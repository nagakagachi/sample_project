#pragma once

#include <memory>
#include <vector>
#include <string>
#include <unordered_map>
#include <functional>
#include <type_traits>

#include <thread>
#include <mutex>


#include "math/math.h"
#include "util/noncopyable.h"
#include "util/singleton.h"

#include "rhi/d3d12/device.d3d12.h"


// resource base.
#include "resource.h"

// resource derived.
#include "gfx/resource/resource_shader.h"

#include "gfx/resource/resource_mesh.h"

#include "gfx/resource/resource_texture.h"

// Res読み込み時の描画スレッド処理を汎用のRenderCommandで実行する.
#include "framework/gfx_render_command_manager.h"

namespace ngl
{
namespace gfx
{
	class ResMeshData;
	class ResShader;
}

namespace res
{

	// メッシュとテクスチャの未使用分を、CPUとGPUの予算内で保持する。
	class ResourceManager : public ngl::Singleton<ResourceManager>
	{
	private:
		// ----------------------------------------------------------------------------------------------------------------------------
		// タイプ毎のロード実装.
		
		// ResShader ロード処理実装部.
		bool LoadResourceImpl(rhi::DeviceDep* p_device, gfx::ResShader* p_res, gfx::ResShader::LoadDesc* p_desc);
		// ResMeshData ロード処理実装部.
		bool LoadResourceImpl(rhi::DeviceDep* p_device, gfx::ResMeshData* p_res, gfx::ResMeshData::LoadDesc* p_desc);
		// ResTextureData ロード処理実装部. DDS or WIC.
		bool LoadResourceImpl(rhi::DeviceDep* p_device, gfx::ResTexture* p_res, gfx::ResTexture::LoadDesc* p_desc);

		// ----------------------------------------------------------------------------------------------------------------------------
		
	public:
		ResourceManager();

		~ResourceManager();

		// Cacheされたリソースをすべて解放. ただし外部で参照が残っている場合はその参照が消えるまでは実体は破棄されない.
		void ReleaseCacheAll();

		struct CacheBytes
		{
			u64 cpu = 0;
			u64 gpu = 0;
		};
		struct CacheStats
		{
			CacheBytes in_use;
			CacheBytes idle;
			u64 hits = 0;
			u64 evictions = 0;
			u64 idle_count = 0;
		};
		static constexpr int k_default_cpu_cache_mib = 256;
		static constexpr int k_default_gpu_cache_mib = 512;

		// 描画スレッドとの同期後に、キャッシュだけが保持するエントリを回収する。
		CacheStats TrimCache(CacheBytes idle_budget);
	public:
		// Load.
		// RES_TYPE は ngl::res::Resource 継承クラス.
		template<typename RES_TYPE>
		ResourceHandle<RES_TYPE> LoadResource(rhi::DeviceDep* p_device, const char* filename, typename RES_TYPE::LoadDesc* p_desc);

	public:
		// TextureUpload用の一時Buffer上メモリを確保.
		void AllocTextureUploadIntermediateBufferMemory(rhi::RefBufferDep& ref_buffer, u8*& p_buffer_memory, u64 require_byte_size, rhi::DeviceDep* p_device);
		// TextureUpload用の一時Buffer上に適切に配置されたイメージデータをテクスチャにコピーする.
		void CopyImageDataToUploadIntermediateBuffer(u8* p_buffer_memory, const rhi::TextureSubresourceLayoutInfo* p_subresource_layout_array, const rhi::TextureUploadSubresourceInfo* p_subresource_data_array, u32 num_subresource_data) const;
		
	private:
		struct CacheEntry
		{
			detail::ResourceHolderHandle handle;
			CacheBytes bytes;
			u64 last_use = 0;
			bool budgeted = false;
		};
		using TypedCache = std::unordered_map<std::string, CacheEntry>;
		detail::ResourceHolderHandle FindHandle(const char* res_typename, const char* filename);
		detail::ResourceHolderHandle Register(const detail::ResourceHolderHandle& handle,
			CacheBytes bytes, bool budgeted);

		static CacheBytes MeasureCacheBytes(const gfx::ResMeshData& mesh);
		static CacheBytes MeasureCacheBytes(const gfx::ResTexture& texture);

		std::unordered_map<std::string, TypedCache> res_type_map_;
		std::mutex res_map_mutex_;
		u64 cache_clock_ = 0;
		u64 cache_hits_ = 0;
		u64 cache_evictions_ = 0;
		std::mutex res_upload_buffer_mutex_;
	};




	// Load処理Template部.
	template<typename RES_TYPE>
	ResourceHandle<RES_TYPE> ResourceManager::LoadResource(rhi::DeviceDep* p_device, const char* filename, typename RES_TYPE::LoadDesc* p_desc)
	{
		// 登録済みか検索.
		auto exist_handle = FindHandle(RES_TYPE::k_resource_type_name, filename);
		if (exist_handle.get())
		{
			// あれば返却.
			return ResourceHandle<RES_TYPE>(exist_handle);
		}

		// 存在しない場合は読み込み.

		// 新規生成.
		auto p_res = new RES_TYPE();
		res::ResourcePrivateAccess::SetResourceInfo(p_res, filename);


		// Resourceタイプ別のロード処理.
		if (!LoadResourceImpl(p_device, p_res, p_desc))
		{
			delete p_res;
			return {};
		}

		// Handle生成.
		auto handle = ResourceHandle(p_res);
		constexpr bool budgeted = std::is_same_v<RES_TYPE, gfx::ResMeshData> || std::is_same_v<RES_TYPE, gfx::ResTexture>;
		CacheBytes bytes{};
		if constexpr (budgeted)
			bytes = MeasureCacheBytes(*p_res);

		auto registered = Register(ResourcePrivateAccess::GetRawHandle(handle), bytes, budgeted);
		return ResourceHandle<RES_TYPE>(registered);
	}
	
}
}
