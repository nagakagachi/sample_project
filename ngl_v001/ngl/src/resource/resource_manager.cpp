
#include "resource/resource_manager.h"

#include <algorithm>

/*
#include "gfx/resource/mesh_loader_assimp.h"
#include "gfx/resource/texture_loader_directxtex.h"
*/

namespace ngl
{
namespace res
{

	ResourceManager::ResourceManager() = default;

	ResourceManager::~ResourceManager()
	{
		ReleaseCacheAll();
	}

	void ResourceManager::ReleaseCacheAll()
	{
		decltype(res_type_map_) released;
		{
			const auto lock = std::lock_guard(res_map_mutex_);
			released.swap(res_type_map_);
		}
		for (const auto& [type, cache] : released)
		{
			for (const auto& [filename, entry] : cache)
			{
				if (const auto references = entry.handle.use_count(); references > 1)
					std::cout << "[~ResourceManager] Undestroyed resources: " << filename << " (" << references << ")" << std::endl;
			}
		}
	}

	detail::ResourceHolderHandle ResourceManager::FindHandle(const char* res_typename, const char* filename)
	{
		const auto lock = std::lock_guard(res_map_mutex_);
		const auto type = res_type_map_.find(res_typename);
		if (type == res_type_map_.end())
			return {};
		const auto entry = type->second.find(filename);
		if (entry == type->second.end())
			return {};
		if (entry->second.budgeted)
		{
			entry->second.last_use = ++cache_clock_;
			++cache_hits_;
		}
		return entry->second.handle;
	}

	detail::ResourceHolderHandle ResourceManager::Register(const detail::ResourceHolderHandle& handle,
		CacheBytes bytes, bool budgeted)
	{
		const auto lock = std::lock_guard(res_map_mutex_);
		auto* resource = handle->p_res_;
		auto& cache = res_type_map_[resource->GetResourceTypeName()];
		const auto entry = cache.find(resource->GetFileName());
		if (entry != cache.end())
		{
			if (entry->second.budgeted)
			{
				entry->second.last_use = ++cache_clock_;
				++cache_hits_;
			}
			return entry->second.handle;
		}

		// 別スレッドから取得可能になる前に、転送を登録してハンドルを保持する。
		if (resource->IsNeedRenderThreadInitialize())
		{
			fwk::PushCommonRenderCommand([handle](fwk::CommonRenderCommandArgRef arg)
			{
				handle->p_res_->RenderThreadInitialize(arg.command_list->GetDevice(), arg.command_list);
			});
		}
		cache.emplace(resource->GetFileName(), CacheEntry{handle, bytes, ++cache_clock_, budgeted});
		return handle;
	}

	ResourceManager::CacheStats ResourceManager::TrimCache(CacheBytes idle_budget)
	{
		CacheStats stats{};
		std::vector<detail::ResourceHolderHandle> released;
		{
			const auto lock = std::lock_guard(res_map_mutex_);
			struct IdleEntry
			{
				TypedCache* cache;
				TypedCache::iterator entry;
			};
			std::vector<IdleEntry> idle_entries;
			for (auto& [type, cache] : res_type_map_)
			{
				for (auto entry = cache.begin(); entry != cache.end(); ++entry)
				{
					auto& resource = entry->second;
					if (!resource.budgeted)
						continue;
					if (resource.handle.use_count() > 1)
					{
						resource.last_use = ++cache_clock_;
						stats.in_use.cpu += resource.bytes.cpu;
						stats.in_use.gpu += resource.bytes.gpu;
					}
					else
					{
						stats.idle.cpu += resource.bytes.cpu;
						stats.idle.gpu += resource.bytes.gpu;
						idle_entries.push_back({&cache, entry});
						++stats.idle_count;
					}
				}
			}

			const auto evict = [&](const IdleEntry& idle)
			{
				auto& resource = idle.entry->second;
				stats.idle.cpu -= resource.bytes.cpu;
				stats.idle.gpu -= resource.bytes.gpu;
				released.push_back(std::move(resource.handle));
				idle.cache->erase(idle.entry);
				++cache_evictions_;
				--stats.idle_count;
			};
			// 単体で予算を超えるものを先に外し、小さいキャッシュまで失うのを防ぐ。
			std::erase_if(idle_entries, [&](const IdleEntry& idle)
			{
				const auto bytes = idle.entry->second.bytes;
				if (bytes.cpu <= idle_budget.cpu && bytes.gpu <= idle_budget.gpu)
					return false;
				evict(idle);
				return true;
			});

			if (stats.idle.cpu > idle_budget.cpu || stats.idle.gpu > idle_budget.gpu)
			{
				std::sort(idle_entries.begin(), idle_entries.end(), [](const auto& a, const auto& b)
				{
					return a.entry->second.last_use < b.entry->second.last_use;
				});
				for (const auto& idle : idle_entries)
				{
					if (stats.idle.cpu <= idle_budget.cpu && stats.idle.gpu <= idle_budget.gpu)
						break;
					evict(idle);
				}
			}
			stats.hits = cache_hits_;
			stats.evictions = cache_evictions_;
		}
		// 最後のリソース参照はロックの外で解放し、GPU側の破棄はRHIに任せる。
		return stats;
	}

	ResourceManager::CacheBytes ResourceManager::MeasureCacheBytes(const gfx::ResMeshData& mesh)
	{
		const auto& data = mesh.data_;
		CacheBytes size{
			sizeof(mesh) + data.raw_data_mem_.capacity() +
				data.shape_layout_array_.capacity() * sizeof(gfx::MeshShapeLayout) +
				data.shape_array_.capacity() * sizeof(gfx::MeshShapePart) +
				mesh.material_data_array_.capacity() * sizeof(gfx::SurfaceMaterialInfo) +
				mesh.shape_material_index_array_.capacity() * sizeof(int),
			0
		};
		const auto add_buffer = [&](const gfx::MeshShapeGeomBufferBase& stream)
		{
			if (stream.rhi_buffer_.IsValid())
				size.gpu += stream.rhi_buffer_->GetOwnedAllocationBytes();
		};
		for (const auto& shape : data.shape_array_)
		{
			add_buffer(shape.position_);
			add_buffer(shape.normal_);
			add_buffer(shape.tangent_);
			add_buffer(shape.binormal_);
			add_buffer(shape.index_);
			size.cpu += shape.color_.capacity() * sizeof(gfx::MeshShapeVertexData<gfx::VertexColor>) +
				shape.texcoord_.capacity() * sizeof(gfx::MeshShapeVertexData<math::Vec2>);
			for (const auto& color : shape.color_)
				add_buffer(color);
			for (const auto& uv : shape.texcoord_)
				add_buffer(uv);
		}
		return size;
	}

	ResourceManager::CacheBytes ResourceManager::MeasureCacheBytes(const gfx::ResTexture& texture)
	{
		// 転送用のピクセルデータは転送コマンド記録後に解放される。
		return {sizeof(texture), texture.ref_texture_.IsValid() ? texture.ref_texture_->GetOwnedAllocationBytes() : 0};
	}

	// TextureUploadBufferテスト.
	void ResourceManager::AllocTextureUploadIntermediateBufferMemory(rhi::RefBufferDep& ref_buffer, u8*& p_buffer_memory, u64 require_byte_size, rhi::DeviceDep* p_device)
	{
		// UploadBufferの確保関連のMutex.
		auto lock = std::lock_guard<std::mutex>(res_upload_buffer_mutex_);
		
		// Upload一時Buffer生成. 現状は要求1つにつき新規にBufferを生成しているが, プール化と1つのバッファ上にAlignを考慮して配置することで効率化できる.
		rhi::RefBufferDep temporal_upload_buffer;
		temporal_upload_buffer.Reset(new rhi::BufferDep());
		{
			rhi::BufferDep::Desc upload_buffer_desc = {};
			{
				upload_buffer_desc.heap_type = rhi::EResourceHeapType::Upload;
				upload_buffer_desc.initial_state = rhi::EResourceState::General;// D3DではUploadはGeneral(GenericRead)要求.
				upload_buffer_desc.element_byte_size = rhi::align_to(static_cast<u32>(require_byte_size), D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
				upload_buffer_desc.element_count = 1;
			}
			if(!temporal_upload_buffer->Initialize(p_device, upload_buffer_desc))
				assert(false);
		}

		ref_buffer = temporal_upload_buffer;
		// 現状は専用に確保したBufferを先頭から使う. Mapしたまま.
		p_buffer_memory = ref_buffer->MapAs<u8>();
	}
	void ResourceManager::CopyImageDataToUploadIntermediateBuffer(u8* p_buffer_memory,
		const rhi::TextureSubresourceLayoutInfo* p_subresource_layout_array, const rhi::TextureUploadSubresourceInfo* p_subresource_data_array, u32 num_subresource_data) const
	{
		// Subresource毎.
		for(u32 subresource_index = 0; subresource_index < num_subresource_data; ++subresource_index)
		{
			// RowPitchのAlignを考慮してコピー.
			if(p_subresource_layout_array[subresource_index].row_pitch != static_cast<u32>(p_subresource_data_array[subresource_index].rowPitch))
			{
				// 読み取りと書き込みのRowPitchがAlighによってずれている場合はRow毎にコピーする.
				const auto* src_pixel_data = p_subresource_data_array[subresource_index].pixels;
				const auto src_row_pitch = p_subresource_data_array[subresource_index].rowPitch;
				const auto src_slice_pitch = p_subresource_data_array[subresource_index].slicePitch;
				const auto num_row = src_slice_pitch / src_row_pitch;
				for(int row_i = 0; row_i<num_row; ++row_i)
				{
					memcpy(p_buffer_memory + p_subresource_layout_array[subresource_index].byte_offset + (row_i * p_subresource_layout_array[subresource_index].row_pitch),
						src_pixel_data + (row_i * src_row_pitch),
						src_row_pitch);
				}
			}
			else
			{
				// RowPitchが一致している場合はSlice全体コピー.
				memcpy(p_buffer_memory + p_subresource_layout_array[subresource_index].byte_offset, p_subresource_data_array[subresource_index].pixels, p_subresource_data_array[subresource_index].slicePitch);
			}
		}
	}
	
}
}