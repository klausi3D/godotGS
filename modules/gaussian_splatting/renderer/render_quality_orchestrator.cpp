#include "render_quality_orchestrator.h"

#include "../interfaces/gpu_sorting_pipeline.h"
#include "../interfaces/gs_raster_thresholds.h"
#include "../logger/gs_logger.h"
#include "core/error/error_macros.h"
#include "core/math/math_defs.h"
#include "core/math/math_funcs.h"
#include "core/object/callable_method_pointer.h"
#include "core/string/ustring.h"
#include "core/templates/hash_map.h"
#include "servers/rendering_server.h"
#include "render_debug_state_orchestrator.h"

namespace {

struct FidelityOverrideSnapshot {
	bool lod_enabled = true;
	bool opacity_aware_culling = true;
	float visibility_threshold = gs::RASTER_ALPHA_THRESHOLD;
	// Override flags must be captured/restored too (#167): while the fidelity
	// override is active we pin them so GPUCuller::update_culling_settings() does
	// not reload opacity_aware_culling / visibility_threshold from the project-wide
	// global each cull and undo the forced full-fidelity values.
	bool opacity_aware_culling_override = false;
	bool visibility_threshold_override = false;
	bool distance_cull_enabled = true;
	float distance_cull_start = 30.0f;
	float distance_cull_max_rate = 0.5f;
	float importance_threshold = 0.0f;
	float importance_baseline = 0.0f;
	float tiny_radius = 0.0f;
	float tiny_baseline = 0.0f;
	bool valid = false;
};

static HashMap<uint64_t, FidelityOverrideSnapshot> g_fidelity_override_snapshots;

static void _apply_source_fidelity_overrides(uint64_t p_renderer_key, GPUCuller *p_gpu_culler, bool p_enable) {
	if (!p_gpu_culler) {
		return;
	}

	GPUCuller::CullingConfig &config = p_gpu_culler->get_config();
	GPUCuller::CullingState &state = p_gpu_culler->get_state();

	if (p_enable) {
		FidelityOverrideSnapshot *existing = g_fidelity_override_snapshots.getptr(p_renderer_key);
		if (!existing) {
			FidelityOverrideSnapshot snapshot;
			snapshot.lod_enabled = config.lod_enabled;
			snapshot.opacity_aware_culling = config.opacity_aware_culling;
			snapshot.visibility_threshold = config.visibility_threshold;
			snapshot.opacity_aware_culling_override = config.opacity_aware_culling_override;
			snapshot.visibility_threshold_override = config.visibility_threshold_override;
			snapshot.distance_cull_enabled = config.distance_cull_enabled;
			snapshot.distance_cull_start = config.distance_cull_start;
			snapshot.distance_cull_max_rate = config.distance_cull_max_rate;
			snapshot.importance_threshold = config.importance_cull_threshold;
			snapshot.importance_baseline = config.importance_cull_baseline;
			snapshot.tiny_radius = state.tiny_splat_screen_radius_px;
			snapshot.tiny_baseline = state.tiny_splat_screen_radius_baseline;
			snapshot.valid = true;
			g_fidelity_override_snapshots.insert(p_renderer_key, snapshot);
		}

		config.lod_enabled = false;
		config.lod_cache_dirty = true;
		config.importance_cull_threshold = 0.0f;
		config.importance_cull_baseline = 0.0f;
		config.opacity_aware_culling = false;
		config.visibility_threshold = 0.0f;
		// Pin against the project-wide global default while the override is active (#167).
		config.opacity_aware_culling_override = true;
		config.visibility_threshold_override = true;
		config.distance_cull_enabled = false;
		config.distance_cull_start = 0.0f;
		config.distance_cull_max_rate = 0.0f;
		config.cull_params_dirty = true;
		state.tiny_splat_screen_radius_px = 0.0f;
		state.tiny_splat_screen_radius_baseline = 0.0f;
		return;
	}

	FidelityOverrideSnapshot *snapshot = g_fidelity_override_snapshots.getptr(p_renderer_key);
	if (!snapshot || !snapshot->valid) {
		return;
	}

	config.lod_enabled = snapshot->lod_enabled;
	config.lod_cache_dirty = true;
	config.opacity_aware_culling = snapshot->opacity_aware_culling;
	config.visibility_threshold = snapshot->visibility_threshold;
	config.opacity_aware_culling_override = snapshot->opacity_aware_culling_override;
	config.visibility_threshold_override = snapshot->visibility_threshold_override;
	config.distance_cull_enabled = snapshot->distance_cull_enabled;
	config.distance_cull_start = snapshot->distance_cull_start;
	config.distance_cull_max_rate = snapshot->distance_cull_max_rate;
	config.importance_cull_threshold = snapshot->importance_threshold;
	config.importance_cull_baseline = snapshot->importance_baseline;
	config.cull_params_dirty = true;
	state.tiny_splat_screen_radius_px = snapshot->tiny_radius;
	state.tiny_splat_screen_radius_baseline = snapshot->tiny_baseline;
	g_fidelity_override_snapshots.erase(p_renderer_key);
}

} // namespace

RenderQualityOrchestrator::RenderQualityOrchestrator(const Dependencies &p_dependencies) :
		renderer(p_dependencies.renderer),
		gpu_culler(p_dependencies.gpu_culler),
		test_data_state(p_dependencies.test_data_state),
		runtime_ports(p_dependencies.runtime_ports) {
	ERR_FAIL_NULL(renderer);
	ERR_FAIL_NULL(gpu_culler);
	ERR_FAIL_NULL(test_data_state);
	ERR_FAIL_COND_MSG(!runtime_ports.refresh_gpu_sorter, "RenderQualityOrchestrator requires a GPU sorter refresh callback.");
	ERR_FAIL_COND_MSG(!runtime_ports.track_resource_owner, "RenderQualityOrchestrator requires a resource-owner tracking callback.");
	ERR_FAIL_COND_MSG(!runtime_ports.get_streaming_state_mut, "RenderQualityOrchestrator requires mutable streaming-state access.");
	ERR_FAIL_COND_MSG(!runtime_ports.get_streaming_state_view, "RenderQualityOrchestrator requires const streaming-state access.");
}

void RenderQualityOrchestrator::set_lod_enabled(bool p_enabled) {
	if (gpu_culler->get_config().lod_enabled == p_enabled) {
		return;
	}
	gpu_culler->get_config().lod_enabled = p_enabled;
	gpu_culler->invalidate_lod_cache();
	renderer->clear_max_splats_refusal_latch(); // Final review M-B: the other mode, other cuts (every writer, presets too).
}

void RenderQualityOrchestrator::set_lod_bias(float p_bias) {
	// Intentionally WIDER than the scene-facing node range
	// [gs::GS_LOD_BIAS_MIN, gs::GS_LOD_BIAS_MAX] = [0.1, 4.0]. This is the
	// low-level renderer API; node values arrive already clamped to the
	// narrower range, so this permissive superset never narrows a node value —
	// it only gives programmatic/preset callers a wider span. Keep [0.01, 8.0].
	float clamped = CLAMP(p_bias, 0.01f, 8.0f);
	if (!Math::is_equal_approx(gpu_culler->get_config().lod_bias, clamped)) {
		gpu_culler->get_config().lod_bias = clamped;
	}
	gpu_culler->get_config().lod_bias_override = true;
	gpu_culler->invalidate_lod_cache();
}

void RenderQualityOrchestrator::set_lod_min_screen_size(float p_pixels) {
	float clamped = CLAMP(p_pixels, 0.0f, 128.0f);
	if (!Math::is_equal_approx(gpu_culler->get_config().lod_min_screen_size, clamped)) {
		gpu_culler->get_config().lod_min_screen_size = clamped;
	}
	gpu_culler->get_config().lod_min_screen_size_override = true;
	gpu_culler->invalidate_lod_cache();
}

void RenderQualityOrchestrator::set_lod_max_distance(float p_distance) {
	float clamped = CLAMP(p_distance, 0.0f, 10000.0f);
	if (!Math::is_equal_approx(gpu_culler->get_config().lod_max_distance, clamped)) {
		gpu_culler->get_config().lod_max_distance = clamped;
	}
	gpu_culler->get_config().lod_max_distance_override = true;
	gpu_culler->invalidate_lod_cache();
}

void RenderQualityOrchestrator::set_importance_cull_threshold(float p_threshold) {
	float clamped = MAX(0.0f, p_threshold);
	if (!Math::is_equal_approx(gpu_culler->get_config().importance_cull_threshold, clamped)) {
		gpu_culler->get_config().importance_cull_threshold = clamped;
		gpu_culler->get_config().importance_cull_baseline = clamped;
	}
	gpu_culler->get_config().importance_cull_override = true;
	gpu_culler->get_config().cull_params_dirty = true;
}

void RenderQualityOrchestrator::set_cull_radius_multiplier(float p_multiplier) {
	float clamped = CLAMP(p_multiplier, 0.5f, 16.0f);
	if (!Math::is_equal_approx(gpu_culler->get_config().cull_radius_multiplier, clamped)) {
		gpu_culler->get_config().cull_radius_multiplier = clamped;
	}
	gpu_culler->get_config().cull_params_dirty = true;

	GaussianSplatRenderer::StreamingState &streaming_state = (renderer->*runtime_ports.get_streaming_state_mut)();
	if (streaming_state.current_streaming_system.is_valid()) {
		streaming_state.current_streaming_system->set_chunk_radius_multiplier(
				p_multiplier * gpu_culler->get_config().cull_frustum_plane_slack);
	}
}

void RenderQualityOrchestrator::set_cull_frustum_plane_slack(float p_slack) {
	float clamped = CLAMP(p_slack, 1.0f, 8.0f);
	if (!Math::is_equal_approx(gpu_culler->get_config().cull_frustum_plane_slack, clamped)) {
		gpu_culler->get_config().cull_frustum_plane_slack = clamped;
	}
	gpu_culler->get_config().cull_params_dirty = true;

	GaussianSplatRenderer::StreamingState &streaming_state = (renderer->*runtime_ports.get_streaming_state_mut)();
	if (streaming_state.current_streaming_system.is_valid()) {
		streaming_state.current_streaming_system->set_chunk_radius_multiplier(
				gpu_culler->get_config().cull_radius_multiplier * p_slack);
	}
}

void RenderQualityOrchestrator::set_cull_near_tolerance(float p_tolerance) {
	float clamped = CLAMP(p_tolerance, 0.0f, 1.0f);
	if (!Math::is_equal_approx(gpu_culler->get_config().cull_near_tolerance, clamped)) {
		gpu_culler->get_config().cull_near_tolerance = clamped;
	}
	gpu_culler->get_config().cull_params_dirty = true;
}

void RenderQualityOrchestrator::set_cull_far_tolerance(float p_tolerance) {
	float clamped = CLAMP(p_tolerance, 0.0f, 1.0f);
	if (!Math::is_equal_approx(gpu_culler->get_config().cull_far_tolerance, clamped)) {
		gpu_culler->get_config().cull_far_tolerance = clamped;
	}
	gpu_culler->get_config().cull_params_dirty = true;
}

void RenderQualityOrchestrator::set_tiny_splat_screen_radius(float p_pixels) {
	float clamped = MAX(0.0f, p_pixels);
	if (!Math::is_equal_approx(gpu_culler->get_state().tiny_splat_screen_radius_px, clamped)) {
		gpu_culler->get_state().tiny_splat_screen_radius_px = clamped;
		gpu_culler->get_state().tiny_splat_screen_radius_baseline = clamped;
	}
	gpu_culler->get_config().cull_params_dirty = true;
}

void RenderQualityOrchestrator::set_opacity_aware_culling(bool p_enabled) {
	// Explicit per-renderer set wins over the project-wide global default (#167).
	// Mark the override even when the value is unchanged, so a value that happens
	// to equal the current one still pins the property against the global.
	gpu_culler->get_config().opacity_aware_culling_override = true;
	if (gpu_culler->get_config().opacity_aware_culling == p_enabled) {
		return;
	}
	gpu_culler->get_config().opacity_aware_culling = p_enabled;
	gpu_culler->get_config().cull_params_dirty = true;
}

void RenderQualityOrchestrator::set_visibility_threshold(float p_threshold) {
	// Keep the lower bound permissive for experiments, but the default now
	// matches GS_RASTER_ALPHA_THRESHOLD (1/255). Binning thresholds looser than
	// the raster alpha cutoff can drop splats that raster would still draw,
	// producing moving tile-boundary bands.
	float clamped = CLAMP(p_threshold, 0.0001f, 0.1f);
	// Explicit per-renderer set wins over the project-wide global default (#167).
	gpu_culler->get_config().visibility_threshold_override = true;
	if (!Math::is_equal_approx(gpu_culler->get_config().visibility_threshold, clamped)) {
		gpu_culler->get_config().visibility_threshold = clamped;
		gpu_culler->get_config().cull_params_dirty = true;
	}
}

void RenderQualityOrchestrator::set_distance_cull_enabled(bool p_enabled) {
	if (gpu_culler->get_config().distance_cull_enabled == p_enabled) {
		return;
	}
	gpu_culler->get_config().distance_cull_enabled = p_enabled;
}

void RenderQualityOrchestrator::set_distance_cull_start(float p_distance) {
	float clamped = MAX(p_distance, 0.0f);
	if (Math::is_equal_approx(gpu_culler->get_config().distance_cull_start, clamped)) {
		return;
	}
	gpu_culler->get_config().distance_cull_start = clamped;
}

void RenderQualityOrchestrator::set_distance_cull_max_rate(float p_rate) {
	float clamped = CLAMP(p_rate, 0.0f, 1.0f);
	if (Math::is_equal_approx(gpu_culler->get_config().distance_cull_max_rate, clamped)) {
		return;
	}
	gpu_culler->get_config().distance_cull_max_rate = clamped;
}

void RenderQualityOrchestrator::set_overflow_autotune_enabled(bool p_enabled) {
	// Explicit per-renderer set wins over the project-wide global default (#167).
	gpu_culler->get_state().overflow_autotune_override = true;
	if (gpu_culler->get_state().overflow_autotune_enabled == p_enabled) {
		return;
	}
	gpu_culler->get_state().overflow_autotune_enabled = p_enabled;
	if (!gpu_culler->get_state().overflow_autotune_enabled) {
		// Restore user baselines when disabling auto-tune.
		gpu_culler->get_config().importance_cull_threshold =
				gpu_culler->get_config().importance_cull_baseline;
		gpu_culler->get_state().tiny_splat_screen_radius_px =
				gpu_culler->get_state().tiny_splat_screen_radius_baseline;
	}
	gpu_culler->get_config().cull_params_dirty = true;
}

void RenderQualityOrchestrator::set_max_splats(int p_count) {
	ERR_FAIL_COND(p_count < 1);
	// #1876: only a contract has a limit for the sorter. With an HLOD world, the sorter may be larger than it although
	// max_splats stays the same.
	auto &resource_state = renderer->get_resource_state();
	const uint32_t sorter_limit = resource_state.hlod_budget_applying_contract ? resource_state.contract_sorter_limit : 0u;
	if (p_count == performance_settings.max_splats && (sorter_limit == 0 || sorter_limit == uint32_t(p_count))) {
		return;
	}
	// PR-11a-3c2 (plan section 2.2, K3/K5): checked before it is set. A value the world's coarsest cut cannot hold, or one
	// above the route's splat reserve whose sort does not fit next to the old one, is refused and the old value stays.
	// On the route, a value inside the reserve (or one the reserve grew for, next to the old sort) rebuilds nothing.
	String reason;
	switch (renderer->hlod_admit_max_splats(p_count, gpu_culler->get_config().lod_enabled, reason)) {
		case GaussianSplatRenderer::MaxSplatsAdmission::REFUSED:
			renderer->note_max_splats_refusal(p_count, reason);
			// Review M1: latched under this LOD mode and residency only (hlod_release_stale_refusal_latch).
			renderer->hlod_arm_refusal_latch(renderer->get_lod_enabled());
			renderer->last_refused_max_splats.store(p_count, std::memory_order_release);
			return;
		case GaussianSplatRenderer::MaxSplatsAdmission::WITHIN_RESERVE:
		case GaussianSplatRenderer::MaxSplatsAdmission::REGROWN:
			performance_settings.max_splats = p_count;
			renderer->clear_max_splats_refusal_latch(); // Review M1: a switch refused under the old value may hold now.
			return;
		case GaussianSplatRenderer::MaxSplatsAdmission::OFF_ROUTE:
			break;
	}
	renderer->clear_max_splats_refusal_latch();
	performance_settings.max_splats = p_count;
	GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
	GaussianSplatRenderer::IFrameMutationAccess &state_mut = state_provider;
	resource_state.contract_sorter_limit = sorter_limit;
	if (sorter_limit > 0) {
		// #1876: clear_world() gives the old max_splats back, 5 million by default. The sorter for that took 17 ms and 114 MB,
		// for nothing. The one that is there stays, unless it is larger than the limit.
		// The pipeline is asked, not gpu_sorter: the publisher makes the sorter bigger without telling the sorting state.
		const Ref<GPUSortingPipeline> &pipeline = renderer->get_subsystem_state().sorting_pipeline;
		const uint32_t held = pipeline.is_valid() ? pipeline->get_max_elements() : 0u;
		if (held > 0 && held <= sorter_limit) {
			state_mut.get_sorting_state_mut().gpu_sorter = pipeline->get_sorter();
			return;
		}
	}
	state_mut.get_sorting_state_mut().sorter_needs_rebuild = true;
	(renderer->*runtime_ports.refresh_gpu_sorter)("set_max_splats");
}

void RenderQualityOrchestrator::set_frustum_culling(bool p_enabled) {
	gpu_culler->get_config().frustum_culling = p_enabled;
}

void RenderQualityOrchestrator::set_async_upload_enabled(bool p_enabled) {
	GaussianSplatRenderer::StreamingState &streaming_state = (renderer->*runtime_ports.get_streaming_state_mut)();
	streaming_state.async_upload_enabled = p_enabled;
}

void RenderQualityOrchestrator::set_quality_preset(const String &p_preset) {
	// Apply quality presets. PR-11a-3c2 (plan section 2.2, L-m6): every field is computed first and the preset's max_splats
	// and LOD mode are checked together; only then is anything set (all of it), else nothing.
	String preset_lower = p_preset.to_lower();
	struct Preset {
		int max_splats = 0;
		float lod_bias = 1.0f;
		bool temporal_coherence = true;
	} preset;
	if (preset_lower == "quality" || preset_lower == "high" || preset_lower == "ultra") {
		preset = { 1000000, 0.8f, true };
	} else if (preset_lower == "balanced" || preset_lower == "medium") {
		preset = { 500000, 1.0f, true };
	} else if (preset_lower == "performance" || preset_lower == "low") {
		preset = { 250000, 1.5f, false };
	}
	bool rebuild_sorter = true;
	if (preset.max_splats > 0) {
		String reason;
		const GaussianSplatRenderer::MaxSplatsAdmission admission = renderer->hlod_admit_max_splats(preset.max_splats, true, reason);
		if (admission == GaussianSplatRenderer::MaxSplatsAdmission::REFUSED) {
			renderer->note_max_splats_refusal(preset.max_splats, "quality_preset:" + reason);
			return; // Nothing of the preset is applied.
		}
		rebuild_sorter = admission == GaussianSplatRenderer::MaxSplatsAdmission::OFF_ROUTE;
		// Final review M-B: an accepted preset changes max_splats (and may switch LOD on), so a value or a LOD-off switch
		// refused under the old settings may hold now.
		renderer->clear_max_splats_refusal_latch();
		performance_settings.max_splats = preset.max_splats;
		set_lod_enabled(true);
		set_lod_bias(preset.lod_bias);
		gpu_culler->get_config().frustum_culling = true;
		gpu_culler->get_config().temporal_coherence = preset.temporal_coherence;
	}

	if (rebuild_sorter) {
		GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
		GaussianSplatRenderer::IFrameMutationAccess &state_mut = state_provider;
		state_mut.get_sorting_state_mut().sorter_needs_rebuild = true;
	}
}

String RenderQualityOrchestrator::get_quality_preset() const {
	// Return current quality level based on settings
	if (performance_settings.max_splats >= 10000000 &&
			!gpu_culler->get_config().lod_enabled) {
		return "ultra";
	} else if (performance_settings.max_splats >= 5000000) {
		return "high";
	} else if (performance_settings.max_splats >= 2000000) {
		return "medium";
	} else {
		return "low";
	}
}

bool RenderQualityOrchestrator::get_async_upload_enabled() const {
	const GaussianSplatRenderer::StreamingState &streaming_state = (renderer->*runtime_ports.get_streaming_state_view)();
	return streaming_state.async_upload_enabled;
}

// GPU culling pass (absorbed from RenderCullingOrchestrator, ISSUE-016).
GaussianRenderState::CullStageOutput RenderQualityOrchestrator::cull_for_view(const Transform3D &p_world_to_camera_transform,
		const Projection &p_projection, const Size2i &p_viewport_size) {
	GaussianRenderState::CullStageOutput output;
	GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
	GaussianSplatRenderer::IFrameMutationAccess &state_mut = state_provider;
	const GaussianSplatRenderer::IFrameStateView &state_view = state_provider;
	GaussianSplatRenderer::FrameState &frame_state = state_mut.get_frame_state_mut();
	GaussianSplatRenderer::PerformanceState &performance_state = state_mut.get_performance_state_mut();
	auto &metrics = performance_state.metrics;
	const GaussianSplatRenderer::SceneState &scene_state = state_view.get_scene_state();
	if (!gpu_culler) {
		frame_state.visible_splat_count.store(0, std::memory_order_release);
		metrics.visible_after_culling = 0;
		metrics.culling_candidate_count = 0;
		metrics.culled_frustum_count = 0;
		metrics.culled_distance_count = 0;
		metrics.culled_screen_count = 0;
		metrics.culled_importance_count = 0;
		metrics.cull_route_uid = RenderRouteUID::COMMON_SKIP_GPU_CULLER_UNAVAILABLE;
		metrics.cull_route_reason = "gpu_culler_unavailable";
		metrics.used_hierarchical_culling = false;
		metrics.culling_time_ms = 0.0f;
		return output;
	}

	const GaussianSplatRenderer::RuntimeFidelityPolicy runtime_policy =
			renderer->build_runtime_fidelity_policy(scene_state, performance_settings);
	const bool preserve_source_fidelity = runtime_policy.preserve_source_fidelity;
	const uint64_t renderer_key = renderer ? uint64_t(renderer->get_instance_id()) : 0u;
	_apply_source_fidelity_overrides(renderer_key, gpu_culler, preserve_source_fidelity);

	GPUCuller::CullingInputs inputs;
	inputs.gaussian_data = scene_state.gaussian_data;
	inputs.test_positions = &test_data_state->positions;
	inputs.test_scales = &test_data_state->scales;
	inputs.cull_route_uid = RenderRouteUID::COMMON_SKIP_NO_DATA;
	inputs.cull_route_reason = "missing_source_data";
	inputs.max_splats = runtime_policy.runtime_budget_splats;
	// Runtime sorting path is GPU/cached only; avoid readbacks that were only needed for CPU sort fallback.
	inputs.readback_distances = false;
	inputs.readback_importance = false;

	GPUCuller::CullingSummary summary =
			gpu_culler->cull_for_view(p_world_to_camera_transform, p_projection, p_viewport_size, inputs);
	const auto &cull_state = gpu_culler->get_state();
	if (cull_state.gpu_visible_indices_buffer.is_valid() && cull_state.gpu_visible_indices_device) {
		(renderer->*runtime_ports.track_resource_owner)(
				cull_state.gpu_visible_indices_buffer, cull_state.gpu_visible_indices_device,
				false, "gpu_cull_visible_indices");
	}

	frame_state.visible_splat_count.store(summary.visible_after_culling, std::memory_order_release);
	metrics.visible_after_culling = summary.visible_after_culling;
	metrics.culling_candidate_count = summary.culling_candidate_count;
	metrics.culled_frustum_count = summary.culled_frustum_count;
	metrics.culled_distance_count = summary.culled_distance_count;
	metrics.culled_screen_count = summary.culled_screen_count;
	metrics.culled_importance_count = summary.culled_importance_count;
	metrics.cull_route_uid = summary.cull_route_uid;
	metrics.cull_route_reason = summary.cull_route_reason;
	metrics.used_hierarchical_culling = summary.used_hierarchical_culling;
	metrics.culling_time_ms = summary.culling_time_ms;

	output.visible_count = summary.visible_after_culling;
	output.candidate_count = summary.culling_candidate_count;
	output.cull_time_ms = summary.culling_time_ms;
	output.has_visible = summary.visible_after_culling > 0;
	output.visible_domain = summary.used_instance_pipeline
			? GaussianRenderState::IndexDomain::CHUNK_REF
			: GaussianRenderState::IndexDomain::GAUSSIAN_GLOBAL;
	return output;
}

void GaussianSplatRenderer::set_lod_enabled(bool p_enabled) {
	// PR-11a-3c2 (plan section 2.2): LOD off on the HLOD route is the leaves cut, so it is refused while max_splats cannot hold
	// every leaf (the cut of the active mode is validated, one implementation). The check needs the route's state: switching
	// LOD off runs on the render thread; a refused switch is latched for the main thread like a refused max_splats.
	if (!p_enabled && get_lod_enabled()) {
		if (last_refused_lod_off.load(std::memory_order_acquire)) {
			return;
		}
		RenderingServer *rs = RenderingServer::get_singleton();
		bool dispatch_submitted = false;
		if (rs && !rs->is_on_render_thread()) {
			if (_dispatch_call_on_render_thread_blocking(
						callable_mp(this, &GaussianSplatRenderer::_set_lod_enabled_on_render_thread).bind(p_enabled),
						&dispatch_submitted)) {
				return;
			}
			if (dispatch_submitted) {
				GS_LOG_RENDERER_WARN("[GaussianSplatRenderer] set_lod_enabled dispatch timed out after submit; skipping unsafe local fallback");
				return;
			}
		}
		_set_lod_enabled_on_render_thread(0, p_enabled);
		return;
	}
	if (p_enabled != get_lod_enabled()) { clear_max_splats_refusal_latch(); } // Review M1: the other mode, other cuts.
	quality_orchestrator->set_lod_enabled(p_enabled);
}

void GaussianSplatRenderer::_set_lod_enabled_on_render_thread(uint64_t p_request_id, bool p_enabled) {
	auto &state = get_resource_state();
	String reason;
	if (!p_enabled && !state.hlod_budget_applying_contract &&
			!hlod_validate_splat_budget(uint64_t(MAX(1, get_max_splats())), false, reason)) {
		note_max_splats_refusal(get_max_splats(), "lod_off:" + reason);
		hlod_arm_refusal_latch(true);
		last_refused_lod_off.store(true, std::memory_order_release);
	} else {
		if (p_enabled != get_lod_enabled()) { clear_max_splats_refusal_latch(); } // Review M1: the other mode, other cuts.
		quality_orchestrator->set_lod_enabled(p_enabled);
	}
	if (p_request_id != 0) {
		_notify_render_thread_dispatch_completed(p_request_id);
	}
}

void GaussianSplatRenderer::set_lod_bias(float p_bias) {
	quality_orchestrator->set_lod_bias(p_bias);
}

void GaussianSplatRenderer::set_lod_min_screen_size(float p_pixels) {
	quality_orchestrator->set_lod_min_screen_size(p_pixels);
}

void GaussianSplatRenderer::set_lod_max_distance(float p_distance) {
	quality_orchestrator->set_lod_max_distance(p_distance);
}

void GaussianSplatRenderer::set_importance_cull_threshold(float p_threshold) {
	quality_orchestrator->set_importance_cull_threshold(p_threshold);
}

void GaussianSplatRenderer::set_cull_radius_multiplier(float p_multiplier) {
	quality_orchestrator->set_cull_radius_multiplier(p_multiplier);
}

void GaussianSplatRenderer::set_cull_frustum_plane_slack(float p_slack) {
	quality_orchestrator->set_cull_frustum_plane_slack(p_slack);
}

void GaussianSplatRenderer::set_cull_near_tolerance(float p_tolerance) {
	quality_orchestrator->set_cull_near_tolerance(p_tolerance);
}

void GaussianSplatRenderer::set_cull_far_tolerance(float p_tolerance) {
	quality_orchestrator->set_cull_far_tolerance(p_tolerance);
}

void GaussianSplatRenderer::set_tiny_splat_screen_radius(float p_pixels) {
	quality_orchestrator->set_tiny_splat_screen_radius(p_pixels);
}

void GaussianSplatRenderer::set_opacity_aware_culling(bool p_enabled) {
	quality_orchestrator->set_opacity_aware_culling(p_enabled);
}

void GaussianSplatRenderer::set_visibility_threshold(float p_threshold) {
	quality_orchestrator->set_visibility_threshold(p_threshold);
}

void GaussianSplatRenderer::set_distance_cull_enabled(bool p_enabled) {
	quality_orchestrator->set_distance_cull_enabled(p_enabled);
}

void GaussianSplatRenderer::set_distance_cull_start(float p_distance) {
	quality_orchestrator->set_distance_cull_start(p_distance);
}

void GaussianSplatRenderer::set_distance_cull_max_rate(float p_rate) {
	quality_orchestrator->set_distance_cull_max_rate(p_rate);
}

void GaussianSplatRenderer::set_overflow_autotune_enabled(bool p_enabled) {
	quality_orchestrator->set_overflow_autotune_enabled(p_enabled);
}

// #1876: see ResourceState::contract_sorter_limit. Called after the admission of the contract's world was applied.
uint32_t GaussianSplatRenderer::_contract_sorter_limit(const Ref<GaussianSplatHlodRuntimeData> &p_world, int p_max_splats,
		bool p_nothing_to_draw) {
	if (p_world.is_null()) { return p_nothing_to_draw ? uint32_t(p_max_splats) : 0u; }
	uint64_t priced = get_resource_state().hlod_budget_classes.inputs.splat_reserve;
	// The first contract of a new renderer comes before its device, so the first frame admits the world. Only K is taken here.
	if (priced == 0 && ensure_rendering_device("world contract")) {
		priced = admit_hlod_world(p_world, p_max_splats).classes.inputs.splat_reserve;
	}
	return priced > 0 ? uint32_t(priced) : uint32_t(p_max_splats);
}

void GaussianSplatRenderer::set_max_splats(int p_count) {
	// Unchanged value: a no-op. RenderQualityOrchestrator::set_max_splats tests
	// the same condition first (a contract calls it directly, #1876), so returning here changes nothing except that it
	// skips a blocking render-thread round trip. That matters because
	// GaussianSplatNode3D re-applies max_splat_count every frame
	// (gaussian_splat_node_helpers.cpp, apply_renderer_settings). The value
	// compared against is the renderer's own setting, so a preset or any other
	// writer that changes it makes the next call dispatch again.
	if (p_count == get_max_splats()) {
		return;
	}
	// PR-11a-3c2 (C-M4, P-m11): the value the render thread refused last is refused again without a round trip, until the
	// world, its objects or the reserve change (clear_max_splats_refusal_latch).
	if (p_count > 0 && p_count == last_refused_max_splats.load(std::memory_order_acquire)) {
		return;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	bool dispatch_submitted = false;
	if (rs && !rs->is_on_render_thread()) {
		if (_dispatch_call_on_render_thread_blocking(
					callable_mp(this, &GaussianSplatRenderer::_set_max_splats_on_render_thread).bind(p_count),
					&dispatch_submitted)) {
			return;
		}
		if (dispatch_submitted) {
			GS_LOG_RENDERER_WARN("[GaussianSplatRenderer] set_max_splats dispatch timed out after submit; skipping unsafe local fallback");
			return;
		}
	}
	quality_orchestrator->set_max_splats(p_count);
}

void GaussianSplatRenderer::_set_max_splats_on_render_thread(uint64_t p_request_id, int p_count) {
	quality_orchestrator->set_max_splats(p_count);
	_notify_render_thread_dispatch_completed(p_request_id);
}

void GaussianSplatRenderer::set_frustum_culling(bool p_enabled) {
	quality_orchestrator->set_frustum_culling(p_enabled);
}

void GaussianSplatRenderer::set_async_upload_enabled(bool p_enabled) {
	quality_orchestrator->set_async_upload_enabled(p_enabled);
}

bool GaussianSplatRenderer::get_async_upload_enabled() const {
	return quality_orchestrator->get_async_upload_enabled();
}

void GaussianSplatRenderer::set_quality_preset(const String &p_preset) {
	// PR-11a-3c2 (review H1): a preset admits its max_splats on the HLOD route (the validation reads the streamer's
	// residency; a value above the reserve builds a sort next to the old one), so it runs on the render thread.
	RenderingServer *rs = RenderingServer::get_singleton();
	bool dispatch_submitted = false;
	if (rs && !rs->is_on_render_thread()) {
		if (_dispatch_call_on_render_thread_blocking(
					callable_mp(this, &GaussianSplatRenderer::_set_quality_preset_on_render_thread).bind(p_preset),
					&dispatch_submitted)) {
			return;
		}
		if (dispatch_submitted) {
			GS_LOG_RENDERER_WARN("[GaussianSplatRenderer] set_quality_preset dispatch timed out after submit; skipping unsafe local fallback");
			return;
		}
	}
	quality_orchestrator->set_quality_preset(p_preset);
}

void GaussianSplatRenderer::_set_quality_preset_on_render_thread(uint64_t p_request_id, const String &p_preset) {
	quality_orchestrator->set_quality_preset(p_preset);
	_notify_render_thread_dispatch_completed(p_request_id);
}

String GaussianSplatRenderer::get_quality_preset() const {
	return quality_orchestrator->get_quality_preset();
}
