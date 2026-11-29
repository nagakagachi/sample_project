
#include "render/test_render_path.h"

#include "imgui/imgui_interface.h"

#include "gfx/rendering/global_render_resource.h"
#include "gfx/material/material_shader_manager.h"
#include "util/time/timer.h"

// Pass.
#include "gfx/game_scene.h"
#include "gfx/game_scene.h"
#include "render/task/pass_pre_z.h"
#include "render/task/pass_gbuffer.h"
#include "render/task/pass_cascade_shadow.h"
#include "render/task/pass_linear_depth.h"
#include "render/task/pass_ss_depth_technique.h"
#include "render/task/pass_directional_light_deferred.h"
#include "render/task/pass_after_lighting.h"
#include "render/task/pass_final_composite.h"

#include "render/task/pass_after_gbuffer_injection.h"

#include "render/task/pass_skybox.h"

#include "render/task/pass_async_compute_test.h"
#include "render/task/pass_raytrace_test.h"


namespace ngl::test
{
	auto TestFrameRenderingPath(
			const RenderFrameDesc& render_frame_desc,
			RenderFrameOut& out_frame_out,
			ngl::rtg::RenderTaskGraphManager& rtg_manager,
			ngl::rtg::RtgSubmitCommandSet* out_command_set
		) -> void
	{
		auto* p_device = render_frame_desc.p_device;
		auto* p_cb_pool = p_device->GetConstantBufferPool();
				
		const auto screen_w = render_frame_desc.screen_w;
		const auto screen_h = render_frame_desc.screen_h;
		const float k_near_z = 0.1f;
		const float k_far_z = 10000.0f;
				
		const ngl::gfx::SceneRepresentation* p_scene = render_frame_desc.p_scene;

		// PassにわたすためのView情報.
		render::task::RenderPassViewInfo view_info;
		{
			view_info.camera_pos = render_frame_desc.camera_pos;
			view_info.camera_pose = render_frame_desc.camera_pose;
			view_info.near_z = k_near_z;
			view_info.far_z = k_far_z;
			view_info.camera_fov_y = render_frame_desc.camera_fov_y;
			view_info.aspect_ratio = (float)screen_w / (float)screen_h;

            view_info.view_mat = ngl::math::CalcViewMatrix(view_info.camera_pos, view_info.camera_pose.GetColumn2(), view_info.camera_pose.GetColumn1());
            view_info.proj_mat = ngl::math::CalcReverseInfiniteFarPerspectiveMatrix(view_info.camera_fov_y, view_info.aspect_ratio, view_info.near_z);
            view_info.ndc_z_to_view_z_coef = ngl::math::CalcViewDepthReconstructCoefFromProjectionMatrix(view_info.proj_mat);

            view_info.main_light_dir_ws = render_frame_desc.feature_config.lighting.directional_light_dir;
		}
		
				
		// Update View Constant Buffer.

		auto scene_cb_h = p_cb_pool->Alloc(sizeof(ngl::gfx::CbSceneView));
		// SceneView ConstantBuffer内容更新.
		{
			if (auto* mapped = scene_cb_h->buffer.MapAs<ngl::gfx::CbSceneView>())
			{
				mapped->cb_view_mtx = view_info.view_mat;
				mapped->cb_proj_mtx = view_info.proj_mat;
				mapped->cb_view_inv_mtx = ngl::math::Mat34::Inverse(view_info.view_mat);
				mapped->cb_proj_inv_mtx = ngl::math::Mat44::Inverse(view_info.proj_mat);
				mapped->cb_prev_view_mtx = render_frame_desc.prev_view_mat;
				mapped->cb_prev_view_inv_mtx = ngl::math::Mat34::Inverse(render_frame_desc.prev_view_mat);
				mapped->cb_prev_proj_mtx = render_frame_desc.prev_proj_mat;

				mapped->cb_ndc_z_to_view_z_coef = view_info.ndc_z_to_view_z_coef;

                mapped->cb_render_resolution = math::Vec2i(screen_w, screen_h);
                mapped->cb_render_resolution_inv = math::Vec2(1.0f / screen_w, 1.0f / screen_h);

				mapped->cb_time_sec = std::fmodf(static_cast<float>(ngl::time::Timer::Instance().GetElapsedSec("AppGameTime")), 60.0f*60.0f*24.0f);
                mapped->cb_time_sec_padding = math::Vec3(0.0f, 0.0f, 0.0f);
                mapped->cb_debug_material_emissive_mask_color_tolerance =
                	math::Vec4(
                		render_frame_desc.feature_config.material_debug.debug_emissive_mask_albedo_color.x,
                		render_frame_desc.feature_config.material_debug.debug_emissive_mask_albedo_color.y,
                		render_frame_desc.feature_config.material_debug.debug_emissive_mask_albedo_color.z,
                		render_frame_desc.feature_config.material_debug.debug_emissive_mask_tolerance);
                mapped->cb_debug_material_emissive_param =
                	math::Vec4(
                		render_frame_desc.feature_config.material_debug.debug_emissive_enable ? 1.0f : 0.0f,
                		render_frame_desc.feature_config.material_debug.debug_emissive_intensity,
                		0.0f,
                		0.0f);

                scene_cb_h->buffer.Unmap();
			}
		}
				
		// RtgによるRenderPathの構築.
		{
			time::Timer::Instance().StartTimer("rtg_pass_construct");
			
			// Rtg構築用オブジェクト, 1回の構築-Compile-実行で使い捨てされる.
			ngl::rtg::RenderTaskGraphBuilder rtg_builder(screen_w, screen_h);
				
			ngl::rtg::RtgResourceHandle h_swapchain = {};
			ngl::rtg::RtgResourceHandle h_vsp_irradiance_volume_sh = {};
			// Rtgへ外部リソースの登録.
			{
				if(render_frame_desc.ref_swapchain.IsValid())
				{
					// このRtgの開始時点のStateと終了時にあるべきStateを指定.
					h_swapchain = rtg_builder.RegisterSwapchainResource(render_frame_desc.ref_swapchain, render_frame_desc.ref_swapchain_rtv, render_frame_desc.swapchain_state_prev, render_frame_desc.swapchain_state_next);
				}

				// RDVのIrradianceVolumeは、RDV更新と後段の照明・デバッグで共有する外部リソース。
				if(auto* p_instant_rdv = render_frame_desc.feature_config.gi.p_instant_rdv)
				{
					h_vsp_irradiance_volume_sh = rtg_builder.RegisterExternalResource(
						p_instant_rdv->GetVspIrradianceVolumeSHTextureResource(),
						{}, {},
						p_instant_rdv->GetVspIrradianceVolumeSHTexture(),
						p_instant_rdv->GetVspIrradianceVolumeSHTextureUav(),
						p_instant_rdv->GetVspIrradianceVolumeSHTextureState(),
						ngl::rhi::EResourceState::ShaderRead);
					p_instant_rdv->NotifyVspIrradianceVolumeSHTextureRtgManaged();
				}
				// TODO. any other.
				// ...
			}
			
			// デバッグのためPassの描画ジョブをスキップ.
			constexpr bool k_force_skip_all_pass_render = false;
			
#define ASYNC_COMPUTE_TEST0 0
#define ASYNC_COMPUTE_TEST1 1
			// 1連のRenderPathを構成するPass群を生成し, それらの間のリソース依存関係を構築.
			{
				// AsyncComputeの依存関係の追い越しパターンテスト用.
				ngl::rtg::RtgResourceHandle async_compute_tex0 = {};
#if ASYNC_COMPUTE_TEST0
				// ----------------------------------------
				// AsyncCompute Pass.
				auto* task_test_compute0 = rtg_builder.AppendTaskNode<ngl::render::task::TaskComputeTest>();
				{
					ngl::render::task::TaskComputeTest::SetupDesc setup_desc{};
					{
						setup_desc.w = screen_w;
						setup_desc.h = screen_h;
						
						setup_desc.ref_scene_cbv = sceneview_cbv;
					}
					task_test_compute0->Setup(rtg_builder, p_device, view_info, {}, setup_desc);
					async_compute_tex0 = task_test_compute0->h_work_tex_;
				}
#endif

				// ----------------------------------------
				// Raytrace Pass.
				rtg::RtgResourceHandle h_rt_result = {};
				if(render_frame_desc.p_rt_scene)
				{
					// 外部からRaytraceSceneが渡されていればPassを生成する.
					auto* task_rt_test = rtg_builder.AppendTaskNode<render::task::TaskRtDispatch>();
					{
						render::task::TaskRtDispatch::SetupDesc setup_desc{};
						{
							setup_desc.p_rt_scene = render_frame_desc.p_rt_scene;
						}
						task_rt_test->Setup(rtg_builder, p_device, view_info, setup_desc);

						h_rt_result = task_rt_test->h_rt_result_;
					}
				}

				// ----------------------------------------
				// PreZ Pass.
				auto* task_depth = rtg_builder.AppendTaskNode<ngl::render::task::TaskDepthPass>();
				{
					ngl::render::task::TaskDepthPass::SetupDesc setup_desc{};
					{
						setup_desc.w = screen_w;
						setup_desc.h = screen_h;
						
						setup_desc.scene_cbv = scene_cb_h;

						setup_desc.gfx_scene = p_scene->gfx_scene_;
						setup_desc.p_mesh_proxy_id_array = &p_scene->mesh_proxy_id_array_;
					}
					task_depth->Setup(rtg_builder, p_device, view_info, setup_desc);
					// Renderをスキップテスト.
					task_depth->is_render_skip_debug_ = k_force_skip_all_pass_render;
				}
					
				// ----------------------------------------
				// Linear Depth Pass.
				auto* task_linear_depth = rtg_builder.AppendTaskNode<ngl::render::task::TaskLinearDepthPass>();
				{
					ngl::render::task::TaskLinearDepthPass::SetupDesc setup_desc{};
					{
						setup_desc.w = screen_w;
						setup_desc.h = screen_h;
						
						setup_desc.scene_cbv = scene_cb_h;
					}
					task_linear_depth->Setup(rtg_builder, p_device, view_info, task_depth->h_depth_, async_compute_tex0, setup_desc);
					// Renderをスキップテスト.
					task_linear_depth->is_render_skip_debug_ = k_force_skip_all_pass_render;
				}


                // ----------------------------------------
                // Screen Space Depth Technique Pass.
                auto* task_ss_depth_technique = rtg_builder.AppendTaskNode<ngl::render::task::TaskScreenSpaceDepthTechniquePass>();
                {
                    ngl::render::task::TaskScreenSpaceDepthTechniquePass::SetupDesc setup_desc{};
                    {
                        setup_desc.w = screen_w;
                        setup_desc.h = screen_h;
                        setup_desc.scene_cbv = scene_cb_h;

                        setup_desc.enable_gtao_demo = render_frame_desc.feature_config.gtao_demo.enable;
                    }
					task_ss_depth_technique->Setup(rtg_builder, p_device, view_info, setup_desc, task_depth->h_depth_, task_linear_depth->h_linear_depth_);
                }

				
				ngl::rtg::RtgResourceHandle async_compute_tex1 = {};
#if ASYNC_COMPUTE_TEST1
				// ----------------------------------------
				// AsyncCompute Pass.
				auto* task_test_compute1 = rtg_builder.AppendTaskNode<ngl::render::task::TaskComputeTest>();
				{
					ngl::render::task::TaskComputeTest::SetupDesc setup_desc{};
					{
						setup_desc.w = screen_w;
						setup_desc.h = screen_h;
						
						setup_desc.scene_cbv = scene_cb_h;
					}
					task_test_compute1->Setup(rtg_builder, p_device, view_info, task_linear_depth->h_linear_depth_, setup_desc);
					// Renderをスキップテスト.
					task_test_compute1->is_render_skip_debug_ = k_force_skip_all_pass_render;

					async_compute_tex1 = task_test_compute1->h_work_tex_;
				}
#endif
					
				// ----------------------------------------
				// GBuffer Pass.
				auto* task_gbuffer = rtg_builder.AppendTaskNode<ngl::render::task::TaskGBufferPass>();
				{
					ngl::render::task::TaskGBufferPass::SetupDesc setup_desc{};
					{
						setup_desc.w = screen_w;
						setup_desc.h = screen_h;
						
						setup_desc.scene_cbv = scene_cb_h;
						
						setup_desc.gfx_scene = p_scene->gfx_scene_;
						setup_desc.p_mesh_proxy_id_array = &p_scene->mesh_proxy_id_array_;
					}
					task_gbuffer->Setup(rtg_builder, p_device, view_info, task_depth->h_depth_, async_compute_tex0, setup_desc);
					// Renderをスキップテスト.
					task_gbuffer->is_render_skip_debug_ = k_force_skip_all_pass_render;
				}

                // After GBuffer Injection Pass.
                auto* task_after_gbuffer_injection = rtg_builder.AppendTaskNode<ngl::render::task::TaskAfterGBufferInjection>();
                {
                    ngl::render::task::TaskAfterGBufferInjection::SetupDesc setup_desc{};
                    {
                        setup_desc.w = screen_w;
                        setup_desc.h = screen_h;
                        
                        setup_desc.scene_cbv = scene_cb_h;
                    }
					task_after_gbuffer_injection->Setup(rtg_builder, p_device, view_info, task_depth->h_depth_, setup_desc);
                }
				
				// ----------------------------------------
				// Skybox Pass.
				auto* task_skybox = rtg_builder.AppendTaskNode<ngl::render::task::PassSkybox>();
				{
					ngl::render::task::PassSkybox::SetupDesc setup_desc{};
					{
						setup_desc.w = screen_w;
						setup_desc.h = screen_h;
						
						setup_desc.scene_cbv = scene_cb_h;

						setup_desc.scene = p_scene->gfx_scene_;
						setup_desc.skybox_proxy_id = p_scene->skybox_proxy_id_;// 個別リソースではなくGfxSceneProxyIDを渡してPass側で参照する.
						
						{
							switch (p_scene->sky_debug_mode_)
							{
							case gfx::SceneRepresentation::EDebugMode::SrcCubemap:
								{
									setup_desc.debug_mode = render::task::PassSkybox::EDebugMode::SrcCubemap;
									break;
								}
							case gfx::SceneRepresentation::EDebugMode::IblSpecular:
								{
									setup_desc.debug_mode = render::task::PassSkybox::EDebugMode::IblSpecular;
									break;
								}
							case gfx::SceneRepresentation::EDebugMode::IblDiffuse:
								{
									setup_desc.debug_mode = render::task::PassSkybox::EDebugMode::IblDiffuse;
									break;
								}
							case gfx::SceneRepresentation::EDebugMode::None:
								{
									setup_desc.debug_mode = render::task::PassSkybox::EDebugMode::None;
									break;
								}
							default:
								{
									assert(false);
									break;
								}
							}
						}
						setup_desc.debug_mip_bias = p_scene->sky_debug_mip_bias_;
					}
					
					task_skybox->Setup(rtg_builder, p_device, view_info, setup_desc, task_depth->h_depth_, {});
				}
				
					
				// ----------------------------------------
				// DirectionalShadow Pass.
				auto* task_d_shadow = rtg_builder.AppendTaskNode<ngl::render::task::TaskDirectionalShadowPass>();
				{
					ngl::render::task::TaskDirectionalShadowPass::SetupDesc setup_desc{};
					{
						setup_desc.scene_cbv = scene_cb_h;
						
						setup_desc.gfx_scene = p_scene->gfx_scene_;
						setup_desc.p_mesh_proxy_id_array = &p_scene->mesh_proxy_id_array_;
						
						// Directionalのライト方向テスト.
						setup_desc.directional_light_dir = ngl::math::Vec3::Normalize(render_frame_desc.feature_config.lighting.directional_light_dir);

						setup_desc.dbg_per_cascade_multithread = render_frame_desc.debug_multithread_cascade_shadow;
					}
					task_d_shadow->Setup(rtg_builder, p_device, view_info, setup_desc);
					// Renderをスキップテスト.
					task_d_shadow->is_render_skip_debug_ = k_force_skip_all_pass_render;
				}
					
                
                    
                    // InstantRdv Begin Pass.
                    auto* task_instant_rdv_begin = rtg_builder.AppendTaskNode<ngl::render::app::RenderTaskInstantRdvBegin>();
                    {
                        ngl::render::app::RenderTaskInstantRdvBegin::SetupDesc setup_desc{};
                        {
							setup_desc.w = screen_w;
							setup_desc.h = screen_h;
                            
							setup_desc.scene_cbv = scene_cb_h;

							setup_desc.p_instant_rdv = render_frame_desc.feature_config.gi.p_instant_rdv;
                            setup_desc.h_vsp_irradiance_volume_sh = h_vsp_irradiance_volume_sh;
                        }
                        task_instant_rdv_begin->Setup(rtg_builder, p_device, view_info, setup_desc);
                    }
                    // InstantRdv View BBV Occupancy Injection Pass.
                    auto* task_instant_rdv_view_bbv_occupancy_injection = rtg_builder.AppendTaskNode<ngl::render::app::RenderTaskInstantRdvViewBbvOccupancyInjection>();
                    {
                        ngl::render::app::RenderTaskInstantRdvViewBbvOccupancyInjection::SetupDesc setup_desc{};
                        {
							setup_desc.w = screen_w;
							setup_desc.h = screen_h;
                            
							setup_desc.scene_cbv = scene_cb_h;
							setup_desc.p_instant_rdv = render_frame_desc.feature_config.gi.p_instant_rdv;

                            // main view DepthBuffer登録.
                            {
								setup_desc.depth_buffer_info.primary.view_mat = view_info.view_mat;
								setup_desc.depth_buffer_info.primary.proj_mat = view_info.proj_mat;
								setup_desc.depth_buffer_info.primary.atlas_offset = math::Vec2i(0,0);
								setup_desc.depth_buffer_info.primary.atlas_resolution = math::Vec2i(screen_w, screen_h);
								setup_desc.depth_buffer_info.primary.h_depth = task_depth->h_depth_;

								setup_desc.depth_buffer_info.primary.is_enable_injection_pass =
									(render_frame_desc.feature_config.gi.enable_instant_rdv_all_injection_pass && render_frame_desc.feature_config.gi.enable_instant_rdv_main_view_injection_pass) && true;// MainView Voxel充填利用するか.
								setup_desc.depth_buffer_info.primary.is_enable_removal_pass =
									(render_frame_desc.feature_config.gi.enable_instant_rdv_all_removal_pass && render_frame_desc.feature_config.gi.enable_instant_rdv_main_view_removal_pass) && true;// MainView Voxel除去に利用するか.
                            }

                            // ShadowMapのDepthBuffer登録. 高速化のためにフレーム毎にカスケードスキップするのもありかもしれない.
							for( int cascade_idx = 0; cascade_idx < task_d_shadow->csm_param_.k_cascade_count; ++cascade_idx )
                            {
                                ngl::render::app::InjectionSourceDepthBufferViewInfo shadow_depth_info{};
                                {
									shadow_depth_info.view_mat = task_d_shadow->csm_param_.light_view_mtx[cascade_idx];
									shadow_depth_info.proj_mat = task_d_shadow->csm_param_.light_ortho_mtx[cascade_idx];
									shadow_depth_info.atlas_offset = math::Vec2i(task_d_shadow->csm_param_.cascade_tile_offset_x[cascade_idx], task_d_shadow->csm_param_.cascade_tile_offset_y[cascade_idx]);
									shadow_depth_info.atlas_resolution = math::Vec2i(task_d_shadow->csm_param_.cascade_tile_size_x[cascade_idx], task_d_shadow->csm_param_.cascade_tile_size_y[cascade_idx]);
									shadow_depth_info.h_depth = task_d_shadow->h_shadow_depth_atlas_;
                                    
									shadow_depth_info.is_enable_injection_pass =
										(render_frame_desc.feature_config.gi.enable_instant_rdv_all_injection_pass && render_frame_desc.feature_config.gi.enable_instant_rdv_shadow_view_injection_pass) && true;// ShadowView Voxel充填に利用するか.
									shadow_depth_info.is_enable_removal_pass =
										(render_frame_desc.feature_config.gi.enable_instant_rdv_all_removal_pass && render_frame_desc.feature_config.gi.enable_instant_rdv_shadow_view_removal_pass) && true;// ShadowView Voxel除去に利用するか.
                                }

									setup_desc.depth_buffer_info.sub_array.push_back(shadow_depth_info);
                            }   
                        }
                        task_instant_rdv_view_bbv_occupancy_injection->Setup(rtg_builder, p_device, view_info, setup_desc);
                    }
                    // InstantRdv Update.
                    auto* task_instant_rdv_update = rtg_builder.AppendTaskNode<ngl::render::app::RenderTaskInstantRdvUpdate>();
                    {
                        ngl::render::app::RenderTaskInstantRdvUpdate::SetupDesc setup_desc{};
                        {
							setup_desc.w = screen_w;
							setup_desc.h = screen_h;
                            
							setup_desc.scene_cbv = scene_cb_h;

							setup_desc.p_instant_rdv = render_frame_desc.feature_config.gi.p_instant_rdv;
                            setup_desc.gi_sample_mode = render_frame_desc.feature_config.gi.sample_mode;
                            setup_desc.h_vsp_irradiance_volume_sh = h_vsp_irradiance_volume_sh;
                             
                            // main view.
							setup_desc.h_depth = task_depth->h_depth_;
                        }
                        task_instant_rdv_update->Setup(rtg_builder, p_device, view_info, setup_desc);
                    }
                    ngl::render::app::RenderTaskInstantRdvDebug* task_instant_rdv_debug = nullptr;



				// ----------------------------------------
				// Deferred Lighting Pass.
				auto* task_light = rtg_builder.AppendTaskNode<ngl::render::task::TaskLightPass>();
				{
					ngl::render::task::TaskLightPass::SetupDesc setup_desc{};
					{
						setup_desc.w = screen_w;
						setup_desc.h = screen_h;
						
						setup_desc.scene_cbv = scene_cb_h;
						setup_desc.ref_shadow_cbv = task_d_shadow->shadow_sample_cbh_;
						
						setup_desc.scene = p_scene->gfx_scene_;
						setup_desc.skybox_proxy_id = p_scene->skybox_proxy_id_;
						
                        setup_desc.d_lit_intensity = render_frame_desc.feature_config.lighting.directional_light_intensity;
                        setup_desc.sky_lit_intensity = render_frame_desc.feature_config.lighting.sky_light_intensity;

                        setup_desc.p_instant_rdv = render_frame_desc.feature_config.gi.p_instant_rdv;
                        setup_desc.h_vsp_irradiance_volume_sh = h_vsp_irradiance_volume_sh;
                        setup_desc.gi_sample_mode = render_frame_desc.feature_config.gi.sample_mode;
                        setup_desc.is_enable_sky_visibility = render_frame_desc.feature_config.gi.enable_sky_visibility;
                        setup_desc.is_enable_radiance = render_frame_desc.feature_config.gi.enable_radiance;
                        setup_desc.probe_sample_offset_view = render_frame_desc.feature_config.gi.probe_sample_offset_view;
                        setup_desc.probe_sample_offset_surface_normal = render_frame_desc.feature_config.gi.probe_sample_offset_surface_normal;
                        setup_desc.probe_sample_offset_bent_normal = render_frame_desc.feature_config.gi.probe_sample_offset_bent_normal;
                        setup_desc.dbg_view_instant_rdv_sky_visibility = render_frame_desc.debugview_instant_rdv_sky_visibility;
                        
						setup_desc.enable_feedback_blur_test = render_frame_desc.debugview_enable_feedback_blur_test;
					}
					task_light->Setup(rtg_builder, p_device, view_info,
					task_skybox->h_light_,
						task_gbuffer->h_gb0_, task_gbuffer->h_gb1_, task_gbuffer->h_gb2_, task_gbuffer->h_gb3_,
						task_gbuffer->h_velocity_, task_linear_depth->h_linear_depth_, render_frame_desc.h_prev_lit,
						task_d_shadow->h_shadow_depth_atlas_, task_ss_depth_technique->h_gtao_bent_normal_,
						async_compute_tex1,
						task_ss_depth_technique->h_bent_normal_,
						setup_desc);
					// Renderをスキップテスト.
					task_light->is_render_skip_debug_ = k_force_skip_all_pass_render;
				}

                    task_instant_rdv_debug = rtg_builder.AppendTaskNode<ngl::render::app::RenderTaskInstantRdvDebug>();
                    {
                        ngl::render::app::RenderTaskInstantRdvDebug::SetupDesc setup_desc{};
                        {
                            setup_desc.w = screen_w;
                            setup_desc.h = screen_h;

                            setup_desc.scene_cbv = scene_cb_h;
                            setup_desc.p_instant_rdv = render_frame_desc.feature_config.gi.p_instant_rdv;
                            setup_desc.h_depth = task_depth->h_depth_;
                            setup_desc.h_color = task_light->h_light_;
                            setup_desc.h_vsp_irradiance_volume_sh = h_vsp_irradiance_volume_sh;
                        }
                        task_instant_rdv_debug->Setup(rtg_builder, p_device, view_info, setup_desc);
                    }

				// ----------------------------------------
				// After Lighting Pass.
                    auto* task_instant_rdv_view_bbv_radiance_injection = rtg_builder.AppendTaskNode<ngl::render::app::RenderTaskInstantRdvViewBbvRadianceInjection>();
                    {
                        ngl::render::app::RenderTaskInstantRdvViewBbvRadianceInjection::SetupDesc setup_desc{};
                        {
                            setup_desc.w = screen_w;
                            setup_desc.h = screen_h;

                            setup_desc.scene_cbv = scene_cb_h;
                            setup_desc.p_instant_rdv = render_frame_desc.feature_config.gi.p_instant_rdv;

                            setup_desc.view_info.view_mat = view_info.view_mat;
                            setup_desc.view_info.proj_mat = view_info.proj_mat;
                            setup_desc.view_info.atlas_offset = math::Vec2i(0, 0);
                            setup_desc.view_info.atlas_resolution = math::Vec2i(screen_w, screen_h);
                            setup_desc.view_info.h_depth = task_depth->h_depth_;
                            setup_desc.view_info.h_color = task_light->h_light_;
                            setup_desc.view_info.is_enable_radiance_injection_pass =
                                (render_frame_desc.feature_config.gi.enable_instant_rdv_all_injection_pass && render_frame_desc.feature_config.gi.enable_instant_rdv_main_view_injection_pass) && true;
                        }
                        task_instant_rdv_view_bbv_radiance_injection->Setup(rtg_builder, p_device, view_info, setup_desc);
                    }

				auto* task_after_light = rtg_builder.AppendTaskNode<ngl::render::task::TaskAfterLightPass>();
				{
					ngl::render::task::TaskAfterLightPass::SetupDesc setup_desc{};
					{
						setup_desc.w = screen_w;
						setup_desc.h = screen_h;
						
						setup_desc.scene_cbv = scene_cb_h;

                        setup_desc.p_instant_rdv = render_frame_desc.feature_config.gi.p_instant_rdv;
                        setup_desc.h_vsp_irradiance_volume_sh = h_vsp_irradiance_volume_sh;
					}
					task_after_light->Setup(rtg_builder, p_device, view_info,
					task_light->h_light_, task_depth->h_depth_,
						setup_desc);
					// Renderをスキップテスト.
					task_after_light->is_render_skip_debug_ = k_force_skip_all_pass_render;
				}

				// ----------------------------------------
				// Final Composite to Swapchain.
				if(!h_swapchain.IsInvalid())
				{
					// Swapchainが指定されている場合のみ最終Passを登録.
					auto* task_final = rtg_builder.AppendTaskNode<ngl::render::task::TaskFinalPass>();
					{
						// GBufferデバッグ表示用のリソース.
						rtg::RtgResourceHandle debug_gbuffer0 = {};
						rtg::RtgResourceHandle debug_gbuffer1 = {};
						rtg::RtgResourceHandle debug_gbuffer2 = {};
						rtg::RtgResourceHandle debug_gbuffer3 = {};
						if(render_frame_desc.debugview_gbuffer || (0<=render_frame_desc.debugview_general_debug_buffer))
						{
							debug_gbuffer0 = task_gbuffer->h_gb0_;
							debug_gbuffer1 = task_gbuffer->h_gb1_;
							debug_gbuffer2 = task_gbuffer->h_gb2_;
							debug_gbuffer3 = task_gbuffer->h_gb3_;
						}
						rtg::RtgResourceHandle debug_dshadow = {};
						if(render_frame_desc.debugview_dshadow || (0<=render_frame_desc.debugview_general_debug_buffer))
						{
							debug_dshadow = task_d_shadow->h_shadow_depth_atlas_;
						}
						
						ngl::render::task::TaskFinalPass::SetupDesc setup_desc{};
						{
							setup_desc.w = screen_w;
							setup_desc.h = screen_h;
						
							setup_desc.scene_cbv = scene_cb_h;

							setup_desc.debugview_halfdot_gray = render_frame_desc.debugview_halfdot_gray;
							setup_desc.debugview_subview_result = render_frame_desc.debugview_subview_result;
							setup_desc.debugview_raytrace_result = render_frame_desc.debugview_raytrace_result;

							setup_desc.debugview_gbuffer = render_frame_desc.debugview_gbuffer;
							setup_desc.debugview_dshadow = render_frame_desc.debugview_dshadow;

                            setup_desc.debugview_general_debug_buffer = render_frame_desc.debugview_general_debug_buffer;
                            setup_desc.debugview_general_debug_channel = render_frame_desc.debugview_general_debug_channel;
                            setup_desc.debugview_general_debug_rate = render_frame_desc.debugview_general_debug_rate;
						}
						
                        rtg::RtgResourceHandle general_debug_tex = {};
                        {
                            // 汎用デバッグテクスチャ指定.
                            switch(render_frame_desc.debugview_general_debug_buffer)
                            {
                            case EDebugBufferMode::GBuffer0:
                                general_debug_tex = debug_gbuffer0;
                                break;
                            case EDebugBufferMode::GBuffer1:
                                general_debug_tex = debug_gbuffer1;
                                break;
                            case EDebugBufferMode::GBuffer2:
                                general_debug_tex = debug_gbuffer2;
                                break;
                            case EDebugBufferMode::GBuffer3:
                                general_debug_tex = debug_gbuffer3;
                                break;
                            case EDebugBufferMode::HardwareDepth:
								general_debug_tex = task_depth->h_depth_;
                                break;

                            case EDebugBufferMode::DirectionalShadowAtlas:
                                general_debug_tex = debug_dshadow;
                                break;
                                
                            case EDebugBufferMode::GtaoDemo:
								general_debug_tex = task_ss_depth_technique->h_gtao_bent_normal_;
                                break;
                            case EDebugBufferMode::BentNormalTest:
								general_debug_tex = task_ss_depth_technique->h_bent_normal_;
                                break;
                            case EDebugBufferMode::InstantRdvDebugTexture:
                                if(task_instant_rdv_debug)
                                    general_debug_tex = task_instant_rdv_debug->h_work_;
                                break;
                            default:
                                break;
                            }
                        }
                        

						task_final->Setup(rtg_builder, p_device, view_info, h_swapchain,
							task_gbuffer->h_depth_, task_linear_depth->h_linear_depth_, task_light->h_light_,
							render_frame_desc.h_other_graph_out_tex, h_rt_result,
							debug_gbuffer0, debug_gbuffer1, debug_gbuffer2, debug_gbuffer3,
							debug_dshadow,

                            general_debug_tex,

							render_frame_desc.ref_test_tex_srv,

							setup_desc);
						// Renderをスキップテスト.
						task_final->is_render_skip_debug_ = k_force_skip_all_pass_render;
					}
				}

                // 履歴用の照明バッファを汚さないよう、最終合成後に線を重ねる。
                if (render_frame_desc.debugview_mesh_wireframe && !k_force_skip_all_pass_render &&
                    !h_swapchain.IsInvalid() &&
                    rtg_builder.GetResourceHandleDesc(h_swapchain).desc.format == gfx::MaterialPassPsoCreator_wireframe::k_color_format)
                {
                    class TaskMeshWireframe : public rtg::IGraphicsTaskNode
                    {
                    public:
                        TaskMeshWireframe() { SetDebugNodeName("Mesh Wireframe"); }
                    };
                    auto* task_wireframe = rtg_builder.AppendTaskNode<TaskMeshWireframe>();
                    const auto h_color = rtg_builder.RecordResourceAccess(*task_wireframe, h_swapchain, rtg::AccessType::RENDER_TARGET);
                    const auto h_depth = rtg_builder.RecordResourceAccess(*task_wireframe, task_depth->h_depth_, rtg::AccessType::DEPTH_TARGET);
                    rtg_builder.RegisterTaskNodeRenderFunction(task_wireframe,
                        [task_wireframe, h_color, h_depth, scene_cb_h, p_scene](rtg::RenderTaskGraphBuilder& builder, rtg::TaskGraphicsCommandListAllocator allocator)
                        {
                            allocator.Alloc(1);
                            auto* command_list = allocator.GetOrCreate(0);
                            NGL_RHI_GPU_SCOPED_EVENT_MARKER(command_list, "Mesh Wireframe");
                            const auto color = builder.GetAllocatedResource(task_wireframe, h_color);
                            const auto depth = builder.GetAllocatedResource(task_wireframe, h_depth);
                            const rhi::RenderTargetViewDep* rtv = color.rtv_.Get();
                            command_list->SetRenderTargets(&rtv, 1, depth.dsv_.Get());
                            gfx::helper::SetFullscreenViewportAndScissor(command_list, depth.tex_->GetWidth(), depth.tex_->GetHeight());

                            gfx::RenderMeshResource resources = {};
                            resources.cbv_sceneview = {"cb_ngl_sceneview", &scene_cb_h->cbv};
                            gfx::RenderMeshWithMaterial(*command_list, gfx::MaterialPassPsoCreator_wireframe::k_name,
                                p_scene->gfx_scene_, p_scene->mesh_proxy_id_array_, resources);
                        });
                }

				// ImGuiの描画用Taskを登録.
				if(!h_swapchain.IsInvalid())
				{
					imgui::ImguiInterface::Instance().AppendImguiRenderTask(rtg_builder, h_swapchain);
				}
					
				// 次回フレームへの伝搬. 次回フレームでは h_prev_light によって前回フレームリソースを利用できる.
				{
					out_frame_out.h_propagate_lit = rtg_builder.PropagateResourceToNextFrame(task_light->h_light_);
				}
			}
			out_frame_out.stat_rtg_construct_sec = static_cast<float>(time::Timer::Instance().GetElapsedSec("rtg_pass_construct"));
			
			// 構築したRtgをCompile.
			//	ここでリソース依存関係とBarrier, 非同期コンピュート同期, リソース再利用などが確定する.
			time::Timer::Instance().StartTimer("rtg_manager_compile");
			rtg_manager.Compile(rtg_builder);
			out_frame_out.stat_rtg_compile_sec = static_cast<float>(time::Timer::Instance().GetElapsedSec("rtg_manager_compile"));
				
			// Rtgを実行し構成TaskのRender処理Lambdaを実行, CommandListを生成する.
			//	Compileによってリソースプールのステートが更新され, その後にCompileされたGraphはそれを前提とするため, Graphは必ずExecuteする必要がある.
			//	各TaskのRender処理Lambdaはそれぞれ別スレッドで並列実行される可能性がある.
			thread::JobSystem* p_job_system = (render_frame_desc.debug_multithread_render_pass)? rtg_manager.GetJobSystem() : nullptr;
			time::Timer::Instance().StartTimer("rtg_builder_execute");
			rtg_builder.Execute(out_command_set, p_job_system);
			out_frame_out.stat_rtg_execute_sec = static_cast<float>(time::Timer::Instance().GetElapsedSec("rtg_builder_execute"));
		}
	}
}
