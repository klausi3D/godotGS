# Generated Renderer Direct-Access Graph

This graph highlights files most strongly coupled to `GaussianSplatRenderer` through raw pointer mentions, state getter calls, or direct header inclusion.

```mermaid
flowchart LR
    renderer["renderer/gaussian_splat_renderer.h"]
    core_performance_monitors_cpp["core/performance_monitors.cpp\nptr:79 state:3 incl"]
    core_performance_monitors_cpp --> renderer
    renderer_render_pipeline_stages_cpp["renderer/render_pipeline_stages.cpp\nptr:20 state:35"]
    renderer_render_pipeline_stages_cpp --> renderer
    renderer_gaussian_splat_renderer_cpp["renderer/gaussian_splat_renderer.cpp\nptr:4 state:43 incl"]
    renderer_gaussian_splat_renderer_cpp --> renderer
    core_gaussian_splat_scene_director_cpp["core/gaussian_splat_scene_director.cpp\nptr:31 state:3 incl"]
    core_gaussian_splat_scene_director_cpp --> renderer
    core_gaussian_splat_scene_director_h["core/gaussian_splat_scene_director.h\nptr:28 state:0"]
    core_gaussian_splat_scene_director_h --> renderer
    renderer_resident_instance_contract_publisher_cpp["renderer/resident_instance_contract_publisher.cpp\nptr:7 state:20 incl"]
    renderer_resident_instance_contract_publisher_cpp --> renderer
    renderer_render_sorting_orchestrator_cpp["renderer/render_sorting_orchestrator.cpp\nptr:4 state:17 incl"]
    renderer_render_sorting_orchestrator_cpp --> renderer
    renderer_render_instancing_orchestrator_cpp["renderer/render_instancing_orchestrator.cpp\nptr:1 state:18"]
    renderer_render_instancing_orchestrator_cpp --> renderer
    interfaces_debug_overlay_system_cpp["interfaces/debug_overlay_system.cpp\nptr:15 state:3 incl"]
    interfaces_debug_overlay_system_cpp --> renderer
    interfaces_debug_overlay_system_h["interfaces/debug_overlay_system.h\nptr:15 state:0 incl"]
    interfaces_debug_overlay_system_h --> renderer
    interfaces_interactive_state_manager_cpp["interfaces/interactive_state_manager.cpp\nptr:11 state:1 incl"]
    interfaces_interactive_state_manager_cpp --> renderer
    interfaces_interactive_state_manager_h["interfaces/interactive_state_manager.h\nptr:11 state:0"]
    interfaces_interactive_state_manager_h --> renderer
    nodes_gaussian_splat_node_helpers_cpp["nodes/gaussian_splat_node_helpers.cpp\nptr:8 state:2 incl"]
    nodes_gaussian_splat_node_helpers_cpp --> renderer
    renderer_gaussian_splat_renderer_h["renderer/gaussian_splat_renderer.h\nptr:5 state:4"]
    renderer_gaussian_splat_renderer_h --> renderer
    renderer_render_diagnostics_orchestrator_cpp["renderer/render_diagnostics_orchestrator.cpp\nptr:3 state:5"]
    renderer_render_diagnostics_orchestrator_cpp --> renderer
    core_gaussian_streaming_h["core/gaussian_streaming.h\nptr:0 state:7"]
    core_gaussian_streaming_h --> renderer
    core_performance_monitors_h["core/performance_monitors.h\nptr:7 state:0"]
    core_performance_monitors_h --> renderer
    renderer_rendering_diagnostics_cpp["renderer/rendering_diagnostics.cpp\nptr:6 state:0 incl"]
    renderer_rendering_diagnostics_cpp --> renderer
    renderer_rendering_diagnostics_h["renderer/rendering_diagnostics.h\nptr:6 state:0"]
    renderer_rendering_diagnostics_h --> renderer
    renderer_render_streaming_orchestrator_cpp["renderer/render_streaming_orchestrator.cpp\nptr:1 state:4"]
    renderer_render_streaming_orchestrator_cpp --> renderer
```
