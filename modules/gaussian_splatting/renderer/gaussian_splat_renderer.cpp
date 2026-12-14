#include "splat_identity_test_control.h"
#include "gaussian_splat_renderer.h"
#include "../core/gs_project_settings.h"
#include "../core/gs_vector_alloc.h" // #798: gs_resize_or_fail() for resize-then-ptrw() outputs
#include "servers/rendering/rendering_server_default.h"
#include "gpu_debug_utils.h"
#include "render_pipeline_stages.h"
#include "render_device_orchestrator.h"
#include "render_debug_state_orchestrator.h"
#include "render_diagnostics_orchestrator.h"
#include "render_sorting_orchestrator.h"
#include "render_streaming_orchestrator.h"
// RenderCullingOrchestrator removed (ISSUE-016) — merged into RenderQualityOrchestrator.
#include "render_quality_orchestrator.h"
#include "render_config_orchestrator.h"
#include "render_instancing_orchestrator.h"
#include "render_resource_orchestrator.h"
#include "render_data_orchestrator.h"
#include "render_output_orchestrator.h"
#include "instance_pipeline_contract.h"
#include "pipeline_io_contracts.h"
#include "resident_instance_contract_publisher.h"
#include "../logger/gs_debug_trace.h"
#include "../logger/startup_trace.h"
#include "core/object/callable_method_pointer.h"

using GaussianSplatting::ScopedGpuMarker;
#include "core/error/error_macros.h"
#include "core/config/project_settings.h"
#include "core/object/object.h"
#include "core/math/math_defs.h"
#include "core/math/math_funcs.h"
#include "core/os/os.h"
#include "core/variant/variant.h"
#include "core/templates/hash_set.h"
#include "core/math/random_pcg.h"
#include "core/templates/hashfuncs.h"
#include "core/typedefs.h"
#include "core/math/vector2.h"
#include "core/math/vector3.h"
#include "core/math/vector3i.h"
// Note: scene/ includes not available in modules - using fallback rendering
// #include "scene/resources/primitive_meshes.h"
#include "servers/rendering/rendering_server_globals.h"
#include "servers/rendering/renderer_compositor.h"
#include <limits>


#include "servers/rendering_server.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/renderer_rd/framebuffer_cache_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/render_data_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/texture_storage.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"
#include "servers/rendering/renderer_scene_cull.h"
#include "../core/gaussian_splat_manager.h"
#include "../core/gaussian_splat_scene_director.h"
#include "../core/performance_monitors.h"
#include "../interfaces/debug_overlay_system.h"
#include "../interfaces/interactive_state_manager.h"
#include "../interfaces/tile_rasterizer.h"
#include "../interfaces/gpu_culler.h"
#include "../interfaces/output_compositor.h"
#include "../interfaces/gpu_sorting_pipeline.h"
#include "../interfaces/overflow_auto_tuner.h"
#include "gpu_buffer_raii.h"
#include "gpu_memory_stream.h"
#include "gpu_sorter.h"
#include "gaussian_gpu_layout.h"
#include "rendering_diagnostics.h"
#include "shader_compilation_helper.h"
#include "quantization_config.h"
#include "sorting_config.h"
#include "gpu_sorting_config.h"
#include "sorting_contract.h"
#include "../logger/gs_logger.h"
#include "../shaders/gaussian_splat.glsl.gen.h"
#include "../shaders/gs_shadow_blit.glsl.gen.h"
#include "gs_shadow_caster.h"
#include "gs_deformation_frame.h"
#include "gs_wind_bounds.h"
#include "servers/rendering/renderer_rd/storage_rd/gaussian_splat_storage.h"
#include "hlod_shadow_caster_plan.h"
#include "hlod_light_view_cut.h"
#include <cstdint>
#include <cstring>
#include <algorithm>
#include <memory>
#include <type_traits>
#include <initializer_list>

#include "core/object/callable_method_pointer.h"

#ifndef kLogFrameDebug
#define kLogFrameDebug 0
#endif

namespace {

constexpr uint32_t FRUSTUM_PLANE_COUNT = 6;
static constexpr real_t SORT_TRANSFORM_TOLERANCE = 1e-4f;

// Project settings helpers provided by gs_project_settings.h (gs::settings namespace).
static bool _get_bool_setting(ProjectSettings *ps, const StringName &name, bool fallback) {
    return gs::settings::get_bool(ps, name, fallback);
}

static int _get_int_setting(ProjectSettings *ps, const StringName &name, int fallback) {
    return static_cast<int>(gs::settings::get_uint(ps, name, static_cast<uint32_t>(fallback)));
}

static int _metadata_int(const Dictionary &p_metadata, const StringName &p_key, int p_default) {
    if (!p_metadata.has(p_key)) {
        return p_default;
    }
    const Variant value = p_metadata[p_key];
    if (value.get_type() == Variant::FLOAT) {
        return int((double)value);
    }
    return int(value);
}

static double _metadata_double(const Dictionary &p_metadata, const StringName &p_key, double p_default) {
    if (!p_metadata.has(p_key)) {
        return p_default;
    }
    const Variant value = p_metadata[p_key];
    if (value.get_type() == Variant::INT) {
        return double(int64_t(value));
    }
    return (double)value;
}

static bool _asset_requests_full_fidelity_runtime(const Ref<GaussianSplatAsset> &p_asset) {
    if (p_asset.is_null()) {
        return false;
    }
    const Dictionary import_metadata = p_asset->get_import_metadata();
    const int import_max_splats = _metadata_int(import_metadata, StringName("max_splats"), -1);
    const double density_multiplier = _metadata_double(import_metadata, StringName("density_multiplier"), 1.0);
    return import_max_splats == 0 && density_multiplier >= 0.999;
}

static bool _renderer_requests_conservative_full_fidelity_runtime(const GaussianSplatRenderer *p_renderer,
        const Ref<GaussianSplatAsset> &p_active_asset) {
    if (_asset_requests_full_fidelity_runtime(p_active_asset)) {
        return true;
    }
    if (!p_renderer) {
        return false;
    }
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!director) {
        return false;
    }

    LocalVector<InstanceAssetRegistration> instance_assets;
    // Use the stable-superset collection: a quality decision over "any registered asset wants
    // full fidelity?" should not flicker as nodes pass in/out of the frustum, and the helper
    // doesn't care about per-frame visibility -- it only looks at the requests_full_fidelity_runtime
    // flag of each asset.
    director->collect_registered_assets_for_renderer(p_renderer, instance_assets);
    if (instance_assets.is_empty()) {
        return false;
    }
    for (const InstanceAssetRegistration &entry : instance_assets) {
        if (entry.requests_full_fidelity_runtime) {
            return true;
        }
    }
    // PR1b (ADR one-route-many-producers): a world on the HLOD route draws the node instances as rows of its own bundle,
    // so their assets are not an unknown active source that calls for the conservative full-fidelity fallback below.
    // That fallback disables LOD renderer-wide, which turns the HLOD cut into a leaves cut (one-route PR-7, OD-3): one node
    // would draw a whole-tree or streamed world at full detail, or refuse it over the caps. An explicit full-fidelity
    // request (above) still wins.
    if (p_renderer->get_resource_state().hlod_snapshot.is_valid() &&
            gs::settings::get_hlod_runtime_cut_enabled(ProjectSettings::get_singleton())) {
        return false;
    }
    if (p_active_asset.is_null()) {
        return true;
    }
    const Ref<GaussianData> active_data = p_active_asset->get_gaussian_data();
    if (active_data.is_null()) {
        return true;
    }
    for (const InstanceAssetRegistration &entry : instance_assets) {
        if (entry.data.is_null()) {
            continue;
        }
        if (entry.data == active_data) {
            return false;
        }
    }
    return true;
}

// Convert SH band level (0-3) to coefficient count limit
static uint8_t _sh_band_to_coeff_limit(int p_band) {
    // SH bands: 0 -> 1 coeff (DC only), 1 -> 4, 2 -> 9, 3 -> 16
    int clamped = CLAMP(p_band, 0, 3);
    return static_cast<uint8_t>((clamped + 1) * (clamped + 1));
}

static void _initialize_lighting_project_settings_defaults() {
    ProjectSettings *ps = ProjectSettings::get_singleton();
    if (!ps) {
        return;
    }

    static const StringName direct_light_scale_path("rendering/gaussian_splatting/lighting/direct_light_scale");
    static const StringName indirect_sh_scale_path("rendering/gaussian_splatting/lighting/indirect_sh_scale");
    static const StringName shadow_strength_path("rendering/gaussian_splatting/lighting/shadow_strength");
    static const StringName shadow_bias_scale_path("rendering/gaussian_splatting/lighting/shadow_receiver_bias_scale");
    static const StringName shadow_bias_min_path("rendering/gaussian_splatting/lighting/shadow_receiver_bias_min");
    static const StringName shadow_bias_max_path("rendering/gaussian_splatting/lighting/shadow_receiver_bias_max");

    if (!ps->has_setting(direct_light_scale_path)) {
        ps->set_setting(direct_light_scale_path, 0.5f); // GS_CI_ALLOW_RENDER_PATH_SETTING_MUTATION
    }
    ps->set_initial_value(direct_light_scale_path, 0.5f);

    if (!ps->has_setting(indirect_sh_scale_path)) {
        ps->set_setting(indirect_sh_scale_path, 1.0f); // GS_CI_ALLOW_RENDER_PATH_SETTING_MUTATION
    }
    ps->set_initial_value(indirect_sh_scale_path, 1.0f);

    if (!ps->has_setting(shadow_strength_path)) {
        ps->set_setting(shadow_strength_path, 1.0f); // GS_CI_ALLOW_RENDER_PATH_SETTING_MUTATION
    }
    ps->set_initial_value(shadow_strength_path, 1.0f);

    if (!ps->has_setting(shadow_bias_scale_path)) {
        ps->set_setting(shadow_bias_scale_path, 0.2f); // GS_CI_ALLOW_RENDER_PATH_SETTING_MUTATION
    }
    ps->set_initial_value(shadow_bias_scale_path, 0.2f);

    if (!ps->has_setting(shadow_bias_min_path)) {
        ps->set_setting(shadow_bias_min_path, 0.0f); // GS_CI_ALLOW_RENDER_PATH_SETTING_MUTATION
    }
    ps->set_initial_value(shadow_bias_min_path, 0.0f);

    if (!ps->has_setting(shadow_bias_max_path)) {
        ps->set_setting(shadow_bias_max_path, 0.0f); // GS_CI_ALLOW_RENDER_PATH_SETTING_MUTATION
    }
    ps->set_initial_value(shadow_bias_max_path, 0.0f);
}

class FrameLogSettingsRegistry {
public:
    static FrameLogSettingsRegistry &get_singleton() {
        static FrameLogSettingsRegistry instance;
        return instance;
    }

    void ensure_initialized() {
        if (initialized) {
            return;
        }
        ProjectSettings *ps = ProjectSettings::get_singleton();
        if (!ps) {
            return;
        }
        Callable callback = callable_mp_static(&FrameLogSettingsRegistry::_on_project_settings_changed);
        if (!ps->is_connected("settings_changed", callback)) {
            ps->connect("settings_changed", callback);
        }
        initialized = true;
        refresh();
    }

    bool is_frame_log_enabled() {
        ensure_initialized();
        return enable_all_debug || enable_frame_logging;
    }

    int get_frame_log_frequency() {
        ensure_initialized();
        return frame_log_frequency;
    }

private:
    static void _on_project_settings_changed() {
        get_singleton().refresh();
    }

    void refresh() {
        enable_all_debug = false;
        enable_frame_logging = false;
        frame_log_frequency = 300;
        if (ProjectSettings *ps = ProjectSettings::get_singleton()) {
            enable_all_debug = gs::settings::get_bool(ps,
                    "rendering/gaussian_splatting/debug/enable_all_debug", false);
            enable_frame_logging = gs::settings::get_bool(ps,
                    "rendering/gaussian_splatting/debug/enable_frame_logging", false);
            frame_log_frequency = static_cast<int>(gs::settings::get_uint(ps,
                    "rendering/gaussian_splatting/debug/frame_log_frequency",
                    static_cast<uint32_t>(frame_log_frequency)));
        }
        if (enable_all_debug && frame_log_frequency <= 0) {
            frame_log_frequency = 1;
        }
    }

    bool initialized = false;
    bool enable_all_debug = false;
    bool enable_frame_logging = false;
    int frame_log_frequency = 300;
};

static bool _is_frame_log_enabled() {
#ifdef GS_SILENCE_LOGS
    // Compile-time silencing for performance testing
    return false;
#elif kLogFrameDebug
    // Compile-time override for active development
    return true;
#elif defined(DEBUG_ENABLED)
    // PROD-1 (#626): Respect project setting even in debug builds
    // Default is false - set rendering/gaussian_splatting/debug/enable_frame_logging to true if needed
    return FrameLogSettingsRegistry::get_singleton().is_frame_log_enabled();
#else
    return false;
#endif
}

static int _get_frame_log_frequency() {
    return FrameLogSettingsRegistry::get_singleton().get_frame_log_frequency();
}

static bool _should_log_frame(uint64_t p_frame) {
    if (!_is_frame_log_enabled()) {
        return false;
    }
    const int freq = _get_frame_log_frequency();
    if (freq <= 0) {
        return false;
    }
    return p_frame == 0 || (p_frame % static_cast<uint64_t>(freq) == 0);
}

static void _trace_render_path(bool p_enabled, uint64_t p_frame, bool p_streaming_enabled, bool p_streaming_ready) {
    if (!p_enabled) {
        return;
    }
    const char *mode = (p_streaming_enabled && p_streaming_ready) ? "streaming" : "resident";
    GS_LOG_RENDERER_DEBUG(vformat("[RENDER-PATH] frame=%s mode=%s streaming_enabled=%s streaming_ready=%s",
            String::num_uint64(p_frame),
            mode, p_streaming_enabled ? "yes" : "no", p_streaming_ready ? "yes" : "no"));
}

static String _streaming_not_ready_route_uid(const char *p_state_token) {
    return String("COMMON.SKIP.STREAMING_NOT_READY.") + String(p_state_token ? p_state_token : "UNKNOWN");
}

static String _resident_not_feasible_route_uid(const String &p_reason) {
    String suffix = p_reason.strip_edges();
    if (suffix.is_empty()) {
        suffix = "unknown";
    }
    suffix = suffix.to_upper().replace(" ", "_").replace(":", "_");
    return String("COMMON.SKIP.RESIDENT_NOT_FEASIBLE.") + suffix;
}

static bool _is_typed_streaming_not_ready_route(const String &p_route_uid) {
    return p_route_uid.begins_with("COMMON.SKIP.STREAMING_NOT_READY.");
}

static String _streaming_not_ready_reason_code(const String &p_route_uid) {
    static const String prefix = "COMMON.SKIP.STREAMING_NOT_READY.";
    if (!p_route_uid.begins_with(prefix)) {
        return "streaming_not_ready_unknown";
    }
    const String suffix = p_route_uid.substr(prefix.length()).to_lower();
    if (suffix.is_empty()) {
        return "streaming_not_ready_unknown";
    }
    return String("streaming_not_ready_") + suffix;
}

static bool _has_primary_resident_render_data(const GaussianSplatRenderer &p_renderer) {
    const GaussianSplatRenderer::SceneState &scene_state = p_renderer.get_scene_state();
    if (scene_state.gaussian_data.is_valid() && scene_state.gaussian_data->get_count() > 0) {
        return true;
    }

    const GaussianSplatRenderer::ResourceState &resource_state = p_renderer.get_resource_state();
    if (!resource_state.buffer_manager.is_valid() || !resource_state.buffer_manager_initialized) {
        return false;
    }
    return resource_state.buffer_manager->get_gaussian_count() > 0;
}

static bool _projection_nearly_equal(const Projection &p_a, const Projection &p_b, real_t p_tolerance = 1e-6f) {
	for (int col = 0; col < 4; col++) {
		for (int row = 0; row < 4; row++) {
			const real_t diff = Math::abs(p_a.columns[col][row] - p_b.columns[col][row]);
			if (diff > p_tolerance) {
				return false;
			}
		}
	}
	return true;
}

} // namespace

const char *GaussianSplatRenderer::_shadow_failure_reason_label(ShadowRenderFailureReason p_reason) {
	switch (p_reason) {
		case ShadowRenderFailureReason::NONE:
			return "SHADOW_RENDERED";
		case ShadowRenderFailureReason::INVALID_ATLAS_RECT:
			return "SHADOW_FAIL_INVALID_ATLAS_RECT";
		case ShadowRenderFailureReason::NO_RENDERING_DEVICE:
			return "SHADOW_FAIL_NO_DEVICE";
		case ShadowRenderFailureReason::NO_CASTER_RASTERED:
			return "SHADOW_SKIP_NO_CASTER_RASTERED";
		case ShadowRenderFailureReason::ROUTE_NOT_HLOD:
			return "SHADOW_SKIP_ROUTE_NOT_HLOD";
	}
	return "SHADOW_FAIL_UNKNOWN";
}

bool GaussianSplatRenderer::_finish_shadow_render_result(const ShadowRenderResult &p_result) {
	// Every hook exit, including pre-device failures and canonical refusals, records exactly one pass.
	auto &state = get_resource_state();
	state.shadow_light_stats.record(p_result.server_frame, p_result.renderer_frame, p_result.light_id,
			p_result.success, p_result.rastered_splat_count, p_result.light_pass, p_result.hlod_refusal, p_result.proven_empty);
	// Publish every exit (including refusals), so no route depends on a later successful pass to expose its data.
	// At most 256 plain light entries; readers copy under the same lock and never touch the live recorder.
	{
		MutexLock lock(state.shadow_light_snapshot_mutex);
		state.shadow_light_snapshot = state.shadow_light_stats.snapshot();
	}
	last_shadow_render_result = p_result;
	if (last_shadow_render_result.route_label.is_empty()) {
		last_shadow_render_result.route_label = _shadow_failure_reason_label(last_shadow_render_result.failure_reason);
	}
	{
		MutexLock lock(state.shadow_light_snapshot_mutex);
		auto &last = state.shadow_last_pass;
		last.valid = true;
		last.route_label = last_shadow_render_result.route_label;
		last.rastered_splats = last_shadow_render_result.rastered_splat_count;
		last.depth_width = last_shadow_render_result.depth_size.x;
		last.depth_height = last_shadow_render_result.depth_size.y;
		last.atlas_width = last_shadow_render_result.atlas_rect.size.x;
		last.atlas_height = last_shadow_render_result.atlas_rect.size.y;
		last.renderer_frame = last_shadow_render_result.renderer_frame;
		if (last_shadow_render_result.failure_reason == ShadowRenderFailureReason::ROUTE_NOT_HLOD) {
			++state.shadow_route_not_hlod_passes;
			state.shadow_route_not_hlod_reason = last_shadow_render_result.route_refusal ? last_shadow_render_result.route_refusal : "";
		}
	}
	return last_shadow_render_result.success;
}

Error GaussianSplatRenderer::get_active_data_source(const SceneState &p_scene_state,
        const StreamingState &p_streaming_state,
        const SortingState &p_sorting_state,
        const InstancePipelineBuffers *p_instance_buffers,
        InstanceBackendPolicy p_instance_backend_policy,
        const ResourceState &p_resource_state,
        const SubsystemState &p_subsystem_state,
        SplatDataSource &r_source,
        String &r_error) {
    r_source = SplatDataSource();
    r_error = String();

    (void)p_scene_state;
    (void)p_resource_state;

    if (p_instance_buffers != nullptr &&
            (p_instance_backend_policy == InstanceBackendPolicy::RESIDENT ||
                    p_instance_backend_policy == InstanceBackendPolicy::STREAMING)) {
        if (!p_instance_buffers->atlas_gaussian_buffer.is_valid()) {
            r_error = "Instance atlas buffer unavailable";
            return ERR_UNAVAILABLE;
        }
        if (!p_subsystem_state.sorting_pipeline.is_valid()) {
            r_error = "Sorting pipeline unavailable";
            return ERR_UNAVAILABLE;
        }

        RID sort_indices = p_subsystem_state.sorting_pipeline->get_sort_indices_buffer();
        if (!sort_indices.is_valid()) {
            r_error = "Sorted indices buffer unavailable";
            return ERR_UNAVAILABLE;
        }

        r_source.source_name = p_instance_backend_policy == InstanceBackendPolicy::RESIDENT
                ? SplatDataSource::kSourceResidentInstance
                : SplatDataSource::kSourceStreaming;
        r_source.gaussian_buffer = p_instance_buffers->atlas_gaussian_buffer;
        r_source.sorted_indices = sort_indices;
        r_source.splat_count = p_sorting_state.sorted_splat_count;
        r_source.total_gaussians = p_instance_buffers->atlas_gaussian_count;
        if (r_source.total_gaussians == 0 && r_source.splat_count > 0) {
            r_source.total_gaussians = r_source.splat_count;
        }
        return OK;
    }

    if (!p_streaming_state.current_streaming_system.is_valid()) {
        r_error = "Streaming system unavailable";
        return ERR_UNCONFIGURED;
    }

    const GlobalAtlasState &atlas_state = p_streaming_state.current_streaming_system->get_global_atlas_state();
    if (!atlas_state.atlas_gaussian_buffer.is_valid()) {
        r_error = "Instance atlas buffer unavailable";
        return ERR_UNAVAILABLE;
    }
    if (!p_subsystem_state.sorting_pipeline.is_valid()) {
        r_error = "Sorting pipeline unavailable";
        return ERR_UNAVAILABLE;
    }

    RID sort_indices = p_subsystem_state.sorting_pipeline->get_sort_indices_buffer();
    if (!sort_indices.is_valid()) {
        r_error = "Sorted indices buffer unavailable";
        return ERR_UNAVAILABLE;
    }

    r_source.source_name = SplatDataSource::kSourceStreaming;
    r_source.gaussian_buffer = atlas_state.atlas_gaussian_buffer;
    r_source.sorted_indices = sort_indices;
    r_source.splat_count = p_sorting_state.sorted_splat_count;
    if (r_source.splat_count == 0) {
        r_source.splat_count = p_streaming_state.current_streaming_system->get_visible_count();
    }
    r_source.total_gaussians = atlas_state.atlas_gaussian_count;
    if (r_source.total_gaussians == 0 && r_source.splat_count > 0) {
        r_source.total_gaussians = r_source.splat_count;
    }

    return OK;
}

GaussianSplatRenderer::DataSourcePlan GaussianSplatRenderer::build_data_source_plan(const SceneState &p_scene_state,
        const StreamingState &p_streaming_state,
        const SortingState &p_sorting_state,
        const InstancePipelineBuffers *p_instance_buffers,
        InstanceBackendPolicy p_instance_backend_policy,
        const ResourceState &p_resource_state,
        const SubsystemState &p_subsystem_state) {
    // Delegate to RenderPipelineStages (T4-PR3)
    return RenderPipelineStages::build_data_source_plan(p_scene_state, p_streaming_state, p_sorting_state,
            p_instance_buffers, p_instance_backend_policy, p_resource_state, p_subsystem_state);
}

void GaussianSplatRenderer::apply_data_source_plan(const DataSourcePlan &p_plan, PerformanceMetrics &p_metrics,
        const ResourceState &p_resource_state) {
    // Delegate to RenderPipelineStages (T4-PR3)
    RenderPipelineStages::apply_data_source_plan(p_plan, p_metrics, p_resource_state);
}

GaussianSplatRenderer::RenderFramePlan GaussianSplatRenderer::build_frame_plan(const SceneState &p_scene_state,
        const StreamingState &p_streaming_state,
        const SortingState &p_sorting_state,
        const InstancePipelineBuffers *p_instance_buffers,
        InstanceBackendPolicy p_instance_backend_policy,
        const ResourceState &p_resource_state,
        const SubsystemState &p_subsystem_state,
        const PipelineFeatureSet *p_pipeline_features,
        bool p_has_render_data,
        const String &p_cull_skip_reason,
        const String &p_sort_skip_reason,
        RenderFallbackReason p_cull_skip_reason_code,
        RenderFallbackReason p_sort_skip_reason_code,
        bool p_set_skip_metrics,
        bool p_clear_cull_state_on_skip,
        const RenderRouteDecision *p_authoritative_route_decision) {
    // Delegate to RenderPipelineStages (T4-PR3)
    return RenderPipelineStages::build_frame_plan(p_scene_state, p_streaming_state, p_sorting_state,
            p_instance_buffers, p_instance_backend_policy, p_resource_state, p_subsystem_state, p_pipeline_features, p_has_render_data, p_cull_skip_reason,
            p_sort_skip_reason, p_cull_skip_reason_code, p_sort_skip_reason_code, p_set_skip_metrics,
            p_clear_cull_state_on_skip, p_authoritative_route_decision);
}

Projection GaussianSplatRenderer::apply_flip_y(const Projection &p_projection, bool p_flip_y) {
	if (!p_flip_y) {
		return p_projection;
	}
	// The engine's own flip (#1159): RenderSceneDataRD::get_cam_projection()
	// left-multiplies set_depth_correction(flip_y), which negates the whole
	// clip-space Y ROW -- columns[j][1] for every j -- not just columns[1][1].
	// reverse_z/remap_z stay false: the gaussian pipeline carries linear
	// view-space depth, so only the Y flip of that correction applies here.
	Projection correction;
	correction.set_depth_correction(true, false, false);
	return correction * p_projection;
}

Projection GaussianSplatRenderer::build_cull_projection(RenderDataRD *p_render_data, const Projection &p_projection) const {
	// Frustum plane extraction must use the same flip as the render path. A
	// whole-row flip only swaps the top and bottom planes of the extracted set,
	// so the cull volume is the camera's real frustum for every projection type.
	return apply_flip_y(p_projection,
			p_render_data && p_render_data->scene_data && p_render_data->scene_data->flip_y);
}

Projection GaussianSplatRenderer::build_render_projection(const Projection &p_projection, bool p_flip_y,
		const Vector2 &p_taa_jitter) {
	// Same flip as build_cull_projection(); the gaussian pipeline deliberately
	// skips the engine's reverse-Z/remap depth correction because it carries
	// linear view-space depth.
	const Projection render_projection = apply_flip_y(p_projection, p_flip_y);
	if (p_taa_jitter == Vector2()) {
		// The overwhelmingly common case (no temporal stage active). Returning
		// here rather than multiplying by an identity keeps the non-temporal
		// path bit-identical to the pre-#929 matrix by construction instead of
		// by a floating-point argument.
		return render_projection;
	}
	// Left-multiplied translation, exactly as RenderSceneDataRD::get_cam_projection()
	// applies it to ordinary geometry (render_scene_data_rd.cpp:40-45). It offsets
	// NDC by +taa_jitter at every depth and leaves columns[0][0]/columns[1][1] --
	// the entries the tile binning shader derives focal_x/focal_y from
	// (shaders/tile_binning.glsl:567-568) -- untouched.
	Projection jitter_correction;
	jitter_correction.add_jitter_offset(p_taa_jitter);
	return jitter_correction * render_projection;
}

bool GaussianSplatRenderer::validate_cull_projection_contract(RenderDataRD *p_render_data, const Projection &p_projection,
		const Projection &p_cull_projection, const char *p_context) {
	const Projection expected = build_cull_projection(p_render_data, p_projection);
	if (_projection_nearly_equal(expected, p_cull_projection)) {
		return true;
	}

	get_performance_state().metrics.cull_projection_contract_mismatch_count++;
	const String context = p_context ? String(p_context) : String("unknown");
	WARN_PRINT_ONCE(vformat("[GaussianSplatRenderer] Cull projection contract mismatch in %s; expected shared flip_y-aware cull projection.",
			context));
	return false;
}

void GaussianSplatRenderer::_forget_tile_renderer_outputs() {
    if (subsystem_state.rasterizer.is_valid()) {
        subsystem_state.rasterizer->clear_output_resource_tracking();
    }
    if (subsystem_state.output_compositor.is_valid()) {
        subsystem_state.output_compositor->invalidate_cached_render();
    }
}

void GaussianSplatRenderer::_warn_tile_depth_copy_incompatible() {
    WARN_PRINT_ONCE("[GaussianSplatRenderer] Tile depth copy contract not satisfied; depth compositing is deterministically disabled for this frame");
}

GaussianSplatRenderer::FrameStateProvider::FrameStateProvider(GaussianSplatRenderer *p_renderer,
        const RenderFrameContext::FrameDeps *p_deps) :
        renderer_view(p_renderer),
        renderer_mut(p_renderer),
        deps(p_deps) {
}

GaussianSplatRenderer::FrameStateProvider::FrameStateProvider(const GaussianSplatRenderer *p_renderer,
        const RenderFrameContext::FrameDeps *p_deps) :
        renderer_view(p_renderer),
        renderer_mut(nullptr),
        deps(p_deps) {
}

OutputCompositor *GaussianSplatRenderer::FrameStateProvider::get_output_compositor() const {
    ERR_FAIL_NULL_V(renderer_view, nullptr);
    if (deps && deps->output_compositor) {
        return deps->output_compositor;
    }
    return renderer_view->get_subsystem_state().output_compositor.ptr();
}

GPUCuller *GaussianSplatRenderer::FrameStateProvider::get_gpu_culler() const {
    ERR_FAIL_NULL_V(renderer_view, nullptr);
    if (deps && deps->gpu_culler) {
        return deps->gpu_culler;
    }
    return renderer_view->get_subsystem_state().gpu_culler.ptr();
}

GPUSortingPipeline *GaussianSplatRenderer::FrameStateProvider::get_sorting_pipeline() const {
    ERR_FAIL_NULL_V(renderer_view, nullptr);
    if (deps && deps->sorting_pipeline) {
        return deps->sorting_pipeline;
    }
    return renderer_view->get_subsystem_state().sorting_pipeline.ptr();
}

RenderingDevice *GaussianSplatRenderer::FrameStateProvider::get_rendering_device() const {
    ERR_FAIL_NULL_V(renderer_view, nullptr);
    if (deps && deps->rendering_device) {
        return deps->rendering_device;
    }
    return renderer_view->get_device_state().rd;
}

const GaussianSplatRenderer::SceneState &GaussianSplatRenderer::FrameStateProvider::get_scene_state() const {
    static SceneState fallback;
    ERR_FAIL_NULL_V(renderer_view, fallback);
    if (deps && deps->scene_state) {
        return *deps->scene_state;
    }
    return renderer_view->get_scene_state();
}

const GaussianSplatRenderer::StreamingState &GaussianSplatRenderer::FrameStateProvider::get_streaming_state() const {
    static StreamingState fallback;
    ERR_FAIL_NULL_V(renderer_view, fallback);
    if (deps && deps->streaming_state) {
        return *deps->streaming_state;
    }
    return renderer_view->get_streaming_state();
}

const GaussianSplatRenderer::DebugState &GaussianSplatRenderer::FrameStateProvider::get_debug_state_view() const {
    static DebugState fallback;
    ERR_FAIL_NULL_V(renderer_view, fallback);
    if (deps && deps->debug_state) {
        return *deps->debug_state;
    }
    return renderer_view->get_debug_state();
}

const GaussianSplatRenderer::SortingState &GaussianSplatRenderer::FrameStateProvider::get_sorting_state_view() const {
    static SortingState fallback;
    ERR_FAIL_NULL_V(renderer_view, fallback);
    if (deps && deps->sorting_state) {
        return *deps->sorting_state;
    }
    return renderer_view->get_sorting_state();
}

const GaussianSplatRenderer::RenderConfig &GaussianSplatRenderer::FrameStateProvider::get_render_config_view() const {
    static RenderConfig fallback;
    ERR_FAIL_NULL_V(renderer_view, fallback);
    if (deps && deps->render_config) {
        return *deps->render_config;
    }
    return renderer_view->get_render_config();
}

const GaussianSplatRenderer::JacobianDebugConfig &GaussianSplatRenderer::FrameStateProvider::get_jacobian_debug_view() const {
    static JacobianDebugConfig fallback;
    ERR_FAIL_NULL_V(renderer_view, fallback);
    if (deps && deps->jacobian_debug) {
        return *deps->jacobian_debug;
    }
    return renderer_view->get_jacobian_debug();
}

const GaussianSplatRenderer::ResourceState &GaussianSplatRenderer::FrameStateProvider::get_resource_state_view() const {
    static ResourceState fallback;
    ERR_FAIL_NULL_V(renderer_view, fallback);
    if (deps && deps->resource_state) {
        return *deps->resource_state;
    }
    return renderer_view->get_resource_state();
}

const GaussianSplatRenderer::FrameState &GaussianSplatRenderer::FrameStateProvider::get_frame_state_view() const {
    static FrameState fallback;
    ERR_FAIL_NULL_V(renderer_view, fallback);
    if (deps && deps->frame_state) {
        return *deps->frame_state;
    }
    return renderer_view->get_frame_state();
}

const GaussianSplatRenderer::PerformanceState &GaussianSplatRenderer::FrameStateProvider::get_performance_state_view() const {
    static PerformanceState fallback;
    ERR_FAIL_NULL_V(renderer_view, fallback);
    if (deps && deps->performance_state) {
        return *deps->performance_state;
    }
    return renderer_view->get_performance_state();
}

const GaussianSplatRenderer::SubsystemState &GaussianSplatRenderer::FrameStateProvider::get_subsystem_state_view() const {
    static SubsystemState fallback;
    ERR_FAIL_NULL_V(renderer_view, fallback);
    if (deps && deps->subsystem_state) {
        return *deps->subsystem_state;
    }
    return renderer_view->get_subsystem_state();
}

GaussianSplatRenderer::SortingState &GaussianSplatRenderer::FrameStateProvider::get_sorting_state_mut() {
    static SortingState fallback;
    DEV_ASSERT(renderer_mut != nullptr);
    ERR_FAIL_NULL_V(renderer_mut, fallback);
    if (deps && deps->sorting_state) {
        return *deps->sorting_state;
    }
    return renderer_mut->get_sorting_state();
}

GaussianSplatRenderer::StreamingState &GaussianSplatRenderer::FrameStateProvider::get_streaming_state_mut() {
    static StreamingState fallback;
    DEV_ASSERT(renderer_mut != nullptr);
    ERR_FAIL_NULL_V(renderer_mut, fallback);
    if (deps && deps->streaming_state) {
        return *deps->streaming_state;
    }
    return renderer_mut->get_streaming_state();
}

GaussianSplatRenderer::DebugState &GaussianSplatRenderer::FrameStateProvider::get_debug_state_mut() {
    static DebugState fallback;
    DEV_ASSERT(renderer_mut != nullptr);
    ERR_FAIL_NULL_V(renderer_mut, fallback);
    if (deps && deps->debug_state) {
        return *deps->debug_state;
    }
    return renderer_mut->get_debug_state();
}

GaussianSplatRenderer::RenderConfig &GaussianSplatRenderer::FrameStateProvider::get_render_config_mut() {
    static RenderConfig fallback;
    DEV_ASSERT(renderer_mut != nullptr);
    ERR_FAIL_NULL_V(renderer_mut, fallback);
    if (deps && deps->render_config) {
        return *deps->render_config;
    }
    return renderer_mut->get_render_config();
}

GaussianSplatRenderer::ResourceState &GaussianSplatRenderer::FrameStateProvider::get_resource_state_mut() {
    static ResourceState fallback;
    DEV_ASSERT(renderer_mut != nullptr);
    ERR_FAIL_NULL_V(renderer_mut, fallback);
    if (deps && deps->resource_state) {
        return *deps->resource_state;
    }
    return renderer_mut->get_resource_state();
}

GaussianSplatRenderer::FrameState &GaussianSplatRenderer::FrameStateProvider::get_frame_state_mut() {
    static FrameState fallback;
    DEV_ASSERT(renderer_mut != nullptr);
    ERR_FAIL_NULL_V(renderer_mut, fallback);
    if (deps && deps->frame_state) {
        return *deps->frame_state;
    }
    return renderer_mut->get_frame_state();
}

GaussianSplatRenderer::PerformanceState &GaussianSplatRenderer::FrameStateProvider::get_performance_state_mut() {
    static PerformanceState fallback;
    DEV_ASSERT(renderer_mut != nullptr);
    ERR_FAIL_NULL_V(renderer_mut, fallback);
    if (deps && deps->performance_state) {
        return *deps->performance_state;
    }
    return renderer_mut->get_performance_state();
}

GaussianSplatRenderer::SubsystemState &GaussianSplatRenderer::FrameStateProvider::get_subsystem_state_mut() {
    static SubsystemState fallback;
    DEV_ASSERT(renderer_mut != nullptr);
    ERR_FAIL_NULL_V(renderer_mut, fallback);
    if (deps && deps->subsystem_state) {
        return *deps->subsystem_state;
    }
    return renderer_mut->get_subsystem_state();
}

const PipelineFeatureSet *GaussianSplatRenderer::FrameStateProvider::get_pipeline_features() const {
    ERR_FAIL_NULL_V(renderer_view, nullptr);
    if (deps && deps->pipeline_features) {
        return deps->pipeline_features;
    }
    return &renderer_view->pipeline_features_effective;
}

const GaussianSplatRenderer::RenderFramePlan *GaussianSplatRenderer::FrameStateProvider::get_frame_plan() const {
    return deps ? deps->frame_plan : nullptr;
}

bool GaussianSplatRenderer::_dispatch_call_on_render_thread_blocking(
        const Callable &p_callable, bool *r_dispatched, bool p_allow_timeout, uint64_t *r_request_id) {
    ERR_FAIL_NULL_V(render_thread_dispatcher, false);
    return render_thread_dispatcher->dispatch_call_on_render_thread_blocking(
            p_callable, r_dispatched, p_allow_timeout, r_request_id, "[GaussianSplatRenderer] Render-thread dispatch");
}

void GaussianSplatRenderer::_notify_render_thread_dispatch_completed(uint64_t p_request_id) {
    ERR_FAIL_NULL(render_thread_dispatcher);
    render_thread_dispatcher->notify_completed(p_request_id);
}

GaussianSplatRenderer::GaussianSplatRenderer(RenderingDevice *p_device) {
    GS_STARTUP_SCOPE("renderer_construct");
    // State buckets: frame_context_manager (view + frame metrics), device state (orchestrator-owned),
    // resource orchestrator state, streaming state (data orchestrator), debug_state_orchestrator, diagnostics_orchestrator.
    RenderingDevice *device = p_device;
    if (!device) {
        if (GaussianSplatManager *manager = GaussianSplatManager::get_singleton()) {
            device = manager->get_primary_rendering_device();
        }
    }

    _initialize_lighting_project_settings_defaults();
    render_thread_dispatcher = std::make_unique<RenderThreadDispatcher>();

    // Initialize modular interface subsystems (Phase 8 migration)
    subsystem_state.device_manager.instantiate();
    subsystem_state.device_manager->initialize(device);  // Pass current device (may be null, will acquire later)
    subsystem_state.debug_overlay_system.instantiate();
    subsystem_state.debug_overlay_system->initialize();
    subsystem_state.interactive_state_manager.instantiate();
    // Note: subsystem_state.interactive_state_manager->initialize() requires RenderingDevice,
    // will be called when device becomes available
    subsystem_state.gpu_culler.instantiate();
    // #722: a null gpu_culler is an INVARIANT VIOLATION, not a supported runtime
    // state -- FrameDeps::validate() rejects it in release (ERR_FAIL_NULL_V_MSG),
    // and ~120 derefs across the renderer/orchestrators assume it is present. Fail
    // ABORT here if instantiation ever fails, rather than surfacing a null deref at
    // the first use below (:897 get_config()). ERR_FAIL_COND would only log and
    // return, leaving a partially-constructed renderer with every subsequent
    // subsystem uninitialized -- a zombie that crashes confusingly on first use.
    // Since a null culler is an INVARIANT VIOLATION (not a recoverable runtime
    // state), fail loud and immediate. instantiate() is memnew, which already
    // aborts on OOM before reaching here, so this only ever fires on a genuine
    // future contract break, where a clean abort beats a deferred null deref.
    CRASH_COND_MSG(subsystem_state.gpu_culler.is_null(),
            "GaussianSplatRenderer: GPUCuller instantiation failed; the renderer cannot operate without a culler (#722).");
    // Respect project setting for LOD - don't hardcode to true
    bool lod_enabled_setting = gs::settings::get_bool(ProjectSettings::get_singleton(),
            "rendering/gaussian_splatting/lod/enabled", true);
    subsystem_state.gpu_culler->get_config().lod_enabled = lod_enabled_setting;
    subsystem_state.gpu_culler->get_config().lod_bias = 1.0f;
    subsystem_state.gpu_culler->get_config().frustum_culling = true;
    subsystem_state.gpu_culler->get_config().temporal_coherence = true;
    // Note: subsystem_state.gpu_culler->initialize() requires RenderingDevice,
    // will be called when device becomes available
    subsystem_state.output_compositor.instantiate();
    subsystem_state.output_compositor->set_device_manager(subsystem_state.device_manager);
    // Phase 15: Wire up callbacks for texture format and owner lookup
    subsystem_state.output_compositor->set_texture_format_callback([this](RenderingDevice *p_device, RID p_texture) -> RD::TextureFormat {
        return _get_texture_format(p_device, p_texture);
    });
    // Note: subsystem_state.output_compositor->initialize() requires RenderingDevice,
    // will be called when device becomes available
    subsystem_state.sorting_pipeline.instantiate();
    subsystem_state.sorting_pipeline->set_device_manager(subsystem_state.device_manager);
    subsystem_state.sorting_pipeline->set_manage_buffers(true);
    // Note: subsystem_state.sorting_pipeline->initialize() requires RenderingDevice,
    // will be called when device becomes available
    subsystem_state.overflow_auto_tuner.instantiate();
    subsystem_state.overflow_auto_tuner->set_baselines(subsystem_state.gpu_culler->get_config().importance_cull_baseline, subsystem_state.gpu_culler->get_state().tiny_splat_screen_radius_baseline);

    // Test splat buffers remain empty until explicitly populated for debugging.
    test_data_state.positions.clear();
    test_data_state.colors.clear();
    test_data_state.scales.clear();
    subsystem_state.gpu_culler->get_state().sort_cache_angle_cos_threshold = Math::cos(Math::deg_to_rad(5.0f));
    float position_threshold = 0.05f;
    subsystem_state.gpu_culler->get_state().sort_cache_position_threshold_sq = position_threshold * position_threshold;
    if (ProjectSettings *project_settings = ProjectSettings::get_singleton()) {
        Callable settings_changed = callable_mp(this, &GaussianSplatRenderer::_mark_streaming_route_policy_dirty);
        if (!project_settings->is_connected("settings_changed", settings_changed)) {
            project_settings->connect("settings_changed", settings_changed);
        }
    }

	// Initialize orchestrators.
	pipeline_stages = std::make_unique<RenderPipelineStages>(this);
	RenderDebugStateOrchestrator::Dependencies debug_state_dependencies;
	debug_state_dependencies.renderer = this;
	debug_state_dependencies.tile_renderer = &tile_renderer_state.renderer;
	debug_state_dependencies.debug_overlay_system = &subsystem_state.debug_overlay_system;
	debug_state_dependencies.jacobian_debug = &jacobian_debug;
	debug_state_dependencies.runtime_ports.dump_pipeline_trace_to_file = &GaussianSplatRenderer::dump_pipeline_trace_to_file;
	debug_state_dependencies.runtime_ports.resolve_resource_owner = &GaussianSplatRenderer::get_resource_owner;
	debug_state_orchestrator = std::make_unique<RenderDebugStateOrchestrator>(debug_state_dependencies);

	RenderDiagnosticsOrchestrator::Dependencies diagnostics_dependencies;
	diagnostics_dependencies.renderer = this;
	diagnostics_dependencies.debug_state_orchestrator = debug_state_orchestrator.get();
	diagnostics_dependencies.build_device_capability_report = [this]() { return _build_device_capability_report(); };
	diagnostics_dependencies.runtime_ports.update_gpu_pass_metrics_from_tile_renderer =
			&GaussianSplatRenderer::update_gpu_pass_metrics_from_tile_renderer;
	diagnostics_orchestrator = std::make_unique<RenderDiagnosticsOrchestrator>(diagnostics_dependencies);
	pipeline_stages->set_debug_state_orchestrator(debug_state_orchestrator.get());
	pipeline_stages->set_diagnostics_orchestrator(diagnostics_orchestrator.get());
    device_orchestrator = std::make_unique<RenderDeviceOrchestrator>(
            this, subsystem_state.device_manager.ptr(), subsystem_state.sorting_pipeline.ptr(),
            [this](const CrossDeviceOperation &p_operation) {
                if (diagnostics_orchestrator) {
                    diagnostics_orchestrator->record_cross_device_operation(p_operation);
                }
            },
            [this](const RenderingError &p_error) {
                if (diagnostics_orchestrator) {
                    diagnostics_orchestrator->record_rendering_error(p_error);
                }
            },
            [this]() {
                if (diagnostics_orchestrator) {
                    diagnostics_orchestrator->emit_runtime_diagnostics_if_requested();
                }
            });

    device_orchestrator->initialize_device_state(device);
    if (!get_device_state().rd) {
        GS_LOG_WARN_DEFAULT("[GaussianSplatRenderer] Local RenderingDevice unavailable; GPU operations will be deferred until device is available");
    }

    RenderQualityOrchestrator::Dependencies quality_dependencies;
    quality_dependencies.renderer = this;
    quality_dependencies.gpu_culler = subsystem_state.gpu_culler.ptr();
    quality_dependencies.test_data_state = &get_test_data_state();
    quality_dependencies.runtime_ports.refresh_gpu_sorter = &GaussianSplatRenderer::refresh_gpu_sorter;
    quality_dependencies.runtime_ports.track_resource_owner = &GaussianSplatRenderer::track_resource_owner;
    quality_dependencies.runtime_ports.get_streaming_state_mut =
            static_cast<StreamingState &(GaussianSplatRenderer::*)()>(&GaussianSplatRenderer::get_streaming_state);
    quality_dependencies.runtime_ports.get_streaming_state_view =
            static_cast<const StreamingState &(GaussianSplatRenderer::*)() const>(&GaussianSplatRenderer::get_streaming_state);
    quality_orchestrator = std::make_unique<RenderQualityOrchestrator>(quality_dependencies);

    RenderSortingOrchestrator::Dependencies sorting_dependencies;
    sorting_dependencies.renderer = this;
    sorting_dependencies.gpu_culler = subsystem_state.gpu_culler.ptr();
    sorting_dependencies.sorting_pipeline = subsystem_state.sorting_pipeline.ptr();
    sorting_dependencies.performance_settings = &get_performance_settings();
    sorting_dependencies.test_data_state = &get_test_data_state();
    sorting_dependencies.device_state = &get_device_state();
    sorting_dependencies.cull_for_view =
            [this](const Transform3D &p_world_to_camera_transform, const Projection &p_projection,
                    const Size2i &p_viewport_size) {
                return _cull_for_view(p_world_to_camera_transform, p_projection, p_viewport_size);
            };
    sorting_dependencies.record_rendering_error = [this](const RenderingError &p_error) {
        if (diagnostics_orchestrator) {
            diagnostics_orchestrator->record_rendering_error(p_error);
        }
    };
    sorting_dependencies.ensure_rendering_device = [this](const char *p_context) {
        return ensure_rendering_device(p_context);
    };
    sorting_orchestrator = std::make_unique<RenderSortingOrchestrator>(sorting_dependencies);

    RenderConfigOrchestrator::Dependencies config_dependencies;
    config_dependencies.interactive_state_manager = &subsystem_state.interactive_state_manager;
    config_dependencies.invalidate_cached_render = [this]() { invalidate_cached_render(); };
    config_dependencies.default_grading_changed_callable =
            callable_mp(this, &GaussianSplatRenderer::_on_renderer_default_grading_changed);
    config_dependencies.invalidate_grading_via_director = [this]() {
        if (GaussianSplatSceneDirector *d = GaussianSplatSceneDirector::get_singleton()) {
            d->invalidate_grading_for_renderer(this);
        }
    };
    config_dependencies.apply_interactive_state = [this](GaussianSplatRenderer::InteractiveState s) -> bool {
        return subsystem_state.interactive_state_manager.is_valid() &&
                subsystem_state.interactive_state_manager->apply_renderer_state(this, s);
    };
    config_orchestrator = std::make_unique<RenderConfigOrchestrator>(config_dependencies);

    RenderInstancingOrchestrator::Dependencies instancing_dependencies;
    instancing_dependencies.renderer = this;
    instancing_dependencies.output_compositor = subsystem_state.output_compositor.ptr();
    instancing_dependencies.pipeline_stages = pipeline_stages.get();
    instancing_dependencies.prepare_render_frame_context =
            [this](RenderDataRD *p_render_data, const Transform3D &p_world_to_camera_transform,
                    const Projection &p_projection, const Projection &p_render_projection,
                    bool p_defer_render_buffers_commit, RenderFrameContext &r_context) {
                _prepare_render_frame_context(p_render_data, p_world_to_camera_transform, p_projection,
                        p_render_projection, p_defer_render_buffers_commit, r_context);
            };
    instancing_dependencies.render_sorted_splats =
            [this](RenderDataRD *p_render_data, const Transform3D &p_world_to_camera_transform,
                    const Projection &p_projection, const Projection &p_render_projection,
                    bool p_defer_render_buffers_commit) {
                render_sorted_splats(p_render_data, p_world_to_camera_transform, p_projection,
                        p_render_projection, p_defer_render_buffers_commit);
            };
    instancing_orchestrator = std::make_unique<RenderInstancingOrchestrator>(instancing_dependencies);
    RenderResourceOrchestrator::Dependencies resource_dependencies;
    resource_dependencies.renderer = this;
    resource_dependencies.device_state = &get_device_state();
    resource_dependencies.performance_settings = &get_performance_settings();
    resource_dependencies.debug_config = &get_debug_config();
    resource_dependencies.test_data_state = &get_test_data_state();
    resource_dependencies.tile_renderer_state = &get_tile_renderer_state();
    resource_dependencies.subsystem_state = &get_subsystem_state();
    resource_dependencies.pipeline_features_effective = &pipeline_features_effective;
    resource_dependencies.pipeline_features_warning_cache = &pipeline_features_warning_cache;
    resource_dependencies.runtime_ports.ensure_rendering_device = &GaussianSplatRenderer::ensure_rendering_device;
    resource_dependencies.runtime_ports.get_submission_device = &GaussianSplatRenderer::get_submission_device;
    resource_dependencies.runtime_ports.get_main_rendering_device = &GaussianSplatRenderer::get_main_rendering_device;
    resource_dependencies.runtime_ports.refresh_gpu_sorter = &GaussianSplatRenderer::refresh_gpu_sorter;
    resource_dependencies.runtime_ports.track_resource_owner = &GaussianSplatRenderer::track_resource_owner;
    resource_dependencies.runtime_ports.free_owned_resource = &GaussianSplatRenderer::free_owned_resource;
    resource_orchestrator = std::make_unique<RenderResourceOrchestrator>(resource_dependencies);
    RenderDataOrchestrator::Dependencies data_dependencies;
    data_dependencies.renderer = this;
    data_dependencies.debug_config = &get_debug_config();
    data_dependencies.performance_settings = &get_performance_settings();
    data_dependencies.culling_config = &get_subsystem_state().gpu_culler->get_config();
    data_dependencies.release_shared_dynamic_asset = [this]() { _release_shared_dynamic_asset(); };
    data_dependencies.acquire_rendering_device = [this]() { return _acquire_rendering_device(); };
    data_dependencies.invalidate_static_chunk_caches = [this](bool p_free_rids) { _invalidate_static_chunk_caches(p_free_rids); };
    data_dependencies.runtime_ports.invalidate_cached_render = &GaussianSplatRenderer::invalidate_cached_render;
    data_orchestrator = std::make_unique<RenderDataOrchestrator>(data_dependencies);
    streaming_orchestrator = std::make_unique<RenderStreamingOrchestrator>(
            RenderStreamingOrchestratorDependencies{this, data_orchestrator.get(), device_orchestrator.get()});
    RenderOutputOrchestrator::Dependencies output_dependencies;
    output_dependencies.renderer = this;
    output_dependencies.output_compositor = subsystem_state.output_compositor.ptr();
    output_dependencies.gpu_culler = subsystem_state.gpu_culler.ptr();
    output_dependencies.view_state = &get_view_state();
    output_dependencies.test_data_state = &get_test_data_state();
    output_dependencies.runtime_ports.create_gpu_resources = [this]() { _create_gpu_resources_safe(); };
    output_dependencies.runtime_ports.ensure_rendering_device = &GaussianSplatRenderer::ensure_rendering_device;
    output_dependencies.runtime_ports.get_texture_format = &GaussianSplatRenderer::get_texture_format;
    output_dependencies.runtime_ports.set_active_viewport_format = &GaussianSplatRenderer::set_active_viewport_format;
    output_dependencies.runtime_ports.set_manual_viewport_format = &GaussianSplatRenderer::set_manual_viewport_format;
    output_dependencies.runtime_ports.get_resource_owner = &GaussianSplatRenderer::get_resource_owner;
    output_dependencies.runtime_ports.render_gaussians = &GaussianSplatRenderer::render_gaussians;
    output_orchestrator = std::make_unique<RenderOutputOrchestrator>(output_dependencies);

    GaussianRenderingDiagnostics::ensure_singleton();
    if (GaussianRenderingDiagnostics::get_singleton()) {
        GaussianRenderingDiagnostics::get_singleton()->register_renderer(this);
    }

    // Register with performance monitors for streaming/VRAM telemetry
    GaussianSplattingPerformanceMonitors::create_singleton();
    if (GaussianSplattingPerformanceMonitors *monitors = GaussianSplattingPerformanceMonitors::get_singleton()) {
        monitors->register_splat_renderer(this);
    }
}

bool GaussianSplatRenderer::ensure_sort_rendering_device(const char *p_context) {
    return ensure_rendering_device(p_context);
}

RenderingDevice *GaussianSplatRenderer::get_sort_rendering_device() const {
    return get_device_state().rd;
}

SortExternalBufferState GaussianSplatRenderer::get_sort_external_buffer_state() const {
    SortExternalBufferState state;
    const ResourceState &resource_state = get_resource_state();
    if (!resource_state.buffer_manager.is_valid() || !resource_state.buffer_manager_initialized) {
        return state;
    }

    GPUBufferManager::BufferHandle manager_keys = resource_state.buffer_manager->get_sort_key_handle();
    GPUBufferManager::BufferHandle manager_indices = resource_state.buffer_manager->get_sorted_indices_handle();
    if (!manager_keys.is_valid() || !manager_indices.is_valid() || manager_keys.device != manager_indices.device) {
        return state;
    }

    state.keys_buffer = manager_keys.buffer;
    state.indices_buffer = manager_indices.buffer;
    state.device = manager_keys.device;
    state.capacity = resource_state.buffer_manager->get_buffer_capacity();
    state.valid = true;
    return state;
}

bool GaussianSplatRenderer::resize_sort_state_byte_vectors(uint32_t p_cpu_capacity, uint32_t p_key_stride_bytes, const char *p_context) {
    const uint64_t key_bytes_u64 = uint64_t(p_cpu_capacity) * uint64_t(p_key_stride_bytes);
    const uint64_t index_bytes_u64 = uint64_t(p_cpu_capacity) * uint64_t(sizeof(uint32_t));
    const uint64_t byte_limit = MIN(uint64_t(std::numeric_limits<uint32_t>::max()), uint64_t(std::numeric_limits<int>::max()));
    if (key_bytes_u64 > byte_limit || index_bytes_u64 > byte_limit) {
        GS_LOG_WARN_DEFAULT(vformat("[GaussianSplatRenderer] %s requested oversized renderer sort buffers (capacity=%s key_stride=%s key_bytes=%s index_bytes=%s limit=%s)",
                String(p_context),
                String::num_uint64(p_cpu_capacity),
                String::num_uint64(p_key_stride_bytes),
                String::num_uint64(key_bytes_u64),
                String::num_uint64(index_bytes_u64),
                String::num_uint64(byte_limit)));
        return false;
    }

    SortingState &sorting_state = get_sorting_state();
    const int key_bytes = int(key_bytes_u64);
    const int index_bytes = int(index_bytes_u64);
    // #798: both are PERSISTENT scratch vectors, so a failed grow leaves them non-empty at
    // their old, too-short size with a still-valid ptrw() -- later writes bounded by the
    // requested capacity would be a silent heap overflow. Returning true with short buffers
    // is just as bad: the callers immediately call set_sort_buffer_binding_state() with a
    // nonzero capacity. Fail closed with this function's own contract -- return false, which
    // both callers in GPUSortingPipeline::ensure_sort_buffers() already handle by logging and
    // calling release_sort_buffers(). The byte counts were already range-checked against
    // byte_limit above, so no overflow is possible here.
    if (sorting_state.sort_key_bytes.size() != key_bytes) {
        if (!gs_resize_or_fail(sorting_state.sort_key_bytes, key_bytes,
                    "GaussianSplatRenderer::resize_sort_state_byte_vectors sort_key_bytes")) {
            return false;
        }
    }
    if (sorting_state.sort_index_bytes.size() != index_bytes) {
        if (!gs_resize_or_fail(sorting_state.sort_index_bytes, index_bytes,
                    "GaussianSplatRenderer::resize_sort_state_byte_vectors sort_index_bytes")) {
            return false;
        }
    }
    return true;
}

void GaussianSplatRenderer::set_sort_buffer_binding_state(bool p_keys_external, bool p_indices_external,
        bool p_pipeline_managed, uint32_t p_capacity) {
    SortingState &sorting_state = get_sorting_state();
    sorting_state.sort_keys_external = p_keys_external;
    sorting_state.sort_indices_external = p_indices_external;
    sorting_state.sort_buffers_pipeline_managed = p_pipeline_managed;
    sorting_state.sort_buffer_capacity = p_capacity;
}

void GaussianSplatRenderer::clear_sort_buffer_binding_state() {
    SortingState &sorting_state = get_sorting_state();
    sorting_state.sort_buffer_capacity = 0;
    sorting_state.local_sort_buffer_capacity = 0;
    sorting_state.culled_position_capacity = 0;
    sorting_state.sort_key_bytes.clear();
    sorting_state.sort_index_bytes.clear();
    sorting_state.culled_position_bytes.clear();
    sorting_state.sort_keys_external = false;
    sorting_state.sort_indices_external = false;
    sorting_state.sort_buffers_pipeline_managed = false;
}

void GaussianSplatRenderer::publish_sorted_indices(const SortPublicationPayload &p_payload) {
    const uint32_t available_splats = static_cast<uint32_t>(p_payload.sorted_indices.size());
    if (!subsystem_state.gpu_culler.is_valid()) {
        return;
    }

    // #798: allocate the persistent CPU mirror FIRST and bail before mutating any cull
    // state. sort_index_bytes is reused frame to frame, so a failed grow leaves it
    // non-empty at its old, too-short size with a still-valid ptrw(); the write loop below
    // is bounded by available_splats, so it would silently overflow a live heap block.
    // Ordering the check first also avoids leaving culled_indices resized-but-unpopulated
    // (LocalVector does not value-initialise trivial types, so those slots would be garbage
    // splat indices). Fail closed with this method's existing contract: the invalid-culler
    // branch above also returns without publishing, which leaves sorted_splat_count and
    // visible_splat_count at the previous frame's values -- a stale but self-consistent
    // order that the next sort replaces. The int64_t widening also removes the old
    // int(available_splats * sizeof(uint32_t)) narrowing cast.
    SortingState &sorting_state = get_sorting_state();
    if (!gs_resize_or_fail(sorting_state.sort_index_bytes,
                int64_t(available_splats) * int64_t(sizeof(uint32_t)),
                "GaussianSplatRenderer::publish_sorted_indices sort_index_bytes")) {
        return;
    }

    GPUCuller::CullingState &cull_state = subsystem_state.gpu_culler->get_state();
    if (static_cast<uint32_t>(cull_state.culled_indices.size()) != available_splats) {
        cull_state.culled_indices.resize(available_splats);
    }

    uint32_t *final_indices = reinterpret_cast<uint32_t *>(sorting_state.sort_index_bytes.ptrw());
    for (uint32_t i = 0; i < available_splats; i++) {
        const uint32_t index = p_payload.sorted_indices[i];
        cull_state.culled_indices[i] = index;
        final_indices[i] = index;
    }

    if (p_payload.sort_indices_buffer.is_valid() && !sorting_state.sort_index_bytes.is_empty()) {
        RenderingDevice *target_device = get_resource_owner(p_payload.sort_indices_buffer,
                p_payload.default_device ? p_payload.default_device : get_device_state().rd);
        if (!target_device) {
            target_device = p_payload.default_device ? p_payload.default_device : get_device_state().rd;
        }
        if (target_device) {
            target_device->buffer_update(p_payload.sort_indices_buffer, 0,
                    sorting_state.sort_index_bytes.size(), sorting_state.sort_index_bytes.ptr());
        }
    }

    sorting_state.sorted_splat_count = available_splats;
    // This sink also accepts asynchronous publications without a request frame.
    sorting_state.sorted_splat_count_source_frame = -1;
    get_frame_state().visible_splat_count.store(available_splats, std::memory_order_release);
    get_frame_state().visible_splat_count_source_frame = -1;
    get_performance_state().metrics.rendered_splat_count =
            get_frame_state().visible_splat_count.load(std::memory_order_acquire);
    get_performance_state().metrics.rendered_splat_count_source_frame = -1;
}

GaussianSplatRenderer::~GaussianSplatRenderer() {
    if (ProjectSettings *project_settings = ProjectSettings::get_singleton()) {
        Callable settings_changed = callable_mp(this, &GaussianSplatRenderer::_mark_streaming_route_policy_dirty);
        if (project_settings->is_connected("settings_changed", settings_changed)) {
            project_settings->disconnect("settings_changed", settings_changed);
        }
    }
    if (GaussianRenderingDiagnostics::get_singleton()) {
        GaussianRenderingDiagnostics::get_singleton()->unregister_renderer(this);
    }

    // Unregister from performance monitors
    if (GaussianSplattingPerformanceMonitors *monitors = GaussianSplattingPerformanceMonitors::get_singleton()) {
        monitors->unregister_splat_renderer(this);
    }

    bool dispatch_submitted = false;
    if (_dispatch_call_on_render_thread_blocking(
                callable_mp(this, &GaussianSplatRenderer::_teardown_on_render_thread),
                &dispatch_submitted,
                false)) {
        return;
    }
    _teardown_resources();
}

// #392 / Codex PR #419 Finding 1: process-static storage for the most recent
// renderer teardown's RDM last-shutdown owned/tracked RID counts. Test-only
// instrumentation; see the header for the rationale.
bool GaussianSplatRenderer::test_last_teardown_rdm_counts_valid = false;
uint32_t GaussianSplatRenderer::test_last_teardown_rdm_owned_count = 0;
uint32_t GaussianSplatRenderer::test_last_teardown_rdm_tracked_count = 0;

void GaussianSplatRenderer::test_reset_last_teardown_rdm_counts() {
    test_last_teardown_rdm_counts_valid = false;
    test_last_teardown_rdm_owned_count = 0;
    test_last_teardown_rdm_tracked_count = 0;
}

bool GaussianSplatRenderer::test_has_last_teardown_rdm_counts() {
    return test_last_teardown_rdm_counts_valid;
}

uint32_t GaussianSplatRenderer::test_get_last_teardown_rdm_owned_count() {
    return test_last_teardown_rdm_owned_count;
}

uint32_t GaussianSplatRenderer::test_get_last_teardown_rdm_tracked_count() {
    return test_last_teardown_rdm_tracked_count;
}

void GaussianSplatRenderer::_teardown_resources() {
    bool expected = false;
    if (!teardown_resources_started.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }

#ifdef TESTS_ENABLED
    _test_gs_game_1_clear_resources();
    _test_cancel_hlod_publication_observation();
#endif
    _release_shared_dynamic_asset();
    get_resource_state().deletion_queue.flush_all();

    StreamingState &streaming_state_ref = get_streaming_state();

    if (subsystem_state.output_compositor.is_valid()) {
        subsystem_state.output_compositor->clear_cached_framebuffers();
        subsystem_state.output_compositor->clear_viewport_blit_resources();
        subsystem_state.output_compositor->shutdown();
        subsystem_state.output_compositor.unref();
    }
    // Unconditional: the shadow-blit shader/sampler are created on
    // RenderingDevice::get_singleton() (see _blit_shadow_depth), independently of
    // device_state.rd. Skipping teardown when device_state.rd is null would strand
    // them even though clear() can free each through its recorded owner.
    shadow_blit_state.clear(get_device_state().rd);
    if (splat_shadow_caster) {
        splat_shadow_caster->clear(); // Frees the caster shader through the device that compiled it.
    }
    // Phase 8: frustum cull resources now managed by GPUCuller interface

    if (streaming_state_ref.registered_gaussian_buffer.is_valid()) {
        forget_resource_owner(streaming_state_ref.registered_gaussian_buffer);
        GaussianSplatManager *manager = GaussianSplatManager::get_singleton();
        if (manager) {
            manager->unregister_gaussian_buffer(streaming_state_ref.registered_gaussian_buffer);
        }
        streaming_state_ref.registered_gaussian_buffer = RID();
        streaming_state_ref.registered_gaussian_data_id = ObjectID();
    }

    // Clean up tile renderer
    if (tile_renderer_state.renderer.is_valid()) {
        _forget_tile_renderer_outputs();
        tile_renderer_state.renderer->cleanup();
        tile_renderer_state.renderer.unref();
    }

    // Clean up mesh instances (disabled - scene classes not available in modules)
    test_data_state.mesh_instances.clear();

    // Clean up streaming system
    if (streaming_state_ref.current_streaming_system.is_valid()) {
        streaming_state_ref.current_streaming_system.unref();
    }
    if (streaming_state_ref.memory_stream.is_valid()) {
        streaming_state_ref.memory_stream->shutdown();
        streaming_state_ref.memory_stream.unref();
    }

    _invalidate_static_chunk_caches(true);

    // Clean up modular interface subsystems
    if (subsystem_state.gpu_culler.is_valid()) {
        subsystem_state.gpu_culler->shutdown();
        subsystem_state.gpu_culler.unref();
    }
    if (subsystem_state.interactive_state_manager.is_valid()) {
        subsystem_state.interactive_state_manager->shutdown();
        subsystem_state.interactive_state_manager.unref();
    }
    if (subsystem_state.debug_overlay_system.is_valid()) {
        subsystem_state.debug_overlay_system->shutdown();
        subsystem_state.debug_overlay_system.unref();
    }
    if (subsystem_state.sorting_pipeline.is_valid()) {
        subsystem_state.sorting_pipeline->set_sort_result_sink(this);
        subsystem_state.sorting_pipeline->set_sort_buffer_host_context(this);
        subsystem_state.sorting_pipeline->release_sort_buffers();
        subsystem_state.sorting_pipeline->shutdown();
        subsystem_state.sorting_pipeline.unref();
    }

    // Clean up GPU buffer manager
    if (get_resource_state().buffer_manager.is_valid()) {
        get_resource_state().buffer_manager.unref();
    }
    get_resource_state().buffer_manager_initialized = false;

    if (get_sorting_state().gpu_sorter.is_valid()) {
        get_sorting_state().gpu_sorter->shutdown();
        get_sorting_state().gpu_sorter.unref();
    }

    release_hlod_resources(true);
    _release_resident_contract_buffers();

    // Clean up GPU resources
    if (get_device_state().rd) {
        ResourceState &resource_state = get_resource_state();
        if (get_pipeline_state().gaussian_shader_source && get_pipeline_state().gaussian_shader_version.is_valid()) {
            get_pipeline_state().gaussian_shader_source->version_free(get_pipeline_state().gaussian_shader_version);
            get_pipeline_state().gaussian_shader_version = RID();
        }
        get_pipeline_state().gaussian_shader = RID();
        get_pipeline_state().gaussian_shader_initialized = false;
        _free_owned_resource(get_device_state().rd, resource_state.instance_buffer);
        resource_state.instance_buffer_capacity = 0;
        resource_state.region_override_buffer.clear();
        resource_state.region_override_segments.clear();
        resource_state.region_override_digests.clear();
        resource_state.region_override_server_frame = UINT64_MAX;
        _free_owned_resource(get_device_state().rd, resource_state.instance_grading_buffer);
        resource_state.instance_grading_buffer_capacity = 0;
        _free_owned_resource(get_device_state().rd, resource_state.instance_visible_chunk_buffer);
        resource_state.instance_visible_chunk_capacity = 0;
        _free_owned_resource(get_device_state().rd, resource_state.instance_splat_ref_buffer);
        resource_state.instance_splat_ref_capacity = 0;
        _free_owned_resource(get_device_state().rd, resource_state.instance_counter_buffer);
        _free_owned_resource(get_device_state().rd, resource_state.instance_chunk_dispatch_buffer);
        _free_owned_resource(get_device_state().rd, resource_state.instance_indirect_count_buffer);
        _free_owned_resource(get_device_state().rd, resource_state.instance_count_buffer);
        _free_owned_resource(get_device_state().rd, test_data_state.vertex_buffer);
        _free_owned_resource(get_device_state().rd, test_data_state.position_buffer);
        _free_owned_resource(get_device_state().rd, test_data_state.scale_buffer);
        _free_owned_resource(get_device_state().rd, test_data_state.rotation_buffer);
        _free_owned_resource(get_device_state().rd, test_data_state.sh_buffer);
    }

    if (get_pipeline_state().gaussian_shader_source) {
        memdelete(get_pipeline_state().gaussian_shader_source);
        get_pipeline_state().gaussian_shader_source = nullptr;
    }

    // Keep device manager alive until all owned RID frees have completed.
    if (subsystem_state.device_manager.is_valid()) {
        subsystem_state.device_manager->shutdown();
        // #392 / Codex PR #419 Finding 1: snapshot the RDM's just-recorded
        // last-shutdown owned/tracked RID counts into the process-static cell
        // BEFORE the RDM is unref()'d (and destroyed). The lifetime fixture
        // reads these back after the renderer is gone to feed
        // record_rdm_shutdown_counts(), restoring COUNT coverage for
        // renderer-owned RIDs (pipelines/shaders/uniform-sets/samplers/
        // framebuffers) that leak without adding buffer/texture BYTES.
        test_last_teardown_rdm_owned_count =
                subsystem_state.device_manager->get_last_shutdown_owned_resource_count();
        test_last_teardown_rdm_tracked_count =
                subsystem_state.device_manager->get_last_shutdown_tracked_resource_count();
        test_last_teardown_rdm_counts_valid = true;
        subsystem_state.device_manager.unref();
    }
}

void GaussianSplatRenderer::_teardown_on_render_thread(uint64_t p_request_id) {
    _teardown_resources();
    _notify_render_thread_dispatch_completed(p_request_id);
}

void GaussianSplatRenderer::_release_resident_contract_buffers() {
    ResourceState &resource_state = get_resource_state();

    auto release_owned_resident_buffer = [this](RID &r_buffer, uint32_t &r_buffer_size) {
        if (r_buffer.is_valid()) {
            RenderingDevice *owner = get_resource_owner(r_buffer, nullptr);
            if (owner != nullptr) {
                _free_owned_resource(owner, r_buffer);
            } else {
                r_buffer = RID();
            }
        }
        r_buffer_size = 0;
    };

    release_owned_resident_buffer(resource_state.resident_atlas_gaussian_buffer,
            resource_state.resident_atlas_gaussian_buffer_size);
    release_owned_resident_buffer(resource_state.resident_asset_meta_buffer,
            resource_state.resident_asset_meta_buffer_size);
    release_owned_resident_buffer(resource_state.resident_chunk_meta_buffer,
            resource_state.resident_chunk_meta_buffer_size);
    release_owned_resident_buffer(resource_state.resident_asset_chunk_index_buffer,
            resource_state.resident_asset_chunk_index_buffer_size);
    // GS-PERF-Q80B: the quantized resident atlas allocates a per-chunk bounds buffer
    // that only the non-quantized publish path freed. Release it here too so a
    // quantized publish followed by teardown/clear/device-migration cannot leak it.
    release_owned_resident_buffer(resource_state.resident_quantization_buffer,
            resource_state.resident_quantization_buffer_size);

    resource_state.instance_pipeline_atlas_generation = 0;
    resource_state.resident_atlas_gaussian_count = 0;
    resource_state.resident_dispatch_chunk_count = 0;
    resource_state.resident_max_chunk_splats = 0;
    resource_state.resident_atlas_reduced = false;
    resource_state.resident_atlas_source_count = 0;
    resource_state.resident_atlas_keep_ratio = 1.0f;
}

void GaussianSplatRenderer::_release_shared_dynamic_asset() {
    StreamingState &streaming_state_ref = get_streaming_state();

    if (!streaming_state_ref.shared_dynamic_asset_handle.is_valid()) {
        return;
    }

    if (GaussianSplatManager *manager = GaussianSplatManager::get_singleton()) {
        manager->release_dynamic_asset(streaming_state_ref.shared_dynamic_asset_handle);
    }

    streaming_state_ref.shared_dynamic_asset_handle = GaussianSplatManager::SharedDynamicAssetHandle();
}

// Phase 13: _bind_methods() moved to gaussian_splat_renderer_bindings.cpp

void GaussianSplatRenderer::_notification(int p_what) {
    // Notification handling disabled for Object-based implementation
    // Will be called manually from module initialization
}

void GaussianSplatRenderer::_mark_streaming_route_policy_dirty() {
    MutexLock lock(route_policy_cache_mutex);
    cached_streaming_route_policy_dirty = true;
}

void GaussianSplatRenderer::_refresh_streaming_route_policy_cache_locked() {
    // Caller holds route_policy_cache_mutex.
    if (!cached_streaming_route_policy_dirty) {
        return;
    }
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    cached_streaming_route_policy = gs::settings::get_streaming_route_policy(project_settings);
    cached_streaming_route_policy_source = gs::settings::get_streaming_route_policy_source(project_settings);
    cached_streaming_route_policy_dirty = false;
}

void GaussianSplatRenderer::_refresh_streaming_route_policy_cache() {
    MutexLock lock(route_policy_cache_mutex);
    _refresh_streaming_route_policy_cache_locked();
}

void GaussianSplatRenderer::_snapshot_streaming_route_policy(int &r_policy, String &r_source) {
    // Refresh-if-dirty and copy the cache out atomically so a concurrent refresh on
    // another thread cannot tear the policy/source pair (the String especially).
    MutexLock lock(route_policy_cache_mutex);
    _refresh_streaming_route_policy_cache_locked();
    r_policy = cached_streaming_route_policy;
    r_source = cached_streaming_route_policy_source;
}

GaussianSplatRenderer::RuntimeFidelityPolicy GaussianSplatRenderer::build_runtime_fidelity_policy(
        const SceneState &p_scene_state, const PerformanceSettings &p_performance_settings) const {
    RuntimeFidelityPolicy policy;
    int route_policy = gs::settings::GS_ROUTE_STREAMING;
    String route_source;
    const_cast<GaussianSplatRenderer *>(this)->_snapshot_streaming_route_policy(route_policy, route_source);
    policy.requested_route_policy = route_policy;
    policy.requested_route_policy_source = route_source;
    policy.prefer_resident_backend =
            should_prefer_resident_backend(policy.requested_route_policy, &policy.backend_preference_reason);
    policy.preserve_source_fidelity =
            _renderer_requests_conservative_full_fidelity_runtime(this, p_scene_state.active_asset);

	// A V4 paged HLOD world has neither resident data nor a chunk source; its leaf count is the real count.
	const bool paged_hlod = get_resource_state().hlod_snapshot.is_valid() && get_resource_state().hlod_snapshot->is_paged();
	const uint32_t real_count = p_scene_state.gaussian_data.is_valid()
			? uint32_t(MAX(0, p_scene_state.gaussian_data->get_count()))
			: (paged_hlod ? get_resource_state().hlod_snapshot->leaf_count : p_scene_state.payload_source_splat_count);
	if (real_count == 0) {
		policy.runtime_budget_splats = 0;
		return policy;
	}

    if (policy.preserve_source_fidelity || p_performance_settings.max_splats <= 0) {
        policy.runtime_budget_splats = real_count;
        return policy;
    }

    policy.runtime_budget_splats = MIN<uint32_t>(real_count, uint32_t(p_performance_settings.max_splats));
    return policy;
}

GaussianSplatRenderer::FrameBackendPlan GaussianSplatRenderer::build_frame_backend_plan(bool p_streaming_ready) const {
	FrameBackendPlan plan;
	plan.runtime_policy = build_runtime_fidelity_policy(get_scene_state(), get_performance_settings());
	const SceneState &scene_state = get_scene_state();
	const bool has_file_backed_payload =
			!scene_state.gaussian_data.is_valid() &&
			scene_state.payload_source_splat_count > 0;
	plan.streaming_requested = (plan.runtime_policy.requested_route_policy == gs::settings::GS_ROUTE_STREAMING) ||
			has_file_backed_payload;
	plan.prefer_resident_backend = plan.runtime_policy.prefer_resident_backend;
	plan.resident_backend_reason = plan.runtime_policy.backend_preference_reason;
	plan.streaming_backend_reason = plan.runtime_policy.backend_preference_reason;
	if (has_file_backed_payload && plan.prefer_resident_backend) {
		plan.prefer_resident_backend = false;
		plan.streaming_backend_reason = "file_backed_payload_requires_streaming";
		plan.resident_backend_reason = "file_backed_payload_requires_streaming";
	}
	plan.streaming_ready = p_streaming_ready;
	plan.should_attempt_streaming_bootstrap =
			plan.streaming_requested && !plan.prefer_resident_backend && !plan.streaming_ready;
	// World submissions (gsplatworld) own the streaming cull/sort/raster
	// contract directly. Carry that ownership bit in the backend plan so
	// the streaming path can reject empty-instance bootstrap instead of
	// inventing a synthetic primary-data instance on the fly. The
	// contract-active flag comes from apply_world_submission_contract(),
	// and the director-side probe catches the case where the contract has
	// not yet been observed by this renderer but a submission is already
	// published.
	const bool world_submission_active = world_submission_contract_active;
	bool director_has_submission = false;
	if (!world_submission_active) {
		if (const GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton()) {
			director_has_submission = director->has_world_submission_for_renderer(this);
		}
	}
	const bool any_world_submission = world_submission_active || director_has_submission;
	plan.has_active_world_submission = any_world_submission;

	// Direct-data callers (`set_gaussian_data()` on a standalone renderer
	// without any SceneDirector / world submission, e.g. tests, tools,
	// editor preview) have no instance to populate
	// `instance_pipeline_instance_cache`. Under the default streaming route
	// policy the streaming backend would then run with an empty instance
	// cache and emit zero splats — the fallback bootstrap instance that
	// used to cover this case was removed when the synthetic-instance shim
	// was pruned (commit de71685b08). Force resident here when we observe
	// direct data on the renderer with no submission, so callers don't
	// need to manually pin `route_policy=resident`.
    if (!plan.prefer_resident_backend && !any_world_submission) {
        const Ref<::GaussianData> &direct_data = get_scene_state().gaussian_data;
        if (direct_data.is_valid() && direct_data->get_count() > 0) {
            plan.prefer_resident_backend = true;
            plan.resident_backend_reason = "direct_data_no_submission";
            plan.should_attempt_streaming_bootstrap = false;
        }
    }
    // The HLOD cut only runs on the resident route. A world that carries a snapshot but takes the chunk-streaming
    // route never reaches it: say so instead of reporting hlod_active=false with no reason. Since the automatic route
    // a world submission with a snapshot asks for the resident backend itself (lod/hlod_auto_route.h), so this is the
    // case of a backend the plan forces to streaming (a file-backed payload) or a submission hint not yet observed.
    if (!plan.prefer_resident_backend && plan.streaming_requested && get_resource_state().hlod_snapshot.is_valid() &&
            gs::settings::get_hlod_runtime_cut_enabled(ProjectSettings::get_singleton())) {
        plan.hlod_route_reason = "hlod_route_policy_chunk_streaming";
    }
    // ADR one-route section 12.7 (PR-1): node instances without a world cut take the HLOD route as an objects-only bundle,
    // which runs on the resident backend. A world without a snapshot next to them was never drawn by the chunk route either
    // (its row exists only without node instances); the objects-only bundle reports it (hlod_world_producer_reason).
    // Owner decision OD-2: the cut opt-out does not keep them off the route.
    if (!plan.prefer_resident_backend && !hlod_world_route_available()) {
        if (const GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton()) {
            if (director->get_instance_count_for_renderer(this) > 0) {
                plan.prefer_resident_backend = true;
                plan.resident_backend_reason = "hlod_objects_only_bundle";
                plan.should_attempt_streaming_bootstrap = false;
            }
        }
    }
    return plan;
}

void GaussianSplatRenderer::apply_hlod_route_reason(const FrameBackendPlan &p_plan) {
    static const String route_reason = "hlod_route_policy_chunk_streaming";
    String &reason = get_resource_state().hlod_reason;
    if (!p_plan.hlod_route_reason.is_empty()) {
        reason = p_plan.hlod_route_reason;
    } else if (reason == route_reason) {
        reason = String(); // The route no longer is chunk-streaming: do not leave a stale reason behind.
    }
}

GaussianSplatRenderer::FrameBackendPlan GaussianSplatRenderer::build_and_apply_frame_backend_plan(bool p_streaming_ready) {
    FrameBackendPlan plan = build_frame_backend_plan(p_streaming_ready);
    apply_hlod_route_reason(plan);
    return plan;
}

void GaussianSplatRenderer::initialize() {
    const uint64_t init_start_usec = OS::get_singleton() ? OS::get_singleton()->get_ticks_usec() : 0;
    bool dispatch_submitted = false;
    if (_dispatch_call_on_render_thread_blocking(
                callable_mp(this, &GaussianSplatRenderer::_initialize_on_render_thread),
                &dispatch_submitted)) {
        return;
    }
    if (dispatch_submitted) {
        // A render-thread callback is already queued; avoid racing it with a
        // local fallback initialization path.
        get_resource_state().gpu_initialization_pending = true;
        GS_LOG_RENDERER_WARN("[GaussianSplatRenderer] initialize fallback skipped because render-thread request is still pending");
        return;
    }

    // Manual initialization called from module
    // Try to initialize GPU resources
    const uint64_t resources_start_usec = OS::get_singleton() ? OS::get_singleton()->get_ticks_usec() : init_start_usec;
    _create_gpu_resources_safe();
    const double resources_ms = double((OS::get_singleton() ? OS::get_singleton()->get_ticks_usec() : resources_start_usec) - resources_start_usec) / 1000.0;

    double sorting_ms = 0.0;
    if (get_device_state().rd) {
        const uint64_t sorting_start_usec = OS::get_singleton() ? OS::get_singleton()->get_ticks_usec() : init_start_usec;
        initialize_sorting();
        sorting_ms = double((OS::get_singleton() ? OS::get_singleton()->get_ticks_usec() : sorting_start_usec) - sorting_start_usec) / 1000.0;
    }

    double bootstrap_ms = 0.0;
    const uint32_t gaussian_count = get_scene_state().gaussian_data.is_valid()
            ? get_scene_state().gaussian_data->get_count()
            : 0;
    if (get_scene_state().gaussian_data.is_valid()) {
        const uint64_t bootstrap_start_usec = OS::get_singleton() ? OS::get_singleton()->get_ticks_usec() : init_start_usec;
        Error data_err = _update_gpu_buffers_with_real_data();
        bootstrap_ms = double((OS::get_singleton() ? OS::get_singleton()->get_ticks_usec() : bootstrap_start_usec) - bootstrap_start_usec) / 1000.0;
        if (data_err == OK) {
            get_frame_state().visible_splat_count.store(get_scene_state().gaussian_data->get_count(), std::memory_order_release);
        } else {
            get_frame_state().visible_splat_count.store(0, std::memory_order_release);
            GS_LOG_ERROR_DEFAULT(vformat("[Hello Splat] Failed to activate gaussian data during initialization: %d", data_err));
        }
    } else {
        get_frame_state().visible_splat_count.store(0, std::memory_order_release);
    }

    const double total_init_ms = double((OS::get_singleton() ? OS::get_singleton()->get_ticks_usec() : init_start_usec) - init_start_usec) / 1000.0;
    GS_LOG_RENDERER_INFO(vformat(
            "[LoadTiming][GaussianSplatRenderer] gaussian_count=%d resource_init_ms=%.2f sorting_init_ms=%.2f bootstrap_ms=%.2f total_init_ms=%.2f",
            gaussian_count,
            resources_ms,
            sorting_ms,
            bootstrap_ms,
            total_init_ms));
}

void GaussianSplatRenderer::_initialize_on_render_thread(uint64_t p_request_id) {
    initialize();
    _notify_render_thread_dispatch_completed(p_request_id);
}

void GaussianSplatRenderer::set_painterly_material(const Ref<PainterlyMaterial> &p_material) {
    // PR-11b-2 (OD-4a): stored and reported, no effect on the frame (renderer/painterly_refusal.h). The only reader is
    // RenderResourceOrchestrator::initialize_shaders() (the gaussian_splat.glsl PAINTERLY_ENABLE_* variant choice).
    subsystem_state.painterly_material = p_material;
}

Ref<PainterlyMaterial> GaussianSplatRenderer::get_painterly_material() const {
    return subsystem_state.painterly_material;
}

void GaussianSplatRenderer::update_depth_range(float p_near, float p_far) {
    // Called from renderer_scene_render_rd.cpp before rendering.
    // Currently a no-op stub - depth range is handled via projection matrix.
    (void)p_near;
    (void)p_far;
}

void GaussianRenderFacadeState::ShadowBlitState::clear(RenderingDevice *p_device) {
    if (sampler.is_valid()) {
        RenderingDevice *owner = sampler_owner.device ? sampler_owner.device : p_device;
        if (owner) {
            owner->free(sampler);
        }
    }
    sampler = RID();
    sampler_owner.clear();

    if (shader.is_valid()) {
        // Free through the device that compiled the shader. p_device is only a
        // last resort for state recorded before shader_owner existed; it is not
        // preferred over the recorded owner, because a non-owning device silently
        // fails to release and the handle is nulled below regardless.
        RenderingDevice *owner = shader_owner.device ? shader_owner.device : p_device;
        if (owner) {
            owner->free(shader);
        }
    }
    shader = RID();
    shader_owner.clear();
    pipeline_cache.clear();
    device_id = 0;
}

bool GaussianSplatRenderer::_ensure_shadow_blit_resources(RenderingDevice *p_device) {
    if (!p_device) {
        return false;
    }

    uint64_t device_id = p_device->get_device_instance_id();
    if (shadow_blit_state.device_id != 0 && shadow_blit_state.device_id != device_id) {
        // clear() resolves each resource's recorded owner itself; no need for the
        // caller to guess which device to hand it.
        shadow_blit_state.clear(p_device);
    }
    shadow_blit_state.device_id = device_id;

    if (!shadow_blit_state.shader_source_initialized) {
        if (!shadow_blit_state.shader_source) {
            shadow_blit_state.shader_source = std::make_unique<GsShadowBlitShaderRD>();
        }
        Vector<String> versions;
        versions.push_back(String());
        shadow_blit_state.shader_source->initialize(versions);
        shadow_blit_state.shader_source_initialized = true;
    }

    if (!shadow_blit_state.shader.is_valid()) {
        RID shader_version = shadow_blit_state.shader_source->version_create();
        if (!shader_version.is_valid()) {
            return false;
        }
        Vector<String> stage_sources = shadow_blit_state.shader_source->version_build_variant_stage_sources(shader_version, 0);
        shadow_blit_state.shader_source->version_free(shader_version);
        if (stage_sources.size() <= RD::SHADER_STAGE_FRAGMENT) {
            return false;
        }
        String compile_error;
        shadow_blit_state.shader = ShaderCompilationHelper::compile_graphics_shader_on_device(
                p_device,
                stage_sources[RD::SHADER_STAGE_VERTEX],
                stage_sources[RD::SHADER_STAGE_FRAGMENT],
                "gs_shadow_blit",
                Vector<String>(),
                &compile_error);
        if (!shadow_blit_state.shader.is_valid()) {
            GS_LOG_ERROR_DEFAULT(vformat("[GS Shadow] Failed to compile shadow blit shader: %s", compile_error));
            return false;
        }
        shadow_blit_state.shader_owner.set(p_device);

        RD::PipelineRasterizationState raster_state;
        raster_state.cull_mode = RD::POLYGON_CULL_DISABLED;
        RD::PipelineDepthStencilState depth_state;
        depth_state.enable_depth_test = true;
        depth_state.enable_depth_write = true;
        depth_state.depth_compare_operator = RD::COMPARE_OP_GREATER_OR_EQUAL;
        RD::PipelineColorBlendState blend_state = RD::PipelineColorBlendState::create_disabled(0);
        shadow_blit_state.pipeline_cache.setup(shadow_blit_state.shader, RD::RENDER_PRIMITIVE_TRIANGLES,
                raster_state, RD::PipelineMultisampleState(), depth_state, blend_state, 0);
    }

    if (!shadow_blit_state.sampler.is_valid() || !shadow_blit_state.sampler_owner.matches(p_device)) {
        if (shadow_blit_state.sampler.is_valid() && shadow_blit_state.sampler_owner.device &&
                !shadow_blit_state.sampler_owner.matches(p_device)) {
            shadow_blit_state.sampler_owner.device->free(shadow_blit_state.sampler);
        }
        RD::SamplerState sampler_state;
        sampler_state.mag_filter = RD::SAMPLER_FILTER_NEAREST;
        sampler_state.min_filter = RD::SAMPLER_FILTER_NEAREST;
        sampler_state.mip_filter = RD::SAMPLER_FILTER_NEAREST;
        sampler_state.repeat_u = RD::SAMPLER_REPEAT_MODE_CLAMP_TO_EDGE;
        sampler_state.repeat_v = RD::SAMPLER_REPEAT_MODE_CLAMP_TO_EDGE;
        sampler_state.repeat_w = RD::SAMPLER_REPEAT_MODE_CLAMP_TO_EDGE;
        sampler_state.enable_compare = false;
        shadow_blit_state.sampler = p_device->sampler_create(sampler_state);
        shadow_blit_state.sampler_owner.set(p_device);
    }

    return shadow_blit_state.shader.is_valid() && shadow_blit_state.sampler.is_valid();
}

bool GaussianSplatRenderer::_blit_shadow_depth(RID p_source_depth, RID p_shadow_fb, const Rect2i &p_atlas_rect, bool p_flip_y) {
    RenderingDevice *rd = RenderingDevice::get_singleton();
    if (!rd || !p_source_depth.is_valid() || !p_shadow_fb.is_valid()) {
        return false;
    }
    if (!rd->framebuffer_is_valid(p_shadow_fb) || !rd->texture_is_valid(p_source_depth)) {
        return false;
    }
    if (!_ensure_shadow_blit_resources(rd)) {
        return false;
    }

    UniformSetCacheRD *uniform_set_cache = UniformSetCacheRD::get_singleton();
    RendererRD::MaterialStorage *material_storage = RendererRD::MaterialStorage::get_singleton();
    ERR_FAIL_NULL_V(uniform_set_cache, false);
    ERR_FAIL_NULL_V(material_storage, false);

    RD::Uniform u_source;
    u_source.uniform_type = RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE;
    u_source.binding = 0;
    u_source.append_id(shadow_blit_state.sampler);
    u_source.append_id(p_source_depth);

    RID uniform_set = uniform_set_cache->get_cache(shadow_blit_state.shader, 0, u_source);
    if (!uniform_set.is_valid()) {
        static bool warned_invalid_shadow_blit_uniform_set = false;
        if (!warned_invalid_shadow_blit_uniform_set) {
            GS_LOG_WARN_DEFAULT("[GS Shadow] Failed to acquire shadow blit uniform set; skipping shadow depth blit.");
            warned_invalid_shadow_blit_uniform_set = true;
        }
        return false;
    }
    RD::FramebufferFormatID fb_format = rd->framebuffer_get_format(p_shadow_fb);
    RID pipeline = shadow_blit_state.pipeline_cache.get_render_pipeline(RD::INVALID_ID, fb_format);

    struct ShadowBlitPushConstant {
        float uv_scale_offset[4];
        float invert_depth;
        float pad0;
        float pad1;
        float pad2;
    } push{};

    const float y_scale = p_flip_y ? -1.0f : 1.0f;
    const float y_offset = p_flip_y ? 1.0f : 0.0f;
    push.uv_scale_offset[0] = 1.0f;
    push.uv_scale_offset[1] = y_scale;
    push.uv_scale_offset[2] = 0.0f;
    push.uv_scale_offset[3] = y_offset;
    push.invert_depth = 1.0f;

    RD::DrawListID draw_list = rd->draw_list_begin(p_shadow_fb, RD::DRAW_DEFAULT_ALL, Vector<Color>(), 1.0f, 0, p_atlas_rect);
    rd->draw_list_bind_render_pipeline(draw_list, pipeline);
    rd->draw_list_bind_uniform_set(draw_list, uniform_set, 0);
    rd->draw_list_bind_index_array(draw_list, material_storage->get_quad_index_array());
    rd->draw_list_set_push_constant(draw_list, &push, sizeof(push));
    rd->draw_list_draw(draw_list, true);
    rd->draw_list_end();

    return true;
}

const char *GaussianSplatRenderer::_hlod_shadow_route_refusal() const {
    const auto &state = get_resource_state();
    // The objects-only bundle (P0 absent, ADR one-route section 12.7, PR-1) owns the shadow route of its node instances: they
    // cast through the same caster, with or without LOD, or the pass refuses with its reason. There is no canonical caster
    // (PR-2 deleted it): a renderer that owns no HLOD shadow route casts nothing and says why. Every key below has a row in
    // docs/reference/hlod_refusal_owners.json (CLN-RT01).
    if (state.hlod_objects_only) {
#ifdef TESTS_ENABLED
        // Forcing control (a): the snapshot gate as it was before PR-1. The pass then refuses as off the route (#1565),
        // so the node-only scene gate must turn red.
        if (OS::get_singleton() && OS::get_singleton()->get_environment("GODOTGS_TEST_HLOD_SHADOW_OWNER_REQUIRES_SNAPSHOT") == "1") {
            return "hlod_no_world_snapshot";
        }
#endif
        return nullptr;
    }
    const GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!director) { return "hlod_no_scene_director"; }
    if (!gs::settings::get_hlod_runtime_cut_enabled(ProjectSettings::get_singleton())) { return "hlod_runtime_cut_disabled"; }
    if (!state.hlod_snapshot.is_valid()) { return "hlod_no_world_snapshot"; }
    if (!director->has_hlod_world_submission(this, state.hlod_owner_key)) { return "hlod_world_submission_inactive"; }
    // LOD off is a leaves cut on the relative path (one-route PR-7, OD-3): its casters are the main view's leaf records.
    return nullptr;
}

// Render-thread-only. At most one entry per live light that actually scheduled an intersecting HLOD shadow pass;
// RendererSceneCull removes it before freeing/replacing the light instance. No RID is retained as a GPU resource.
static HashMap<uint64_t, gs_shadow_refresh::LightState> hlod_shadow_lights;

gs_shadow_refresh::LightUpdate GaussianSplatRenderer::prepare_hlod_shadow_light(RID p_light,
        const LocalVector<gs_shadow_refresh::Owner> &p_owners, const Vector3 &p_center, real_t p_range, real_t p_spot_angle) {
    const gs_shadow_refresh::LightState *state = hlod_shadow_lights.getptr(p_light.get_id());
    const gs_shadow_refresh::LightState empty;
    return gs_shadow_refresh::prepare_light(p_owners, p_center,
            gs_shadow_refresh::positional_sphere_radius(p_range, p_spot_angle), state ? *state : empty);
}

void GaussianSplatRenderer::commit_hlod_shadow_light(RID p_light, const gs_shadow_refresh::LightUpdate &p_update) {
    if (p_update.owners.is_empty()) { hlod_shadow_lights.erase(p_light.get_id()); return; }
    hlod_shadow_lights[p_light.get_id()].commit(p_update);
}

void GaussianSplatRenderer::forget_hlod_shadow_light(RID p_light) {
    hlod_shadow_lights.erase(p_light.get_id());
}

// RSG::rasterizer is not nulled when a RenderingServer finishes (rendering_server_default.cpp memdeletes it), so a
// renderer that outlives its server, or runs where none exists (host tests), must not dereference it. The
// RenderingServer singleton IS cleared in its destructor, so it gates the compositor read.
static RendererCompositor *gs_live_rasterizer() {
    return RenderingServer::get_singleton() ? RSG::rasterizer : nullptr;
}

uint64_t GaussianSplatRenderer::live_server_frame() {
    return gs_live_rasterizer() ? gs_live_rasterizer()->get_frame_number() : 0;
}

bool GaussianSplatRenderer::hlod_shadow_rows_latched() const {
    const auto &state = get_resource_state();
    return gs_live_rasterizer() && gs_shadow_caster::rows_frame_latched(gs_live_rasterizer()->get_frame_number(),
            state.hlod_bundle_builds, state.hlod_shadow_rows_server_frame, state.hlod_shadow_rows_bundle_builds);
}

void GaussianSplatRenderer::publish_hlod_shadow_rows_snapshot() {
    auto &state = get_resource_state();
    gs_shadow_caster::RowSyncSnapshot snapshot;
    snapshot.observed_server_frame = gs_live_rasterizer() ? gs_live_rasterizer()->get_frame_number() : 0;
    snapshot.synced_server_frame = state.hlod_shadow_rows_server_frame;
    snapshot.generation = state.hlod_shadow_rows_generation;
    snapshot.entry_renderer_frame = state.hlod_instance_view_frame;
    snapshot.entered = state.hlod_shadow_rows_entered_this_frame_not_cast;
    snapshot.current = hlod_shadow_rows_latched() && state.hlod_shadow_rows_refusal == gs_shadow_caster::Refusal::NONE;
    snapshot.refusal = snapshot.current ? gs_shadow_caster::Refusal::NONE :
            (state.hlod_shadow_rows_refusal == gs_shadow_caster::Refusal::NONE ?
                    gs_shadow_caster::Refusal::ROWS_NOT_CURRENT : state.hlod_shadow_rows_refusal);
    MutexLock lock(state.shadow_light_snapshot_mutex);
    state.hlod_shadow_rows_snapshot = snapshot;
}

bool GaussianSplatRenderer::hlod_shadow_colour_refused() const {
    const auto &state = get_resource_state();
    return gs_live_rasterizer() && state.hlod_shadow_rows_contract_refused_frame == gs_live_rasterizer()->get_frame_number();
}

void GaussianSplatRenderer::note_hlod_shadow_rows_contract_refusal(const String &p_site) {
    auto &state = get_resource_state();
    // Once per RS frame: the first refusal stamps the frame, and the nested and outer publishers repeat it after that.
    if (hlod_shadow_colour_refused()) { return; }
    ++state.hlod_shadow_rows_contract_refusals;
    String detail = p_site;
    if (!state.has_hlod_prepared_bundle()) {
        detail += ":no_prepared_bundle";
    } else {
        const char *branch = "";
        const auto change = hlod_prepared_contract_change(&branch);
        detail += String(":") + gs_hlod_bundle::contract_change_reason_name(change.reason) + ":" + branch;
    }
    if (detail != state.hlod_shadow_rows_contract_refusal_site) {
        print_verbose(vformat("[GaussianSplatRenderer] HLOD shadow rows latched, contract publication refused (#1545): %s (server frame %d, refusals %d)",
                detail, int64_t(gs_live_rasterizer() ? gs_live_rasterizer()->get_frame_number() : 0),
                int64_t(state.hlod_shadow_rows_contract_refusals)));
    }
    state.hlod_shadow_rows_contract_refusal_site = detail;
}

gs_shadow_caster::Refusal GaussianSplatRenderer::refresh_hlod_shadow_rows() {
    auto &state = get_resource_state();
    auto &record = state.hlod_shadow_caster_record;
    auto refuse = [&](gs_shadow_caster::Refusal p_reason) {
        state.hlod_shadow_rows_refusal = p_reason;
        publish_hlod_shadow_rows_snapshot();
        return p_reason;
    };
    if (!record.valid) { return refuse(gs_shadow_caster::Refusal::NO_ACTIVE_HLOD_VIEW); }
    if (record.bundle_builds != state.hlod_bundle_builds || record.draw_list_upload != state.hlod_draw_list_uploads ||
            !state.hlod_relative.buffers.hlod_relative) {
        return refuse(gs_shadow_caster::Refusal::BUNDLE_CHANGED);
    }
    // The main thread may already be processing the next scene update while RS draws. Freeze this successful snapshot
    // through every cascade and colour publication in the server frame, as we already freeze the animation clock.
    if (hlod_shadow_colour_refused()) { return refuse(gs_shadow_caster::Refusal::BUNDLE_CHANGED); }
    if (!sync_region_overrides()) { return refuse(gs_shadow_caster::Refusal::ROWS_NOT_CURRENT); }
    if (hlod_shadow_rows_latched()) { return refuse(gs_shadow_caster::Refusal::NONE); }
    auto *director = GaussianSplatSceneDirector::get_singleton();
    if (!director || get_device_state().rd != RenderingDevice::get_singleton() || !get_device_state().rd) {
        return refuse(gs_shadow_caster::Refusal::ROWS_NOT_CURRENT);
    }
    // #1545, commit before latch: a frame latches only the rows of a contract its colour publication can keep. A pending
    // rebuild (anything but a rows-only change, e.g. a grading or resource change the rows do not show) refuses this
    // frame's casters here, before anything is latched, and the publication commits it. Latched first, the publication
    // had to refuse the whole route (hlod_shadow_rows_contract_changed_within_frame), and every following frame latched
    // the same stale contract again, so the route stayed refused. A change after the latch still refuses there.
    bool commit_before_latch = true;
#ifdef TESTS_ENABLED
    // #1545 forcing control, a runtime switch: latch over a pending rebuild, as before the fix.
    commit_before_latch = !(OS::get_singleton() && OS::get_singleton()->get_environment("GODOTGS_TEST_SHADOW_LATCH_BEFORE_COMMIT") == "1");
#endif
    if (commit_before_latch && state.has_hlod_prepared_bundle() &&
            hlod_prepared_contract_change().action != gs_hlod_bundle::ContractChangeAction::ROWS_ONLY) {
        ++state.hlod_shadow_rows_commit_pending_refusals;
        return refuse(gs_shadow_caster::Refusal::BUNDLE_CHANGED);
    }
    // The record names an exact ordered domain, not merely a row count. In particular a same-size visible-node swap
    // must never reinterpret the previous list's indices. The upload path checks freshly built rows before writing too.
    const auto domain = gs_shadow_caster::current_rows_refusal(record, state.hlod_instance_row_data, state.hlod_instance_row_keys);
    if (domain != gs_shadow_caster::Refusal::NONE) { return refuse(gs_shadow_caster::Refusal::ROWS_MISMATCH); }
#ifdef TESTS_ENABLED
    if (GSSplatIdentityTestControl::rows_after_shadow.load()) {
        // O2: deliberately keep the preceding valid GPU rows for the caster.
        // The colour refresh bypasses this test latch and uploads the new rows.
        state.hlod_shadow_rows_server_frame = gs_live_rasterizer() ? gs_live_rasterizer()->get_frame_number() : 0;
        state.hlod_shadow_rows_bundle_builds = state.hlod_bundle_builds;
        state.hlod_shadow_rows_refusal = gs_shadow_caster::Refusal::NONE;
        publish_hlod_shadow_rows_snapshot();
        return gs_shadow_caster::Refusal::NONE;
    }
#endif
    gs_shadow_caster::Refusal upload_refusal = gs_shadow_caster::Refusal::ROWS_NOT_CURRENT;
    // Render thread, outside any draw/compute list. RD::buffer_update stages a copy and tracks COPY_TO against prior
    // shader reads, including previous-frame stages (rendering_device.cpp:457-536; rendering_device_graph.h:185-190;
    // rendering_device_graph.cpp:550-582,1678-1696). The same buffer is safe: GPU reads -> update -> new reads, no sync().
    if (!refresh_hlod_instance_rows(&upload_refusal)) { return refuse(upload_refusal); }
    if (state.hlod_instance_asset_generation != hlod_admitted_asset_generation(director)) {
        return refuse(gs_shadow_caster::Refusal::BUNDLE_CHANGED);
    }
    if (state.hlod_instance_generation != hlod_row_generation(director)) {
        return refuse(gs_shadow_caster::Refusal::ROWS_NOT_CURRENT);
    }
    LocalVector<uint64_t> caster_keys;
    const bool world_casts = director->collect_hlod_shadow_caster_keys_for_renderer(this, caster_keys);
    if (state.hlod_instance_asset_generation != hlod_admitted_asset_generation(director)) {
        return refuse(gs_shadow_caster::Refusal::BUNDLE_CHANGED);
    }
    if (state.hlod_instance_generation != hlod_row_generation(director)) {
        return refuse(gs_shadow_caster::Refusal::ROWS_NOT_CURRENT);
    }
    gs_shadow_caster::build_row_casts(state.hlod_instance_row_keys, world_casts, caster_keys, record.row_casts);
    record.world_splats = world_casts ? record.world_list_splats : 0;
    record.instance_splats = 0;
    if (record.row_in_list.size() != record.row_keys.size()) { return refuse(gs_shadow_caster::Refusal::ROWS_MISMATCH); }
    for (uint32_t row = 1; row < record.row_keys.size(); ++row) {
        if (!record.row_in_list[row] || !record.row_casts[row]) { continue; }
        const int asset = state.hlod_instance_region.find(record.row_asset_ids[row]);
        if (asset < 0) { return refuse(gs_shadow_caster::Refusal::ROWS_MISMATCH); }
        record.instance_splats += state.hlod_instance_region.assets[asset].splat_count;
    }
    state.hlod_shadow_rows_generation = state.hlod_instance_generation;
    state.hlod_shadow_rows_server_frame = gs_live_rasterizer() ? gs_live_rasterizer()->get_frame_number() : 0;
    state.hlod_shadow_rows_bundle_builds = state.hlod_bundle_builds;
    return refuse(gs_shadow_caster::Refusal::NONE);
}

bool GaussianSplatRenderer::prepare_hlod_light_view_casters() {
    auto &state = get_resource_state();
    const gs_shadow_caster::FrameRecord &record = state.hlod_shadow_caster_record;
    const uint64_t server_frame = gs_live_rasterizer() ? gs_live_rasterizer()->get_frame_number() : UINT64_MAX;
    gs_shadow_caster::CasterSource source = gs_shadow_caster::CasterSource::LIGHT_VIEW_DEMAND;
#ifdef TESTS_ENABLED
    // PR-4 forcing control, a runtime switch: the light views take the main view's object records only (the pre-PR-4
    // list). An object outside the camera frustum then casts nothing, so the light-view gate must turn red.
    if (OS::get_singleton() && OS::get_singleton()->get_environment("GODOTGS_TEST_SHADOW_CASTERS_MAIN_VIEW_ONLY") == "1") {
        source = gs_shadow_caster::CasterSource::MAIN_VIEW_LIST;
    }
#endif
    auto &content = state.hlod_shadow_light_view;
    const auto &rows = state.hlod_instance_row_data.instances;
    if (content.matches(server_frame, record, source) && state.hlod_shadow_light_record.valid &&
            state.hlod_shadow_face_cull.matches(state.hlod_shadow_light_record, server_frame) &&
            state.hlod_shadow_row_margins.size() == rows.size()) {
        return true;
    }
    content.clear();
    state.hlod_shadow_light_record = gs_shadow_caster::FrameRecord();
    state.hlod_shadow_face_cull.clear();
    if (!record.valid || record.row_casts.size() != rows.size()) { return false; }
    // Per-row displacement bound of every row (wind and position effectors), formed from the rows alone: an object
    // outside the camera frustum carries its own margin into its light-view support (hlod_shadow_face_cull.h).
    const auto wind = gs::settings::get_wind_settings(ProjectSettings::get_singleton());
    GaussianSplatting::TileRenderParams params;
    // Uses the existing director world_mutex only to copy its selected payload, exactly as the caster does.
    gs_wind::fill_frame_params(this, 0.0, params);
    GsSplatShadowCaster::DeformationUniform effects;
    GaussianSplatting::pack_deformation_effectors(params, effects.effector_meta, effects.effector_spheres,
            effects.effector_configs, effects.effector_opacity_configs);
    double effector_push = 0.0;
    for (uint32_t slot = 0; slot < uint32_t(effects.effector_meta[0]); ++slot) {
        if (effects.effector_configs[slot][0] > 0.5f && effects.effector_opacity_configs[slot][0] > 0.5f) {
            effector_push += std::abs(double(effects.effector_configs[slot][1]));
        }
    }
    auto &row_animated = state.hlod_shadow_row_animated;
    auto &row_margins = state.hlod_shadow_row_margins;
    row_animated.resize(rows.size());
    row_margins.resize(rows.size());
    real_t owner_margin = 0;
    for (uint32_t row = 0; row < rows.size(); ++row) {
        const bool casts = record.row_casts[row] != 0;
        row_animated[row] = gs_wind::wind_active_on_casting_row(wind, rows[row], casts) ||
                gs_shadow_refresh::effectors_active_on_casting_row(rows[row], casts, effects.effector_meta,
                        effects.effector_spheres, effects.effector_configs, effects.effector_opacity_configs);
        const double margin = gs_wind::frame_displacement_bound(wind, &rows[row], 1, effector_push,
                effects.effector_meta[3] <= 0.5f);
        real_t rounded = real_t(margin);
        if (double(rounded) < margin) { rounded = std::nextafter(rounded, std::numeric_limits<real_t>::infinity()); }
        row_margins[row] = rounded;
        owner_margin = MAX(owner_margin, rounded);
    }
    state.hlod_shadow_owner_margin = owner_margin;
    bool reform_world_offsets = true;
#ifdef TESTS_ENABLED
    // PR-8 FORCING control, a runtime switch: a moved world's records keep the offsets the previous main view formed, so
    // its shadow lags the world by a frame and the moving placed-world shadow gate must turn red.
    if (OS::get_singleton() && OS::get_singleton()->get_environment("GODOTGS_TEST_WORLD_SHADOW_OFFSETS_NOT_REFORMED") == "1") {
        reform_world_offsets = false;
    }
#endif
    if (!gs_shadow_light_view::build_content(record, state.hlod_shadow_content, state.hlod_instance_region,
                state.hlod_instance_row_data, state.hlod_relative.shadow_instance_geometry, source, server_frame, content,
                reform_world_offsets)) {
        return false;
    }
    gs_shadow_light_view::light_record(record, content, state.hlod_shadow_light_record);
    // Same rows and margins as the refresh index: this RS frame's per-view caster lists cull against it.
    state.hlod_shadow_face_cull.build(state.hlod_shadow_light_record, content.list, rows, row_margins, server_frame);
    return state.hlod_shadow_face_cull.valid;
}

gs_shadow_light_view::Caps GaussianSplatRenderer::hlod_light_view_caps() const {
    gs_shadow_light_view::Caps caps;
    // One light view never submits more object splats than one main view's cap (C, the cap objects reserve from).
    caps.max_splats = get_hlod_view_splat_cap();
#ifdef TESTS_ENABLED
    // PR-4 cap control, a runtime switch: a small object cap must refuse and count, never silently drop.
    const String max_objects = OS::get_singleton() ? OS::get_singleton()->get_environment("GODOTGS_TEST_SHADOW_LIGHT_VIEW_MAX_OBJECTS") : String();
    if (!max_objects.is_empty() && max_objects.is_valid_int() && max_objects.to_int() >= 0) {
        caps.max_objects = uint32_t(MIN(max_objects.to_int(), int64_t(UINT32_MAX)));
    }
#endif
    return caps;
}

void GaussianSplatRenderer::set_shadow_scenario(RID p_scenario) {
    shadow_scenario = p_scenario;
}

RID GaussianSplatRenderer::get_shadow_scenario() const {
    return shadow_scenario;
}

void GaussianSplatRenderer::collect_hlod_shadow_refresh_owners(const PagedArray<RID> &p_visible,
        const PagedArray<RID> &p_scenario_casters, LocalVector<gs_shadow_refresh::Owner> &r_owners) {
    r_owners.clear();
    auto *storage = RendererRD::GaussianSplatStorage::get_singleton();
    if (!storage) { return; }
    HashSet<uint64_t> indexed_renderers; // Publish one stable list owner per shared renderer, not per storage RID.
    // The camera's slots first, so a renderer with an on-screen caster keeps the owner (and bounds) it had; then the
    // scenario's casting slots, so a renderer whose casters are all off screen still refreshes its lights (decision 34).
    const uint64_t visible_count = p_visible.size();
    for (uint64_t i = 0; i < visible_count + p_scenario_casters.size(); ++i) {
        const RID owner_rid = i < visible_count ? p_visible[i] : p_scenario_casters[i - visible_count];
        if (!storage->gaussian_get_casts_shadow(owner_rid)) { continue; }
        // The existing storage slot_mutex protects these short copies, and is released before renderer/director calls.
        const Ref<GaussianSplatRenderer> renderer = storage->gaussian_get_renderer(owner_rid);
        if (renderer.is_null() || !renderer->uses_hlod_shadow_casters()) { continue; }
        const uint64_t renderer_key = uint64_t(renderer->get_instance_id());
        if (indexed_renderers.has(renderer_key)) { continue; }
        // Before positional shadow-cache decisions, so a moving row invalidates a stationary light this frame.
        if (renderer->refresh_hlod_shadow_rows() != gs_shadow_caster::Refusal::NONE) { continue; }
        auto &state = renderer->get_resource_state();
        auto &record = state.hlod_shadow_caster_record;
        // Match the caster's previous-main-view list/bundle generations. These fields and uploaded row copies are
        // render-thread owned: no mutex or GPU wait. Never combine cast bits with rows from a replacement bundle.
        if (!record.valid || record.bundle_builds != state.hlod_bundle_builds ||
                record.draw_list_upload != state.hlod_draw_list_uploads || !state.hlod_relative.buffers.hlod_relative ||
                record.row_casts.size() != state.hlod_instance_row_data.instances.size()) { continue; }
        gs_shadow_refresh::Owner owner;
        owner.owner = renderer_key; // RID admission/churn elsewhere cannot dirty an unchanged light-local set.
        owner.renderer = renderer_key;
        owner.opacity = renderer->get_render_config().opacity_multiplier;
        // World-space bounds (the World3D/Node3D producers transform their local bounds). gaussian_get_aabb() is
        // instance-local: the scene cull applies the instance transform to it (#1548).
        owner.bounds = storage->gaussian_get_world_aabb(owner_rid);
        // The light views' caster list of this RS frame (light-view demand, PR-4) with its per-row margins; the per-view
        // lists cull against the same snapshot, so the index and the casters describe one set.
        if (!renderer->prepare_hlod_light_view_casters()) { continue; }
        const auto &rows = state.hlod_instance_row_data.instances;
        auto &index = state.hlod_shadow_index;
        auto region_content = state.hlod_shadow_light_view.list;
        for (uint32_t i = 0; i < region_content.geometry.size() && i < region_content.draws.size(); ++i) {
            const uint32_t row = region_content.draws[i].instance_id;
            if (row >= rows.size()) { continue; }
            const uint64_t key = uint64_t(rows[row].placement_key[0]) | (uint64_t(rows[row].placement_key[1]) << 32);
            if (const auto *digest = state.region_override_digests.getptr(key)) {
                region_content.geometry[i].payload = gs_shadow_refresh::hash_value(region_content.geometry[i].payload, *digest);
            }
        }
        index.rebuild(region_content, state.hlod_shadow_light_record, rows, state.hlod_shadow_row_margins,
                state.hlod_shadow_row_animated);
        // Capped light views admit objects in camera order: that order joins the light's content identity when it binds.
        gs_shadow_light_view::set_index_selection(index, state.hlod_shadow_light_view, state.hlod_shadow_light_record,
                renderer->hlod_light_view_caps());
        owner.content = &index;
        indexed_renderers.insert(renderer_key);
        owner.bounds.grow_by(state.hlod_shadow_owner_margin);
        // A shared renderer's casting objects can lie beyond the visible owner's storage AABB (off-screen casters are in
        // the light views' list). Keep the coarse test enclosing that whole set; only the per-record query below decides
        // whether this particular lamp has content.
        if (!index.cells.is_empty()) { owner.bounds = gs_shadow_refresh::enclosing_merge(owner.bounds, index.cells[0].bounds); }
        r_owners.push_back(owner);
    }
}

bool GaussianSplatRenderer::_render_hlod_shadow_casters(const Projection &p_light_projection,
        const Transform3D &p_light_transform, const Rect2i &p_atlas_rect, RID p_shadow_framebuffer, bool p_flip_y,
        bool p_offscreen_only, ShadowRenderResult &r_result) {
    auto &state = get_resource_state();
    // Also covers directional-only scenes and direct shadow hooks. The generation check makes repeated passes
    // upload-free; rows are never deferred until prepare_hlod_frame (which runs after these passes).
    gs_shadow_caster::Refusal rows_refusal = refresh_hlod_shadow_rows();
    // Light-view demand (renderer/hlod_shadow_light_view.h, one-route PR-4): the passes plan against the light views'
    // list (the main view's world records plus every casting object of the current rows), never the main view's objects.
    if (rows_refusal == gs_shadow_caster::Refusal::NONE && state.hlod_shadow_caster_record.valid &&
            !prepare_hlod_light_view_casters()) {
        rows_refusal = gs_shadow_caster::Refusal::ROWS_MISMATCH;
    }
    const bool light_list = rows_refusal == gs_shadow_caster::Refusal::NONE && state.hlod_shadow_light_record.valid;
    const gs_shadow_caster::FrameRecord &record = light_list ? state.hlod_shadow_light_record : state.hlod_shadow_caster_record;
    const gs_shadow_light_view::Content &content = state.hlod_shadow_light_view;
    const InstancePipelineBuffers &buffers = state.hlod_relative.buffers;
    RenderingDevice *main_device = RenderingDevice::get_singleton();
    // The record must name the relative bundle that still exists: same build, the draw list it was recorded with (no
    // upload since; a streamed world's end-of-frame idle restore zeroes only the bound draw count and the GPU counter, which
    // the caster never reads, so the bound count is not the key), every buffer valid on the device that owns the shadow
    // framebuffer.
    auto valid_buffer = [main_device](RID p_buffer) { return p_buffer.is_valid() && main_device->buffer_is_valid(p_buffer); };
    const bool bundle_current = record.valid && main_device && record.bundle_builds == state.hlod_bundle_builds &&
            buffers.hlod_relative && record.draw_list_upload == state.hlod_draw_list_uploads &&
            buffers.max_chunk_splats == record.max_chunk_splats && valid_buffer(buffers.atlas_gaussian_buffer) &&
            valid_buffer(buffers.instance_buffer) && valid_buffer(buffers.chunk_meta_buffer) &&
            valid_buffer(buffers.hlod_page_table_buffer) &&
            valid_buffer(buffers.visible_chunk_buffer) &&
            // The payload layout the record names is the bundle's; a quantized one also needs its bounds table (A7b).
            record.quantized == state.hlod_relative.quantized &&
            (!record.quantized || (buffers.quantization_required && valid_buffer(buffers.quantization_buffer)));
    // Cube views arrive before Godot converts this light's combined mesh/splat cube into the atlas. Explicit type
    // and projection checks prevent identity cameras or direct paraboloids from masquerading as directional views.
    // The instance-slot limit binds the list this view finally draws (finish_slots below), not the uncapped light list.
    // One-route PR-5b (#1599; renderer/hlod_light_view_cut.h): a directional cascade of a world casts the world from its own
    // light-view cut, committed for this RS frame before the passes (prepare_hlod_light_views), never from the main view's
    // records. Positional faces keep the main view's world records until #1424.
    using gs_light_view_cut::WorldRefusal;
    bool world_cut_pass = light_list && r_result.light_pass.kind == gs_shadow_caster::LightKind::DIRECTIONAL &&
            !state.hlod_objects_only && state.hlod_prepared_snapshot.is_valid();
#ifdef TESTS_ENABLED
    // PR-5b FORCING control, a runtime switch: a directional cascade casts the main view's world records (the list before
    // PR-5b). A world occluder outside the camera frustum then casts nothing: the light-view world gate must turn red.
    if (OS::get_singleton() && OS::get_singleton()->get_environment("GODOTGS_TEST_LIGHT_VIEW_MAIN_VIEW_CUT") == "1") {
        world_cut_pass = false;
    }
#endif
    const GaussianRenderFacadeState::ResourceState::HlodLightViewCut *world_cut =
            world_cut_pass ? find_hlod_light_view_cut(r_result.light_id, uint32_t(MAX(r_result.light_pass.pass_index, 0))) : nullptr;
    WorldRefusal world_refusal = !world_cut_pass ? WorldRefusal::NONE : (world_cut ? world_cut->refusal : WorldRefusal::NO_CUT);
    if (world_refusal == WorldRefusal::NONE && world_cut &&
            (world_cut->bundle_builds != state.hlod_bundle_builds || world_cut->anchor != record.camera ||
                    state.hlod_instance_row_data.instances.is_empty() ||
                    memcmp(&world_cut->world_row, &state.hlod_instance_row_data.instances[0], sizeof(InstanceDataGPU)) != 0)) {
        // Formed for another bundle, anchor or world placement: never drawn against this one.
        world_refusal = WorldRefusal::FAILED;
    }
    bool coverage_miss = false;
    if (world_refusal == WorldRefusal::NONE && world_cut) {
        // The coverage check: this pass's actual light box against the volume the cut was selected for.
        bool check = true;
#ifdef TESTS_ENABLED
        check = !(OS::get_singleton() && OS::get_singleton()->get_environment("GODOTGS_TEST_LIGHT_VIEW_COVERAGE_CHECK_OFF") == "1");
#endif
        gs_light_view_cut::Volume actual;
        if (check && (!gs_light_view_cut::selection_volume(p_light_projection, p_light_transform, world_cut->texel_world_size, actual) ||
                    !gs_light_view_cut::covers(world_cut->volume, actual))) {
            coverage_miss = true;
        }
    }
    const bool world_casts = !record.row_casts.is_empty() && record.row_casts[0] != 0;
    const uint32_t cut_records = world_refusal == WorldRefusal::NONE && world_cut ? world_cut->draws.size() : 0u;
    gs_shadow_caster::FrameRecord pass_record;
    if (world_cut_pass) {
        // The pass plans against its own world part: the light views' objects plus this cascade's cut.
        pass_record = record;
        pass_record.world_records = cut_records;
        pass_record.world_splats = world_casts && world_cut && cut_records ? world_cut->record_splats : 0u;
        pass_record.draw_count = content.object_records + cut_records;
    }
    gs_shadow_caster::PassPlan plan = light_list
            ? gs_shadow_light_view::plan_light_pass(world_cut_pass ? pass_record : record, r_result.light_pass, bundle_current, rows_refusal)
            : gs_shadow_caster::plan_pass(record, r_result.light_pass, bundle_current, rows_refusal);
    if (world_cut_pass) {
        plan.world_cut_pass = true;
        plan.world_refused = uint8_t(world_refusal);
        if (coverage_miss && plan.draws()) {
            plan = gs_shadow_caster::PassPlan();
            plan.refusal = gs_shadow_caster::Refusal::LIGHT_VIEW_COVERAGE_MISS;
            plan.world_cut_pass = true;
            plan.coverage_miss = true;
        }
    }
#ifdef TESTS_ENABLED
    // GS-COMBINED-1 forcing control 3 (disable_shadow_caster_pass), as a runtime switch: the caster pass draws nothing and
    // refuses, so S1 must turn red (tests/runtime/gs_combined_1_verdict.py CONTROLS[3]).
    if (OS::get_singleton() && OS::get_singleton()->get_environment("GODOTGS_TEST_DISABLE_SHADOW_CASTER_PASS") == "1") {
        plan = gs_shadow_caster::PassPlan();
        plan.refusal = gs_shadow_caster::Refusal::PIPELINE_UNAVAILABLE;
    }
    // A7b forcing control (#1593): the behaviour before the quantized caster lift, where every quantized payload refused.
    // The quantized shadow proof (tests/runtime/test_hlod_resident_main_view.gd) must then see no cast pass.
    if (plan.draws() && record.quantized && OS::get_singleton() &&
            OS::get_singleton()->get_environment("GODOTGS_TEST_SHADOW_CASTER_REFUSE_QUANTIZED") == "1") {
        plan = gs_shadow_caster::PassPlan();
        plan.refusal = gs_shadow_caster::Refusal::QUANTIZED_PAYLOAD;
    }
#endif
    bool listed_view = false;
    GsSplatShadowCaster::IndirectRoute caster_route = GsSplatShadowCaster::IndirectRoute::NOT_DRAWN;
    uint32_t listed_records = 0, available_records = 0;
    if (plan.draws()) {
        if (!splat_shadow_caster) {
            splat_shadow_caster = std::make_unique<GsSplatShadowCaster>();
        }
        GsSplatShadowCaster::Inputs inputs;
        inputs.atlas_gaussian_buffer = buffers.atlas_gaussian_buffer;
        inputs.atlas_record_count = buffers.atlas_gaussian_count;
        inputs.instance_buffer = buffers.instance_buffer;
        inputs.region_override_buffer = get_region_override_buffer();
        inputs.chunk_meta_buffer = buffers.chunk_meta_buffer;
        inputs.draw_list_buffer = buffers.visible_chunk_buffer;
        inputs.page_table_buffer = buffers.hlod_page_table_buffer;
        inputs.quantized = record.quantized;
        inputs.quantization_buffer = record.quantized ? buffers.quantization_buffer : RID();
        inputs.draw_count = record.draw_count;
        inputs.slot_stride = record.max_chunk_splats;
        inputs.instance_slots = plan.instance_slots;
        // The hook does not carry the light's pancake size; casters in front of a cascade's near
        // plane are always clamped (Godot's default directional pancake is on). Never rejected.
        inputs.perspective = !r_result.light_pass.orthographic;
        inputs.pancake = !inputs.perspective;
        // The colour path scales every splat of every row by the renderer-wide multiplier (render_pipeline_stages.cpp
        // render_params.opacity_multiplier -> tile_binning.glsl); the caster applies the same current value.
        inputs.opacity_multiplier = get_render_config().opacity_multiplier;
        inputs.row_casts = &record.row_casts;
        GaussianSplatting::TileRenderParams deformation_params;
        const auto wind = gs::settings::get_wind_settings(ProjectSettings::get_singleton());
        const double animation_time = RenderFrameContextManager::sample_render_animation_time_seconds();
        gs_wind::fill_frame_params(this, animation_time, deformation_params);
        auto &deformation = inputs.deformation;
        deformation.wind_dir_strength[0] = wind.direction.x;
        deformation.wind_dir_strength[1] = wind.direction.y;
        deformation.wind_dir_strength[2] = wind.direction.z;
        deformation.wind_dir_strength[3] = MAX(0.0f, wind.strength);
        inputs.deformation.wind_time_config[0] = gs::settings::compute_wind_time_seconds(wind, animation_time);
        deformation.wind_time_config[1] = MAX(0.0f, wind.frequency);
        deformation.wind_time_config[2] = wind.spatial_frequency;
        deformation.wind_time_config[3] = wind.enabled ? 1.0f : 0.0f;
        GaussianSplatting::pack_deformation_effectors(deformation_params, deformation.effector_meta,
                deformation.effector_spheres, deformation.effector_configs, deformation.effector_opacity_configs);
        deformation.frame_anchor[0] = record.camera.x;
        deformation.frame_anchor[1] = record.camera.y;
        deformation.frame_anchor[2] = record.camera.z;
        const Projection light_from_frame = gs_shadow_caster::frame_relative_shadow_clip(p_light_projection,
                p_light_transform, p_flip_y, record.camera);
        // Per-view caster list (renderer/hlod_shadow_face_cull.h): only records of the light views' list whose caster
        // support can reach this view, uploaded byte for byte. The whole-list reference (TEST-ONLY SVW) takes every
        // casting record instead; either way the depth written is identical. Then the per-light-view caps
        // (hlod_shadow_light_view.h) admit the reaching objects whole, and count every object they refuse.
        const uint64_t server_frame = gs_live_rasterizer() ? gs_live_rasterizer()->get_frame_number() : UINT64_MAX;
        bool view_list = state.hlod_shadow_face_cull.matches(record, server_frame) && content.size() == record.draw_count;
        bool unsafe_view_list = false;
#ifdef TESTS_ENABLED
        view_list = view_list && !GSSplatIdentityTestControl::shadow_view_lists_disabled.load();
        unsafe_view_list = GSSplatIdentityTestControl::shadow_view_lists_unsafe.load();
#endif
        gs_shadow_face_cull::ListStats list_stats;
        auto &list = state.hlod_shadow_view_list;
        const gs_shadow_face_cull::View view(light_from_frame, record.camera, p_atlas_rect.size, inputs.perspective,
                unsafe_view_list ? 0.0 : gs_shadow_face_cull::kGuardTexels);
        if (view_list) {
            gs_shadow_face_cull::build_view_list(state.hlod_shadow_face_cull, record.row_casts, view, list, list_stats,
                    unsafe_view_list);
        } else {
            // Whole list: every casting record (the shader rejects the others exactly so). It proves no face empty.
            list.clear();
            list_stats.total = content.size();
            for (uint32_t i = 0; i < content.size(); ++i) {
                const uint32_t row = content.list.gpu_draws[i].instance_id;
                if (row < record.row_casts.size() && record.row_casts[row] == 0) {
                    ++list_stats.culled_noncasting;
                    continue;
                }
                list.push_back(i);
                list_stats.listed_splats += content.list.geometry[i].splats;
            }
            if (list.is_empty() && content.size() > 0) { list.push_back(0); } // Non-casting: emits nothing.
            list_stats.listed = list.size();
        }
        gs_shadow_light_view::CapStats cap_stats;
        gs_shadow_light_view::apply_caps(content, hlod_light_view_caps(), list, list_stats, cap_stats);
        auto &view_draws = state.hlod_shadow_view_draws;
        uint32_t placeholder_record = UINT32_MAX; // A content record proven to emit nothing into this view.
        if (world_cut_pass) {
            // The main view's world records leave a directional list; this cascade's own cut takes their place.
            const bool was_placeholder = list_stats.placeholder;
            if (was_placeholder && !list.is_empty()) { placeholder_record = list[0]; }
            uint32_t kept = 0;
            for (uint32_t i = 0; i < list.size() && !was_placeholder; ++i) {
                const uint32_t index = list[i];
                if (index < content.record_producer.size() && content.record_producer[index] == uint8_t(gs_shadow_light_view::Producer::WORLD)) {
                    list_stats.listed_splats -= world_casts ? content.list.geometry[index].splats : 0u;
                    continue;
                }
                list[kept++] = index;
            }
            list.resize(was_placeholder ? 0u : kept);
            list_stats.placeholder = false;
            list_stats.total = list_stats.total - content.world_records + cut_records;
        }
        // What the indirect args pass issues for this list: min(payload, stride) per submitted record, placeholders included
        // (PassPlan::listed_payload; the args pass checks neither row casts nor face reach).
        const uint64_t payload_stride = record.max_chunk_splats;
        uint64_t listed_payload = 0;
        view_draws.resize(list.size());
        for (uint32_t i = 0; i < view_draws.size(); ++i) {
            view_draws[i] = content.list.gpu_draws[list[i]];
            listed_payload += MIN<uint64_t>(content.list.geometry[list[i]].splats, payload_stride);
        }
        if (world_cut_pass) {
            uint32_t world_listed = 0;
            uint64_t world_splats = 0;
            uint32_t world_outside = UINT32_MAX;
            for (uint32_t j = 0; j < cut_records && world_casts; ++j) {
                if (view_list && world_cut->known[j] && view.box_outside(world_cut->boxes[j])) {
                    if (world_outside == UINT32_MAX) { world_outside = j; }
                    continue;
                }
                view_draws.push_back(world_cut->draws[j]);
                ++world_listed;
                world_splats += world_cut->splats[j];
                listed_payload += MIN<uint64_t>(world_cut->splats[j], payload_stride);
            }
            list_stats.listed_splats += world_splats;
            plan.world_records = world_listed;
            plan.world_splats = world_splats;
            cap_stats.emptied = cap_stats.emptied && world_listed == 0;
            if (view_draws.is_empty()) {
                // Proven empty: one record that emits nothing keeps the pass's side effects (hlod_shadow_face_cull.h).
                if (placeholder_record != UINT32_MAX) {
                    view_draws.push_back(content.list.gpu_draws[placeholder_record]);
                    listed_payload += MIN<uint64_t>(content.list.geometry[placeholder_record].splats, payload_stride);
                } else if (world_outside != UINT32_MAX) {
                    view_draws.push_back(world_cut->draws[world_outside]);
                    listed_payload += MIN<uint64_t>(world_cut->splats[world_outside], payload_stride);
                }
                list_stats.placeholder = !view_draws.is_empty() && view_list;
                list_stats.listed_splats = 0;
            }
            list_stats.listed = view_draws.size();
            if (view_draws.is_empty() && plan.draws()) {
                const uint8_t refused = plan.world_refused;
                plan = gs_shadow_caster::PassPlan();
                plan.refusal = gs_shadow_caster::Refusal::EMPTY_DRAW_LIST;
                plan.world_cut_pass = true;
                plan.world_refused = refused;
            }
        }
        inputs.view_draws = &view_draws;
        inputs.draw_count = view_draws.size();
        if (view_list) {
            // S1 per light face (PR-3): this view reports its own listed splats; a placeholder-only list is proven empty.
            gs_shadow_face_cull::apply_view_list(plan, list_stats);
        } else {
            plan.casters = list_stats.listed_splats;
        }
        gs_shadow_light_view::apply_cap_outcome(plan, cap_stats);
        gs_shadow_light_view::finish_slots(plan, view_draws.size(), record.max_chunk_splats);
        plan.listed_payload = plan.draws() ? listed_payload : 0u;
        inputs.instance_slots = plan.instance_slots;
        listed_view = view_list;
        listed_records = list_stats.listed;
        available_records = list_stats.total;
        // Off-screen route (owner decision 34): no casting row of this renderer reaches the view and none is on screen, so
        // the view gets nothing from it. Skipped, not drawn and not a cast or refused pass; counted.
        if (gs_shadow_caster::offscreen_pass_out_of_reach(p_offscreen_only, view_list, plan)) {
            state.hlod_shadow_offscreen_stats.record_no_reach();
            return false;
        }
        state.hlod_shadow_caster_stats.source = content.source;
        String error;
        if (plan.draws() && !splat_shadow_caster->draw(main_device, p_shadow_framebuffer, p_atlas_rect, light_from_frame, inputs, error)) {
            WARN_PRINT_ONCE(vformat("[GS Shadow] HLOD splat caster pass not drawn: %s", error));
            plan = gs_shadow_caster::PassPlan();
            plan.refusal = gs_shadow_caster::Refusal::PIPELINE_UNAVAILABLE;
        }
        caster_route = splat_shadow_caster->last_indirect_route();
    }
    state.hlod_shadow_caster_stats.record(get_frame_state().frame_counter, plan);
    state.hlod_shadow_caster_stats.record_payload(plan, record.quantized);
    state.hlod_shadow_caster_stats.record_list(plan, listed_view, listed_records, available_records);
    state.hlod_shadow_caster_stats.record_draw(plan, caster_route == GsSplatShadowCaster::IndirectRoute::INDIRECT,
            caster_route != GsSplatShadowCaster::IndirectRoute::INDIRECT && caster_route != GsSplatShadowCaster::IndirectRoute::FORCED_DIRECT,
            uint8_t(caster_route));
    if (p_offscreen_only && plan.draws()) {
        state.hlod_shadow_offscreen_stats.record_cast();
    }
    r_result.hlod_refusal = plan.refusal;
    r_result.rastered_splat_count = plan.draws() ? plan.casters : 0;
    r_result.proven_empty = plan.draws() && plan.proven_empty;
    r_result.depth_size = p_atlas_rect.size;
    r_result.success = plan.draws();
    r_result.failure_reason = plan.draws() ? ShadowRenderFailureReason::NONE : ShadowRenderFailureReason::NO_CASTER_RASTERED;
    r_result.route_label = !plan.draws() ? String("SHADOW_SKIP_") + gs_shadow_caster::refusal_reason(plan.refusal)
            : r_result.proven_empty      ? String("SHADOW_HLOD_FACE_PROVEN_EMPTY")
                                         : String("SHADOW_HLOD_SPLAT_CASTERS");
    return _finish_shadow_render_result(r_result);
}

bool GaussianSplatRenderer::render_shadow_depth_map(const Projection &p_light_projection, const Transform3D &p_light_transform,
        const Rect2i &p_atlas_rect, RID p_shadow_framebuffer, bool p_flip_y, RID p_light,
        int p_light_type, int p_omni_shadow_mode, int p_shadow_pass, bool p_offscreen_only) {
    ShadowRenderResult result;
    // Render-thread frame key: begin_frame() advances it once before all viewport/shadow work. Canonical shadow
    // rasterization may advance our renderer counter, but never this key. Standalone calls without an RS compositor
    // share key 0; they cannot observe an RS frame transition. Invalid light IDs are ignored by the accounting.
    result.server_frame = gs_live_rasterizer() ? gs_live_rasterizer()->get_frame_number() : 0;
    result.renderer_frame = get_frame_state().frame_counter;
    result.light_id = p_light.get_id();
    result.light_pass.light_type = p_light_type;
    result.light_pass.omni_shadow_mode = p_omni_shadow_mode;
    result.light_pass.pass_index = p_shadow_pass;
    result.light_pass.orthographic = p_light_projection.is_orthogonal();
    if (p_light_type == RS::LIGHT_DIRECTIONAL) {
        result.light_pass.kind = gs_shadow_caster::LightKind::DIRECTIONAL;
    } else if (p_light_type == RS::LIGHT_OMNI) {
        if (p_omni_shadow_mode == RS::LIGHT_OMNI_SHADOW_CUBE) {
            result.light_pass.kind = gs_shadow_caster::LightKind::OMNI_CUBE;
        } else if (p_omni_shadow_mode == RS::LIGHT_OMNI_SHADOW_DUAL_PARABOLOID) {
            result.light_pass.kind = gs_shadow_caster::LightKind::OMNI_PARABOLOID;
        }
    } else if (p_light_type == RS::LIGHT_SPOT) {
        result.light_pass.kind = gs_shadow_caster::LightKind::SPOT;
    }
    result.atlas_rect = p_atlas_rect;
    if (p_offscreen_only) {
        // A pass this renderer gets only through an off-screen caster (owner decision 34): counted per RS frame.
        get_resource_state().hlod_shadow_offscreen_stats.begin_pass(result.server_frame);
#ifdef TESTS_ENABLED
        // Forcing control: the behaviour before decision 34, where Godot handed such a renderer no pass at all. Nothing
        // is drawn or recorded, so the off-screen gate (tests/runtime/test_hlod_resident_main_view.gd) must turn red.
        if (OS::get_singleton() && OS::get_singleton()->get_environment("GODOTGS_TEST_SHADOW_OFFSCREEN_PASS_DISABLED") == "1") {
            return false;
        }
#endif
    }
    static bool logged_once = false;
    if (!logged_once) {
        logged_once = true;
        float z_near = p_light_projection.get_z_near();
        float z_far = p_light_projection.get_z_far();
        WARN_PRINT(vformat("[GS Shadow] render_shadow_depth_map called: atlas_rect=(%d,%d,%d,%d) znear=%f zfar=%f flip_y=%s fb_valid=%s",
                p_atlas_rect.position.x, p_atlas_rect.position.y, p_atlas_rect.size.x, p_atlas_rect.size.y,
                z_near, z_far, p_flip_y ? "true" : "false", p_shadow_framebuffer.is_valid() ? "true" : "false"));
    }
    if (p_atlas_rect.size.x <= 0 || p_atlas_rect.size.y <= 0) {
        result.failure_reason = ShadowRenderFailureReason::INVALID_ATLAS_RECT;
        return _finish_shadow_render_result(result);
    }
    if (!ensure_rendering_device("render_shadow_depth_map")) {
        result.failure_reason = ShadowRenderFailureReason::NO_RENDERING_DEVICE;
        return _finish_shadow_render_result(result);
    }
    RenderingDevice *rd = get_device_state().rd;
    if (!rd) {
        result.failure_reason = ShadowRenderFailureReason::NO_RENDERING_DEVICE;
        return _finish_shadow_render_result(result);
    }

    const char *route_refusal = _hlod_shadow_route_refusal();
    if (route_refusal == nullptr) {
        // HLOD route (#1095, #1163): real casters from the main view's draw list, or an explicit refusal. Never the
        // color pipeline: a light view there would refuse the route and could release or idle the HLOD bundle.
        return _render_hlod_shadow_casters(p_light_projection, p_light_transform, p_atlas_rect, p_shadow_framebuffer, p_flip_y,
                p_offscreen_only, result);
    }

    // Off the HLOD route (one-route PR-2, ADR section 12.7.2 path (a)): the canonical shadow pass is gone. It ran the colour
    // pipeline for the light view and never rastered a caster (it failed closed as NO_CASTER_RASTERED, #1089). This pass
    // writes nothing, is counted (shadow_route_not_hlod_passes and the per-light accounting) and names its cause.
    result.failure_reason = ShadowRenderFailureReason::ROUTE_NOT_HLOD;
    result.route_refusal = route_refusal;
    result.hlod_refusal = gs_shadow_caster::Refusal::ROUTE_NOT_HLOD;
    result.route_label = String("SHADOW_SKIP_ROUTE_NOT_HLOD:") + route_refusal;
    if (shadow_route_not_hlod_warned != route_refusal) {
        shadow_route_not_hlod_warned = route_refusal;
        WARN_PRINT(vformat("[GS Shadow] The splats of this renderer cast no shadow (%s): it does not own an HLOD shadow route "
                           "and there is no canonical shadow pass. See the render stats shadow_route_not_hlod_reason and "
                           "shadow_route_not_hlod_passes.", route_refusal));
    }
#ifdef TESTS_ENABLED
    // Forcing control (one-route PR-2): re-enable a canonical blit. The pass copies the depth image the shared rasterizer
    // still holds (the main camera's) into the atlas, as the canonical pass did before the #1089 guard; the atlas-untouched
    // GPU case (tests/test_shadow_pass_isolation.h) must then fail.
    if (OS::get_singleton() && OS::get_singleton()->get_environment("GODOTGS_TEST_CANONICAL_SHADOW_BLIT") == "1") {
        WARN_PRINT("[GS Shadow] TEST CONTROL GODOTGS_TEST_CANONICAL_SHADOW_BLIT: canonical blit re-enabled");
        const RID held_depth = subsystem_state.rasterizer.is_valid() ? subsystem_state.rasterizer->get_depth_texture() : RID();
        if (held_depth.is_valid()) {
            result.blit_attempted = true;
            _blit_shadow_depth(held_depth, p_shadow_framebuffer, p_atlas_rect, p_flip_y);
        }
    }
#endif
    return _finish_shadow_render_result(result);
}

GaussianSplatRenderer::SortStageSummary GaussianSplatRenderer::sort_gaussians_for_view(
        const Transform3D &p_world_to_camera_transform, IndexDomain p_input_domain) {
    return sorting_orchestrator->sort_gaussians_for_view(p_world_to_camera_transform, p_input_domain);
}

GaussianSplatRenderer::CullStageOutput GaussianSplatRenderer::_cull_for_view(const Transform3D &p_world_to_camera_transform,
        const Projection &p_projection, const Size2i &p_viewport_size) {
    return quality_orchestrator->cull_for_view(p_world_to_camera_transform, p_projection, p_viewport_size);
}

const Gaussian *GaussianSplatRenderer::_get_streamed_gaussian(uint32_t p_index) const {
    const StreamingState &streaming_state = get_streaming_state();
    if (!streaming_state.use_streamed_data || streaming_state.cached_streamed_gaussians.is_empty()) {
        return nullptr;
    }

    if (const uint32_t *offset = streaming_state.cached_streamed_index_lookup.getptr(p_index)) {
        uint32_t position = *offset;
        if (position < (uint32_t)streaming_state.cached_streamed_gaussians.size()) {
            return &streaming_state.cached_streamed_gaussians[position];
        }
    }

    return nullptr;
}

RID GaussianSplatRenderer::_get_viewport_color_target(RenderSceneBuffersRD *p_render_buffers) {
    if (!p_render_buffers) {
        return RID();
    }

    if (p_render_buffers->has_internal_texture()) {
        RID internal_texture = p_render_buffers->get_internal_texture();
        if (internal_texture.is_valid()) {
            RenderingDevice *main_device = get_main_rendering_device();
            if (!main_device || main_device->texture_is_valid(internal_texture)) {
                if (main_device) {
                    track_resource_owner(internal_texture, main_device);
                }
                return internal_texture;
            }
        }
    }

    RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();
    if (texture_storage) {
        RID render_target_rid = p_render_buffers->get_render_target();
        if (render_target_rid.is_valid()) {
            RID render_target_texture = texture_storage->render_target_get_rd_texture(render_target_rid);
            if (render_target_texture.is_valid()) {
                if (RenderingDevice *main_device = get_main_rendering_device()) {
                    track_resource_owner(render_target_texture, main_device);
                }
                return render_target_texture;
            }
        }
    }

    return RID();
}

// _check_dual_state_sync was removed: it was advertised as the canonical-vs-derived
// state guardrail but only null-checked the orchestrators and validated nothing
// (a (void)p_context no-op). Keeping it gave false confidence in a codebase with a
// desync-bug history, so the no-op and its call site were deleted outright rather
// than silently retained. Its inert companion toggle
// (debug/enable_state_guardrails, the enable_state_guardrails debug-config member,
// and set/get_debug_state_guardrails_enabled) was likewise removed since nothing
// consumed it. If a real canonical-vs-derived comparison is implemented later,
// reintroduce an explicit gate here behind a freshly added debug toggle.

void GaussianSplatRenderer::_set_manual_viewport_format(RD::DataFormat p_format, const char *p_context) {
    (void)p_context;
    get_view_state().manual_viewport_format_override = p_format;
}

void GaussianSplatRenderer::_set_active_viewport_format(RD::DataFormat p_format, const char *p_context) {
    (void)p_context;
    get_view_state().active_viewport_color_format = p_format;
}

void GaussianSplatRenderer::_prepare_render_frame_context(RenderDataRD *p_render_data, const Transform3D &p_world_to_camera_transform,
        const Projection &p_projection, const Projection &p_render_projection, bool p_defer_render_buffers_commit,
        RenderFrameContext &r_context) {
    // Delegate to RenderPipelineStages (T4-PR3)
    pipeline_stages->prepare_frame_context(p_render_data, p_world_to_camera_transform, p_projection,
            p_render_projection, p_defer_render_buffers_commit, r_context);
}

void GaussianSplatRenderer::_run_pipeline_entry(const RenderFrameContext &p_frame_context,
        bool p_has_render_data, const String &p_cull_skip_reason, const String &p_sort_skip_reason,
        RenderFallbackReason p_cull_skip_reason_code, RenderFallbackReason p_sort_skip_reason_code,
        bool p_set_skip_metrics, bool p_clear_cull_state_on_skip) {
    // Delegate to RenderPipelineStages (T4-PR3)
    pipeline_stages->execute_frame_entry(p_frame_context, p_has_render_data, p_cull_skip_reason,
            p_sort_skip_reason, p_cull_skip_reason_code, p_sort_skip_reason_code, p_set_skip_metrics,
            p_clear_cull_state_on_skip);
}

void GaussianSplatRenderer::_run_cull_sort_pipeline_frame(RenderDataRD *p_render_data,
        const Transform3D &p_world_to_camera_transform, const Projection &p_projection,
        const Projection &p_render_projection, RenderSceneBuffersRD *p_render_buffers,
        bool p_has_render_data, const String &p_cull_skip_reason, const String &p_sort_skip_reason,
        RenderFallbackReason p_cull_skip_reason_code, RenderFallbackReason p_sort_skip_reason_code,
        bool p_set_skip_metrics, bool p_clear_cull_state_on_skip) {
    StageMetrics stage_metrics{};
    RenderFrameContext frame_context;
    _prepare_render_frame_context(p_render_data, p_world_to_camera_transform, p_projection, p_render_projection,
            p_render_buffers != nullptr, frame_context);
    frame_context.metrics = &stage_metrics;
    FrameStateProvider frame_provider(this, &frame_context.deps);
    const IFrameStateView &state_view = frame_provider;
    IFrameMutationAccess &state_mut = frame_provider;
    frame_context.state_view = &state_view;
    frame_context.mutation_access = &state_mut;
    _run_pipeline_entry(frame_context, p_has_render_data, p_cull_skip_reason, p_sort_skip_reason,
            p_cull_skip_reason_code, p_sort_skip_reason_code, p_set_skip_metrics, p_clear_cull_state_on_skip);
}

void GaussianSplatRenderer::_reset_legacy_streaming_data_path_state() {
    StreamingState &streaming_state = get_streaming_state();
    streaming_state.use_streamed_data = false;
    streaming_state.cached_streamed_gaussians.clear();
    streaming_state.cached_streamed_indices.clear();
    streaming_state.cached_streamed_source_indices.clear();
    streaming_state.cached_streamed_sh_limits.clear();
    streaming_state.cached_streamed_index_lookup.clear();
    streaming_state.current_stream_gpu_buffer = RID();
    streaming_state.streaming_gpu_splat_count = 0;
    streaming_state.streaming_gpu_total_capacity = 0;
    streaming_state.streamed_indices_generation = 0;
    streaming_state.streamed_indices_are_local = false;
    streaming_state.cached_streamed_indices_valid = false;
}

bool GaussianSplatRenderer::_try_render_resident_frame(RenderDataRD *p_render_data,
        const Transform3D &p_world_to_camera_transform, const Projection &p_projection,
        const Projection &p_render_projection, RenderSceneBuffersRD *p_render_buffers,
        String *r_reason) {
    _reset_legacy_streaming_data_path_state();

    if (r_reason) {
        *r_reason = String();
    }

    // Package F1 (ADR 14.5): there is NO early gate here. The publisher below decides after its HLOD publish attempt, because
    // that attempt is what rebuilds a released streamer from the committed snapshot (an early return made it unreachable).
    const bool has_gaussian_dataset = get_scene_state().gaussian_data.is_valid();
    bool has_buffer_manager_data = get_resource_state().buffer_manager.is_valid() &&
            get_resource_state().buffer_manager_initialized;
    if (has_buffer_manager_data) {
        has_buffer_manager_data = get_resource_state().buffer_manager->get_gaussian_count() > 0;
    }

#if defined(DEBUG_ENABLED) || kLogFrameDebug
    // DEBUG: Log instance transform in resident path
    const bool frame_logs_enabled = _is_frame_log_enabled();
    const uint64_t log_frame = get_frame_state().frame_counter;
    const bool should_log_frame = _should_log_frame(log_frame);
    if (should_log_frame) {
        const bool instance_buffers_valid = has_instance_pipeline_buffers();
        GS_LOG_RENDERER_DEBUG(vformat("[RESIDENT-DEBUG] Frame %d: instance_pipeline_buffers_valid=%s",
                log_frame, instance_buffers_valid ? "TRUE" : "FALSE"));
    }
#endif

    // Package E1: a V4 paged HLOD world renders through the HLOD route only (its payload is in the file).
    const bool has_paged_hlod = get_resource_state().hlod_snapshot.is_valid() && get_resource_state().hlod_snapshot->is_paged();
    const GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    const bool has_director_instances = director != nullptr && director->get_instance_count_for_renderer(this) > 0;
    // PR-11a-3b-1: every frame the route can own (a paged world, a world the route takes, or node instances, which take the
    // route as an objects-only bundle) is provisioned before the publication, so the route draws from the first frame with
    // a present target. Only a paged world reports the failure as its frame reason (it has no other route); the others keep
    // it in hlod_provision_reason, which the publication's ledger refusal names.
    if (has_paged_hlod || hlod_world_route_available() || has_director_instances) {
        String provision_reason;
        if (!provision_hlod_route_frame(p_render_buffers, provision_reason) && has_paged_hlod) {
            get_resource_state().hlod_reason = provision_reason;
        }
    }
    if (!has_gaussian_dataset && !has_buffer_manager_data && !has_paged_hlod) {
        // The resident contract publisher below builds the atlas from director-registered
        // InstanceRecords even when scene_state has no primary gaussian_data. Asset-backed
        // GaussianSplatNode3D scenes hit this path: they register their asset with the director
        // but never call renderer->set_gaussian_data(). Only skip when the director also has
        // nothing registered for this renderer.
        if (!has_director_instances) {
            if (r_reason) {
                *r_reason = "no_render_data";
            }
            return false;
        }
    }

    // PR-11a-3b-2, owner decision 9: the publication refuses a frame the route owns when it has no usable render target
    // (render buffers with a size and a colour texture): the route could never draw it, and no other publisher may.
    {
        bool has_render_target = p_render_buffers != nullptr;
        if (has_render_target) {
            const Size2i target_size = p_render_buffers->get_internal_size();
            has_render_target = target_size.x > 0 && target_size.y > 0 && p_render_buffers->get_internal_texture().is_valid();
        }
        get_resource_state().hlod_frame_without_render_target = !has_render_target;
    }
    String resident_contract_reason = "resident_contract_published";
    const bool resident_contract_ready = _publish_resident_direct_data_contract(&resident_contract_reason);
    get_resource_state().hlod_frame_without_render_target = false;
    _set_instance_backend_diagnostics(InstanceBackendPolicy::RESIDENT,
            resident_contract_ready ? String("resident_contract_published") : resident_contract_reason,
            resident_contract_ready,
            String("atlas_emulation"));

    if (resident_contract_ready) {
        // #351: the resident route is now committed. Produce the authoritative
        // per-frame route decision ONCE here (the true selection point) via the
        // single producer, store it, and derive the debug route_uid from it. The
        // contract publisher above has already set instance_backend_policy=RESIDENT,
        // so build_route_decision yields route_uid INSTANCE.RESIDENT -- identical to
        // what build_frame_plan derived downstream before this change.
        const RenderRouteDecision resident_decision = RenderPipelineStages::build_route_decision(
                InstanceBackendPolicy::RESIDENT, DataSourcePlan(), true, String());
        set_authoritative_route_decision(resident_decision);
        if (debug_state_orchestrator) {
            get_debug_state().route_uid = resident_decision.route_uid;
        }
        LocalVector<Transform3D> instance_transforms;
        instance_transforms.push_back(Transform3D());
        render_instanced(p_render_data, GaussianSplatManager::SharedDynamicAssetHandle(),
                p_world_to_camera_transform, p_projection, p_render_projection, instance_transforms);
        if (r_reason) {
            *r_reason = "resident_contract_published";
        }
        return true;
    }

    if (r_reason) {
        *r_reason = resident_contract_reason;
    }
    return false;
}

void GaussianSplatRenderer::_render_resident_frame(RenderDataRD *p_render_data, const Transform3D &p_world_to_camera_transform,
        const Projection &p_projection, const Projection &p_render_projection, RenderSceneBuffersRD *p_render_buffers) {
    _try_render_resident_frame(p_render_data, p_world_to_camera_transform, p_projection,
            p_render_projection, p_render_buffers, nullptr);
}

uint32_t GaussianSplatRenderer::get_render_view_count(const RenderDataRD *p_render_data) {
    uint32_t view_count = 1;
    if (!p_render_data) {
        return view_count;
    }
    if (p_render_data->scene_data) {
        view_count = MAX(view_count, p_render_data->scene_data->view_count);
    }
    if (p_render_data->render_buffers.is_valid()) {
        const RenderSceneBuffersRD *render_buffers =
                Object::cast_to<RenderSceneBuffersRD>(p_render_data->render_buffers.ptr());
        if (render_buffers) {
            view_count = MAX(view_count, render_buffers->get_view_count());
        }
    }
    return view_count;
}

void GaussianSplatRenderer::_finish_skipped_scene_instance_frame(const StageMetrics &p_stage_metrics) {
    get_frame_state().visible_splat_count.store(0, std::memory_order_release);
    get_frame_state().visible_splat_count_source_frame = get_frame_state().frame_counter;
    get_frame_state().render_time_ms = 0.0f;
    get_frame_state().sort_time_ms = 0.0f;
    get_sorting_state().sorted_splat_count = 0;
    if (get_subsystem_state().gpu_culler.is_valid()) {
        get_subsystem_state().gpu_culler->get_state().culled_indices.clear();
        get_subsystem_state().gpu_culler->get_state().culled_distances_sq.clear();
        get_subsystem_state().gpu_culler->get_state().culled_importance_weights.clear();
    }
    pipeline_stages->reset_render_state_for_frame();
    if (debug_state_orchestrator) {
        debug_state_orchestrator->store_stage_metrics(p_stage_metrics);
    }
    if (get_streaming_state().memory_stream.is_valid()) {
        get_streaming_state().memory_stream->end_frame();
    }
    if (get_streaming_state().current_streaming_system.is_valid()) {
        get_streaming_state().current_streaming_system->end_frame();
    }
}

void GaussianSplatRenderer::render_scene_instance(RenderDataRD *p_render_data) {
    // Render flow: render_scene_instance -> (streaming ? render_streaming_frame : render_resident_frame)
    // -> RenderPipelineStages::render_sorted_splats_with_context -> raster/composite.

    if (debug_state_orchestrator) {
        DebugState &debug_state = get_debug_state();
        debug_state.route_uid = RenderRouteUID::COMMON_UNSET_ROUTE;
        debug_state.sort_route_uid = RenderRouteUID::COMMON_UNSET_SORT_ROUTE;
    }
    // #351: clear the authoritative per-frame route decision so this frame's
    // selected route branch is the only producer. Downstream build_frame_plan calls
    // derive from instance_backend_policy until the branch publishes the decision.
    reset_authoritative_route_decision();

    {
        // PR-11a-3c1 (ADR section 13.1): one main view more. A world refused at its admission draws no world record in it: it
        // is counted here, because such a frame may never reach the route (no objects: nothing is published, the frame is
        // skipped), and render stat hlod_world_absent_frames stayed 0 for a world that never drew. Counted once per view (the
        // route's own count of the same view sees the same sequence).
        auto &state = get_resource_state();
        ++state.hlod_main_view_sequence;
        // #1313 (A2): the view and server frame whose splat composites the render stats report.
        state.main_view_viewport_id = (p_render_data && p_render_data->render_buffers.is_valid())
                ? uint64_t(p_render_data->render_buffers->get_instance_id()) : 0u;
        state.main_view_server_frame = live_server_frame();
        if (state.main_view_viewport_id != 0) {
            gs_hlod_sources::splat_composites().observe(state.main_view_viewport_id, state.main_view_server_frame);
        }
        // Review M3 (PR #1677 round 1): a refused world is admitted again when G changes. Such a frame may never reach the
        // publication (no objects), so the changed setting is looked at here, once per main view.
        if (state.hlod_snapshot.is_valid() && state.hlod_world_admission == gs_hlod_budget::WorldAdmission::REFUSED && get_device_state().rd) {
            readmit_hlod_world_for_budget_change();
        }
        if (state.hlod_snapshot.is_valid() && state.hlod_world_admission == gs_hlod_budget::WorldAdmission::REFUSED &&
                state.hlod_world_absent_frame != state.hlod_main_view_sequence) {
            state.hlod_world_absent_frame = state.hlod_main_view_sequence;
            ++state.hlod_world_absent_frames;
        }
    }
    get_resource_state().deletion_queue.process_frame();
    // Dual-state-sync guardrail removed (was a no-op); see _check_dual_state_sync deletion note.

    if (get_subsystem_state().output_compositor.is_valid()) {
        auto &output_cache = get_subsystem_state().output_compositor->get_cache_state();
        output_cache.render_buffers_commit_pending = false;
        output_cache.pending_render_buffers_size = Size2i();
    }

    // #1160: refuse multiview (XR/stereo) viewports before any GPU work. The
    // pipeline renders one view with scene_data->cam_projection, which for a
    // multiview viewport is the engine's COMBINED frustum, and the composite
    // cannot address the 2-layer array target, so rendering would pay the full
    // cull/sort/raster cost, fail the composite every frame and show nothing.
    // Per-eye rendering is tracked as step 2 of #1160.
    const uint32_t render_view_count = get_render_view_count(p_render_data);
    if (render_view_count != 1) {
        WARN_PRINT_ONCE(vformat("[GaussianSplatRenderer] Gaussian splats are not rendered in this viewport: view_count=%d (multiview/XR) is not supported yet, only view_count=1 (#1160). Splats are skipped; meshes render normally.",
                render_view_count));
        if (debug_state_orchestrator) {
            get_debug_state().route_uid = RenderRouteUID::COMMON_SKIP_MULTIVIEW_UNSUPPORTED;
        }
        // PR-11a-1: the refusal has its own key and counter (render stats hlod_multiview_refused_views,
        // hlod_refused_views_by_reason, hlod_last_refusal_reason). A world on the HLOD route draws no world splat here, as in
        // every view the route refuses: path (c), the canonical whole-tree copy, is gone.
        ++get_resource_state().hlod_multiview_refused_views;
        note_hlod_view_refusal(HLOD_VIEW_MULTIVIEW_UNSUPPORTED, false); // The warning above names the cause.
        if (get_resource_state().has_hlod_prepared_bundle()) {
            get_resource_state().hlod_reason = HLOD_VIEW_MULTIVIEW_UNSUPPORTED;
        }
        StageMetrics skipped_metrics;
        skipped_metrics.route_uid = RenderRouteUID::COMMON_SKIP_MULTIVIEW_UNSUPPORTED;
        skipped_metrics.skip_cause_stage = "view_count";
        _finish_skipped_scene_instance_frame(skipped_metrics);
        return;
    }

    if (!ensure_rendering_device("render_scene_instance")) {
        if (debug_state_orchestrator) {
            get_debug_state().route_uid = RenderRouteUID::COMMON_FAIL_NO_DEVICE;
        }
        _finish_skipped_scene_instance_frame(StageMetrics());
        return;
    }

    Transform3D cam_transform = get_view_state().last_camera_to_world_transform;
    Projection cam_projection = get_view_state().last_camera_projection;

    RenderSceneBuffersRD *render_buffers_rd = nullptr;
    get_view_state().using_scene_data = false;

#if defined(DEBUG_ENABLED) || kLogFrameDebug
    // DEBUG: Track camera source
    const bool frame_logs_enabled = _is_frame_log_enabled();
    const uint64_t log_frame = get_frame_state().frame_counter;
    const bool should_log_frame = _should_log_frame(log_frame);
    String cam_source = frame_logs_enabled ? "FALLBACK (cached)" : String();
#endif

    if (p_render_data) {
        if (p_render_data->scene_data) {
            cam_transform = p_render_data->scene_data->cam_transform;
            cam_projection = p_render_data->scene_data->cam_projection;
            get_view_state().using_scene_data = true;
#if defined(DEBUG_ENABLED) || kLogFrameDebug
            if (frame_logs_enabled) {
                cam_source = "scene_data (viewport camera)";
            }
#endif
        }

        if (p_render_data->render_buffers.is_valid()) {
            render_buffers_rd = Object::cast_to<RenderSceneBuffersRD>(p_render_data->render_buffers.ptr());
        }
    }
    if (GaussianSplatting::is_debug_frame_logging_enabled()) {
        static int rb_dbg = 0;
        if (++rb_dbg <= 3) {
            GS_LOG_RENDERER_DEBUG(vformat("[RB-DBG] render_buffers_rd=%s", render_buffers_rd ? "valid" : "NULL"));
        }
    }

    get_view_state().last_camera_position = cam_transform.origin;
    get_view_state().last_camera_to_world_transform = cam_transform;
    get_view_state().last_camera_render_frame = get_frame_state().frame_counter;
    get_frame_state().visible_splat_count_source_frame = -1;
    get_performance_state().metrics.rendered_splat_count_source_frame = -1;
    get_view_state().last_camera_projection = cam_projection;

    // Always derive a view-space transform (world -> camera) once and reuse it throughout the frame.
    Transform3D view_transform = cam_transform.affine_inverse();
    // Flip_y plus the engine's temporal jitter; see build_render_projection().
    // taa_jitter must come from scene_data verbatim -- the composite depth test
    // compares GS depth against the engine's (jittered) scene depth, so a
    // differently scaled or opposite-signed value would misregister silhouettes
    // rather than fix them (#929).
    const bool scene_data_available =
            get_view_state().using_scene_data && p_render_data && p_render_data->scene_data;
    const Vector2 taa_jitter = scene_data_available ? p_render_data->scene_data->taa_jitter : Vector2();
    const Projection render_projection = build_render_projection(cam_projection,
            scene_data_available && p_render_data->scene_data->flip_y, taa_jitter);
#if defined(DEBUG_ENABLED) || kLogFrameDebug
    // DEBUG: Log camera source at the configured frame-log interval (and frame 0)
    if (should_log_frame) {
        GS_LOG_RENDERER_DEBUG(vformat("[CAM-SOURCE] Frame %d: %s", log_frame, cam_source));
        GS_LOG_RENDERER_DEBUG(vformat("  cam_transform.origin (WORLD): (%.2f, %.2f, %.2f)", cam_transform.origin.x, cam_transform.origin.y, cam_transform.origin.z));
        GS_LOG_RENDERER_DEBUG(vformat("  cam_transform.basis[0]: (%.4f, %.4f, %.4f)", cam_transform.basis[0][0], cam_transform.basis[0][1], cam_transform.basis[0][2]));
        GS_LOG_RENDERER_DEBUG(vformat("  view_transform.origin: (%.2f, %.2f, %.2f)", view_transform.origin.x, view_transform.origin.y, view_transform.origin.z));
        // Debug projection values - all columns
        GS_LOG_RENDERER_DEBUG(vformat("  cam_projection[0]: (%.4f, %.4f, %.4f, %.4f)", cam_projection.columns[0][0], cam_projection.columns[0][1], cam_projection.columns[0][2], cam_projection.columns[0][3]));
        GS_LOG_RENDERER_DEBUG(vformat("  cam_projection[1]: (%.4f, %.4f, %.4f, %.4f)", cam_projection.columns[1][0], cam_projection.columns[1][1], cam_projection.columns[1][2], cam_projection.columns[1][3]));
        GS_LOG_RENDERER_DEBUG(vformat("  cam_projection[2]: (%.4f, %.4f, %.4f, %.4f)", cam_projection.columns[2][0], cam_projection.columns[2][1], cam_projection.columns[2][2], cam_projection.columns[2][3]));
        GS_LOG_RENDERER_DEBUG(vformat("  cam_projection[3]: (%.4f, %.4f, %.4f, %.4f)", cam_projection.columns[3][0], cam_projection.columns[3][1], cam_projection.columns[3][2], cam_projection.columns[3][3]));
        GS_LOG_RENDERER_DEBUG(vformat("  render_projection[0]: (%.4f, %.4f, %.4f, %.4f)", render_projection.columns[0][0], render_projection.columns[0][1], render_projection.columns[0][2], render_projection.columns[0][3]));
        GS_LOG_RENDERER_DEBUG(vformat("  render_projection[1]: (%.4f, %.4f, %.4f, %.4f)", render_projection.columns[1][0], render_projection.columns[1][1], render_projection.columns[1][2], render_projection.columns[1][3]));
        GS_LOG_RENDERER_DEBUG(vformat("  render_projection[2]: (%.4f, %.4f, %.4f, %.4f)", render_projection.columns[2][0], render_projection.columns[2][1], render_projection.columns[2][2], render_projection.columns[2][3]));
        GS_LOG_RENDERER_DEBUG(vformat("  render_projection[3]: (%.4f, %.4f, %.4f, %.4f)", render_projection.columns[3][0], render_projection.columns[3][1], render_projection.columns[3][2], render_projection.columns[3][3]));
        GS_LOG_RENDERER_DEBUG(vformat("  cam_projection.near/far: %.4f / %.4f", cam_projection.get_z_near(), cam_projection.get_z_far()));
        if (p_render_data && p_render_data->scene_data) {
            GS_LOG_RENDERER_DEBUG(vformat("  scene_data->flip_y: %s", p_render_data->scene_data->flip_y ? "TRUE" : "FALSE"));
        }
    }
#endif

    // Update interactive state if needed
    if (get_interactive_state_config().state_dirty && get_subsystem_state().interactive_state_manager.is_valid()) {
        get_subsystem_state().interactive_state_manager->update_renderer_state_uniforms(this);
    }

    // Update streaming system if active.
    FrameBackendPlan backend_plan =
            build_and_apply_frame_backend_plan(get_streaming_state().current_streaming_system.is_valid());
    _set_route_policy_diagnostics(backend_plan.runtime_policy.requested_route_policy,
            backend_plan.runtime_policy.requested_route_policy_source.utf8().get_data());
    static uint64_t render_debug_count = 0;
    const auto &debug_config = get_debug_config();
    const bool trace_enabled = GaussianSplatting::debug_trace_is_enabled();
    const bool render_log_enabled = debug_config.enable_frame_logging ||
            debug_config.enable_data_logging ||
            debug_config.enable_all_debug;
    if (render_log_enabled && (++render_debug_count % 300) == 1) {
        GS_LOG_RENDERER_DEBUG(vformat("[RENDER-DBG] streaming_requested=%s streaming_ready=%s",
                backend_plan.streaming_requested ? "yes" : "no",
                backend_plan.streaming_ready ? "yes" : "no"));
    }
#if defined(DEBUG_ENABLED) || kLogFrameDebug
    if (should_log_frame) {
        _trace_render_path(true, log_frame,
                backend_plan.streaming_requested && !backend_plan.prefer_resident_backend,
                backend_plan.streaming_ready);
    }
#endif
    // Package F1: an edited world has exactly one route (the resident/HLOD one, which draws the edit or nothing): never the
    // legacy streaming backend, which would draw the unedited data, even while the HLOD streamer is alive.
    apply_hlod_edit_backend_override(hlod_edit_committed_here(), backend_plan);
    if (backend_plan.should_attempt_streaming_bootstrap && streaming_orchestrator) {
        if (hlod_edit_committed_here()) { ++get_resource_state().hlod_edit_legacy_bootstrap_attempts; }
        if (streaming_orchestrator->ensure_instance_streaming_system(backend_plan)) {
            backend_plan.streaming_ready = get_streaming_state().current_streaming_system.is_valid();
        }
        backend_plan.should_attempt_streaming_bootstrap = false;
    }
    // DEBUG: Track why render_streaming_frame might not be called
    static int render_gate_counter = 0;
    if (trace_enabled && ++render_gate_counter % 60 == 1) {
        GaussianSplatting::debug_trace_record_event("render_gate",
                vformat("streaming_requested=%s streaming_ready=%s",
                        backend_plan.streaming_requested ? "YES" : "no",
                        backend_plan.streaming_ready ? "YES" : "no"),
                false);
    }
    if (backend_plan.prefer_resident_backend) {
        String resident_attempt_reason;
        if (_try_render_resident_frame(p_render_data, view_transform, cam_projection, render_projection,
                    render_buffers_rd, &resident_attempt_reason)) {
            _set_instance_backend_diagnostics(InstanceBackendPolicy::RESIDENT,
                    backend_plan.resident_backend_reason,
                    is_instance_contract_ready(),
                    get_instance_contract_shape());
            return;
        }

        const String resident_rejection_reason =
                vformat("%s_not_feasible:%s", backend_plan.resident_backend_reason, resident_attempt_reason);
        const String resident_rejection_route_uid = _resident_not_feasible_route_uid(resident_attempt_reason);
        // #351 (option B): the single-route / no-alternate-fallback invariants are
        // now carried on the route decision and READ here instead of being enforced
        // by the WARN string alone. The skip decision keeps the struct defaults
        // (single_route_per_frame = true, alternate_backend_fallback_forbidden = true).
        RenderRouteDecision resident_skip_decision;
        resident_skip_decision.valid = true;
        resident_skip_decision.selected_backend = RenderRouteBackend::NONE;
        resident_skip_decision.selected_backend_name =
                GaussianRenderPipeline::render_route_backend_to_string(RenderRouteBackend::NONE);
        resident_skip_decision.route_uid = resident_rejection_route_uid;
        resident_skip_decision.reason = resident_rejection_reason;
        resident_skip_decision.has_render_data = false;
        set_authoritative_route_decision(resident_skip_decision);
        if (debug_state_orchestrator) {
            get_debug_state().route_uid = resident_rejection_route_uid;
        }
        publish_route_skip_stage_metrics(resident_rejection_route_uid, InstanceBackendPolicy::RESIDENT,
                String("resident_not_feasible_") + resident_attempt_reason,
                "Cull skipped: resident route not feasible",
                RenderFallbackReason::DATA_UNAVAILABLE);
        _set_instance_backend_diagnostics(InstanceBackendPolicy::RESIDENT,
                resident_rejection_reason,
                false,
                "atlas_emulation");
        // The invariant flags drive the hard skip: with single_route_per_frame /
        // alternate_backend_fallback_forbidden set we never fall through to an
        // alternate backend on the same frame. Reading them here makes the flags
        // load-bearing while preserving the existing skip+warn behavior.
        const bool enforce_single_route = resident_skip_decision.single_route_per_frame ||
                resident_skip_decision.alternate_backend_fallback_forbidden;
        if (enforce_single_route) {
            WARN_PRINT_ONCE(vformat("[GaussianSplatRenderer] Resident route rejected (reason=%s); frame skipped to preserve single-route-per-frame contract.",
                    resident_rejection_reason));
        }
        // The single-route invariant always holds (flag defaults true); skip the frame
        // rather than attempting an alternate backend.
        return;
    }
    if (backend_plan.streaming_requested && backend_plan.streaming_ready) {
        _set_instance_backend_diagnostics(InstanceBackendPolicy::STREAMING,
                backend_plan.streaming_backend_reason, has_instance_pipeline_buffers(), "atlas_emulation");
        // #351: streaming is the committed route for this frame. Produce the
        // authoritative decision ONCE here via the single producer and derive the
        // debug route_uid from it; the streaming render path's downstream
        // build_frame_plan consumes this same decision instead of re-deriving it.
        const RenderRouteDecision streaming_decision = RenderPipelineStages::build_route_decision(
                InstanceBackendPolicy::STREAMING, DataSourcePlan(), true, String());
        set_authoritative_route_decision(streaming_decision);
        if (debug_state_orchestrator) {
            get_debug_state().route_uid = streaming_decision.route_uid;
        }
        const bool streaming_frame_rendered = streaming_orchestrator &&
                streaming_orchestrator->render_streaming_frame(
                        p_render_data, cam_transform, view_transform, cam_projection, render_projection, render_buffers_rd,
                        backend_plan);
        if (streaming_frame_rendered) {
            _set_instance_backend_diagnostics(InstanceBackendPolicy::STREAMING,
                    backend_plan.streaming_contract_ready_reason,
                    is_instance_contract_ready(),
                    get_instance_contract_shape());
            return;
        }
    }
    // Streaming was requested. Either bootstrap failed, ready state was false, or
    // render_streaming_frame() rejected the frame. Hard-fail with the typed skip
    // route rather than silently falling through to the resident render path —
    // that bounce is exactly the fallback-for-fallback sprawl we are retiring.
    if (backend_plan.streaming_requested) {
        String fallback_route_uid;
        if (debug_state_orchestrator) {
            DebugState &debug_state = get_debug_state();
            const bool prior_is_typed = !debug_state.route_uid.is_empty() &&
                    _is_typed_streaming_not_ready_route(debug_state.route_uid) &&
                    debug_state.route_uid != RenderRouteUID::COMMON_SKIP_STREAMING_NOT_READY;
            if (!prior_is_typed) {
                const char *state_token = backend_plan.streaming_ready ? "UNKNOWN" : "MISSING_STREAMING_SYSTEM";
                debug_state.route_uid = _streaming_not_ready_route_uid(state_token);
            }
            fallback_route_uid = debug_state.route_uid;
        }
        if (fallback_route_uid.is_empty()) {
            const char *state_token = backend_plan.streaming_ready ? "UNKNOWN" : "MISSING_STREAMING_SYSTEM";
            fallback_route_uid = _streaming_not_ready_route_uid(state_token);
        }
        const String &reason = backend_plan.streaming_ready
                ? backend_plan.streaming_not_ready_fallback_reason
                : backend_plan.streaming_unavailable_fallback_reason;
        // #351 (option B): record the skip as the authoritative decision (overriding
        // any streaming decision committed above when render_streaming_frame rejected
        // the frame) and read the single-route / no-alternate-fallback invariants from
        // it. Defaults stay true, so the hard skip+warn behavior is preserved.
        RenderRouteDecision streaming_skip_decision;
        streaming_skip_decision.valid = true;
        streaming_skip_decision.selected_backend = RenderRouteBackend::NONE;
        streaming_skip_decision.selected_backend_name =
                GaussianRenderPipeline::render_route_backend_to_string(RenderRouteBackend::NONE);
        streaming_skip_decision.route_uid = fallback_route_uid;
        streaming_skip_decision.reason = reason;
        streaming_skip_decision.has_render_data = false;
        set_authoritative_route_decision(streaming_skip_decision);
        publish_route_skip_stage_metrics(fallback_route_uid, InstanceBackendPolicy::STREAMING,
                _streaming_not_ready_reason_code(fallback_route_uid),
                "Cull skipped: streaming path not ready",
                RenderFallbackReason::STREAMING_DATA_UNAVAILABLE);
        _set_instance_backend_diagnostics(InstanceBackendPolicy::STREAMING, reason,
                has_instance_pipeline_buffers(), "atlas_emulation");
        // The invariant flags drive the hard skip: never fall through to the resident
        // render path on the same frame once streaming was requested. Reading them
        // here makes the flags load-bearing while preserving the existing skip+warn.
        const bool enforce_single_route = streaming_skip_decision.single_route_per_frame ||
                streaming_skip_decision.alternate_backend_fallback_forbidden;
        if (enforce_single_route) {
            WARN_PRINT_ONCE(vformat("[GaussianSplatRenderer] Streaming requested but not ready (route=%s); frame skipped to preserve single-route-per-frame contract.",
                    fallback_route_uid));
        }
        // The single-route invariant always holds (flag defaults true); skip the frame
        // rather than bouncing to the resident path.
        return;
    }
    // Streaming was not requested at all (explicit resident policy). Run the
    // resident render path normally; this is not a bounce.
    _render_resident_frame(p_render_data, view_transform, cam_projection, render_projection, render_buffers_rd);
}

void GaussianSplatRenderer::tick_streaming_only(const Transform3D &p_camera_to_world_transform, const Projection &p_projection) {
    // When route policy is resident, skip streaming tick entirely — don't create
    // or update the streaming system.  This eliminates all per-frame streaming
    // overhead (visibility scan, prefetch, eviction, worker threads).
    const FrameBackendPlan backend_plan =
            build_frame_backend_plan(get_streaming_state().current_streaming_system.is_valid());
    if (backend_plan.prefer_resident_backend || !backend_plan.streaming_requested) {
        return;
    }
    if (!streaming_orchestrator) {
        return;
    }

    get_view_state().last_camera_to_world_transform = p_camera_to_world_transform;
    get_view_state().last_camera_render_frame = -1; // Streaming-only tick, no rendered pose.
    get_view_state().last_camera_projection = p_projection;

    streaming_orchestrator->tick_streaming_only(p_camera_to_world_transform, p_projection, backend_plan);
}

void GaussianSplatRenderer::render_gaussians(RenderDataRD *p_render_data, const PagedArray<RID> &p_instances) {
    render_scene_instance(p_render_data);
    // Force continuous redraw for gaussian splats (sorting depends on camera)
    RenderingServerDefault::redraw_request();
}

void GaussianSplatRenderer::render_sorted_splats(RenderDataRD *p_render_data,
		const Transform3D &p_world_to_camera_transform, const Projection &p_projection, const Projection &p_render_projection,
	bool p_defer_render_buffers_commit) {
	if (debug_state_orchestrator) {
		DebugState &debug_state = get_debug_state();
		debug_state.sort_route_uid = RenderRouteUID::COMMON_UNSET_SORT_ROUTE;
	}
	StageMetrics stage_metrics{};
	RenderFrameContext frame_context;
	_prepare_render_frame_context(p_render_data, p_world_to_camera_transform, p_projection, p_render_projection,
			p_defer_render_buffers_commit, frame_context);
	frame_context.metrics = &stage_metrics;
	FrameStateProvider frame_provider(this, &frame_context.deps);
	const IFrameStateView &state_view = frame_provider;
	IFrameMutationAccess &state_mut = frame_provider;
	frame_context.state_view = &state_view;
	frame_context.mutation_access = &state_mut;
    if (get_resource_state().has_hlod_prepared_bundle()) {
        // Shared sort indices belong to the last bundle. Rebuild the complete
        // canonical manual contract before raster; never reuse HLOD indices.
        pipeline_stages->execute_frame_entry(frame_context, true, String(), String(),
                RenderFallbackReason::NONE, RenderFallbackReason::NONE, false, false);
        return;
    }
	const InstancePipelineBuffers *instance_buffers = has_instance_pipeline_buffers() ? &get_instance_pipeline_buffers() : nullptr;
	RenderFramePlan frame_plan = build_frame_plan(state_view.get_scene_state(), state_view.get_streaming_state(), state_view.get_sorting_state_view(),
			instance_buffers, get_instance_backend_policy(), state_view.get_resource_state_view(), state_view.get_subsystem_state_view(), state_view.get_pipeline_features(),
			true, String(), String(), RenderFallbackReason::NONE, RenderFallbackReason::NONE, false, false,
			&get_authoritative_route_decision());
    frame_context.deps.frame_plan = &frame_plan;
    DEV_ASSERT(frame_context.deps.frame_plan);
	ERR_FAIL_COND(!frame_context.deps.validate());
	const FrameState &frame_state = state_view.get_frame_state_view();
	const SortingState &sorting_state = state_view.get_sorting_state_view();
	frame_context.snapshot.valid = true;
	frame_context.snapshot.visible_splats = frame_state.visible_splat_count.load(std::memory_order_acquire);
	frame_context.snapshot.sorted_splats = sorting_state.sorted_splat_count;
	frame_context.snapshot.cull_visible_domain = has_instance_pipeline_buffers() ?
			IndexDomain::CHUNK_REF :
			IndexDomain::GAUSSIAN_GLOBAL;
	frame_context.snapshot.sorted_index_domain = has_instance_pipeline_buffers() ?
			IndexDomain::SPLAT_REF :
			IndexDomain::GAUSSIAN_GLOBAL;
	pipeline_stages->render_sorted_splats_with_context(frame_context);
}

RID GaussianSplatRenderer::get_final_texture() const {
    if (subsystem_state.output_compositor.is_valid()) {
        return subsystem_state.output_compositor->get_final_render_texture();
    }
    return RID();
}

bool GaussianSplatRenderer::has_rendered_content() const {
    if (subsystem_state.output_compositor.is_valid()) {
        return subsystem_state.output_compositor->get_has_valid_render()
                && get_frame_state().visible_splat_count.load(std::memory_order_acquire) > 0;
    }
    return false;
}

AABB GaussianSplatRenderer::get_aabb() const {
    if (get_scene_state().gaussian_data.is_valid()) {
        return get_scene_state().gaussian_data->get_aabb();
    }
    return AABB(Vector3(-1, -1, -1), Vector3(2, 2, 2)); // Default AABB
}

GaussianSplatRenderer::SceneState &GaussianSplatRenderer::get_scene_state() {
    static SceneState fallback;
    ERR_FAIL_NULL_V(data_orchestrator, fallback);
    return data_orchestrator->access_scene_state_mutable();
}

const GaussianSplatRenderer::SceneState &GaussianSplatRenderer::get_scene_state() const {
    static SceneState fallback;
    ERR_FAIL_NULL_V(data_orchestrator, fallback);
    return data_orchestrator->get_scene_state();
}

GaussianSplatRenderer::RenderConfig &GaussianSplatRenderer::get_render_config() {
    static RenderConfig fallback;
    ERR_FAIL_NULL_V(config_orchestrator, fallback);
    return config_orchestrator->get_render_config();
}

const GaussianSplatRenderer::RenderConfig &GaussianSplatRenderer::get_render_config() const {
    static RenderConfig fallback;
    ERR_FAIL_NULL_V(config_orchestrator, fallback);
    return config_orchestrator->get_render_config();
}

GaussianSplatRenderer::DeviceState &GaussianSplatRenderer::get_device_state() {
    static DeviceState fallback;
    ERR_FAIL_NULL_V(device_orchestrator, fallback);
    return device_orchestrator->get_device_state();
}

const GaussianSplatRenderer::DeviceState &GaussianSplatRenderer::get_device_state() const {
    static DeviceState fallback;
    ERR_FAIL_NULL_V(device_orchestrator, fallback);
    return device_orchestrator->get_device_state();
}

GaussianSplatRenderer::PipelineState &GaussianSplatRenderer::get_pipeline_state() {
    static PipelineState fallback;
    ERR_FAIL_NULL_V(resource_orchestrator, fallback);
    return resource_orchestrator->get_pipeline_state();
}

const GaussianSplatRenderer::PipelineState &GaussianSplatRenderer::get_pipeline_state() const {
    static PipelineState fallback;
    ERR_FAIL_NULL_V(resource_orchestrator, fallback);
    return resource_orchestrator->get_pipeline_state();
}

GaussianSplatRenderer::PerformanceSettings &GaussianSplatRenderer::get_performance_settings() {
    static PerformanceSettings fallback;
    ERR_FAIL_NULL_V(quality_orchestrator, fallback);
    return quality_orchestrator->get_performance_settings();
}

const GaussianSplatRenderer::PerformanceSettings &GaussianSplatRenderer::get_performance_settings() const {
    static PerformanceSettings fallback;
    ERR_FAIL_NULL_V(quality_orchestrator, fallback);
    return quality_orchestrator->get_performance_settings();
}

GaussianSplatRenderer::CullingConfig &GaussianSplatRenderer::get_culling_config() {
    static CullingConfig fallback;
    ERR_FAIL_NULL_V(config_orchestrator, fallback);
    return config_orchestrator->get_culling_config();
}

const GaussianSplatRenderer::CullingConfig &GaussianSplatRenderer::get_culling_config() const {
    static CullingConfig fallback;
    ERR_FAIL_NULL_V(config_orchestrator, fallback);
    return config_orchestrator->get_culling_config();
}

GaussianSplatRenderer::PainterlyConfig &GaussianSplatRenderer::get_painterly_config() {
    static PainterlyConfig fallback;
    ERR_FAIL_NULL_V(config_orchestrator, fallback);
    return config_orchestrator->get_painterly_config();
}

const GaussianSplatRenderer::PainterlyConfig &GaussianSplatRenderer::get_painterly_config() const {
    static PainterlyConfig fallback;
    ERR_FAIL_NULL_V(config_orchestrator, fallback);
    return config_orchestrator->get_painterly_config();
}

String GaussianSplatRenderer::get_painterly_refusal_reason() const {
    return get_painterly_config().enabled ? String(GaussianSplatting::PAINTERLY_REFUSAL_REASON) : String();
}

uint64_t GaussianSplatRenderer::get_painterly_refused_frames() const {
    ERR_FAIL_NULL_V(config_orchestrator, 0);
    return config_orchestrator->get_painterly_refusal_state().refused_frames.load(std::memory_order_acquire);
}

void GaussianSplatRenderer::record_painterly_refused_frame() {
    ERR_FAIL_NULL(config_orchestrator);
    config_orchestrator->get_painterly_refusal_state().refused_frames.fetch_add(1, std::memory_order_acq_rel);
    config_orchestrator->warn_painterly_refused_once("a raster pass requested painterly");
}

GaussianSplatRenderer::InteractiveStateConfig &GaussianSplatRenderer::get_interactive_state_config() {
    static InteractiveStateConfig fallback;
    ERR_FAIL_NULL_V(config_orchestrator, fallback);
    return config_orchestrator->get_interactive_state();
}

const GaussianSplatRenderer::InteractiveStateConfig &GaussianSplatRenderer::get_interactive_state_config() const {
    static InteractiveStateConfig fallback;
    ERR_FAIL_NULL_V(config_orchestrator, fallback);
    return config_orchestrator->get_interactive_state();
}

GaussianSplatRenderer::SortingState &GaussianSplatRenderer::get_sorting_state() {
    static SortingState fallback;
    ERR_FAIL_NULL_V(sorting_orchestrator, fallback);
    return sorting_orchestrator->access_sorting_state_mutable();
}

const GaussianSplatRenderer::SortingState &GaussianSplatRenderer::get_sorting_state() const {
    static const SortingState fallback;
    ERR_FAIL_NULL_V(sorting_orchestrator, fallback);
    return sorting_orchestrator->get_sorting_state();
}

GaussianSplatRenderer::StreamingState &GaussianSplatRenderer::get_streaming_state() {
    static StreamingState fallback;
    ERR_FAIL_NULL_V(data_orchestrator, fallback);
    return data_orchestrator->access_streaming_state_mutable();
}

const GaussianSplatRenderer::StreamingState &GaussianSplatRenderer::get_streaming_state() const {
    static StreamingState fallback;
    ERR_FAIL_NULL_V(data_orchestrator, fallback);
    return data_orchestrator->get_streaming_state();
}

GaussianSplatRenderer::ResourceState &GaussianSplatRenderer::get_resource_state() {
    static ResourceState fallback;
    ERR_FAIL_NULL_V(resource_orchestrator, fallback);
    return resource_orchestrator->get_resource_state();
}

const GaussianSplatRenderer::ResourceState &GaussianSplatRenderer::get_resource_state() const {
    static ResourceState fallback;
    ERR_FAIL_NULL_V(resource_orchestrator, fallback);
    return resource_orchestrator->get_resource_state();
}

bool GaussianSplatRenderer::get_submission_residency_hint(int32_t *r_hint, String *r_source) const {
    ERR_FAIL_NULL_V(r_hint, false);

    if (world_submission_contract_active && world_submission_has_residency_hint) {
        *r_hint = world_submission_residency_hint;
        if (r_source) {
            *r_source = "world_submission";
        }
        return true;
    }

    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (director == nullptr) {
        if (r_source) {
            *r_source = "director_unavailable";
        }
        return false;
    }

    return director->get_submission_residency_hint_for_renderer(this, r_hint, r_source);
}

bool GaussianSplatRenderer::should_prefer_resident_backend(int p_requested_route_policy, String *r_reason) const {
    if (r_reason) {
        *r_reason = "requested_streaming_policy";
    }

    if (p_requested_route_policy == gs::settings::GS_ROUTE_RESIDENT) {
        if (r_reason) {
            *r_reason = "requested_resident_policy";
        }
        return true;
    }

    int32_t submission_hint = GaussianSplatSceneDirector::SUBMISSION_RESIDENCY_HINT_RESIDENT;
    String submission_hint_source;
    if (!get_submission_residency_hint(&submission_hint, &submission_hint_source)) {
        return false;
    }

    if (submission_hint == GaussianSplatSceneDirector::SUBMISSION_RESIDENCY_HINT_RESIDENT) {
        if (r_reason) {
            *r_reason = submission_hint_source.is_empty()
                    ? String("submission_hint_resident")
                    : vformat("submission_hint_resident:%s", submission_hint_source);
        }
        return true;
    }

    if (r_reason) {
        *r_reason = submission_hint_source.is_empty()
                ? String("submission_hint_streaming")
                : vformat("submission_hint_streaming:%s", submission_hint_source);
    }
    return false;
}

void GaussianSplatRenderer::_set_route_policy_diagnostics(int p_requested_route_policy, const char *p_policy_source) {
    if (!debug_state_orchestrator) {
        return;
    }
    DebugState &debug_state = get_debug_state();
    debug_state.requested_route_policy = gs::settings::get_streaming_route_policy_token(p_requested_route_policy);
    debug_state.requested_route_policy_source = p_policy_source ? String(p_policy_source) : String("default_fallback");
}

void GaussianSplatRenderer::_set_instance_backend_diagnostics(InstanceBackendPolicy p_backend_policy,
        const String &p_reason, bool p_contract_ready, const String &p_contract_shape) {
    if (!debug_state_orchestrator) {
        return;
    }
    DebugState &debug_state = get_debug_state();
    debug_state.instance_backend_policy = instance_backend_policy_to_string(p_backend_policy);
    debug_state.backend_selection_reason = p_reason;
    debug_state.instance_contract_shape = p_contract_shape;
    debug_state.instance_contract_ready = p_contract_ready;
}

bool GaussianSplatRenderer::_publish_resident_direct_data_contract(String *r_reason) {
    return ResidentInstanceContractPublisher::publish_resident_direct_data_contract(this, r_reason);
}

void GaussianSplatRenderer::publish_instance_pipeline_contract(const InstancePipelineBuffers &p_buffers,
        const PublishedInstanceAssetRemap &p_remap, InstanceBackendPolicy p_backend_policy,
        uint64_t p_source_generation, const String &p_contract_shape) {
    if (instance_pipeline_buffers_valid &&
            instance_backend_policy == InstanceBackendPolicy::RESIDENT &&
            p_backend_policy != InstanceBackendPolicy::RESIDENT) {
        _release_resident_contract_buffers();
    }

    instance_pipeline_buffers = p_buffers;
    if (get_region_override_buffer().is_valid()) {
        instance_pipeline_buffers.region_override_buffer = get_region_override_buffer();
    }
    instance_asset_remap = p_remap;
    instance_backend_policy = p_backend_policy;
    instance_contract_shape = p_contract_shape;
    instance_contract_source_generation = p_source_generation;

    StreamingState &streaming_state = get_streaming_state();
    if (instance_pipeline_buffers.atlas_gaussian_count == 0 &&
            streaming_state.shared_dynamic_asset_handle.is_valid()) {
        instance_pipeline_buffers.atlas_gaussian_count = streaming_state.shared_dynamic_asset_handle.gaussian_count;
    }
    if (instance_pipeline_buffers.atlas_gaussian_count == 0 &&
            instance_pipeline_buffers.max_visible_splats > 0) {
        instance_pipeline_buffers.atlas_gaussian_count = instance_pipeline_buffers.max_visible_splats;
        WARN_PRINT_ONCE("[GaussianSplatRenderer] atlas_gaussian_count missing; using max_visible_splats as bounds.");
    }
    instance_pipeline_buffers_valid = true;
}

void GaussianSplatRenderer::set_instance_pipeline_buffers(const InstancePipelineBuffers &p_buffers) {
    publish_instance_pipeline_contract(p_buffers, instance_asset_remap, instance_backend_policy,
            instance_contract_source_generation, instance_contract_shape);
}

void GaussianSplatRenderer::clear_instance_pipeline_buffers() {
    _release_resident_contract_buffers();
    instance_pipeline_buffers = InstancePipelineBuffers();
    instance_asset_remap.clear();
    instance_pipeline_buffers_valid = false;
    instance_backend_policy = InstanceBackendPolicy::NONE;
    instance_contract_shape = "none";
    instance_contract_source_generation = 0;
}

void GaussianSplatRenderer::publish_route_skip_stage_metrics(const String &p_route_uid,
        InstanceBackendPolicy p_backend_policy, const String &p_cull_route_reason,
        const String &p_cull_stage_reason, RenderFallbackReason p_fallback_reason) {
    get_debug_state().route_uid = p_route_uid;
    get_performance_state().metrics.cull_route_uid = p_route_uid;
    get_performance_state().metrics.cull_route_reason = p_cull_route_reason;
    get_performance_state().metrics.raster_path = "skipped";
    get_frame_state().visible_splat_count.store(0, std::memory_order_release);
    get_frame_state().visible_splat_count_source_frame = get_frame_state().frame_counter;
    get_frame_state().render_time_ms = 0.0f;
    get_frame_state().sort_time_ms = 0.0f;
    get_sorting_state().sorted_splat_count = 0;

    const String cull_stage_reason = p_cull_stage_reason.is_empty()
            ? String("Cull skipped: route not ready")
            : p_cull_stage_reason;
    const String sort_stage_reason = p_cull_stage_reason.is_empty()
            ? String("Sort skipped: route not ready")
            : vformat("Sort skipped: %s", p_cull_stage_reason);
    StageMetrics metrics = RenderPipelineStages::make_route_skip_metrics(p_route_uid,
            instance_backend_policy_to_string(p_backend_policy), cull_stage_reason, sort_stage_reason,
            p_fallback_reason);
    if (debug_state_orchestrator) {
        debug_state_orchestrator->store_stage_metrics(metrics);
    } else {
        get_debug_state().last_stage_metrics = metrics;
        get_debug_state().last_stage_metrics_valid = true;
    }
    // A skipped frame's stage results replace the last drawn frame's in the stats snapshot (PR-11a-3b-2).
    if (diagnostics_orchestrator) {
        diagnostics_orchestrator->overlay_skipped_frame_stage_results();
    }
}

bool GaussianSplatRenderer::update_instance_buffer(LocalVector<InstanceDataGPU> &p_instances, const PublishedInstanceAssetRemap &p_remap,
        const LocalVector<uint64_t> *p_submission_asset_ids) {
    if (!_ensure_rendering_device("update_instance_buffer")) {
        return false;
    }

    if (!prepare_region_override_rows(p_instances)) { return false; }
    const uint32_t instance_count = p_instances.size();
    if (instance_count == 0) {
        instance_pipeline_buffers.instance_count = 0;
        return true;
    }

    if (!p_remap.valid) {
        WARN_PRINT_ONCE("[GaussianSplatRenderer] Instance buffer upload skipped; published asset remap unavailable.");
        instance_pipeline_buffers.instance_count = 0;
        return false;
    }

    // The GPU InstanceDataGPU::ids[0] field is only 32 bits, so it cannot carry the
    // full 64-bit host submission identity once ObjectIDs differ above the low 32 bits.
    // Prefer the parallel 64-bit submission-id array (collision-free key into the
    // published remap); fall back to the truncated ids[0] tag only when the caller has
    // no 64-bit identities to supply (e.g. legacy/test callers with small ids).
    const bool use_wide_keys = p_submission_asset_ids != nullptr &&
            p_submission_asset_ids->size() == instance_count;
    if (p_submission_asset_ids != nullptr && p_submission_asset_ids->size() != instance_count) {
        WARN_PRINT_ONCE(vformat("[GaussianSplatRenderer] submission_asset_ids size (%u) != instance count (%u); "
                                "falling back to 32-bit ids[0] keys.",
                p_submission_asset_ids->size(), instance_count));
    }

    const uint32_t published_generation = p_remap.generation == 0
            ? 1u
            : uint32_t(p_remap.generation & uint64_t(UINT32_MAX));
    for (uint32_t i = 0; i < instance_count; i++) {
        const uint64_t incoming_asset_id = use_wide_keys
                ? (*p_submission_asset_ids)[i]
                : uint64_t(p_instances[i].ids[0]);
        uint32_t dense_id = 0u;
        if (const uint32_t *mapped_dense_id = p_remap.asset_to_dense_id.getptr(incoming_asset_id)) {
            dense_id = *mapped_dense_id;
        } else {
            WARN_PRINT_ONCE(vformat("[GaussianSplatRenderer] Instance asset_id %s is not published; using primary resident asset.",
                    String::num_uint64(incoming_asset_id)));
        }
        p_instances[i].ids[0] = dense_id;
        p_instances[i].placement_pad[1] = published_generation;
    }

    RenderingDevice *rd = get_device_state().rd;
    if (!rd) {
        WARN_PRINT_ONCE("[GaussianSplatRenderer] Instance buffer upload skipped; rendering device not available.");
        instance_pipeline_buffers.instance_count = 0;
        return false;
    }

    ResourceState &resource_state = get_resource_state();
    if (!resource_state.instance_buffer.is_valid() || resource_state.instance_buffer_capacity < instance_count) {
        const uint32_t new_capacity = next_power_of_2(MAX(instance_count, (uint32_t)1));
        const uint64_t buffer_size = static_cast<uint64_t>(new_capacity) * sizeof(InstanceDataGPU);
        if (resource_state.instance_buffer.is_valid()) {
            _free_owned_resource(rd, resource_state.instance_buffer);
        }
        resource_state.instance_buffer = rd->storage_buffer_create(buffer_size);
        if (!resource_state.instance_buffer.is_valid()) {
            resource_state.instance_buffer_capacity = 0;
            WARN_PRINT_ONCE("[GaussianSplatRenderer] Failed to allocate instance buffer.");
            instance_pipeline_buffers.instance_count = 0;
            return false;
        }
        rd->set_resource_name(resource_state.instance_buffer, "GS_InstanceBuffer");
        track_resource_owner(resource_state.instance_buffer, rd);
        resource_state.instance_buffer_capacity = new_capacity;
    }

    const uint64_t upload_size = static_cast<uint64_t>(instance_count) * sizeof(InstanceDataGPU);
    rd->buffer_update(resource_state.instance_buffer, 0, upload_size, p_instances.ptr());
    instance_pipeline_buffers.instance_buffer = resource_state.instance_buffer;
    instance_pipeline_buffers.instance_count = instance_count;

    return true;
}

bool GaussianSplatRenderer::update_instance_grading_buffer(const LocalVector<InstanceGradingGPU> &p_gradings) {
    // Sibling SSBO to instance_buffer. Must always resolve to a valid RID — the shader
    // binds it unconditionally at binding 20. When the caller passes zero rows (e.g.
    // transient empty world) we still allocate a 1-row buffer and write a neutral default
    // so the shader's indexed read is well-defined.
    if (!_ensure_rendering_device("update_instance_grading_buffer")) {
        return false;
    }

    RenderingDevice *rd = get_device_state().rd;
    if (!rd) {
        WARN_PRINT_ONCE("[GaussianSplatRenderer] Grading buffer upload skipped; rendering device not available.");
        return false;
    }

    ResourceState &resource_state = get_resource_state();

    const uint32_t row_count = MAX(p_gradings.size(), (uint32_t)1);
    if (!resource_state.instance_grading_buffer.is_valid() || resource_state.instance_grading_buffer_capacity < row_count) {
        const uint32_t new_capacity = next_power_of_2(row_count);
        const uint64_t buffer_size = static_cast<uint64_t>(new_capacity) * sizeof(InstanceGradingGPU);
        if (resource_state.instance_grading_buffer.is_valid()) {
            _free_owned_resource(rd, resource_state.instance_grading_buffer);
        }
        resource_state.instance_grading_buffer = rd->storage_buffer_create(buffer_size);
        if (!resource_state.instance_grading_buffer.is_valid()) {
            resource_state.instance_grading_buffer_capacity = 0;
            WARN_PRINT_ONCE("[GaussianSplatRenderer] Failed to allocate instance grading buffer.");
            return false;
        }
        rd->set_resource_name(resource_state.instance_grading_buffer, "GS_InstanceGradingBuffer");
        track_resource_owner(resource_state.instance_grading_buffer, rd);
        resource_state.instance_grading_buffer_capacity = new_capacity;
    }

    if (p_gradings.is_empty()) {
        // Write a single neutral row so shader indexing is always valid.
        InstanceGradingGPU neutral = {};
        neutral.primary[2] = 1.0f; // contrast = 1
        neutral.primary[3] = 1.0f; // saturation = 1
        rd->buffer_update(resource_state.instance_grading_buffer, 0, sizeof(InstanceGradingGPU), &neutral);
    } else {
        const uint64_t upload_size = static_cast<uint64_t>(p_gradings.size()) * sizeof(InstanceGradingGPU);
        rd->buffer_update(resource_state.instance_grading_buffer, 0, upload_size, p_gradings.ptr());
    }

    instance_pipeline_buffers.instance_grading_buffer = resource_state.instance_grading_buffer;
    return true;
}

GaussianSplatRenderer::DebugConfig &GaussianSplatRenderer::get_debug_config() {
    return debug_state_orchestrator->get_config();
}

const GaussianSplatRenderer::DebugConfig &GaussianSplatRenderer::get_debug_config() const {
    return debug_state_orchestrator->get_config();
}

GaussianSplatRenderer::DebugState &GaussianSplatRenderer::get_debug_state() {
    return debug_state_orchestrator->get_state();
}

const GaussianSplatRenderer::DebugState &GaussianSplatRenderer::get_debug_state() const {
    return debug_state_orchestrator->get_state();
}

#ifdef TESTS_ENABLED
void GaussianSplatRenderer::_test_dispatch_noop_callback(uint64_t p_request_id) {
    (void)p_request_id;
}

void GaussianSplatRenderer::test_force_disable_streaming() {
    StreamingState &streaming_state = get_streaming_state();
    streaming_state.use_streamed_data = false;
    streaming_state.streaming_gpu_splat_count = 0;
    streaming_state.streaming_gpu_total_capacity = 0;
    streaming_state.streamed_indices_generation = 0;
    streaming_state.streamed_indices_are_local = false;
    streaming_state.cached_streamed_indices_valid = false;
    get_sorting_state().sorted_splat_count = 0;
    if (streaming_state.current_streaming_system.is_valid()) {
        streaming_state.current_streaming_system->end_frame();
        streaming_state.current_streaming_system.unref();
    }
    streaming_state.cached_streamed_gaussians.clear();
    streaming_state.cached_streamed_indices.clear();
    streaming_state.cached_streamed_source_indices.clear();
    streaming_state.cached_streamed_sh_limits.clear();
    streaming_state.cached_streamed_index_lookup.clear();
    streaming_state.current_stream_gpu_buffer = RID();
    if (streaming_state.memory_stream.is_valid()) {
        streaming_state.memory_stream->shutdown();
    }
}

void GaussianSplatRenderer::test_release_current_streaming_system() {
    StreamingState &streaming_state = get_streaming_state();
    if (streaming_state.current_streaming_system.is_valid()) {
        streaming_state.current_streaming_system->end_frame();
        streaming_state.current_streaming_system.unref();
    }
}

bool GaussianSplatRenderer::test_has_current_streaming_system() const {
    return get_streaming_state().current_streaming_system.is_valid();
}

bool GaussianSplatRenderer::test_has_output_compositor() const {
    return get_subsystem_state().output_compositor.is_valid();
}

RID GaussianSplatRenderer::test_get_cached_render_depth() const {
    const Ref<OutputCompositor> output_compositor = get_subsystem_state().output_compositor;
    return output_compositor.is_valid() ? output_compositor->get_cached_render_depth() : RID();
}

uint32_t GaussianSplatRenderer::test_get_output_blit_variant_count() const {
    const Ref<OutputCompositor> output_compositor = get_subsystem_state().output_compositor;
    return output_compositor.is_valid() ? output_compositor->get_blit_variant_count() : 0;
}

void GaussianSplatRenderer::test_clear_output_viewport_blit_resources() {
    const Ref<OutputCompositor> output_compositor = get_subsystem_state().output_compositor;
    if (output_compositor.is_valid()) {
        output_compositor->clear_viewport_blit_resources();
    }
}

void GaussianSplatRenderer::test_reset_output_viewport_copy_state() {
    const Ref<OutputCompositor> output_compositor = get_subsystem_state().output_compositor;
    if (output_compositor.is_valid()) {
        output_compositor->test_reset_last_viewport_copy_state();
    }
}

void GaussianSplatRenderer::test_integrate_final_output(RenderDataRD *p_render_data, RenderSceneBuffersRD *p_render_buffers,
        const RID &p_final_output, RID &r_render_target, const Size2i &p_viewport_size,
        bool p_defer_commit, const RID &p_cached_depth) {
    const Ref<OutputCompositor> output_compositor = get_subsystem_state().output_compositor;
    if (output_compositor.is_valid()) {
        output_compositor->integrate_final_output(this, p_render_data, p_render_buffers, p_final_output,
                r_render_target, p_viewport_size, p_defer_commit, p_cached_depth);
    }
}

void GaussianSplatRenderer::test_set_test_splats(const Vector<Vector3> &p_positions, const Vector<Vector3> &p_scales) {
    const int count = p_positions.size();
    get_test_data_state().positions.resize(count);
    get_test_data_state().colors.resize(count);
    get_test_data_state().scales.resize(count);

    const int scale_count = p_scales.size();
    for (int i = 0; i < count; i++) {
        get_test_data_state().positions[i] = p_positions[i];
        get_test_data_state().colors[i] = Color(1.0f, 1.0f, 1.0f, 1.0f);
        if (i < scale_count) {
            get_test_data_state().scales[i] = p_scales[i];
        } else {
            get_test_data_state().scales[i] = Vector3(1.0f, 1.0f, 1.0f);
        }
    }

    get_test_data_state().content_generation++;
}

int GaussianSplatRenderer::test_cull_visible_count(const Transform3D &p_world_to_camera_transform,
        const Projection &p_projection, const Size2i &p_viewport_size) {
    get_scene_state().gaussian_data.unref();
    get_subsystem_state().gpu_culler->get_config().last_cull_viewport_size = p_viewport_size;
    Transform3D view_transform = p_world_to_camera_transform.affine_inverse();
    CullStageOutput output = _cull_for_view(view_transform, p_projection, p_viewport_size);
    return static_cast<int>(output.visible_count);
}

void GaussianSplatRenderer::test_finalize_frame_metrics() {
    if (diagnostics_orchestrator) {
        diagnostics_orchestrator->finalize_frame_metrics(OS::get_singleton()->get_ticks_usec());
    }
}

GaussianSplatRenderer::SortStageSummary GaussianSplatRenderer::test_sort_for_view(
        const Transform3D &p_world_to_camera_transform, IndexDomain p_input_domain) {
    return sort_gaussians_for_view(p_world_to_camera_transform, p_input_domain);
}

void GaussianSplatRenderer::test_disable_gpu_culler() {
    // Releasing the owning Ref destroys the GPUCuller, but four orchestrators cached RAW
    // pointers into it at construction time (see initialize(): quality/sorting/output
    // .gpu_culler and data .culling_config = &gpu_culler->get_config()). Left alone those
    // dangle while staying non-null, so every `if (!gpu_culler)` unavailable-cascade guard
    // is bypassed and the freed object is dereferenced instead -- the 0xC0000005 this hook
    // produced under a real RenderingServer. Clear the caches FIRST, then drop the Ref, so
    // the hook models a genuinely unavailable culler. (#694)
    if (quality_orchestrator) {
        quality_orchestrator->test_clear_gpu_culler();
    }
    if (sorting_orchestrator) {
        sorting_orchestrator->test_clear_gpu_culler();
    }
    if (output_orchestrator) {
        output_orchestrator->test_clear_gpu_culler();
    }
    if (data_orchestrator) {
        data_orchestrator->test_clear_culling_config();
    }
    subsystem_state.gpu_culler.unref();
}

void GaussianSplatRenderer::test_disable_rasterizer() {
    if (tile_renderer_state.renderer.is_valid()) {
        tile_renderer_state.renderer->cleanup();
    }
    tile_renderer_state.renderer.unref();
    tile_renderer_state.init_failed = true;
    subsystem_state.rasterizer.unref();
}

void GaussianSplatRenderer::test_set_render_thread_dispatch_timeout_usec(uint64_t p_timeout_usec) {
    if (render_thread_dispatcher) {
        render_thread_dispatcher->set_timeout_usec(p_timeout_usec);
    }
}

uint64_t GaussianSplatRenderer::test_get_render_thread_dispatch_timeout_usec() const {
    return render_thread_dispatcher ? render_thread_dispatcher->get_timeout_usec() : 0;
}

bool GaussianSplatRenderer::test_dispatch_call_on_render_thread_blocking_without_completion() {
    return _dispatch_call_on_render_thread_blocking(callable_mp(this, &GaussianSplatRenderer::_test_dispatch_noop_callback));
}

bool GaussianSplatRenderer::test_dispatch_call_on_render_thread_blocking_with_completion() {
    return _dispatch_call_on_render_thread_blocking(callable_mp(this, &GaussianSplatRenderer::_notify_render_thread_dispatch_completed));
}

bool GaussianSplatRenderer::test_is_render_thread_dispatch_path_active() const {
    return render_thread_dispatcher && render_thread_dispatcher->is_render_thread_dispatch_path_active();
}

void GaussianSplatRenderer::test_notify_render_thread_dispatch_completed(uint64_t p_request_id) {
    _notify_render_thread_dispatch_completed(p_request_id);
}

uint64_t GaussianSplatRenderer::test_get_render_thread_dispatch_completed_request_id() const {
    return render_thread_dispatcher ? render_thread_dispatcher->get_completed_request_id() : 0;
}

std::unique_ptr<IRenderThreadDispatcher> GaussianSplatRenderer::test_swap_render_thread_dispatcher(
        std::unique_ptr<IRenderThreadDispatcher> p_dispatcher) {
    std::unique_ptr<IRenderThreadDispatcher> previous = std::move(render_thread_dispatcher);
    render_thread_dispatcher = std::move(p_dispatcher);
    return previous;
}
#endif


bool GaussianSplatRenderer::sync_region_overrides() {
    auto &state = get_resource_state();
    // Freeze the table with the row snapshot through all shadow cascades and colour.
    const uint64_t frame = gs_live_rasterizer() ? gs_live_rasterizer()->get_frame_number() : UINT64_MAX;
    if (frame != UINT64_MAX && frame == state.region_override_server_frame && state.region_override_buffer.get().is_valid()) { return true; }
    LocalVector<GaussianSplatSceneDirector::RegionOverrideSource> sources;
    if (auto *director = GaussianSplatSceneDirector::get_singleton()) { director->collect_region_overrides(this, sources); }
    LocalVector<RegionOverrideGPU> entries;
    HashMap<uint64_t, uint64_t> segments;
    HashMap<uint64_t, uint64_t> digests;
    for (const auto &source : sources) {
        LocalVector<RegionOverrideGPU> segment;
        source.state->snapshot(segment); // Float snapshots packed at this upload boundary.
        if (uint64_t(entries.size()) + segment.size() > UINT32_MAX / sizeof(RegionOverrideGPU)) { return false; }
        segments[source.placement] = uint64_t(entries.size()) | (uint64_t(segment.size()) << 32);
        digests[source.placement] = gs_shadow_refresh::hash_bytes(gs_shadow_refresh::HASH_SEED, segment.ptr(), uint64_t(segment.size()) * sizeof(RegionOverrideGPU));
        for (const auto &entry : segment) { entries.push_back(entry); }
    }
    if (entries.is_empty()) { entries.push_back(GSRegionOverrideBuffer::neutral()); }
    // Called outside draw/compute lists, before shadow recording and before sort-cache reuse.
    if (!state.region_override_buffer.update(get_device_state().rd, entries)) { return false; }
    state.region_override_segments = segments;
    state.region_override_digests = digests;
    state.region_override_server_frame = frame;
    instance_pipeline_buffers.region_override_buffer = state.region_override_buffer.get();
    return true;
}

bool GaussianSplatRenderer::prepare_region_override_rows(LocalVector<InstanceDataGPU> &p_rows) {
    if (!sync_region_overrides()) { return false; }
    const auto &segments = get_resource_state().region_override_segments;
    for (auto &row : p_rows) {
        const uint64_t placement = uint64_t(row.placement_key[0]) | (uint64_t(row.placement_key[1]) << 32);
        const uint64_t *segment = segments.getptr(placement);
        row.lod[1] = segment ? uint32_t(*segment) : UINT32_MAX;
        row.placement_pad[0] = segment ? uint32_t(*segment >> 32) : 0;
#ifdef TESTS_ENABLED
        row.ids[1] &= ~(GS_INSTANCE_TEST_OVERRIDE_BY_ADDRESS | GS_INSTANCE_TEST_HIDE_ONLY_IN_RASTER);
        if (GSSplatIdentityTestControl::override_by_address.load()) { row.ids[1] |= GS_INSTANCE_TEST_OVERRIDE_BY_ADDRESS; }
        if (GSSplatIdentityTestControl::hide_only_in_raster.load()) { row.ids[1] |= GS_INSTANCE_TEST_HIDE_ONLY_IN_RASTER; }
#endif
    }
    return true;
}
