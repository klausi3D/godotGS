# Generated Coupling Report

This report is generated from static source heuristics. It is useful for architecture reasoning, not as a perfect semantic model.

## Scope

- Source files scanned: `436`
- Subsystems scanned: `17`
- Local include edges: `1437`
- Symbol-reference edges: `3714`

## Top Outgoing Include Dependencies

| File | Local include edges |
| --- | ---: |
| `renderer/gaussian_splat_renderer.cpp` | 48 |
| `register_types.cpp` | 46 |
| `renderer/gaussian_splat_renderer.h` | 36 |
| `renderer/resident_instance_contract_publisher.cpp` | 32 |
| `core/gaussian_streaming.cpp` | 23 |
| `renderer/render_pipeline_stages.cpp` | 23 |
| `renderer/tile_renderer.cpp` | 22 |
| `interfaces/gpu_sorting_pipeline.cpp` | 21 |
| `nodes/gaussian_splat_node_3d.cpp` | 20 |
| `renderer/render_diagnostics_orchestrator.cpp` | 17 |
| `renderer/render_sorting_orchestrator.cpp` | 17 |
| `renderer/render_types/render_facade_state_types.h` | 17 |
| `io/gaussian_splat_world_io.cpp` | 16 |
| `renderer/tile_render_resolve.cpp` | 16 |
| `interfaces/gpu_culler.cpp` | 15 |

## Top Incoming Include Dependencies

| File | Incoming local includes |
| --- | ---: |
| `logger/gs_logger.h` | 75 |
| `core/gaussian_data.h` | 56 |
| `core/gs_vector_alloc.h` | 49 |
| `renderer/gaussian_gpu_layout.h` | 45 |
| `core/gs_project_settings.h` | 43 |
| `renderer/gaussian_splat_renderer.h` | 38 |
| `core/gaussian_splat_asset.h` | 25 |
| `core/gaussian_splat_scene_director.h` | 25 |
| `interfaces/sync_policy.h` | 23 |
| `renderer/gpu_sorting_config.h` | 21 |
| `core/gaussian_splat_manager.h` | 20 |
| `core/gaussian_streaming.h` | 20 |
| `renderer/gpu_debug_utils.h` | 17 |
| `renderer/tile_renderer.h` | 17 |
| `nodes/gaussian_splat_node_3d.h` | 16 |

## GaussianSplatRenderer Direct-Access Hotspots

Files with explicit `GaussianSplatRenderer *`, renderer header includes, or `get_*_state()` calls.

| File | Renderer* mentions | `get_*_state()` calls | Includes renderer header |
| --- | ---: | ---: | :---: |
| `core/gaussian_splat_scene_director.cpp` | 31 | 3 | yes |
| `core/gaussian_splat_scene_director.h` | 28 | 0 |  |
| `core/gaussian_streaming.h` | 0 | 7 |  |
| `core/performance_monitors.cpp` | 79 | 3 | yes |
| `core/performance_monitors.h` | 7 | 0 |  |
| `core/scene_director_renderer_lifecycle.h` | 1 | 0 |  |
| `core/scene_director_sphere_effectors.cpp` | 3 | 0 | yes |
| `core/streaming_diagnostics_surface.cpp` | 0 | 2 |  |
| `editor/gaussian_editor_plugin.h` | 0 | 0 | yes |
| `editor/gaussian_editor_services.cpp` | 0 | 0 | yes |
| `editor/gaussian_inspector_plugins.cpp` | 2 | 0 | yes |
| `interfaces/debug_overlay_system.cpp` | 15 | 3 | yes |
| `interfaces/debug_overlay_system.h` | 15 | 0 | yes |
| `interfaces/gpu_sorting_pipeline.cpp` | 1 | 1 | yes |
| `interfaces/gpu_sorting_pipeline.h` | 1 | 0 |  |
| `interfaces/interactive_state_manager.cpp` | 11 | 1 | yes |
| `interfaces/interactive_state_manager.h` | 11 | 0 |  |
| `interfaces/output_compositor.cpp` | 1 | 0 | yes |
| `interfaces/output_compositor.h` | 1 | 0 |  |
| `nodes/gaussian_splat_debug_hud.cpp` | 0 | 0 | yes |
| `nodes/gaussian_splat_node_3d.cpp` | 1 | 0 | yes |
| `nodes/gaussian_splat_node_3d.h` | 1 | 0 |  |
| `nodes/gaussian_splat_node_helpers.cpp` | 8 | 2 | yes |
| `nodes/gaussian_splat_node_helpers.h` | 3 | 0 |  |
| `nodes/gaussian_splat_performance_overlay.cpp` | 2 | 0 | yes |
| `nodes/gaussian_splat_performance_overlay.h` | 1 | 0 |  |
| `nodes/gaussian_splat_world_3d.cpp` | 0 | 0 | yes |
| `register_types.cpp` | 0 | 0 | yes |
| `renderer/debug_overlay_methods.cpp` | 0 | 0 | yes |
| `renderer/gaussian_splat_renderer.cpp` | 4 | 43 | yes |
| `renderer/gaussian_splat_renderer.h` | 5 | 4 |  |
| `renderer/gaussian_splat_renderer_bindings.cpp` | 0 | 1 | yes |
| `renderer/gs_deformation_frame.h` | 1 | 0 |  |
| `renderer/hlod_light_view_world_cut.cpp` | 0 | 0 | yes |
| `renderer/instance_pipeline_contract.h` | 0 | 0 | yes |
| `renderer/render_config_orchestrator.h` | 0 | 0 | yes |
| `renderer/render_data_orchestrator.cpp` | 0 | 1 | yes |
| `renderer/render_data_orchestrator.h` | 2 | 0 | yes |
| `renderer/render_debug_state_orchestrator.cpp` | 1 | 2 |  |
| `renderer/render_debug_state_orchestrator.h` | 2 | 0 | yes |
| `renderer/render_device_orchestrator.cpp` | 1 | 0 |  |
| `renderer/render_device_orchestrator.h` | 2 | 0 | yes |
| `renderer/render_diagnostics_orchestrator.cpp` | 3 | 5 |  |
| `renderer/render_diagnostics_orchestrator.h` | 2 | 0 | yes |
| `renderer/render_instancing_orchestrator.cpp` | 1 | 18 |  |
| `renderer/render_instancing_orchestrator.h` | 2 | 0 | yes |
| `renderer/render_output_orchestrator.cpp` | 0 | 2 |  |
| `renderer/render_output_orchestrator.h` | 2 | 0 | yes |
| `renderer/render_pipeline_stages.cpp` | 20 | 35 |  |
| `renderer/render_pipeline_stages.h` | 2 | 0 | yes |
| `renderer/render_quality_orchestrator.cpp` | 0 | 1 |  |
| `renderer/render_quality_orchestrator.h` | 2 | 0 | yes |
| `renderer/render_resource_orchestrator.h` | 2 | 0 | yes |
| `renderer/render_sorting_orchestrator.cpp` | 4 | 17 | yes |
| `renderer/render_sorting_orchestrator.h` | 2 | 0 | yes |
| `renderer/render_streaming_orchestrator.cpp` | 1 | 4 |  |
| `renderer/render_streaming_orchestrator.h` | 2 | 0 | yes |
| `renderer/rendering_diagnostics.cpp` | 6 | 0 | yes |
| `renderer/rendering_diagnostics.h` | 6 | 0 |  |
| `renderer/resident_instance_contract_publisher.cpp` | 7 | 20 | yes |
| `renderer/resident_instance_contract_publisher.h` | 1 | 0 |  |

## Top Renderer State Accessors

| File | Accessors |
| --- | --- |
| `renderer/gaussian_splat_renderer.cpp` | `get_cache_state` x1, `get_debug_state` x2, `get_device_state` x3, `get_frame_state` x2, `get_global_atlas_state` x1, `get_interactive_state` x2, `get_painterly_refusal_state` x2, `get_performance_state` x2, `get_pipeline_state` x2, `get_resource_state` x9, `get_scene_state` x4, `get_sorting_state` x3, `get_streaming_state` x4, `get_subsystem_state` x5, `get_view_state` x1 |
| `renderer/render_pipeline_stages.cpp` | `get_cache_state` x5, `get_debug_state` x10, `get_frame_state` x1, `get_performance_state` x1, `get_resource_state` x3, `get_scene_state` x2, `get_streaming_state` x6, `get_tile_renderer_state` x3, `get_view_state` x4 |
| `renderer/resident_instance_contract_publisher.cpp` | `get_device_state` x3, `get_resource_state` x14, `get_scene_state` x1, `get_subsystem_state` x2 |
| `renderer/render_instancing_orchestrator.cpp` | `get_cache_state` x1, `get_debug_state` x5, `get_device_state` x2, `get_resource_state` x6, `get_scene_state` x3, `get_streaming_state` x1 |
| `renderer/render_sorting_orchestrator.cpp` | `get_device_state` x2, `get_resource_state` x1, `get_scene_state` x2, `get_sorting_state` x1, `get_streaming_state` x8, `get_test_data_state` x1, `get_view_state` x2 |
| `core/gaussian_streaming.h` | `get_global_atlas_state` x7 |
| `renderer/render_diagnostics_orchestrator.cpp` | `get_scene_state` x3, `get_streaming_state` x2 |
| `renderer/gaussian_splat_renderer.h` | `get_frame_state` x2, `get_view_state` x2 |
| `renderer/render_streaming_orchestrator.cpp` | `get_global_atlas_state` x2, `get_scene_state` x2 |
| `core/gaussian_splat_scene_director.cpp` | `get_resource_state` x3 |
| `core/performance_monitors.cpp` | `get_debug_state` x1, `get_frame_state` x1, `get_performance_state` x1 |
| `interfaces/debug_overlay_system.cpp` | `get_debug_state` x2, `get_device_state` x1 |
| `core/streaming_diagnostics_surface.cpp` | `get_task_debug_state` x2 |
| `nodes/gaussian_splat_node_helpers.cpp` | `get_scene_state` x2 |
| `renderer/render_debug_state_orchestrator.cpp` | `get_streaming_state` x1, `get_subsystem_state` x1 |

## Files Including `gaussian_splat_renderer.h`

| File |
| --- |
| `core/gaussian_splat_scene_director.cpp` |
| `core/performance_monitors.cpp` |
| `core/scene_director_sphere_effectors.cpp` |
| `editor/gaussian_editor_plugin.h` |
| `editor/gaussian_editor_services.cpp` |
| `editor/gaussian_inspector_plugins.cpp` |
| `interfaces/debug_overlay_system.cpp` |
| `interfaces/debug_overlay_system.h` |
| `interfaces/gpu_sorting_pipeline.cpp` |
| `interfaces/interactive_state_manager.cpp` |
| `interfaces/output_compositor.cpp` |
| `nodes/gaussian_splat_debug_hud.cpp` |
| `nodes/gaussian_splat_node_3d.cpp` |
| `nodes/gaussian_splat_node_helpers.cpp` |
| `nodes/gaussian_splat_performance_overlay.cpp` |
| `nodes/gaussian_splat_world_3d.cpp` |
| `register_types.cpp` |
| `renderer/debug_overlay_methods.cpp` |
| `renderer/gaussian_splat_renderer.cpp` |
| `renderer/gaussian_splat_renderer_bindings.cpp` |
| `renderer/hlod_light_view_world_cut.cpp` |
| `renderer/instance_pipeline_contract.h` |
| `renderer/render_config_orchestrator.h` |
| `renderer/render_data_orchestrator.cpp` |
| `renderer/render_data_orchestrator.h` |
| `renderer/render_debug_state_orchestrator.h` |
| `renderer/render_device_orchestrator.h` |
| `renderer/render_diagnostics_orchestrator.h` |
| `renderer/render_instancing_orchestrator.h` |
| `renderer/render_output_orchestrator.h` |
| `renderer/render_pipeline_stages.h` |
| `renderer/render_quality_orchestrator.h` |
| `renderer/render_resource_orchestrator.h` |
| `renderer/render_sorting_orchestrator.cpp` |
| `renderer/render_sorting_orchestrator.h` |
| `renderer/render_streaming_orchestrator.h` |
| `renderer/rendering_diagnostics.cpp` |
| `renderer/resident_instance_contract_publisher.cpp` |

## Notes

- Include edges show build-time/module coupling.
- Symbol-reference edges add a rough semantic layer but are heuristic-based.
- Renderer direct-access metrics are the best signal here for renderer-centric architecture leakage.
