#include "render_diagnostics_orchestrator.h"

#include "../core/gaussian_splat_scene_director.h"
#include "../core/effective_config_snapshot.h"
#include "../core/gs_project_settings.h"
#include "render_route_labels.h"
#include "render_debug_state_orchestrator.h"
#include "pipeline_feature_set.h"
#include "sh_config.h"
#include "splat_identity.h"
#include "hlod_world_placement.h"
#include "gs_shadow_caster.h"
#include "hlod_source_counters.h"
#include "tile_renderer.h"
#include "../lod/hlod_auto_route.h"
#include "../lod/hlod_resident_auto_tree.h"

#include "core/config/project_settings.h"
#include "core/error/error_macros.h"
#include "core/math/math_defs.h"
#include "core/math/math_funcs.h"
#include "core/math/vector2i.h"
#include "core/os/os.h"
#include "core/string/ustring.h"
#include "core/variant/variant.h"
#include "rendering_diagnostics.h"
#include "sorting_config.h"
#include "gpu_sorter.h"
#include "../interfaces/debug_overlay_system.h"
#include "../interfaces/gpu_sorting_pipeline.h"
#include "../interfaces/rasterizer_interfaces.h"
#include "../logger/gs_logger.h"

namespace {
static String _stage_status_to_string(GaussianSplatRenderer::StageResult::StageStatus p_status) {
	switch (p_status) {
		case GaussianSplatRenderer::StageResult::StageStatus::SUCCESS:
			return "success";
		case GaussianSplatRenderer::StageResult::StageStatus::SKIPPED:
			return "skipped";
		case GaussianSplatRenderer::StageResult::StageStatus::FALLBACK:
			return "fallback";
		case GaussianSplatRenderer::StageResult::StageStatus::FAILED:
			return "failed";
	}
	return "unknown";
}

static String _normalize_route_uid_for_stats(const String &p_route_uid) {
	if (p_route_uid.is_empty()) {
		return RenderRouteUID::COMMON_UNKNOWN_ROUTE;
	}
	return p_route_uid;
}

static String _normalize_sort_route_uid_for_stats(const String &p_sort_route_uid) {
	if (p_sort_route_uid.is_empty()) {
		return RenderRouteUID::COMMON_UNKNOWN_SORT_ROUTE;
	}
	return p_sort_route_uid;
}

static String _normalize_cull_route_uid_for_stats(const String &p_cull_route_uid) {
	if (p_cull_route_uid.is_empty()) {
		return RenderRouteUID::COMMON_UNKNOWN_ROUTE;
	}
	return p_cull_route_uid;
}

struct ProductionMetricsConfig {
	bool validate_metrics = true;
	uint32_t summary_interval_frames = 600;
	uint32_t summary_history_size = 60;
	bool perf_gate_enabled = false;
	uint32_t perf_gate_splat_threshold = 100000;
	float perf_gate_budget_ms = 16.0f;
};

// Project settings helpers provided by gs_project_settings.h (gs::settings namespace).
static uint32_t _get_uint_setting(ProjectSettings *p_settings, const StringName &p_name, uint32_t p_fallback) {
	return gs::settings::get_uint(p_settings, p_name, p_fallback);
}

static float _get_float_setting(ProjectSettings *p_settings, const StringName &p_name, float p_fallback) {
	return gs::settings::get_float(p_settings, p_name, p_fallback);
}

static bool _get_bool_setting(ProjectSettings *p_settings, const StringName &p_name, bool p_fallback) {
	return gs::settings::get_bool(p_settings, p_name, p_fallback);
}

static ProductionMetricsConfig _load_production_metrics_config() {
	ProductionMetricsConfig config;
	ProjectSettings *settings = ProjectSettings::get_singleton();
	if (!settings) {
		return config;
	}
	config.validate_metrics = _get_bool_setting(settings,
			"rendering/gaussian_splatting/diagnostics/validate_production_metrics",
			config.validate_metrics);
	config.summary_interval_frames = _get_uint_setting(settings,
			"rendering/gaussian_splatting/diagnostics/summary_interval_frames",
			config.summary_interval_frames);
	config.summary_history_size = _get_uint_setting(settings,
			"rendering/gaussian_splatting/diagnostics/summary_history_size",
			config.summary_history_size);
	config.perf_gate_enabled = _get_bool_setting(settings,
			"rendering/gaussian_splatting/diagnostics/perf_gate_enabled",
			config.perf_gate_enabled);
	config.perf_gate_splat_threshold = _get_uint_setting(settings,
			"rendering/gaussian_splatting/diagnostics/perf_gate_splat_threshold",
			config.perf_gate_splat_threshold);
	config.perf_gate_budget_ms = _get_float_setting(settings,
			"rendering/gaussian_splatting/diagnostics/perf_gate_budget_ms",
			config.perf_gate_budget_ms);
	if (config.summary_interval_frames == 0) {
		config.summary_interval_frames = 1;
	}
	if (config.summary_history_size == 0) {
		config.summary_history_size = 1;
	}
	if (config.perf_gate_budget_ms < 0.0f) {
		config.perf_gate_budget_ms = 0.0f;
	}
	return config;
}

static Array _production_metrics_contract() {
	Array keys;
	keys.push_back("frame");
	keys.push_back("visible_splats");
	keys.push_back("total_splats");
	keys.push_back("cull_ms");
	keys.push_back("sort_ms");
	keys.push_back("raster_ms");
	keys.push_back("composite_ms");
	keys.push_back("stage_total_ms");
	keys.push_back("render_ms");
	keys.push_back("frame_time_ms");
	keys.push_back("gpu_frame_ms");
	keys.push_back("gpu_frame_valid");
	keys.push_back("gpu_overlap_count_ms");
	keys.push_back("gpu_overlap_count_valid");
	keys.push_back("gpu_overlap_emit_ms");
	keys.push_back("gpu_overlap_emit_valid");
	keys.push_back("gpu_overlap_sort_ms");
	keys.push_back("gpu_overlap_sort_valid");
	keys.push_back("overlap_sort_cpu_dispatch_ms");
	keys.push_back("overlap_sort_cpu_dispatch_valid");
	keys.push_back("gpu_binning_ms");
	keys.push_back("gpu_binning_valid");
	// BV-04b: the passes that were untimed before (part of the fixed cost F).
	keys.push_back("gpu_cull_ms");
	keys.push_back("gpu_cull_valid");
	keys.push_back("gpu_projection_ms");
	keys.push_back("gpu_projection_valid");
	keys.push_back("gpu_presort_ms");
	keys.push_back("gpu_presort_valid");
	keys.push_back("gpu_composite_ms");
	keys.push_back("gpu_composite_valid");
	keys.push_back("gpu_coherent_frame_serial");
	keys.push_back("gpu_coherent_pass_mask");
	keys.push_back("gpu_coherent_total_ms");
	keys.push_back("gpu_prefix_ms");
	keys.push_back("gpu_prefix_valid");
	keys.push_back("prefix_cpu_sync_fallback_ms");
	keys.push_back("prefix_cpu_sync_fallback_valid");
	keys.push_back("gpu_raster_ms");
	keys.push_back("gpu_raster_valid");
	keys.push_back("gpu_resolve_ms");
	keys.push_back("gpu_resolve_valid");
	keys.push_back("gpu_timing_frame_serial");
	keys.push_back("gpu_timing_frames_behind");
	keys.push_back("gpu_pass_breakdown_available");
	keys.push_back("data_source");
	keys.push_back("data_source_error");
	keys.push_back("raster_path");
	keys.push_back("raster_path_reason");
	keys.push_back("raster_compute_allowed");
	keys.push_back("raster_total_tiles");
	keys.push_back("raster_empty_tiles");
	keys.push_back("raster_overflow_tiles");
	keys.push_back("raster_max_splats_per_tile");
	keys.push_back("raster_avg_splats_per_tile");
	keys.push_back("raster_occupancy_ratio");
	keys.push_back("raster_dense_ratio");
	keys.push_back("raster_overflow_ratio");
	keys.push_back("raster_overlap_records");
	keys.push_back("raster_overlap_record_budget");
	keys.push_back("raster_overlap_record_budget_effective");
	keys.push_back("raster_overlap_record_budget_configured");
	keys.push_back("raster_overlap_sort_capacity");
	keys.push_back("raster_overlap_sort_capacity_high_water");
	keys.push_back("raster_overlap_sort_bytes");
	keys.push_back("raster_overlap_sort_resize_peak_bytes");
	keys.push_back("raster_overlap_sort_resize_preflight_refusals");
	keys.push_back("raster_overlap_thinning_keep_ratio");
	keys.push_back("raster_feature_global_sort");
	keys.push_back("raster_feature_packed_stage_data");
	keys.push_back("raster_feature_tighter_bounds");
	keys.push_back("raster_feature_sh_amortization");
	keys.push_back("raster_sh_amortization_divisor");
	keys.push_back("raster_feature_quantized_storage");
	keys.push_back("raster_feature_debug_counters");
	keys.push_back("raster_tile_splat_capacity");
	keys.push_back("raster_max_raster_splats_per_tile");
	keys.push_back("raster_shader_defines_hash");
	keys.push_back("raster_pipeline_reformats");
	keys.push_back("render_mode");
	keys.push_back("stage_metrics_valid");
	keys.push_back("stage_cull_status");
	keys.push_back("stage_sort_status");
	keys.push_back("stage_raster_status");
	keys.push_back("stage_composite_status");
	keys.push_back("stage_first_failure");
	keys.push_back("stage_skip_cause");
	keys.push_back("stage_has_degradation");
	keys.push_back("stage_composite_depth_test_honored");
	keys.push_back("selected_route_uid");
	keys.push_back("selected_route_backend");
	keys.push_back("route_uid");
	keys.push_back("sort_route_uid");
	keys.push_back("cull_route_uid");
	keys.push_back("cull_route_reason");
	return keys;
}

static void _merge_dictionary(Dictionary &p_target, const Dictionary &p_source) {
	Array keys = p_source.keys();
	for (int i = 0; i < keys.size(); i++) {
		const Variant &key = keys[i];
		p_target[key] = p_source[key];
	}
}

static bool _is_finite(float p_value) {
	return !(Math::is_nan(p_value) || Math::is_inf(p_value));
}

static void _append_raster_specialization_metrics(const GaussianSplatRenderer::PerformanceMetrics &p_perf,
		Dictionary &r_metrics) {
	r_metrics["raster_path_reason"] = p_perf.raster_path_reason;
	r_metrics["raster_compute_allowed"] = p_perf.raster_compute_allowed;
	r_metrics["raster_total_tiles"] = static_cast<int64_t>(p_perf.raster_total_tiles);
	r_metrics["raster_empty_tiles"] = static_cast<int64_t>(p_perf.raster_empty_tiles);
	r_metrics["raster_overflow_tiles"] = static_cast<int64_t>(p_perf.raster_overflow_tiles);
	r_metrics["raster_max_splats_per_tile"] = static_cast<int64_t>(p_perf.raster_max_splats_per_tile);
	r_metrics["raster_avg_splats_per_tile"] = p_perf.raster_avg_splats_per_tile;
	r_metrics["raster_occupancy_ratio"] = p_perf.raster_occupancy_ratio;
	r_metrics["raster_dense_ratio"] = p_perf.raster_dense_ratio;
	r_metrics["raster_overflow_ratio"] = p_perf.raster_overflow_ratio;
	r_metrics["raster_overlap_records"] = static_cast<int64_t>(p_perf.raster_overlap_records);
	r_metrics["raster_overlap_record_budget"] = static_cast<int64_t>(p_perf.raster_overlap_record_budget);
	r_metrics["raster_overlap_record_budget_effective"] = static_cast<int64_t>(p_perf.raster_overlap_record_budget_effective);
	r_metrics["raster_overlap_record_budget_configured"] = static_cast<int64_t>(p_perf.raster_overlap_record_budget_configured);
	r_metrics["raster_overlap_sort_capacity"] = static_cast<int64_t>(p_perf.raster_overlap_sort_capacity);
	r_metrics["raster_overlap_sort_capacity_high_water"] = static_cast<int64_t>(p_perf.raster_overlap_sort_capacity_high_water);
	r_metrics["raster_overlap_sort_bytes"] = static_cast<int64_t>(p_perf.raster_overlap_sort_bytes);
	r_metrics["raster_overlap_sort_resize_peak_bytes"] = static_cast<int64_t>(p_perf.raster_overlap_sort_resize_peak_bytes);
	r_metrics["raster_overlap_sort_resize_preflight_refusals"] = static_cast<int64_t>(p_perf.raster_overlap_sort_resize_preflight_refusals);
	r_metrics["raster_overlap_thinning_keep_ratio"] = p_perf.raster_overlap_thinning_keep_ratio;
	r_metrics["raster_feature_global_sort"] = p_perf.raster_feature_global_sort;
	r_metrics["raster_feature_packed_stage_data"] = p_perf.raster_feature_packed_stage_data;
	r_metrics["raster_feature_tighter_bounds"] = p_perf.raster_feature_tighter_bounds;
	r_metrics["raster_feature_sh_amortization"] = p_perf.raster_feature_sh_amortization;
	r_metrics["raster_sh_amortization_divisor"] = static_cast<int64_t>(p_perf.raster_sh_amortization_divisor);
	r_metrics["raster_feature_quantized_storage"] = p_perf.raster_feature_quantized_storage;
	r_metrics["raster_feature_debug_counters"] = p_perf.raster_feature_debug_counters;
	r_metrics["raster_tile_splat_capacity"] = static_cast<int64_t>(p_perf.raster_tile_splat_capacity);
	r_metrics["raster_max_raster_splats_per_tile"] = static_cast<int64_t>(p_perf.raster_max_raster_splats_per_tile);
	r_metrics["raster_shader_defines_hash"] = String::num_uint64(p_perf.raster_shader_defines_hash);
	r_metrics["raster_pipeline_reformats"] = static_cast<int64_t>(p_perf.raster_pipeline_reformats);
}

static uint32_t _resolve_production_total_splats(const GaussianSplatRenderer::SceneState &p_scene_state) {
	if (p_scene_state.gaussian_data.is_valid()) {
		return p_scene_state.gaussian_data->get_count();
	}
	return p_scene_state.payload_source_splat_count;
}

static void _resolve_production_stage_times(const GaussianSplatRenderer::StageMetrics &p_stage_metrics,
		bool p_stage_valid, const GaussianSplatRenderer::PerformanceMetrics &p_perf,
		const GaussianSplatRenderer::FrameState &p_frame_state, float &r_cull_ms, float &r_sort_ms,
		float &r_raster_ms, float &r_composite_ms) {
	if (p_stage_valid) {
		r_cull_ms = p_stage_metrics.cull.cull_time_ms;
		r_sort_ms = p_stage_metrics.sort.sort_time_ms;
		r_raster_ms = p_stage_metrics.raster.render_time_ms;
		r_composite_ms = p_stage_metrics.composite_time_ms;
		return;
	}
	r_cull_ms = p_perf.culling_time_ms;
	r_sort_ms = p_frame_state.sort_time_ms;
	r_raster_ms = p_frame_state.render_time_ms;
	r_composite_ms = 0.0f;
}

static bool _has_gpu_pass_breakdown(const GaussianSplatRenderer::PerformanceMetrics &p_perf) {
	const bool valid_flags[] = {
		p_perf.gpu_tile_overlap_count_time_valid,
		p_perf.gpu_tile_overlap_emit_time_valid,
		p_perf.gpu_tile_overlap_sort_time_valid,
		p_perf.tile_overlap_sort_cpu_dispatch_valid,
		p_perf.gpu_tile_prefix_time_valid,
		p_perf.tile_prefix_cpu_sync_fallback_valid,
		p_perf.gpu_tile_raster_time_valid,
		p_perf.gpu_tile_resolve_time_valid,
	};
	for (int i = 0; i < 8; i++) {
		if (valid_flags[i]) {
			return true;
		}
	}

	// BV-04b binning validity: binning counts through its valid flag, never through a bare
	// non-zero value (absence of a flag is not a measurement).
	if (p_perf.gpu_tile_binning_time_valid) {
		return true;
	}
	const float timing_values[] = {
		p_perf.gpu_tile_prefix_time_ms,
		p_perf.gpu_tile_raster_time_ms,
		p_perf.gpu_tile_resolve_time_ms,
	};
	for (int i = 0; i < 3; i++) {
		if (timing_values[i] > 0.0f) {
			return true;
		}
	}
	return false;
}

static void _append_production_frame_metrics(Dictionary &r_metrics,
		const GaussianSplatRenderer::FrameState &p_frame_state, uint32_t p_visible_splats,
		uint32_t p_total_splats, float p_frame_time_ms, float p_cull_ms, float p_sort_ms,
		float p_raster_ms, float p_composite_ms) {
	r_metrics["frame"] = static_cast<int64_t>(p_frame_state.frame_counter);
	r_metrics["visible_splats"] = static_cast<int64_t>(p_visible_splats);
	r_metrics["total_splats"] = static_cast<int64_t>(p_total_splats);
	r_metrics["cull_ms"] = p_cull_ms;
	r_metrics["sort_ms"] = p_sort_ms;
	r_metrics["raster_ms"] = p_raster_ms;
	r_metrics["composite_ms"] = p_composite_ms;
	r_metrics["stage_total_ms"] = p_cull_ms + p_sort_ms + p_raster_ms;
	r_metrics["render_ms"] = p_frame_state.render_time_ms;
	r_metrics["frame_time_ms"] = p_frame_time_ms;
}

static void _append_production_gpu_metrics(Dictionary &r_metrics,
		const GaussianSplatRenderer::PerformanceMetrics &p_perf) {
	r_metrics["gpu_frame_ms"] = p_perf.gpu_frame_time_ms;
	r_metrics["gpu_frame_valid"] = p_perf.gpu_frame_time_valid;
	r_metrics["gpu_overlap_count_ms"] = p_perf.gpu_tile_overlap_count_time_ms;
	r_metrics["gpu_overlap_count_valid"] = p_perf.gpu_tile_overlap_count_time_valid;
	r_metrics["gpu_overlap_emit_ms"] = p_perf.gpu_tile_overlap_emit_time_ms;
	r_metrics["gpu_overlap_emit_valid"] = p_perf.gpu_tile_overlap_emit_time_valid;
	r_metrics["gpu_overlap_sort_ms"] = p_perf.gpu_tile_overlap_sort_time_ms;
	r_metrics["gpu_overlap_sort_valid"] = p_perf.gpu_tile_overlap_sort_time_valid;
	r_metrics["overlap_sort_cpu_dispatch_ms"] = p_perf.tile_overlap_sort_cpu_dispatch_ms;
	r_metrics["overlap_sort_cpu_dispatch_valid"] = p_perf.tile_overlap_sort_cpu_dispatch_valid;
	r_metrics["gpu_binning_ms"] = p_perf.gpu_tile_binning_time_ms;
	r_metrics["gpu_binning_valid"] = p_perf.gpu_tile_binning_time_valid;
	{
		using namespace GaussianSplatting::GpuPassTiming;
		const PassTimingSnapshot &pt = p_perf.gpu_pass_timing;
		r_metrics["gpu_cull_ms"] = pt.ms[PASS_CULL];
		r_metrics["gpu_cull_valid"] = pt.valid[PASS_CULL];
		r_metrics["gpu_projection_ms"] = pt.ms[PASS_PROJECTION];
		r_metrics["gpu_projection_valid"] = pt.valid[PASS_PROJECTION];
		// #1180: an omitted pre-sort has no time; the last measured one would be stale.
		const bool presort_omitted = (pt.coherent_dispatch.omitted_pass_mask & (1u << PASS_PRESORT)) != 0u;
		r_metrics["gpu_presort_ms"] = presort_omitted ? 0.0f : pt.ms[PASS_PRESORT];
		r_metrics["gpu_presort_valid"] = !presort_omitted && pt.valid[PASS_PRESORT];
		r_metrics["gpu_presort_omitted"] = presort_omitted;
		r_metrics["gpu_composite_ms"] = pt.ms[PASS_COMPOSITE];
		r_metrics["gpu_composite_valid"] = pt.valid[PASS_COMPOSITE];
		r_metrics["gpu_coherent_frame_serial"] = static_cast<int64_t>(pt.coherent_frame_serial);
		r_metrics["gpu_coherent_pass_mask"] = static_cast<int64_t>(pt.coherent_pass_mask);
		r_metrics["gpu_coherent_total_ms"] = pt.coherent_total_ms;
#ifdef TESTS_ENABLED
        r_metrics["gs_game_1_submission_frame"] = int64_t(current_frame_serial());
        r_metrics["gs_game_1_coherent_valid"] = pt.all_route_passes_coherent();
#endif
	}
	r_metrics["gpu_prefix_ms"] = p_perf.gpu_tile_prefix_time_ms;
	r_metrics["gpu_prefix_valid"] = p_perf.gpu_tile_prefix_time_valid;
	r_metrics["prefix_cpu_sync_fallback_ms"] = p_perf.tile_prefix_cpu_sync_fallback_ms;
	r_metrics["prefix_cpu_sync_fallback_valid"] = p_perf.tile_prefix_cpu_sync_fallback_valid;
	r_metrics["gpu_raster_ms"] = p_perf.gpu_tile_raster_time_ms;
	r_metrics["gpu_raster_valid"] = p_perf.gpu_tile_raster_time_valid;
	r_metrics["gpu_resolve_ms"] = p_perf.gpu_tile_resolve_time_ms;
	r_metrics["gpu_resolve_valid"] = p_perf.gpu_tile_resolve_time_valid;
	r_metrics["gpu_timing_frame_serial"] = static_cast<int64_t>(p_perf.gpu_timing_frame_serial);
	r_metrics["gpu_timing_frames_behind"] = static_cast<int64_t>(p_perf.gpu_timing_frames_behind);
	r_metrics["gpu_pass_breakdown_available"] = _has_gpu_pass_breakdown(p_perf);
}

static String _resolve_production_raster_path(const GaussianSplatRenderer::PerformanceMetrics &p_perf,
		const GaussianSplatRenderer::StageMetrics &p_stage_metrics, bool p_stage_valid) {
	String raster_path = p_perf.raster_path;
	if (p_stage_valid && !p_stage_metrics.raster.raster_path.is_empty()) {
		raster_path = p_stage_metrics.raster.raster_path;
	}
	if (raster_path.is_empty()) {
		raster_path = "unknown";
	}
	return raster_path;
}

static String _stage_status_snapshot(bool p_stage_valid,
		GaussianSplatRenderer::StageResult::StageStatus p_status) {
	if (!p_stage_valid) {
		return "unknown";
	}
	return _stage_status_to_string(p_status);
}

static void _append_production_stage_contract_metrics(Dictionary &r_metrics,
		const GaussianSplatRenderer::StageMetrics &p_stage_metrics, bool p_stage_valid) {
	r_metrics["stage_metrics_valid"] = p_stage_valid;
	r_metrics["stage_cull_status"] = _stage_status_snapshot(p_stage_valid, p_stage_metrics.cull_result.status);
	r_metrics["stage_sort_status"] = _stage_status_snapshot(p_stage_valid, p_stage_metrics.sort_result.status);
	r_metrics["stage_sort_presort_omitted"] = p_stage_valid && p_stage_metrics.sort.presort_omitted; // #1180
	r_metrics["stage_raster_status"] = _stage_status_snapshot(p_stage_valid, p_stage_metrics.raster_result.status);
	r_metrics["stage_composite_status"] = _stage_status_snapshot(p_stage_valid, p_stage_metrics.composite_result.status);
	r_metrics["stage_first_failure"] = p_stage_valid ? p_stage_metrics.first_failure_stage : String();
	r_metrics["stage_skip_cause"] = p_stage_valid ? p_stage_metrics.skip_cause_stage : String();
	r_metrics["stage_has_degradation"] = p_stage_valid ? p_stage_metrics.has_degradation : false;
	r_metrics["stage_composite_depth_test_honored"] = p_stage_valid ? p_stage_metrics.composite_depth_test_honored : true;
	r_metrics["selected_route_uid"] = p_stage_valid ? p_stage_metrics.route_uid : String();
	r_metrics["selected_route_backend"] = p_stage_valid ? p_stage_metrics.selected_route_backend : String();
}

static Dictionary _build_production_metrics_snapshot(GaussianSplatRenderer &p_renderer,
		const GaussianSplatRenderer::StageMetrics &p_stage_metrics, bool p_stage_valid, float p_frame_time_ms) {
	Dictionary metrics;
	GaussianSplatRenderer::FrameStateProvider state_provider(&p_renderer);
	const GaussianSplatRenderer::IFrameStateView &state_view = state_provider;
	const auto &frame_state = state_view.get_frame_state_view();
	const auto &perf = state_view.get_performance_state_view().metrics;
	const auto &debug_state = state_view.get_debug_state_view();
	uint32_t visible_splats = frame_state.visible_splat_count.load(std::memory_order_acquire);
	const auto &scene_state = state_view.get_scene_state();
	uint32_t total_splats = _resolve_production_total_splats(scene_state);
	float cull_ms = 0.0f;
	float sort_ms = 0.0f;
	float raster_ms = 0.0f;
	float composite_ms = 0.0f;
	_resolve_production_stage_times(p_stage_metrics, p_stage_valid, perf, frame_state,
			cull_ms, sort_ms, raster_ms, composite_ms);

	_append_production_frame_metrics(metrics, frame_state, visible_splats, total_splats, p_frame_time_ms,
			cull_ms, sort_ms, raster_ms, composite_ms);
	_append_production_gpu_metrics(metrics, perf);
	metrics["data_source"] = perf.data_source;
	metrics["data_source_error"] = perf.data_source_error;
	metrics["raster_path"] = _resolve_production_raster_path(perf, p_stage_metrics, p_stage_valid);
	// Per-splat scene-depth clip (slice D): distinguishes mid-cloud clipping frames from
	// whole-pixel-composite-only frames (off by setting, no scene depth, or degraded).
	metrics["raster_scene_clip_active"] = perf.raster_scene_clip_active;
	_append_raster_specialization_metrics(perf, metrics);
	const auto &render_config = state_view.get_render_config_view();
	metrics["render_mode"] = static_cast<int64_t>(render_config.render_mode);
	_append_production_stage_contract_metrics(metrics, p_stage_metrics, p_stage_valid);
	metrics["route_uid"] = debug_state.route_uid;
	metrics["sort_route_uid"] = debug_state.sort_route_uid;
	metrics["cull_route_uid"] = _normalize_cull_route_uid_for_stats(perf.cull_route_uid);
	metrics["cull_route_reason"] = perf.cull_route_reason;

	return metrics;
}

static void _append_telemetry_extras(const GaussianSplatRenderer &p_renderer,
		const GaussianSplatRenderer::StageMetrics &p_stage_metrics, bool p_stage_valid,
		float p_frame_time_ms, Dictionary &r_metrics) {
	GaussianSplatRenderer::FrameStateProvider state_provider(&p_renderer);
	const GaussianSplatRenderer::IFrameStateView &state_view = state_provider;
	const auto &frame_state = state_view.get_frame_state_view();
	const auto &perf = state_view.get_performance_state_view().metrics;
	const auto &sorting_state = state_view.get_sorting_state_view();
	const auto &debug_state = state_view.get_debug_state_view();
	const auto &subsystem_state = state_view.get_subsystem_state_view();

	// frame_count is the renderer pass serial (shadow passes advance it too); main_view_frame_count is
	// frame identity: one per completed main view (#1519).
	r_metrics["frame_count"] = static_cast<int64_t>(frame_state.frame_counter);
	r_metrics["main_view_frame_count"] = static_cast<int64_t>(frame_state.main_view_frame_counter);
	r_metrics["sorted_splats"] = static_cast<int64_t>(sorting_state.sorted_splat_count);
	// Depth sorts executed in renderer frame sort_dispatch_frame (-1: none yet). The frame just drawn is frame_count - 1.
	r_metrics["sort_dispatch_frame"] = sorting_state.sort_dispatch_frame == UINT64_MAX ? int64_t(-1) : static_cast<int64_t>(sorting_state.sort_dispatch_frame);
	r_metrics["sort_dispatches_frame"] = static_cast<int64_t>(sorting_state.sort_dispatches_frame);
	r_metrics["instance_sort_buffer_republishes"] = static_cast<int64_t>(sorting_state.instance_sort_buffer_republishes);
	r_metrics["render_time_ms"] = frame_state.render_time_ms;
	r_metrics["sort_time_ms"] = frame_state.sort_time_ms;
	r_metrics["frame_time_ms"] = p_frame_time_ms;
	r_metrics["total_frames_rendered"] = static_cast<int64_t>(perf.total_frames_rendered);
	r_metrics["avg_frame_time_ms"] = perf.avg_frame_time_ms;
	r_metrics["avg_frame_to_frame_ms"] = perf.avg_frame_to_frame_ms;
	r_metrics["peak_frame_time_ms"] = perf.peak_frame_time_ms;
	r_metrics["cull_projection_contract_mismatches"] = static_cast<int64_t>(perf.cull_projection_contract_mismatch_count);
	r_metrics["raster_pipeline_reformats"] = static_cast<int64_t>(perf.raster_pipeline_reformats);
	r_metrics["buffer_upload_time_ms"] = perf.buffer_upload_time_ms;
	r_metrics["culling_time_ms"] = perf.culling_time_ms;
	r_metrics["cull_route_uid"] = _normalize_cull_route_uid_for_stats(perf.cull_route_uid);
	r_metrics["cull_route_reason"] = perf.cull_route_reason;
	r_metrics["gpu_memory_usage_mb"] = perf.gpu_memory_usage_mb;
	r_metrics["uploaded_splat_count"] = static_cast<int64_t>(perf.uploaded_splat_count);
	r_metrics["rendered_splat_count"] = static_cast<int64_t>(perf.rendered_splat_count);
	r_metrics["rendered_splat_count_source_frame"] = perf.rendered_splat_count_source_frame;
	r_metrics["using_real_data"] = perf.using_real_data;
	r_metrics["sort_submission_time_ms"] = perf.sort_submission_time_ms;
	r_metrics["sort_wait_time_ms"] = perf.sort_wait_time_ms;
	r_metrics["sort_input_build_time_ms"] = perf.sort_input_build_time_ms;
	r_metrics["instance_sort_sync_fallback_count"] = static_cast<int64_t>(perf.instance_sort_sync_fallback_count);
	r_metrics["tile_sort_sync_fallback_count"] = static_cast<int64_t>(perf.tile_sort_sync_fallback_count);
	r_metrics["sort_sync_fallback_count"] = static_cast<int64_t>(
			perf.instance_sort_sync_fallback_count + perf.tile_sort_sync_fallback_count);
	r_metrics["sort_cached_fallback_count"] = static_cast<int64_t>(perf.sort_cached_fallback_count);
	r_metrics["sort_identity_fallback_count"] = static_cast<int64_t>(perf.sort_identity_fallback_count);
	r_metrics["sort_cull_order_fallback_count"] = static_cast<int64_t>(perf.sort_cull_order_fallback_count);
	r_metrics["sort_total_route_fallback_count"] = static_cast<int64_t>(
			perf.sort_cached_fallback_count + perf.sort_identity_fallback_count + perf.sort_cull_order_fallback_count);
	r_metrics["sort_active_algorithm"] = sorting_state.active_sort_algorithm;
	r_metrics["sort_switch_reason"] = sorting_state.sort_switch_reason;
	r_metrics["sort_override_force_cpu"] = sorting_state.override_force_cpu;
	r_metrics["sort_override_force_algorithm"] = sorting_state.override_force_algorithm;
	r_metrics["sort_override_forced_algorithm"] = sorting_state.override_forced_algorithm;
	r_metrics["async_sort_used"] = perf.async_sort_used;
	r_metrics["async_sort_waited"] = perf.async_sort_waited;
	r_metrics["async_overlap_efficiency"] = perf.async_overlap_efficiency;
	r_metrics["culled_by_frustum"] = perf.culled_frustum_count;
	r_metrics["culled_by_distance"] = perf.culled_distance_count;
	r_metrics["culled_by_screen"] = perf.culled_screen_count;
	r_metrics["culled_by_importance"] = perf.culled_importance_count;
	r_metrics["culling_candidate_count"] = perf.culling_candidate_count;
	r_metrics["visible_after_culling"] = perf.visible_after_culling;
	r_metrics["used_hierarchical_culling"] = perf.used_hierarchical_culling;
	r_metrics["sort_cache_hits"] = static_cast<int64_t>(perf.sort_cache_hits);
	r_metrics["sort_cache_misses"] = static_cast<int64_t>(perf.sort_cache_misses);
	r_metrics["gpu_utilization_percent"] = perf.gpu_utilization;
	r_metrics["gpu_frame_time_ms"] = perf.gpu_frame_time_ms;
	r_metrics["gpu_frame_time_valid"] = perf.gpu_frame_time_valid;
	r_metrics["gpu_tile_overlap_count_time_ms"] = perf.gpu_tile_overlap_count_time_ms;
	r_metrics["gpu_tile_overlap_count_time_valid"] = perf.gpu_tile_overlap_count_time_valid;
	r_metrics["gpu_tile_binning_time_ms"] = perf.gpu_tile_binning_time_ms;
	r_metrics["gpu_tile_binning_time_valid"] = perf.gpu_tile_binning_time_valid;
	r_metrics["gpu_tile_overlap_emit_time_ms"] = perf.gpu_tile_overlap_emit_time_ms;
	r_metrics["gpu_tile_overlap_emit_time_valid"] = perf.gpu_tile_overlap_emit_time_valid;
	r_metrics["gpu_tile_overlap_sort_time_ms"] = perf.gpu_tile_overlap_sort_time_ms;
	r_metrics["gpu_tile_overlap_sort_time_valid"] = perf.gpu_tile_overlap_sort_time_valid;
	r_metrics["tile_overlap_sort_cpu_dispatch_ms"] = perf.tile_overlap_sort_cpu_dispatch_ms;
	r_metrics["tile_overlap_sort_cpu_dispatch_valid"] = perf.tile_overlap_sort_cpu_dispatch_valid;
	r_metrics["gpu_tile_raster_time_ms"] = perf.gpu_tile_raster_time_ms;
	r_metrics["gpu_tile_raster_time_valid"] = perf.gpu_tile_raster_time_valid;
	r_metrics["gpu_tile_prefix_time_ms"] = perf.gpu_tile_prefix_time_ms;
	r_metrics["gpu_tile_prefix_time_valid"] = perf.gpu_tile_prefix_time_valid;
	r_metrics["tile_prefix_cpu_sync_fallback_ms"] = perf.tile_prefix_cpu_sync_fallback_ms;
	r_metrics["tile_prefix_cpu_sync_fallback_valid"] = perf.tile_prefix_cpu_sync_fallback_valid;
	r_metrics["gpu_tile_resolve_time_ms"] = perf.gpu_tile_resolve_time_ms;
	r_metrics["gpu_tile_resolve_time_valid"] = perf.gpu_tile_resolve_time_valid;
	r_metrics["gpu_timing_frame_serial"] = static_cast<int64_t>(perf.gpu_timing_frame_serial);
	r_metrics["gpu_timing_frames_behind"] = static_cast<int64_t>(perf.gpu_timing_frames_behind);
	GaussianSplatting::GpuPassTiming::append_to_dictionary(r_metrics, perf.gpu_pass_timing);
	r_metrics["gpu_timeline_inflight_frames"] = static_cast<int64_t>(perf.gpu_timeline_inflight_frames);
	r_metrics["gpu_timeline_completed_frames"] = static_cast<int64_t>(perf.gpu_timeline_completed_frames);
	r_metrics["gpu_timeline_stall_count"] = static_cast<int64_t>(perf.gpu_timeline_stall_count);
	r_metrics["gpu_timeline_stall_ms"] = perf.gpu_timeline_stall_ms;
	r_metrics["gpu_timeline_last_value"] = static_cast<int64_t>(perf.gpu_timeline_last_value);
	r_metrics["tile_assignment_ms"] = debug_state.last_tile_assignment_ms;
	r_metrics["tile_rasterization_ms"] = debug_state.last_tile_rasterization_ms;
	r_metrics["debug_last_render_time_ms"] = debug_state.last_render_time_ms;
	r_metrics["debug_last_sort_time_ms"] = debug_state.last_sort_time_ms;
	r_metrics["stage_metrics_valid"] = p_stage_valid;
	r_metrics["stage_cull_has_visible"] = p_stage_metrics.cull.has_visible;
	r_metrics["stage_cull_visible_count"] = p_stage_metrics.cull.visible_count;
	r_metrics["stage_cull_candidate_count"] = p_stage_metrics.cull.candidate_count;
	r_metrics["stage_cull_time_ms"] = p_stage_metrics.cull.cull_time_ms;
	r_metrics["stage_cull_visible_domain"] = GaussianRenderState::index_domain_to_string(p_stage_metrics.cull.visible_domain);
	r_metrics["stage_sort_executed"] = p_stage_metrics.sort.did_sort;
	r_metrics["stage_sort_input_count"] = p_stage_metrics.sort.input_count;
	r_metrics["stage_sort_sorted_count"] = p_stage_metrics.sort.sorted_count;
	r_metrics["stage_sort_time_ms"] = p_stage_metrics.sort.sort_time_ms;
	r_metrics["stage_sort_input_domain"] = GaussianRenderState::index_domain_to_string(p_stage_metrics.sort.input_domain);
	r_metrics["stage_sort_output_domain"] = GaussianRenderState::index_domain_to_string(p_stage_metrics.sort.output_domain);
	r_metrics["stage_raster_time_ms"] = p_stage_metrics.raster.render_time_ms;
	r_metrics["stage_raster_cached"] = p_stage_metrics.raster.reused_cached_render;
	// PR-11b (OD-4a): no raster takes a painterly path any more (the pass is deleted); the key stays because frozen
	// fixtures carry it (renderer/painterly_refusal.h).
	r_metrics["stage_raster_painterly"] = false;
	r_metrics["stage_composite_executed"] = p_stage_metrics.composite_executed;
	r_metrics["stage_composite_time_ms"] = p_stage_metrics.composite_time_ms;
	r_metrics["stage_cull_status"] = p_stage_valid ? _stage_status_to_string(p_stage_metrics.cull_result.status) : String("unknown");
	r_metrics["stage_cull_reason"] = p_stage_metrics.cull_result.reason;
	r_metrics["stage_cull_is_error"] = p_stage_metrics.cull_result.is_error;
	r_metrics["stage_sort_status"] = p_stage_valid ? _stage_status_to_string(p_stage_metrics.sort_result.status) : String("unknown");
	r_metrics["stage_sort_reason"] = p_stage_metrics.sort_result.reason;
	r_metrics["stage_sort_is_error"] = p_stage_metrics.sort_result.is_error;
	r_metrics["stage_raster_status"] = p_stage_valid ? _stage_status_to_string(p_stage_metrics.raster_result.status) : String("unknown");
	r_metrics["stage_raster_reason"] = p_stage_metrics.raster_result.reason;
	r_metrics["stage_raster_is_error"] = p_stage_metrics.raster_result.is_error;
	r_metrics["stage_composite_status"] = p_stage_valid ? _stage_status_to_string(p_stage_metrics.composite_result.status) : String("unknown");
	r_metrics["stage_composite_reason"] = p_stage_metrics.composite_result.reason;
	r_metrics["stage_composite_is_error"] = p_stage_metrics.composite_result.is_error;
	r_metrics["stage_first_failure"] = p_stage_metrics.first_failure_stage;
	r_metrics["stage_skip_cause"] = p_stage_metrics.skip_cause_stage;
	r_metrics["stage_first_failure_instance_index"] = static_cast<int64_t>(p_stage_metrics.first_failure_instance_index);
	r_metrics["stage_first_skipped_instance_index"] = static_cast<int64_t>(p_stage_metrics.first_skipped_instance_index);
	r_metrics["stage_has_degradation"] = p_stage_metrics.has_degradation;
	r_metrics["stage_degradation_reason"] = p_stage_metrics.degradation_reason;
	r_metrics["stage_composite_depth_test_honored"] = p_stage_metrics.composite_depth_test_honored;
	r_metrics["stage_composite_degraded"] = p_stage_metrics.composite_result.degraded;
	r_metrics["stage_composite_strict_contract_violation"] = p_stage_metrics.composite_result.strict_contract_violation;
	r_metrics["selected_route_uid"] = p_stage_valid ? p_stage_metrics.route_uid : String();
	r_metrics["selected_route_backend"] = p_stage_valid ? p_stage_metrics.selected_route_backend : String();
	r_metrics["route_uid"] = debug_state.route_uid;
	r_metrics["sort_route_uid"] = debug_state.sort_route_uid;
	_append_raster_specialization_metrics(perf, r_metrics);

	const Dictionary streaming_state = state_view.get_performance_state_view().resolve_streaming_state();
	if (!streaming_state.is_empty()) {
		r_metrics["streaming_state"] = streaming_state;
		Dictionary streaming_diagnostics;
		if (streaming_state.has("diagnostics")) {
			streaming_diagnostics = streaming_state["diagnostics"];
			r_metrics["streaming_diagnostics"] = streaming_diagnostics;
		}
		r_metrics["streaming_diagnostics_category"] = streaming_state.get("diagnostics_category", String("ok"));
		r_metrics["streaming_diagnostics_reason"] = streaming_state.get("diagnostics_reason", String("healthy"));
		r_metrics["streaming_diagnostics_fingerprint"] = streaming_state.get("diagnostics_fingerprint", String("ok"));
		r_metrics["streaming_diagnostics_has_failure"] = streaming_state.get("diagnostics_has_failure", false);
		r_metrics["streaming_cap_tier_preset"] = streaming_state.get("cap_tier_preset", String("custom"));
		r_metrics["streaming_cap_tier_active"] = streaming_state.get("cap_tier_active", false);
		r_metrics["streaming_effective_upload_cap_mb_per_frame"] = streaming_state.get("effective_upload_cap_mb_per_frame", int64_t(0));
		r_metrics["streaming_effective_upload_cap_mb_per_slice"] = streaming_state.get("effective_upload_cap_mb_per_slice", int64_t(0));
		r_metrics["streaming_effective_upload_cap_mb_per_second"] = streaming_state.get("effective_upload_cap_mb_per_second", int64_t(0));
		r_metrics["streaming_effective_vram_budget_mb"] = streaming_state.get("effective_vram_budget_mb", int64_t(0));
		r_metrics["streaming_effective_vram_min_chunks"] = streaming_state.get("effective_vram_min_chunks", int64_t(0));
		r_metrics["streaming_effective_vram_max_chunks"] = streaming_state.get("effective_vram_max_chunks", int64_t(0));
		r_metrics["streaming_requested_vram_budget_mb"] = streaming_state.get("requested_vram_budget_mb", int64_t(0));
		r_metrics["streaming_cap_source_upload_mb_per_frame"] = streaming_state.get("cap_source_upload_mb_per_frame", String("project_default"));
		r_metrics["streaming_cap_source_upload_mb_per_slice"] = streaming_state.get("cap_source_upload_mb_per_slice", String("project_default"));
		r_metrics["streaming_cap_source_upload_mb_per_second"] = streaming_state.get("cap_source_upload_mb_per_second", String("project_default"));
		r_metrics["streaming_cap_source_vram_budget_mb"] = streaming_state.get("cap_source_vram_budget_mb", String("project_default"));
		r_metrics["streaming_requested_cap_source_vram_budget_mb"] = streaming_state.get("requested_cap_source_vram_budget_mb", String("project_default"));
		r_metrics["streaming_cap_source_vram_min_chunks"] = streaming_state.get("cap_source_vram_min_chunks", String("project_default"));
		r_metrics["streaming_cap_source_vram_max_chunks"] = streaming_state.get("cap_source_vram_max_chunks", String("project_default"));
		r_metrics["streaming_vram_budget_capacity_verified"] = streaming_state.get("vram_budget_capacity_verified", false);
		r_metrics["streaming_vram_budget_unknown_capacity_fallback"] = streaming_state.get("vram_budget_unknown_capacity_fallback", false);
		r_metrics["streaming_vram_budget_unverified"] = streaming_state.get("vram_budget_unverified", false);
		r_metrics["streaming_upload_frame_cap_hit"] = streaming_state.get("upload_frame_cap_hit", false);
		r_metrics["streaming_upload_slice_cap_hit"] = streaming_state.get("upload_slice_cap_hit", false);
		r_metrics["streaming_upload_bandwidth_cap_hit"] = streaming_state.get("upload_bandwidth_cap_hit", false);
		r_metrics["streaming_chunk_load_cap_hit"] = streaming_state.get("chunk_load_cap_hit", false);
		r_metrics["streaming_vram_chunk_cap_hit"] = streaming_state.get("vram_chunk_cap_hit", false);
		r_metrics["streaming_queue_pressure_active"] = streaming_state.get("queue_pressure_active", false);
		r_metrics["streaming_queue_pressure_frames"] = streaming_diagnostics.get("queue_pressure_frames", int64_t(0));
		r_metrics["streaming_vram_cap_hit_frames"] = streaming_diagnostics.get("vram_cap_hit_frames", int64_t(0));
		r_metrics["streaming_initial_capacity"] = streaming_state.get("streaming_initial_capacity", int64_t(0));
		r_metrics["streaming_current_capacity"] = streaming_state.get("streaming_current_capacity", int64_t(0));
		r_metrics["streaming_grow_count"] = streaming_state.get("streaming_grow_count", int64_t(0));
	} else {
		r_metrics["streaming_diagnostics_category"] = String("unknown");
		r_metrics["streaming_diagnostics_reason"] = String("unavailable");
		r_metrics["streaming_diagnostics_fingerprint"] = String("unavailable");
		r_metrics["streaming_diagnostics_has_failure"] = false;
		r_metrics["streaming_cap_tier_preset"] = String("custom");
		r_metrics["streaming_cap_tier_active"] = false;
		r_metrics["streaming_effective_upload_cap_mb_per_frame"] = static_cast<int64_t>(0);
		r_metrics["streaming_effective_upload_cap_mb_per_slice"] = static_cast<int64_t>(0);
		r_metrics["streaming_effective_upload_cap_mb_per_second"] = static_cast<int64_t>(0);
		r_metrics["streaming_effective_vram_budget_mb"] = static_cast<int64_t>(0);
		r_metrics["streaming_effective_vram_min_chunks"] = static_cast<int64_t>(0);
		r_metrics["streaming_effective_vram_max_chunks"] = static_cast<int64_t>(0);
		r_metrics["streaming_requested_vram_budget_mb"] = static_cast<int64_t>(0);
		r_metrics["streaming_cap_source_upload_mb_per_frame"] = String("project_default");
		r_metrics["streaming_cap_source_upload_mb_per_slice"] = String("project_default");
		r_metrics["streaming_cap_source_upload_mb_per_second"] = String("project_default");
		r_metrics["streaming_cap_source_vram_budget_mb"] = String("project_default");
		r_metrics["streaming_requested_cap_source_vram_budget_mb"] = String("project_default");
		r_metrics["streaming_cap_source_vram_min_chunks"] = String("project_default");
		r_metrics["streaming_cap_source_vram_max_chunks"] = String("project_default");
		r_metrics["streaming_vram_budget_capacity_verified"] = false;
		r_metrics["streaming_vram_budget_unknown_capacity_fallback"] = false;
		r_metrics["streaming_vram_budget_unverified"] = false;
		r_metrics["streaming_upload_frame_cap_hit"] = false;
		r_metrics["streaming_upload_slice_cap_hit"] = false;
		r_metrics["streaming_upload_bandwidth_cap_hit"] = false;
		r_metrics["streaming_chunk_load_cap_hit"] = false;
		r_metrics["streaming_vram_chunk_cap_hit"] = false;
		r_metrics["streaming_queue_pressure_active"] = false;
		r_metrics["streaming_queue_pressure_frames"] = static_cast<int64_t>(0);
		r_metrics["streaming_vram_cap_hit_frames"] = static_cast<int64_t>(0);
		r_metrics["streaming_initial_capacity"] = static_cast<int64_t>(0);
		r_metrics["streaming_current_capacity"] = static_cast<int64_t>(0);
		r_metrics["streaming_grow_count"] = static_cast<int64_t>(0);
	}

	if (subsystem_state.rasterizer.is_valid()) {
		Vector2i tile_grid = subsystem_state.rasterizer->get_tile_grid_size();
		r_metrics["tile_grid_size"] = tile_grid;
		r_metrics["tile_size"] = subsystem_state.rasterizer->get_tile_size();
		RasterStats raster_stats = subsystem_state.rasterizer->get_render_stats();
		r_metrics["raster_total_tiles"] = static_cast<int64_t>(raster_stats.total_tiles);
		r_metrics["raster_empty_tiles"] = static_cast<int64_t>(raster_stats.empty_tiles);
		r_metrics["raster_overflow_tiles"] = static_cast<int64_t>(raster_stats.tiles_with_overflow);
		r_metrics["raster_max_splats_per_tile"] = static_cast<int64_t>(raster_stats.max_splats_in_tile);
		r_metrics["raster_avg_splats_per_tile"] = raster_stats.average_splats_per_tile;
		r_metrics["raster_occupancy_ratio"] = raster_stats.occupancy_ratio;
		r_metrics["raster_dense_ratio"] = raster_stats.dense_ratio;
		r_metrics["raster_overflow_ratio"] = raster_stats.overflow_ratio;
		r_metrics["raster_path_reason"] = raster_stats.last_raster_choice_reason;
		r_metrics["raster_compute_allowed"] = raster_stats.allow_compute_raster;
		r_metrics["raster_feature_global_sort"] = raster_stats.global_sort_enabled;
		r_metrics["raster_feature_packed_stage_data"] = raster_stats.feature_packed_stage_data;
		r_metrics["raster_feature_tighter_bounds"] = raster_stats.feature_tighter_bounds;
		r_metrics["raster_feature_sh_amortization"] = raster_stats.feature_sh_amortization;
		r_metrics["raster_sh_amortization_divisor"] = static_cast<int64_t>(raster_stats.sh_amortization_divisor);
		r_metrics["raster_feature_quantized_storage"] = raster_stats.feature_quantized_storage;
		r_metrics["raster_feature_debug_counters"] = raster_stats.feature_debug_counters;
		r_metrics["raster_tile_splat_capacity"] = static_cast<int64_t>(raster_stats.raster_tile_splat_capacity);
		r_metrics["raster_max_raster_splats_per_tile"] = static_cast<int64_t>(raster_stats.max_raster_splats_per_tile);
		r_metrics["raster_shader_defines_hash"] = String::num_uint64(raster_stats.shader_defines_hash);
		r_metrics["overlap_records"] = static_cast<int64_t>(raster_stats.overlap_records);
		r_metrics["overlap_record_budget"] = static_cast<int64_t>(raster_stats.overlap_record_budget);
		r_metrics["overlap_record_budget_effective"] = static_cast<int64_t>(raster_stats.overlap_record_budget_effective);
		r_metrics["overlap_record_budget_configured"] = static_cast<int64_t>(raster_stats.overlap_record_budget_configured);
		r_metrics["overlap_thinning_keep_ratio"] = raster_stats.overlap_thinning_keep_ratio;
		r_metrics["raster_overlap_records"] = static_cast<int64_t>(raster_stats.overlap_records);
		r_metrics["raster_overlap_record_budget"] = static_cast<int64_t>(raster_stats.overlap_record_budget);
		r_metrics["raster_overlap_record_budget_effective"] = static_cast<int64_t>(raster_stats.overlap_record_budget_effective);
		r_metrics["raster_overlap_record_budget_configured"] = static_cast<int64_t>(raster_stats.overlap_record_budget_configured);
		r_metrics["raster_overlap_thinning_keep_ratio"] = raster_stats.overlap_thinning_keep_ratio;
		// Derived tile-density fields. raster_avg_splats_per_tile is reported
		// by the renderer over ALL tiles including empties, which understates
		// per-active-tile load by ~15x at typical occupancy. Expose explicit
		// active-tile counts and a pessimistic per-pixel-ops estimate so the
		// raster cost can be reasoned about directly.
		const int64_t total_tiles_i = static_cast<int64_t>(raster_stats.total_tiles);
		const int64_t empty_tiles_i = static_cast<int64_t>(raster_stats.empty_tiles);
		const int64_t active_tiles_i = total_tiles_i > empty_tiles_i ? (total_tiles_i - empty_tiles_i) : 0;
		r_metrics["raster_active_tiles"] = active_tiles_i;
		const double records_d = double(raster_stats.overlap_records);
		r_metrics["raster_avg_splats_per_active_tile"] = active_tiles_i > 0
				? records_d / double(active_tiles_i)
				: 0.0;
		const int tile_size_px = subsystem_state.rasterizer->get_tile_size();
		const double tile_pixel_count = double(tile_size_px) * double(tile_size_px);
		r_metrics["raster_splat_pixel_ops_estimate"] = records_d * tile_pixel_count;
		// Shader counter readback (populated when GS_COLLECT_RASTER_STATS is
		// compiled in AND debug_flags[1] runtime flag is on -- HUD,
		// splat-coverage overlay, or perf_capture_raster_shader_counters).
		// Zero when shader counters are off; the perf-capture harness should
		// flip set_perf_capture_raster_shader_counters(true) to populate.
		RasterOverflowStats overflow = subsystem_state.rasterizer->get_overflow_stats();
		r_metrics["raster_sample_count"] = static_cast<int64_t>(overflow.raster_sample_count);
		r_metrics["raster_splats_iterated"] = static_cast<int64_t>(overflow.raster_splats_iterated);
		r_metrics["raster_splats_contributed"] = static_cast<int64_t>(overflow.raster_splats_contributed);
		r_metrics["raster_reject_sorted_idx_oob"] = static_cast<int64_t>(overflow.raster_reject_sorted_idx_oob);
		r_metrics["raster_reject_gaussian_idx_oob"] = static_cast<int64_t>(overflow.raster_reject_gaussian_idx_oob);
		r_metrics["raster_reject_base_opacity"] = static_cast<int64_t>(overflow.raster_reject_base_opacity);
		r_metrics["raster_reject_nan_inf"] = static_cast<int64_t>(overflow.raster_reject_nan_inf);
		r_metrics["raster_reject_weight"] = static_cast<int64_t>(overflow.raster_reject_weight);
		r_metrics["raster_reject_alpha"] = static_cast<int64_t>(overflow.raster_reject_alpha);
		r_metrics["raster_reject_index_mismatch"] = static_cast<int64_t>(overflow.raster_reject_index_mismatch);
		r_metrics["raster_break_remaining_alpha"] = static_cast<int64_t>(overflow.raster_break_remaining_alpha);
		r_metrics["raster_break_final_alpha"] = static_cast<int64_t>(overflow.raster_break_final_alpha);
		r_metrics["raster_break_subgroup_early_exit"] = static_cast<int64_t>(overflow.raster_break_subgroup_early_exit);
		r_metrics["raster_has_depth"] = static_cast<int64_t>(overflow.raster_has_depth);
		r_metrics["raster_alpha_sum_q10"] = static_cast<int64_t>(overflow.raster_alpha_sum_q10);
		// Previously-uninstrumented continue paths. Splits the "iterated but
		// neither contributed nor rejected" bucket into measurable parts:
		// (a) conic spatial-extent reject, (b) LOD-modulated opacity reject,
		// (c) zero blend-alpha reject. Without these the inner-loop cost story
		// can't distinguish "math wasted on low-contribution splats" from
		// "spatial coverage too wide".
		r_metrics["raster_reject_quadratic"] = static_cast<int64_t>(overflow.raster_reject_quadratic);
		r_metrics["raster_reject_lod_opacity"] = static_cast<int64_t>(overflow.raster_reject_lod_opacity);
		r_metrics["raster_reject_blend_alpha"] = static_cast<int64_t>(overflow.raster_reject_blend_alpha);
		r_metrics["sorted_indices_blend_fallback_active"] = raster_stats.sorted_indices_blend_fallback_active;
		r_metrics["sorted_indices_blend_fallback_reason"] = raster_stats.sorted_indices_blend_fallback_reason;
	} else {
		r_metrics["tile_grid_size"] = Vector2i(0, 0);
		r_metrics["tile_size"] = 0;
		r_metrics["overlap_records"] = static_cast<int64_t>(0);
		r_metrics["overlap_record_budget"] = static_cast<int64_t>(0);
		r_metrics["overlap_record_budget_effective"] = static_cast<int64_t>(0);
		r_metrics["overlap_record_budget_configured"] = static_cast<int64_t>(0);
		r_metrics["overlap_thinning_keep_ratio"] = 1.0f;
		r_metrics["sorted_indices_blend_fallback_active"] = false;
		r_metrics["sorted_indices_blend_fallback_reason"] = String();
	}
}

static Dictionary _validate_production_metrics(const Dictionary &p_metrics) {
	Array issues;
	Array contract = _production_metrics_contract();
	for (int i = 0; i < contract.size(); i++) {
		const String key = contract[i];
		if (!p_metrics.has(key)) {
			issues.push_back(vformat("missing:%s", key));
		}
	}

	const int64_t visible_splats = p_metrics.get("visible_splats", int64_t(-1));
	const int64_t total_splats = p_metrics.get("total_splats", int64_t(-1));
	if (visible_splats < 0) {
		issues.push_back("visible_splats_negative");
	}
	if (total_splats < 0) {
		issues.push_back("total_splats_negative");
	}
	// NOTE: visible_splats CAN exceed total_splats with instance pipeline because:
	// - visible_splats is aggregated across all instances
	// - total_splats is from a single GaussianData asset
	// - overlap rendering duplicates splats across tile boundaries
	// This is expected behavior, not a contract violation.

	const float cull_ms = static_cast<float>(p_metrics.get("cull_ms", -1.0f));
	const float sort_ms = static_cast<float>(p_metrics.get("sort_ms", -1.0f));
	const float raster_ms = static_cast<float>(p_metrics.get("raster_ms", -1.0f));
	const float composite_ms = static_cast<float>(p_metrics.get("composite_ms", -1.0f));
	const float stage_total_ms = static_cast<float>(p_metrics.get("stage_total_ms", -1.0f));
	const float render_ms = static_cast<float>(p_metrics.get("render_ms", -1.0f));
	const float frame_time_ms = static_cast<float>(p_metrics.get("frame_time_ms", -1.0f));
	const float gpu_frame_ms = static_cast<float>(p_metrics.get("gpu_frame_ms", -1.0f));
	const float gpu_binning_ms = static_cast<float>(p_metrics.get("gpu_binning_ms", -1.0f));
	const float gpu_prefix_ms = static_cast<float>(p_metrics.get("gpu_prefix_ms", -1.0f));
	const float gpu_raster_ms = static_cast<float>(p_metrics.get("gpu_raster_ms", -1.0f));
	const float gpu_resolve_ms = static_cast<float>(p_metrics.get("gpu_resolve_ms", -1.0f));
	const float raster_avg_splats_per_tile = static_cast<float>(p_metrics.get("raster_avg_splats_per_tile", 0.0f));
	const float raster_occupancy_ratio = static_cast<float>(p_metrics.get("raster_occupancy_ratio", 0.0f));
	const float raster_dense_ratio = static_cast<float>(p_metrics.get("raster_dense_ratio", 0.0f));
	const float raster_overflow_ratio = static_cast<float>(p_metrics.get("raster_overflow_ratio", 0.0f));
	const float raster_overlap_thinning_keep_ratio = static_cast<float>(p_metrics.get("raster_overlap_thinning_keep_ratio", 1.0f));
	const int64_t gpu_timing_frame_serial = p_metrics.get("gpu_timing_frame_serial", int64_t(-1));
	const int64_t gpu_timing_frames_behind = p_metrics.get("gpu_timing_frames_behind", int64_t(-1));
	const int64_t raster_total_tiles = p_metrics.get("raster_total_tiles", int64_t(-1));
	const int64_t raster_empty_tiles = p_metrics.get("raster_empty_tiles", int64_t(-1));
	const int64_t raster_overflow_tiles = p_metrics.get("raster_overflow_tiles", int64_t(-1));
	const int64_t raster_max_splats_per_tile = p_metrics.get("raster_max_splats_per_tile", int64_t(-1));
	const int64_t raster_overlap_records = p_metrics.get("raster_overlap_records", int64_t(-1));
	const int64_t raster_overlap_record_budget = p_metrics.get("raster_overlap_record_budget", int64_t(-1));
	const int64_t raster_overlap_record_budget_effective = p_metrics.get("raster_overlap_record_budget_effective", int64_t(-1));
	const int64_t raster_overlap_record_budget_configured = p_metrics.get("raster_overlap_record_budget_configured", int64_t(-1));
	const int64_t raster_sh_amortization_divisor = p_metrics.get("raster_sh_amortization_divisor", int64_t(-1));
	const int64_t raster_tile_splat_capacity = p_metrics.get("raster_tile_splat_capacity", int64_t(-1));
	const int64_t raster_max_raster_splats_per_tile = p_metrics.get("raster_max_raster_splats_per_tile", int64_t(-1));

	if (cull_ms < 0.0f || !_is_finite(cull_ms)) {
		issues.push_back("cull_ms_invalid");
	}
	if (sort_ms < 0.0f || !_is_finite(sort_ms)) {
		issues.push_back("sort_ms_invalid");
	}
	if (raster_ms < 0.0f || !_is_finite(raster_ms)) {
		issues.push_back("raster_ms_invalid");
	}
	if (composite_ms < 0.0f || !_is_finite(composite_ms)) {
		issues.push_back("composite_ms_invalid");
	}
	if (stage_total_ms < 0.0f || !_is_finite(stage_total_ms)) {
		issues.push_back("stage_total_ms_invalid");
	}
	if (render_ms < 0.0f || !_is_finite(render_ms)) {
		issues.push_back("render_ms_invalid");
	}
	if (frame_time_ms < 0.0f || !_is_finite(frame_time_ms)) {
		issues.push_back("frame_time_ms_invalid");
	}
	if (gpu_frame_ms < 0.0f || !_is_finite(gpu_frame_ms)) {
		issues.push_back("gpu_frame_ms_invalid");
	}
	if (gpu_binning_ms < 0.0f || !_is_finite(gpu_binning_ms)) {
		issues.push_back("gpu_binning_ms_invalid");
	}
	if (gpu_prefix_ms < 0.0f || !_is_finite(gpu_prefix_ms)) {
		issues.push_back("gpu_prefix_ms_invalid");
	}
	if (gpu_raster_ms < 0.0f || !_is_finite(gpu_raster_ms)) {
		issues.push_back("gpu_raster_ms_invalid");
	}
	if (gpu_resolve_ms < 0.0f || !_is_finite(gpu_resolve_ms)) {
		issues.push_back("gpu_resolve_ms_invalid");
	}
	if (gpu_timing_frame_serial < 0) {
		issues.push_back("gpu_timing_frame_serial_invalid");
	}
	if (gpu_timing_frames_behind < 0) {
		issues.push_back("gpu_timing_frames_behind_invalid");
	}
	if (raster_total_tiles < 0 || raster_empty_tiles < 0 || raster_overflow_tiles < 0 ||
			raster_max_splats_per_tile < 0 || raster_overlap_records < 0 ||
			raster_overlap_record_budget < 0 || raster_overlap_record_budget_effective < 0 ||
			raster_overlap_record_budget_configured < 0 || raster_sh_amortization_divisor < 0 ||
			raster_tile_splat_capacity < 0 || raster_max_raster_splats_per_tile < 0) {
		issues.push_back("raster_counters_invalid");
	}
	if (!_is_finite(raster_avg_splats_per_tile) || raster_avg_splats_per_tile < 0.0f ||
			!_is_finite(raster_occupancy_ratio) || raster_occupancy_ratio < 0.0f ||
			!_is_finite(raster_dense_ratio) || raster_dense_ratio < 0.0f ||
			!_is_finite(raster_overflow_ratio) || raster_overflow_ratio < 0.0f ||
			!_is_finite(raster_overlap_thinning_keep_ratio) || raster_overlap_thinning_keep_ratio < 0.0f) {
		issues.push_back("raster_ratios_invalid");
	}

	const bool stage_valid = bool(p_metrics.get("stage_metrics_valid", false));
	if (!stage_valid) {
		issues.push_back("stage_metrics_invalid");
	}
	const String route_uid = p_metrics.get("route_uid", String());
	const String selected_route_uid = p_metrics.get("selected_route_uid", String());
	const String selected_route_backend = p_metrics.get("selected_route_backend", String());
	const String sort_route_uid = p_metrics.get("sort_route_uid", String());
	const String cull_route_uid = p_metrics.get("cull_route_uid", String());
	const String cull_route_reason = p_metrics.get("cull_route_reason", String());
	const bool route_no_device = route_uid == String(RenderRouteUID::COMMON_FAIL_NO_DEVICE);
	if (stage_valid && route_uid.is_empty()) {
		issues.push_back("route_uid_empty");
	}
	if (stage_valid && selected_route_uid.is_empty()) {
		issues.push_back("selected_route_uid_empty");
	}
	if (stage_valid && RenderRouteUID::is_route_uid_missing(selected_route_uid)) {
		issues.push_back("selected_route_uid_missing");
	}
	if (stage_valid && selected_route_backend.is_empty()) {
		issues.push_back("selected_route_backend_empty");
	}
	// No-device fallback can legitimately skip sort-route assignment.
	if (stage_valid && !route_no_device && sort_route_uid.is_empty()) {
		issues.push_back("sort_route_uid_empty");
	}
	if (stage_valid && cull_route_uid.is_empty()) {
		issues.push_back("cull_route_uid_empty");
	}
	if (stage_valid && RenderRouteUID::is_route_uid_missing(cull_route_uid)) {
		issues.push_back("cull_route_uid_missing");
	}
	if (stage_valid && cull_route_reason.is_empty()) {
		issues.push_back("cull_route_reason_empty");
	}
	const String stage_cull_status = p_metrics.get("stage_cull_status", String("unknown"));
	const String stage_sort_status = p_metrics.get("stage_sort_status", String("unknown"));
	const String stage_raster_status = p_metrics.get("stage_raster_status", String("unknown"));
	if (!route_uid.is_empty() && !sort_route_uid.is_empty()) {
		const bool sort_route_no_device = sort_route_uid == String(RenderRouteUID::COMMON_FAIL_NO_DEVICE);
		if (route_no_device != sort_route_no_device) {
			issues.push_back("route_sort_route_device_mismatch");
		}
		if (stage_sort_status == "success" && sort_route_uid.begins_with("COMMON.FAIL.")) {
			issues.push_back("sort_route_uid_status_mismatch");
		}
	}
	const bool has_meaningful_workload = MAX(visible_splats, total_splats) >= 1024;
	if (stage_valid && has_meaningful_workload && total_splats > 0 && stage_cull_status == "success" && cull_ms <= 0.0f) {
		issues.push_back("cull_ms_placeholder");
	}
	// #1180: a frame whose sort stage reports the omitted depth pre-sort has no sort time, and may not carry one.
	const bool presort_omitted = p_metrics.get("stage_sort_presort_omitted", false);
	if (stage_valid && presort_omitted && sort_ms > 0.0f) {
		issues.push_back("sort_ms_on_omitted_presort");
	}
	if (stage_valid && has_meaningful_workload && visible_splats > 0 && stage_sort_status == "success" && !presort_omitted && sort_ms <= 0.0f) {
		issues.push_back("sort_ms_placeholder");
	}
	if (stage_valid && has_meaningful_workload && visible_splats > 0 && stage_raster_status == "success" && raster_ms <= 0.0f) {
		issues.push_back("raster_ms_placeholder");
	}
	const bool has_gpu_breakdown = bool(p_metrics.get("gpu_pass_breakdown_available", false)) ||
			gpu_binning_ms > 0.0f ||
			gpu_prefix_ms > 0.0f ||
			gpu_raster_ms > 0.0f ||
			gpu_resolve_ms > 0.0f;
	if (stage_valid && has_meaningful_workload && visible_splats > 0 &&
			stage_raster_status == "success" &&
			gpu_timing_frame_serial > 0 &&
			gpu_frame_ms > 0.0f &&
			!has_gpu_breakdown) {
		issues.push_back("gpu_pass_timing_placeholder");
	}

	const String data_source = p_metrics.get("data_source", String());
	if (data_source.is_empty()) {
		issues.push_back("data_source_empty");
	}
	const String raster_path = p_metrics.get("raster_path", String());
	if (raster_path.is_empty()) {
		issues.push_back("raster_path_empty");
	}
	const String raster_shader_defines_hash = p_metrics.get("raster_shader_defines_hash", String());
	if (raster_shader_defines_hash.is_empty()) {
		issues.push_back("raster_shader_defines_hash_empty");
	}

	String issues_text;
	for (int i = 0; i < issues.size(); i++) {
		if (i > 0) {
			issues_text += ", ";
		}
		const String issue = issues[i];
		issues_text += issue;
	}
	if (!issues.is_empty()) {
		GS_LOG_WARN_DEFAULT(vformat("[Diagnostics] Production metrics contract violated: %s", issues_text));
#ifdef DEV_ENABLED
		WARN_PRINT(vformat("Production metrics contract violated: %s", issues_text));
#endif
	}

	Dictionary validation;
	validation["valid"] = issues.is_empty();
	validation["issues"] = issues;
	validation["frame"] = p_metrics.get("frame", int64_t(0));
	return validation;
}

static Dictionary _evaluate_perf_gate(const ProductionMetricsConfig &p_config, const Dictionary &p_metrics) {
	Dictionary result;
	result["enabled"] = p_config.perf_gate_enabled;
	result["applicable"] = false;
	result["passed"] = true;
	result["budget_ms"] = p_config.perf_gate_budget_ms;
	result["splat_threshold"] = static_cast<int64_t>(p_config.perf_gate_splat_threshold);

	if (!p_config.perf_gate_enabled) {
		result["reason"] = "disabled";
		return result;
	}

	const bool stage_valid = bool(p_metrics.get("stage_metrics_valid", false));
	const int64_t visible_splats = p_metrics.get("visible_splats", int64_t(0));
	const float stage_total_ms = static_cast<float>(p_metrics.get("stage_total_ms", 0.0f));
	result["visible_splats"] = visible_splats;
	result["stage_total_ms"] = stage_total_ms;

	if (!stage_valid) {
		result["reason"] = "stage_metrics_invalid";
		return result;
	}
	if (visible_splats < static_cast<int64_t>(p_config.perf_gate_splat_threshold)) {
		result["reason"] = "below_splat_threshold";
		return result;
	}

	result["applicable"] = true;
	const bool passed = stage_total_ms <= p_config.perf_gate_budget_ms;
	result["passed"] = passed;
	result["reason"] = passed ? "within_budget" : "budget_exceeded";
	result["over_budget_ms"] = passed ? 0.0f : (stage_total_ms - p_config.perf_gate_budget_ms);
	return result;
}

static void _update_production_summary(GaussianSplatRenderer::DiagnosticsState &p_state,
		const ProductionMetricsConfig &p_config,
		const Dictionary &p_metrics,
		const Dictionary &p_perf_gate_result,
		uint64_t p_frame_end_usec) {
	const uint64_t frame = static_cast<uint64_t>(p_metrics.get("frame", int64_t(0)));
	if (p_state.production_metrics_window_frames == 0) {
		p_state.production_metrics_window_start_frame = frame;
		p_state.production_metrics_window_start_usec = p_frame_end_usec;
	}

	p_state.production_metrics_window_frames++;

	const float render_ms = static_cast<float>(p_metrics.get("render_ms", 0.0f));
	const float frame_time_ms = static_cast<float>(p_metrics.get("frame_time_ms", 0.0f));
	const float cull_ms = static_cast<float>(p_metrics.get("cull_ms", 0.0f));
	const float sort_ms = static_cast<float>(p_metrics.get("sort_ms", 0.0f));
	const float raster_ms = static_cast<float>(p_metrics.get("raster_ms", 0.0f));
	const float composite_ms = static_cast<float>(p_metrics.get("composite_ms", 0.0f));
	const float stage_total_ms = static_cast<float>(p_metrics.get("stage_total_ms", 0.0f));
	const uint32_t visible_splats = static_cast<uint32_t>(static_cast<int64_t>(p_metrics.get("visible_splats", int64_t(0))));

	p_state.production_metrics_frame_ms_sum += static_cast<double>(frame_time_ms > 0.0f ? frame_time_ms : render_ms);
	p_state.production_metrics_cull_ms_sum += static_cast<double>(cull_ms);
	p_state.production_metrics_sort_ms_sum += static_cast<double>(sort_ms);
	p_state.production_metrics_raster_ms_sum += static_cast<double>(raster_ms);
	p_state.production_metrics_composite_ms_sum += static_cast<double>(composite_ms);
	p_state.production_metrics_stage_total_ms_sum += static_cast<double>(stage_total_ms);
	p_state.production_metrics_frame_ms_peak = MAX(p_state.production_metrics_frame_ms_peak,
			static_cast<double>(frame_time_ms > 0.0f ? frame_time_ms : render_ms));
	p_state.production_metrics_stage_ms_peak = MAX(p_state.production_metrics_stage_ms_peak, static_cast<double>(stage_total_ms));
	p_state.production_metrics_visible_peak = MAX(p_state.production_metrics_visible_peak, visible_splats);
	p_state.production_metrics_visible_sum += visible_splats;

	if (bool(p_perf_gate_result.get("enabled", false)) && bool(p_perf_gate_result.get("applicable", false))) {
		p_state.production_metrics_perf_gate_checks++;
		if (!bool(p_perf_gate_result.get("passed", true))) {
			p_state.production_metrics_perf_gate_failures++;
		}
	}

	if (p_state.production_metrics_window_frames < p_config.summary_interval_frames) {
		return;
	}

	const double frame_count = static_cast<double>(p_state.production_metrics_window_frames);
	Dictionary summary;
	summary["start_frame"] = static_cast<int64_t>(p_state.production_metrics_window_start_frame);
	summary["end_frame"] = static_cast<int64_t>(frame);
	summary["frame_count"] = static_cast<int64_t>(p_state.production_metrics_window_frames);
	summary["window_start_usec"] = static_cast<int64_t>(p_state.production_metrics_window_start_usec);
	summary["window_end_usec"] = static_cast<int64_t>(p_frame_end_usec);
	summary["avg_frame_ms"] = frame_count > 0.0 ? p_state.production_metrics_frame_ms_sum / frame_count : 0.0;
	summary["avg_cull_ms"] = frame_count > 0.0 ? p_state.production_metrics_cull_ms_sum / frame_count : 0.0;
	summary["avg_sort_ms"] = frame_count > 0.0 ? p_state.production_metrics_sort_ms_sum / frame_count : 0.0;
	summary["avg_raster_ms"] = frame_count > 0.0 ? p_state.production_metrics_raster_ms_sum / frame_count : 0.0;
	summary["avg_composite_ms"] = frame_count > 0.0 ? p_state.production_metrics_composite_ms_sum / frame_count : 0.0;
	summary["avg_stage_total_ms"] = frame_count > 0.0 ? p_state.production_metrics_stage_total_ms_sum / frame_count : 0.0;
	summary["peak_frame_ms"] = p_state.production_metrics_frame_ms_peak;
	summary["peak_stage_total_ms"] = p_state.production_metrics_stage_ms_peak;
	summary["max_visible_splats"] = static_cast<int64_t>(p_state.production_metrics_visible_peak);
	summary["avg_visible_splats"] = frame_count > 0.0
			? static_cast<double>(p_state.production_metrics_visible_sum) / frame_count
			: 0.0;
	summary["perf_gate_checks"] = static_cast<int64_t>(p_state.production_metrics_perf_gate_checks);
	summary["perf_gate_failures"] = static_cast<int64_t>(p_state.production_metrics_perf_gate_failures);

	p_state.production_metrics_summaries.push_back(summary);
	while (p_state.production_metrics_summaries.size() > p_config.summary_history_size) {
		p_state.production_metrics_summaries.remove_at(0);
	}

	p_state.production_metrics_window_start_frame = 0;
	p_state.production_metrics_window_start_usec = 0;
	p_state.production_metrics_window_frames = 0;
	p_state.production_metrics_frame_ms_sum = 0.0;
	p_state.production_metrics_cull_ms_sum = 0.0;
	p_state.production_metrics_sort_ms_sum = 0.0;
	p_state.production_metrics_raster_ms_sum = 0.0;
	p_state.production_metrics_composite_ms_sum = 0.0;
	p_state.production_metrics_stage_total_ms_sum = 0.0;
	p_state.production_metrics_frame_ms_peak = 0.0;
	p_state.production_metrics_stage_ms_peak = 0.0;
	p_state.production_metrics_visible_peak = 0;
	p_state.production_metrics_visible_sum = 0;
	p_state.production_metrics_perf_gate_checks = 0;
	p_state.production_metrics_perf_gate_failures = 0;
}
} // namespace

RenderDiagnosticsOrchestrator::RenderDiagnosticsOrchestrator(const Dependencies &p_dependencies) :
		renderer(p_dependencies.renderer),
		debug_state_orchestrator(p_dependencies.debug_state_orchestrator),
		build_device_capability_report(p_dependencies.build_device_capability_report),
		runtime_ports(p_dependencies.runtime_ports) {
	ERR_FAIL_NULL(renderer);
	ERR_FAIL_NULL(debug_state_orchestrator);
	ERR_FAIL_COND_MSG(!build_device_capability_report, "RenderDiagnosticsOrchestrator requires device capability callback.");
	ERR_FAIL_COND_MSG(!runtime_ports.update_gpu_pass_metrics_from_tile_renderer,
			"RenderDiagnosticsOrchestrator requires GPU pass metric refresh callback.");
	ERR_FAIL_COND_MSG(!runtime_ports.get_painterly_config,
			"RenderDiagnosticsOrchestrator requires painterly-config runtime port.");
	ERR_FAIL_COND_MSG(!runtime_ports.get_view_state,
			"RenderDiagnosticsOrchestrator requires view-state runtime port.");
	ERR_FAIL_COND_MSG(!runtime_ports.get_debug_config,
			"RenderDiagnosticsOrchestrator requires debug-config runtime port.");
	ERR_FAIL_COND_MSG(!runtime_ports.resolve_resource_owner,
			"RenderDiagnosticsOrchestrator requires resource-owner runtime port.");
}

void RenderDiagnosticsOrchestrator::record_rendering_error(const RenderingError &p_error) {
	diagnostics_state.runtime_error_statistics.total_errors++;
	if (p_error.get_severity() == RenderingError::Severity::WARNING) {
		diagnostics_state.runtime_error_statistics.total_warnings++;
	}
	diagnostics_state.runtime_error_statistics.last_error = p_error;
	diagnostics_state.runtime_error_statistics.last_error_time_usec = OS::get_singleton()->get_ticks_usec();
	diagnostics_state.runtime_error_statistics.last_error_context = p_error.get_context();
	diagnostics_state.runtime_error_statistics.error_code_counts[p_error.get_code().id]++;
	diagnostics_state.runtime_error_statistics.recent_errors.push_back(p_error);
	if (diagnostics_state.runtime_error_statistics.recent_errors.size() > 16) {
		diagnostics_state.runtime_error_statistics.recent_errors.remove_at(0);
	}
	diagnostics_state.runtime_diagnostics_requested = true;
	GaussianSplatRenderer::ErrorRecoveryStateMachine::State next_state =
			diagnostics_state.recovery_state_machine.state == GaussianSplatRenderer::ErrorRecoveryStateMachine::State::DISABLED
			? GaussianSplatRenderer::ErrorRecoveryStateMachine::State::DISABLED
			: GaussianSplatRenderer::ErrorRecoveryStateMachine::State::DIAGNOSTIC;
	transition_recovery_state(next_state, p_error.get_message());
	// Do NOT call ensure_singleton() here: after module unload calls
	// destroy_singleton(), reviving the instance on a stray late callback would
	// leak it (no second destroy). Module init at register_types.cpp:122 is the
	// canonical creation point; null-guarded get_singleton() is the safe access
	// pattern.
	if (GaussianRenderingDiagnostics::get_singleton()) {
		GaussianRenderingDiagnostics::get_singleton()->notify_error(renderer, p_error);
	}
}

void RenderDiagnosticsOrchestrator::transition_recovery_state(GaussianSplatRenderer::ErrorRecoveryStateMachine::State p_state,
		const String &p_reason) {
	if (diagnostics_state.recovery_state_machine.state == p_state &&
			diagnostics_state.recovery_state_machine.reason == p_reason) {
		return;
	}
	GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
	diagnostics_state.recovery_state_machine.state = p_state;
	diagnostics_state.recovery_state_machine.reason = p_reason;
	diagnostics_state.recovery_state_machine.last_transition_frame = state_provider.get_frame_state_view().frame_counter;
	diagnostics_state.recovery_state_machine.last_transition_time_usec = OS::get_singleton()->get_ticks_usec();
}

void RenderDiagnosticsOrchestrator::record_cross_device_operation(
		const GaussianSplatRenderer::CrossDeviceOperation &p_operation) {
	diagnostics_state.cross_device_operations.push_back(p_operation);
	const int MAX_OPS = 64;
	while (diagnostics_state.cross_device_operations.size() > MAX_OPS) {
		diagnostics_state.cross_device_operations.remove_at(0);
	}
}

void RenderDiagnosticsOrchestrator::capture_frame_timing_sample() {
	GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
	const auto &frame_state = state_provider.get_frame_state_view();
	const auto &sorting_state = state_provider.get_sorting_state_view();
	GaussianSplatRenderer::FrameTimingSample sample;
	sample.timestamp_usec = OS::get_singleton()->get_ticks_usec();
	sample.frame = frame_state.frame_counter;
	sample.render_ms = frame_state.render_time_ms;
	sample.sort_ms = frame_state.sort_time_ms;
	sample.total_ms = frame_state.render_time_ms + frame_state.sort_time_ms;
	sample.visible_splats = frame_state.visible_splat_count.load(std::memory_order_acquire);
	sample.used_gpu = sorting_state.gpu_sorter.is_valid();
	diagnostics_state.frame_timing_history.push_back(sample);
	const int MAX_SAMPLES = 240;
	while (diagnostics_state.frame_timing_history.size() > MAX_SAMPLES) {
		diagnostics_state.frame_timing_history.remove_at(0);
	}
}

void RenderDiagnosticsOrchestrator::increment_frame_counter(bool p_main_view_completed) {
	GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
	capture_frame_timing_sample();
	state_provider.get_frame_state_mut().frame_counter++;
	if (p_main_view_completed) {
		state_provider.get_frame_state_mut().main_view_frame_counter++;
		// #1313 (B1): a main view in which a GPU drop signal advanced had its drawn set cut by a capacity.
		uint64_t signal = 0;
		const Ref<TileRenderer> tile = renderer->get_tile_renderer();
		if (tile.is_valid()) {
			signal += uint64_t(tile->get_overflow_drop_events()) + uint64_t(tile->get_binning_drop_events()) +
					uint64_t(tile->get_raster_tile_cap_drop_events());
		}
		if (GPUSortingPipeline *sorting_pipeline = state_provider.get_sorting_pipeline()) {
			signal += uint64_t(sorting_pipeline->get_instance_count_overflow_events());
		}
		auto &resource_state = renderer->get_resource_state();
		if (signal > resource_state.truncation_signal_total) { ++resource_state.silent_truncation_frames; }
		resource_state.truncation_signal_total = signal;
	}
	// See notify_error: avoid post-destroy resurrection.
	if (GaussianRenderingDiagnostics::get_singleton()) {
		GaussianRenderingDiagnostics::get_singleton()->notify_frame_completed(renderer);
	}
	emit_runtime_diagnostics_if_requested();
}

void RenderDiagnosticsOrchestrator::emit_runtime_diagnostics_if_requested() {
	if (!diagnostics_state.runtime_diagnostics_requested) {
		return;
	}
	// See notify_error: avoid post-destroy resurrection.
	if (GaussianRenderingDiagnostics::get_singleton()) {
		GaussianRenderingDiagnostics::get_singleton()->request_runtime_report();
	}
	diagnostics_state.runtime_diagnostics_requested = false;
}

Array RenderDiagnosticsOrchestrator::serialize_texture_trace() const {
	Array result;
	for (const GaussianSplatRenderer::TextureTraceEntry &entry : diagnostics_state.texture_allocation_trace) {
		Dictionary dict;
		dict["timestamp_usec"] = static_cast<int64_t>(entry.timestamp_usec);
		dict["action"] = entry.action;
		dict["texture_rid"] = static_cast<int64_t>(entry.texture_rid);
		dict["device_instance_id"] = static_cast<int64_t>(entry.device_instance_id);
		dict["format"] = entry.format_label;
		dict["width"] = entry.extent.x;
		dict["height"] = entry.extent.y;
		result.push_back(dict);
	}
	return result;
}

Array RenderDiagnosticsOrchestrator::serialize_cross_device_operations() const {
	Array result;
	for (const GaussianSplatRenderer::CrossDeviceOperation &op : diagnostics_state.cross_device_operations) {
		Dictionary dict;
		dict["timestamp_usec"] = static_cast<int64_t>(op.timestamp_usec);
		dict["context"] = op.context;
		dict["source_device"] = static_cast<int64_t>(op.source_device);
		dict["target_device"] = static_cast<int64_t>(op.target_device);
		result.push_back(dict);
	}
	return result;
}

Array RenderDiagnosticsOrchestrator::serialize_frame_timing() const {
	Array result;
	for (const GaussianSplatRenderer::FrameTimingSample &sample : diagnostics_state.frame_timing_history) {
		Dictionary dict;
		dict["timestamp_usec"] = static_cast<int64_t>(sample.timestamp_usec);
		dict["frame"] = static_cast<int64_t>(sample.frame);
		dict["render_ms"] = sample.render_ms;
		dict["sort_ms"] = sample.sort_ms;
		dict["total_ms"] = sample.total_ms;
		dict["visible_splats"] = static_cast<int64_t>(sample.visible_splats);
		dict["used_gpu"] = sample.used_gpu;
		result.push_back(dict);
	}
	return result;
}

Dictionary RenderDiagnosticsOrchestrator::serialize_error_statistics() const {
	Dictionary dict;
	dict["total_errors"] = static_cast<int64_t>(diagnostics_state.runtime_error_statistics.total_errors);
	dict["total_warnings"] = static_cast<int64_t>(diagnostics_state.runtime_error_statistics.total_warnings);
	dict["total_recoveries"] = static_cast<int64_t>(diagnostics_state.runtime_error_statistics.total_recoveries);
	dict["last_error_time_usec"] = static_cast<int64_t>(diagnostics_state.runtime_error_statistics.last_error_time_usec);
	dict["last_recovery_time_usec"] = static_cast<int64_t>(diagnostics_state.runtime_error_statistics.last_recovery_time_usec);
	dict["last_error"] = diagnostics_state.runtime_error_statistics.last_error.to_dictionary();
	dict["last_error_context"] = diagnostics_state.runtime_error_statistics.last_error_context.duplicate(true);

	Dictionary error_counts;
	for (const KeyValue<int, uint64_t> &kv : diagnostics_state.runtime_error_statistics.error_code_counts) {
		error_counts[String::num_int64(kv.key)] = static_cast<int64_t>(kv.value);
	}
	dict["error_code_counts"] = error_counts;

	Dictionary recovery_counts;
	for (const KeyValue<int, uint64_t> &kv : diagnostics_state.runtime_error_statistics.recovery_code_counts) {
		recovery_counts[String::num_int64(kv.key)] = static_cast<int64_t>(kv.value);
	}
	dict["recovery_code_counts"] = recovery_counts;

	Array history;
	for (const RenderingError &error : diagnostics_state.runtime_error_statistics.recent_errors) {
		history.push_back(error.to_dictionary());
	}
	dict["recent_errors"] = history;
	dict["recovery_state"] = static_cast<int64_t>(diagnostics_state.recovery_state_machine.state);
	dict["recovery_reason"] = diagnostics_state.recovery_state_machine.reason;
	dict["recovery_transition_frame"] = static_cast<int64_t>(diagnostics_state.recovery_state_machine.last_transition_frame);
	dict["recovery_transition_time_usec"] = static_cast<int64_t>(diagnostics_state.recovery_state_machine.last_transition_time_usec);
	return dict;
}

Dictionary RenderDiagnosticsOrchestrator::build_render_stats() const {
	Dictionary stats;
	const GaussianSplatRenderer *const_renderer = renderer;
	GaussianSplatRenderer *mutable_renderer = renderer;
	GaussianSplatRenderer::FrameStateProvider state_provider(const_renderer);
	const GaussianSplatRenderer::IFrameStateView &state_view = state_provider;
	const auto &frame_state = state_view.get_frame_state_view();
	const auto &perf = state_view.get_performance_state_view().metrics;
	const auto &debug_state = state_view.get_debug_state_view();
	const auto &scene_state = state_view.get_scene_state();
	const auto &render_config = state_view.get_render_config_view();
	const auto &sorting_state = state_view.get_sorting_state_view();
	const auto &resource_state = state_view.get_resource_state_view();
	const auto &subsystem_state = state_view.get_subsystem_state_view();
	GPUCuller *gpu_culler = state_view.get_gpu_culler();
	GPUSortingPipeline *sorting_pipeline = state_view.get_sorting_pipeline();
	RenderingDevice *rendering_device = state_view.get_rendering_device();
	const auto &painterly_config = (renderer->*runtime_ports.get_painterly_config)();
	const auto &view_state = (renderer->*runtime_ports.get_view_state)();
	const auto &debug_config = (renderer->*runtime_ports.get_debug_config)();
	const Ref<DebugOverlaySystem> &overlay_system_ref = subsystem_state.debug_overlay_system;
	DebugOverlaySystem *overlay_system = overlay_system_ref.is_valid() ? overlay_system_ref.ptr() : nullptr;
	const DebugOverlayQueryView overlay_query = overlay_system
			? overlay_system->build_query_view(const_renderer)
			: DebugOverlayQueryView();
	const DebugOverlayOptions overlay_options = overlay_query.get_options();
	const DebugOverlayCommandSink overlay_command = overlay_system
			? overlay_system->build_command_sink(mutable_renderer)
			: DebugOverlayCommandSink();
	if (overlay_system && debug_state.overlay_dirty) {
		overlay_system->rebuild_renderer_overlay_statistics_from_cache(overlay_query, overlay_command);
	}
	if (overlay_system && debug_state.hud_dirty) {
		overlay_system->rebuild_renderer_performance_hud_lines(overlay_query, overlay_command);
	}
	// Copies, down to the last level: a frame that is skipped writes into these very dictionaries later
	// (overlay_skipped_frame_stage_results()), while a script may still hold what it got here (#1030).
	const Dictionary telemetry = diagnostics_state.last_telemetry_snapshot.duplicate(true);
	if (!telemetry.is_empty()) {
		_merge_dictionary(stats, telemetry);
	} else {
		stats["visible_splats"] = frame_state.visible_splat_count.load(std::memory_order_acquire);
		stats["total_splats"] = scene_state.gaussian_data.is_valid() ? scene_state.gaussian_data->get_count() : scene_state.payload_source_splat_count;
		stats["sort_time_ms"] = frame_state.sort_time_ms;
		stats["render_time_ms"] = frame_state.render_time_ms;
		stats["frame_count"] = frame_state.frame_counter;
		stats["main_view_frame_count"] = frame_state.main_view_frame_counter;
		stats["render_mode"] = render_config.render_mode;
		const bool stage_metrics_valid = debug_state.last_stage_metrics_valid;
		GaussianSplatRenderer::StageMetrics stage_metrics = stage_metrics_valid
				? debug_state.last_stage_metrics
				: GaussianSplatRenderer::StageMetrics();
		_append_telemetry_extras(*const_renderer, stage_metrics, stage_metrics_valid,
				frame_state.render_time_ms, stats);
	}
	stats["painterly_enabled"] = painterly_config.enabled;
	// PR-11b (OD-4a, renderer/painterly_refusal.h): painterly is refused renderer-wide. The reason is set while painterly
	// is enabled; the counter counts raster passes that requested painterly and drew without it. stage_raster_painterly
	// stays and is always false.
	stats["painterly_refusal_reason"] = const_renderer->get_painterly_refusal_reason();
	stats["painterly_refused_frames"] = const_renderer->get_painterly_refused_frames();
	stats["painterly_low_end_mode"] = painterly_config.low_end_mode;
	// The pass graph that used to report its applied scale is deleted (PR-11b-2); the stored setting is reported.
	stats["painterly_internal_scale"] = painterly_config.internal_scale;
	stats["using_scene_data_camera"] = view_state.using_scene_data;
	// Debug: expose camera transform values to verify they're updating
	stats["debug_cam_origin_x"] = view_state.last_camera_to_world_transform.origin.x;
	// Same pre-completion counter domain as SortRuntimeState::frame_counter.
	stats["render_frame_counter"] = view_state.last_camera_render_frame;
	stats["debug_cam_origin_y"] = view_state.last_camera_to_world_transform.origin.y;
	stats["debug_cam_origin_z"] = view_state.last_camera_to_world_transform.origin.z;
	// Expose view matrix basis[0][0] as rotation indicator
	stats["debug_cam_basis_00"] = view_state.last_camera_to_world_transform.basis[0][0];
	const Vector3 camera_forward = -view_state.last_camera_to_world_transform.basis.get_column(2);
	const Vector3 camera_up = view_state.last_camera_to_world_transform.basis.get_column(1);
	stats["debug_cam_forward_x"] = camera_forward.x;
	stats["debug_cam_forward_y"] = camera_forward.y;
	stats["debug_cam_forward_z"] = camera_forward.z;
	stats["debug_cam_up_x"] = camera_up.x;
	stats["debug_cam_up_y"] = camera_up.y;
	stats["debug_cam_up_z"] = camera_up.z;

	if (debug_state_orchestrator) {
		if (debug_config.enable_binning_counters || debug_config.dump_gpu_counters) {
			const Dictionary binning = debug_state_orchestrator->get_binning_debug_counters();
			if (!binning.is_empty()) {
				stats["sh_cache_hits"] = binning.get("sh_cache_hits", 0);
				stats["sh_cache_updates"] = binning.get("sh_cache_updates", 0);
				stats["sh_cache_forced_updates"] = binning.get("sh_cache_forced_updates", 0);
				stats["sh_cache_hit_rate"] = binning.get("sh_cache_hit_rate", 0.0);
			}
		}
		// #1393: the always-on overlap-record drop telemetry, read from cached counters (no
		// readback is issued here). Absent when no tile renderer exists, never a zero.
		debug_state_orchestrator->append_drop_telemetry(stats);
		// #1544 (A2b-1): sort order contract, stage stability, total-order and depth-order counters.
		debug_state_orchestrator->append_sort_order_telemetry(stats, state_view.get_sorting_pipeline());
	}

	PackedInt32Array sorted_preview;
	if (gpu_culler) {
		const auto &cull_state = gpu_culler->get_state();
		int preview_count = MIN((int)cull_state.culled_indices.size(), 32);
		if (preview_count > 0) {
			sorted_preview.resize(preview_count);
			for (int i = 0; i < preview_count; i++) {
				sorted_preview.set(i, (int)cull_state.culled_indices[i]);
			}
		}
	}
	stats["sorted_indices_preview"] = sorted_preview;

	// GPU sorter state and metrics
	const bool has_gpu_sorter = sorting_state.gpu_sorter.is_valid();
	stats["gpu_sorter_initialized"] = has_gpu_sorter;
	stats["gpu_sorter_async_pipeline_ready"] = sorting_pipeline && sorting_pipeline->is_ready();
	// The instance-count clamp is distinct from tile overlap-record drops. Export the
	// existing always-on counter on the stats path used by runtime probes too; an
	// absent pipeline cannot supply an observation and must not manufacture a zero.
	if (sorting_pipeline) {
		stats["instance_count_overflow_events"] = int64_t(sorting_pipeline->get_instance_count_overflow_events());
		// PR-11a-3c2: sorter (re)creations, sort buffer pairs allocated and depth shaders created (an absent pipeline reports
		// nothing rather than a zero).
		stats["gpu_sorter_rebuilds"] = int64_t(sorting_pipeline->get_sorter_rebuild_count());
		stats["gpu_sort_buffer_allocations"] = int64_t(sorting_pipeline->get_sort_buffer_allocation_count());
		stats["gpu_sort_depth_shader_creations"] = int64_t(sorting_pipeline->get_depth_shader_creation_count());
	}
	stats["rendering_device_ready"] = rendering_device != nullptr;
	stats["sort_active_algorithm"] = sorting_state.active_sort_algorithm;
	stats["sort_switch_reason"] = sorting_state.sort_switch_reason;
	stats["sort_override_force_cpu"] = sorting_state.override_force_cpu;
	stats["sort_force_cpu_refused_reason"] = sorting_state.force_cpu_refused_reason;
	stats["sort_force_cpu_refused_sorts"] = static_cast<int64_t>(sorting_state.force_cpu_refused_sorts);
	{
		// The sort mode the last sorted frame actually used: "gpu", "cpu" or "none" (no sort sample yet, or a skipped sort).
		const auto &sort_history = state_view.get_performance_state_view().sort_metrics_history;
		String effective_mode = "none";
		if (!sort_history.is_empty()) {
			const auto &last_sort = sort_history[sort_history.size() - 1];
			effective_mode = last_sort.used_gpu ? "gpu" : (last_sort.used_cpu_fallback ? "cpu" : "none");
		}
		stats["sort_effective_mode"] = effective_mode;
	}
	stats["sort_override_force_algorithm"] = sorting_state.override_force_algorithm;
	stats["sort_override_forced_algorithm"] = sorting_state.override_forced_algorithm;

	if (has_gpu_sorter) {
		stats["gpu_sorter_algorithm"] = sorting_state.gpu_sorter->get_algorithm_name();
		stats["gpu_sorter_ready"] = sorting_state.gpu_sorter->is_ready();
		stats["gpu_sorter_max_elements"] = (int)sorting_state.gpu_sorter->get_max_elements();
		stats["gpu_sorter_last_sort_ms"] = sorting_state.gpu_sorter->get_last_sort_time_ms();

		SortingMetrics sorter_metrics = sorting_state.gpu_sorter->get_metrics();
		stats["gpu_sorter_avg_sort_ms"] = sorter_metrics.avg_sort_time_ms;
		stats["gpu_sorter_peak_sort_ms"] = sorter_metrics.peak_sort_time_ms;
		stats["gpu_sorter_total_sorts"] = (int64_t)sorter_metrics.total_sorts;
		stats["gpu_sorter_async_sorts"] = (int64_t)sorter_metrics.async_sorts;
		stats["gpu_sorter_total_elements"] = (int64_t)sorter_metrics.total_elements_sorted;
		stats["gpu_sorter_last_element_count"] = (int64_t)sorter_metrics.last_element_count;
		stats["gpu_sorter_last_element_count_known"] = sorter_metrics.last_element_count_known;
		stats["gpu_sorter_last_key_bits"] = (int64_t)sorter_metrics.last_key_bits;
		stats["gpu_sorter_last_radix_bits"] = (int64_t)sorter_metrics.last_radix_bits;
		stats["gpu_sorter_last_pass_count"] = (int64_t)sorter_metrics.last_pass_count;
		stats["gpu_sorter_last_sort_indirect"] = sorter_metrics.last_sort_indirect;
		stats["gpu_sorter_last_sort_async"] = sorter_metrics.last_sort_async;
		stats["gpu_sorter_bandwidth_utilization"] = sorter_metrics.bandwidth_utilization;
		stats["gpu_sorter_fallback_events"] = (int64_t)sorter_metrics.fallback_events;
		stats["gpu_sorter_last_fallback_reason"] = sorter_metrics.last_fallback_reason;
		stats["gpu_sorter_fallback_reason_counts"] = sorter_metrics.fallback_reason_counts;
	} else {
		stats["gpu_sorter_algorithm"] = String();
		stats["gpu_sorter_ready"] = false;
		stats["gpu_sorter_max_elements"] = 0;
		stats["gpu_sorter_last_sort_ms"] = 0.0f;
		stats["gpu_sorter_avg_sort_ms"] = 0.0f;
		stats["gpu_sorter_peak_sort_ms"] = 0.0f;
		stats["gpu_sorter_total_sorts"] = 0;
		stats["gpu_sorter_async_sorts"] = 0;
		stats["gpu_sorter_total_elements"] = 0;
		stats["gpu_sorter_last_element_count"] = 0;
		stats["gpu_sorter_last_element_count_known"] = false;
		stats["gpu_sorter_last_key_bits"] = 0;
		stats["gpu_sorter_last_radix_bits"] = 0;
		stats["gpu_sorter_last_pass_count"] = 0;
		stats["gpu_sorter_last_sort_indirect"] = false;
		stats["gpu_sorter_last_sort_async"] = false;
		stats["gpu_sorter_bandwidth_utilization"] = 0.0f;
		stats["gpu_sorter_fallback_events"] = 0;
		stats["gpu_sorter_last_fallback_reason"] = String();
		stats["gpu_sorter_fallback_reason_counts"] = Dictionary();
	}

	SortingMetrics pipeline_metrics_for_overlap;
	if (sorting_pipeline) {
		pipeline_metrics_for_overlap = sorting_pipeline->get_metrics();
		stats["sorting_pipeline_sorter_last_element_count"] = (int64_t)pipeline_metrics_for_overlap.last_element_count;
		stats["sorting_pipeline_sorter_last_element_count_known"] = pipeline_metrics_for_overlap.last_element_count_known;
		stats["sorting_pipeline_sorter_last_key_bits"] = (int64_t)pipeline_metrics_for_overlap.last_key_bits;
		stats["sorting_pipeline_sorter_last_radix_bits"] = (int64_t)pipeline_metrics_for_overlap.last_radix_bits;
		stats["sorting_pipeline_sorter_last_pass_count"] = (int64_t)pipeline_metrics_for_overlap.last_pass_count;
		stats["sorting_pipeline_sorter_last_sort_indirect"] = pipeline_metrics_for_overlap.last_sort_indirect;
		stats["sorting_pipeline_sorter_last_sort_async"] = pipeline_metrics_for_overlap.last_sort_async;
	} else {
		stats["sorting_pipeline_sorter_last_element_count"] = 0;
		stats["sorting_pipeline_sorter_last_element_count_known"] = false;
		stats["sorting_pipeline_sorter_last_key_bits"] = 0;
		stats["sorting_pipeline_sorter_last_radix_bits"] = 0;
		stats["sorting_pipeline_sorter_last_pass_count"] = 0;
		stats["sorting_pipeline_sorter_last_sort_indirect"] = false;
		stats["sorting_pipeline_sorter_last_sort_async"] = false;
	}

	// Explicit overlap-sort metadata: the sorter that sorts the tile overlap records. The tile renderer's own sorter
	// (TileGlobalSortResources) does that on the tile and HLOD routes and is asked first. sorting_pipeline's sorter
	// runs the depth pre-sort (32-bit keys); asked first, it described that sort instead, and stayed stale in frames
	// that omit the pre-sort (#1814 review, A). The pipeline and then the global gpu_sorter remain the sources when
	// the tile renderer has not sorted (pass_count 0). Consumers should read these instead of guessing between
	// sorting_pipeline_sorter_* and gpu_sorter_last_*.
	{
		const Ref<TileRenderer> overlap_tile = renderer->get_tile_renderer();
		const SortingMetrics tile_metrics = overlap_tile.is_valid() ? overlap_tile->get_sorter_metrics() : SortingMetrics();
		const bool pipeline_ran = sorting_pipeline && pipeline_metrics_for_overlap.last_pass_count > 0;
		SortingMetrics overlap_metrics;
		if (tile_metrics.last_pass_count > 0) {
			overlap_metrics = tile_metrics;
		} else if (pipeline_ran) {
			overlap_metrics = pipeline_metrics_for_overlap;
		} else if (has_gpu_sorter) {
			overlap_metrics = sorting_state.gpu_sorter->get_metrics();
		}
		stats["overlap_sort_element_count"] = (int64_t)overlap_metrics.last_element_count;
		stats["overlap_sort_element_count_known"] = overlap_metrics.last_element_count_known;
		stats["overlap_sort_key_bits"] = (int64_t)overlap_metrics.last_key_bits;
		stats["overlap_sort_radix_bits"] = (int64_t)overlap_metrics.last_radix_bits;
		stats["overlap_sort_pass_count"] = (int64_t)overlap_metrics.last_pass_count;
		stats["overlap_sort_indirect"] = overlap_metrics.last_sort_indirect;
		stats["overlap_sort_async"] = overlap_metrics.last_sort_async;
		stats["overlap_sort_block_path"] = overlap_metrics.last_sort_block_path;
		// Review of #1814: legacy kernels because the block path's layout probe has not answered yet (first frames only).
		stats["overlap_sort_block_probe_pending"] = overlap_metrics.last_sort_block_probe_pending;
	}

	if (!resource_state.gpu_resources_initialized) {
		stats["visible_ratio"] = 0.0;
		stats["culled_ratio"] = 0.0;
	}

	stats["debug_show_tile_grid"] = overlay_system ? overlay_options.show_tile_grid : debug_state.show_tile_grid;
	stats["debug_show_density_heatmap"] = overlay_system ? overlay_options.show_density_heatmap : debug_state.show_density_heatmap;
	stats["debug_show_performance_hud"] = overlay_system ? overlay_options.show_performance_hud : debug_state.show_performance_hud;
	stats["debug_show_residency_hud"] = overlay_system ? overlay_options.show_residency_hud : debug_state.show_residency_hud;
	const String normalized_route_uid = _normalize_route_uid_for_stats(debug_state.route_uid);
	const String normalized_sort_route_uid = _normalize_sort_route_uid_for_stats(debug_state.sort_route_uid);
	const String normalized_cull_route_uid = _normalize_cull_route_uid_for_stats(perf.cull_route_uid);
	stats["route_uid"] = normalized_route_uid;
	stats["sort_route_uid"] = normalized_sort_route_uid;
	stats["cull_route_uid"] = normalized_cull_route_uid;
	stats["route_label"] = GaussianRenderRouteLabels::describe_route_uid(normalized_route_uid);
	stats["sort_route_label"] = GaussianRenderRouteLabels::describe_sort_route_uid(normalized_sort_route_uid);
	stats["cull_route_label"] = GaussianRenderRouteLabels::describe_cull_route_uid(normalized_cull_route_uid);
	stats["requested_route_policy"] = debug_state.requested_route_policy;
	stats["requested_route_policy_source"] = debug_state.requested_route_policy_source;
	const bool resident_payload_active = scene_state.gaussian_data.is_valid() && scene_state.gaussian_data->get_count() > 0;
	const bool payload_source_active = !resident_payload_active && scene_state.payload_source_splat_count > 0;
	const String payload_mode = payload_source_active ? String("streamable_uncompressed")
			: (resident_payload_active ? String("resident_only") : String("empty"));
	const String payload_resident_only_reason = payload_source_active ? String()
			: (resident_payload_active ? String("resident_payload_no_file_source") : String("no_renderable_payload"));
	stats["payload_mode"] = payload_mode;
	stats["payload_streamable"] = payload_source_active;
	stats["payload_source_active"] = payload_source_active;
	stats["resident_payload_active"] = resident_payload_active;
	stats["payload_resident_only_reason"] = payload_resident_only_reason;
	// Resident atlas VRAM-budget LOD clamp telemetry (#321 follow-up). `reduced` is true when
	// the atlas was thinned by importance to fit the device VRAM budget; surfaced so the
	// degradation is observable in the residency HUD / debug stats rather than silent.
    const DeviceVramLedger::Snapshot ledger_snapshot = resource_state.device_vram_ledger.snapshot();
    {
        // BV-11 (ADR D-11): the device ledger. `live` splits the measured device bytes; what it does not explain is unattributed.
        Dictionary ledger;
        ledger["device_heap_bytes"] = int64_t(ledger_snapshot.device_heap_bytes);
        ledger["limit_bytes"] = int64_t(ledger_snapshot.limit_bytes);
        ledger["engine_driver_reserve_bytes"] = int64_t(ledger_snapshot.engine_driver_reserve_bytes);
        ledger["max_buffer_bytes"] = int64_t(ledger_snapshot.max_buffer_bytes); // Codex F7: the device's binding limit.
        ledger["device_observed"] = ledger_snapshot.device_observed;
        ledger["device_bytes"] = int64_t(ledger_snapshot.device_bytes);
        ledger["attributed_bytes"] = int64_t(ledger_snapshot.attributed_bytes);
        ledger["unattributed_bytes"] = int64_t(ledger_snapshot.unattributed_bytes);
        ledger["pending_bytes"] = int64_t(ledger_snapshot.pending_bytes);
        ledger["headroom_bytes"] = int64_t(ledger_snapshot.headroom_bytes);
        ledger["refused_reservations"] = int64_t(ledger_snapshot.refused_reservations);
        ledger["report_only_overruns"] = int64_t(ledger_snapshot.report_only_overruns);
        Dictionary ledger_live;
        for (uint32_t i = 0; i < DeviceVramLedger::CATEGORY_COUNT; ++i) {
            ledger_live[DeviceVramLedger::category_name(DeviceVramLedger::Category(i))] = int64_t(ledger_snapshot.live[i]);
        }
        ledger["live"] = ledger_live;
        stats["device_vram_ledger"] = ledger;
        // #1313 (GS-COMBINED-1 B1): the ledger sum, the device bytes it must explain and the GS share it must stay within.
        // device_allocated_bytes is the device-wide measurement (get_hlod_device_byte_measurement: every RD buffer, foreign
        // Godot buffers included, plus the tracked textures), never the ledger's device_bytes: on the HLOD route that field
        // holds the route's OWN bytes. Without a measurement neither key is published, so B1 cannot compare an unmeasured device.
        if (ledger_snapshot.device_observed && resource_state.hlod_device_bytes_last > 0) {
            stats["ledger_bytes"] = int64_t(ledger_snapshot.attributed_bytes);
            stats["device_allocated_bytes"] = int64_t(resource_state.hlod_device_bytes_last);
        }
        if (ledger_snapshot.limit_bytes > 0) { stats["ledger_budget_bytes"] = int64_t(ledger_snapshot.limit_bytes); }
    }
    {
        // #1313 (B1): main views whose drawn set a capacity cut (render_diagnostics_orchestrator increment_frame_counter). Only
        // once a drop-signal readback completed: before that a zero is not evidence.
        const Ref<TileRenderer> drop_tile = renderer->get_tile_renderer();
        if (drop_tile.is_valid() && drop_tile->get_drop_signal_samples() > 0) {
            stats["silent_truncation_frames"] = int64_t(resource_state.silent_truncation_frames);
        }
    }
    stats["hlod_active"] = resource_state.hlod_frame_active;
    stats["hlod_tile_stage_refused_frames"] = int64_t(resource_state.hlod_tile_stage_refused_frames);
    stats["hlod_route_owned_bytes"] = int64_t(ledger_snapshot.admitted_device_bytes); // ledger + device buffers, as last admitted
    // Node streaming (package D). Loading, ready and failed are separate counts (ADR 14.2).
    stats["hlod_streaming"] = resource_state.hlod_streaming;
    stats["hlod_drawn_nodes_paged"] = resource_state.hlod_drawn_nodes_paged;
    stats["hlod_drawn_nodes_contiguous"] = resource_state.hlod_drawn_nodes_contiguous;
    stats["hlod_drawn_nodes_paged_total"] = int64_t(resource_state.hlod_drawn_nodes_paged_total);
    stats["hlod_drawn_nodes_contiguous_total"] = int64_t(resource_state.hlod_drawn_nodes_contiguous_total);
    // #1466: the published bundles' device bytes, and the host bytes their creation staged (payload vectors that
    // RenderingDevice copies through a transfer staging buffer). A buffer cleared on the device stages nothing.
    stats["hlod_bundle_device_bytes"] = int64_t(resource_state.hlod_relative.bytes);
    stats["hlod_bundle_host_staged_bytes"] = int64_t(resource_state.hlod_relative.host_staged_bytes);
    // BV-17: the streamed atlas limit the last streamed publication was priced against, and what bound it
    // (ledger_share, buffer_limit, override, unknown_heap_staging_ceiling, no_ledger_share; none without a streamed bundle).
    stats["hlod_stream_atlas_limit_bytes"] = int64_t(resource_state.hlod_stream_atlas_limit_bytes);
    stats["hlod_stream_atlas_limit_bound"] = String(DeviceVramLedger::streamed_atlas_bound_name(
            DeviceVramLedger::StreamedAtlasBound(resource_state.hlod_stream_atlas_limit_bound)));
    stats["hlod_stream_page_store_active"] = resource_state.hlod_streaming &&resource_state.hlod_streamer.is_valid() &&
            resource_state.hlod_streamer->uses_page_store(resource_state.hlod_page_store.get());
    const auto &payload_streaming_state = state_view.get_streaming_state();
    if (!resource_state.hlod_streaming && payload_streaming_state.current_streaming_system.is_valid()) {
        stats["payload_telemetry"] = payload_streaming_state.current_streaming_system->get_payload_telemetry();
    }
    if (resource_state.hlod_streaming && resource_state.hlod_streamer.is_valid()) {
        stats["payload_telemetry"] = resource_state.hlod_streamer->get_payload_telemetry();
        const HlodNodeStreamer::Telemetry &t = resource_state.hlod_streamer->get_telemetry();
        stats["hlod_stream_frames"] = int64_t(resource_state.hlod_stream_frames);
        // Service order (ADR adr-hlod-streaming.md 6.6), report-only. Null until the first update: absent is not zero.
        stats["hlod_stream_frame"] = int64_t(resource_state.hlod_streamer->get_frame());
        stats["hlod_stream_registered_views"] = int64_t(resource_state.hlod_streamer->registered_view_count());
        stats["hlod_stream_priority_measured"] = t.priority_measured;
        stats["hlod_stream_priority_service_order"] = t.priority_measured ? Variant(t.priority_fifo_forced ? "fifo_forced" : "priority") : Variant();
        stats["hlod_stream_priority_uploads_total"] = t.priority_measured ? Variant(int64_t(t.priority_uploads_total)) : Variant();
        stats["hlod_stream_priority_inversions_total"] = t.priority_measured ? Variant(int64_t(t.priority_inversions_total)) : Variant();
        stats["hlod_stream_priority_ready_inversions_total"] = t.priority_measured ? Variant(int64_t(t.priority_ready_inversions_total)) : Variant();
        stats["hlod_stream_priority_jobs_started_total"] = t.priority_measured ? Variant(int64_t(t.priority_jobs_started_total)) : Variant();
        stats["hlod_stream_priority_start_inversions_total"] = t.priority_measured ? Variant(int64_t(t.priority_start_inversions_total)) : Variant();
        stats["hlod_stream_upload_events"] = resource_state.hlod_streamer->get_upload_events();
        stats["hlod_stream_ready_frames"] = resource_state.hlod_stream_ready_frames;
        stats["hlod_stream_loading_frames"] = resource_state.hlod_stream_loading_frames;
        stats["hlod_stream_first_ready_frame"] = resource_state.hlod_stream_first_ready_frame;
        stats["hlod_stream_nonresident_drawn"] = resource_state.hlod_stream_nonresident_drawn;
        stats["hlod_stream_desired_nodes"] = t.desired;
        stats["hlod_stream_resident_nodes"] = t.resident;
        stats["hlod_stream_loading_nodes"] = t.loading;
        stats["hlod_stream_failed_nodes"] = t.failed;
        stats["hlod_stream_permanently_failed_nodes"] = t.permanently_failed;
        stats["hlod_stream_retry_later_waiting_nodes"] = t.retry_later_waiting;
        stats["hlod_stream_drawn_nodes"] = t.drawn;
        stats["hlod_stream_requested_this_frame"] = t.requested_this_frame;
        stats["hlod_stream_uploaded_this_frame"] = t.uploaded_this_frame;
        stats["hlod_stream_uploaded_bytes_this_frame"] = int64_t(t.uploaded_bytes_this_frame);
        stats["hlod_stream_uploaded_bytes_total"] = int64_t(t.uploaded_bytes_total);
        stats["hlod_stream_page_table_publish_refusals_total"] = int64_t(t.page_table_publish_refusals_total);
        stats["hlod_stream_page_table_publish_refusals_this_frame"] = t.page_table_publish_refusals_this_frame;
        stats["hlod_stream_pages_capacity"] = t.pages_capacity;
        stats["hlod_stream_pages_resident"] = t.pages_resident;
        stats["hlod_stream_pages_in_flight"] = t.pages_in_flight;
        stats["hlod_stream_pages_retiring"] = t.pages_retiring;
        stats["hlod_stream_atlas_records"] = resource_state.hlod_stream_atlas_records;
        // Real loss (zero rule) and the harmless cancelled-then-late completions are kept apart.
        stats["hlod_stream_late_dropped_total"] = int64_t(t.late_dropped_total);
        stats["hlod_stream_late_dropped_cancelled_total"] = int64_t(t.late_dropped_cancelled_total);
        stats["hlod_stream_cancelled_total"] = int64_t(t.cancelled_total);
        stats["hlod_stream_evicted_total"] = int64_t(t.evicted_total);
        stats["hlod_stream_failed_total"] = int64_t(t.failed_total);
        stats["hlod_stream_failed_permanent_total"] = int64_t(t.failed_permanent_total);
        stats["hlod_stream_failed_retry_later_total"] = int64_t(t.failed_retry_later_total);
        // MF-5: nodes that entered permanent failure (once each), and those that exhausted the bounded retry-later.
        stats["hlod_stream_nodes_failed_permanently_total"] = int64_t(t.nodes_failed_permanently_total);
        stats["hlod_stream_retry_later_exhausted_total"] = int64_t(t.retry_later_exhausted_total);
        stats["hlod_stream_last_permanent_failure_node"] = t.last_permanent_failure_node == UINT32_MAX ?
                Variant() : Variant(int64_t(t.last_permanent_failure_node));
        stats["hlod_stream_skipped_groups_total"] = int64_t(t.skipped_groups_total);
        stats["hlod_stream_held_groups_total"] = int64_t(t.held_groups_total);
        stats["hlod_stream_stall_frames"] = t.stall_frames;
        stats["hlod_stream_blocked_groups"] = t.blocked_groups_this_frame;
        stats["hlod_stream_fragmented_groups"] = t.fragmented_groups_this_frame;
        // Step 0 pressure observations are report-only. Keep a missing sample
        // distinct from a measured zero, including before the first update.
        stats["hlod_stream_pressure_measured"] = t.pressure_measured;
        stats["hlod_stream_placement_reserve_pages"] = t.placement_reserve_measured ? Variant(int64_t(t.placement_reserve_pages)) : Variant();
        stats["hlod_stream_placement_reserve_state"] = t.placement_reserve_state != gs_hlod_runtime::CutHistory::RESERVE_ABSENT ? Variant(int64_t(t.placement_reserve_state)) : Variant();
        stats["hlod_stream_protected_sibling_nodes"] = t.transitions_measured ? Variant(int64_t(t.protected_sibling_nodes)) : Variant();
        stats["hlod_stream_abandoned_transitions_total"] = t.transitions_measured ? Variant(int64_t(t.abandoned_transitions_total)) : Variant();
        stats["hlod_stream_abandoned_transitions_this_frame"] = t.transitions_measured ? Variant(int64_t(t.abandoned_transitions_this_frame)) : Variant();
        stats["hlod_stream_transition_state"] = int64_t(t.transition_state); // TRANSITIONS_ABSENT remains -1, never normal/zero.
        // ADR A7a: shared owners (0 = one owner), starvation from the shared request cap, refused and expired owners, and
        // evictions of a node some owner's latest drawn cut holds (zero rule; only the legacy forcing control moves it).
        stats["hlod_stream_owners"] = t.transitions_measured ? Variant(int64_t(t.owners)) : Variant();
        stats["hlod_stream_owner_starved_passes_total"] = t.transitions_measured ? Variant(int64_t(t.owner_starved_passes_total)) : Variant();
        stats["hlod_stream_owner_starve_streak_max"] = t.transitions_measured ? Variant(int64_t(t.owner_starve_streak_max)) : Variant();
        stats["hlod_stream_owner_refused_total"] = t.transitions_measured ? Variant(int64_t(t.owner_refused_total)) : Variant();
        stats["hlod_stream_owners_expired_total"] = t.transitions_measured ? Variant(int64_t(t.owners_expired_total)) : Variant();
        stats["hlod_stream_evicted_owner_drawn_total"] = t.transitions_measured ? Variant(int64_t(t.evicted_owner_drawn_total)) : Variant();
        stats["hlod_stream_legacy_shared_owners_forced"] = t.legacy_shared_owners_forced;
        stats["hlod_stream_pressure_epoch"] = t.pressure_measured ? int64_t(t.pressure_epoch) : -1;
        stats["hlod_stream_pages_free"] = t.pressure_measured ? int64_t(t.pages_free) : -1;
        stats["hlod_stream_largest_free_run"] = t.pressure_measured ? int64_t(t.largest_free_run) : -1;
        stats["hlod_stream_allocation_refused_total"] = t.pressure_measured ? int64_t(t.allocation_refused_total) : -1;
        stats["hlod_stream_allocation_no_contiguous_run_total"] = t.pressure_measured ? int64_t(t.allocation_no_contiguous_run_total) : -1;
        stats["hlod_stream_allocation_protected_capacity_total"] = t.pressure_measured ? int64_t(t.allocation_protected_capacity_total) : -1;
        stats["hlod_stream_allocation_over_page_budget_total"] = t.pressure_measured ? int64_t(t.allocation_over_page_budget_total) : -1;
        stats["hlod_stream_allocation_pending_retire_total"] = t.pressure_measured ? int64_t(t.allocation_pending_retire_total) : -1;
        stats["hlod_stream_allocation_eviction_limit_total"] = t.pressure_measured ? int64_t(t.allocation_eviction_limit_total) : -1;
        stats["hlod_stream_allocation_other_total"] = t.pressure_measured ? int64_t(t.allocation_other_total) : -1;
        stats["hlod_stream_evicted_in_cut_total"] = t.pressure_measured ? int64_t(t.evicted_in_cut_total) : -1;
        stats["hlod_stream_evicted_in_transition_total"] = t.pressure_measured ? int64_t(t.evicted_in_transition_total) : -1;
        stats["hlod_stream_evicted_neither_total"] = t.pressure_measured ? int64_t(t.evicted_neither_total) : -1;
        stats["hlod_stream_eviction_events_dropped_total"] = t.pressure_measured ? int64_t(t.eviction_events_dropped_total) : -1;
        stats["hlod_stream_eviction_events_truncated_total"] = t.pressure_measured ? int64_t(t.eviction_events_truncated_total) : -1;
        stats["hlod_stream_eviction_events"] = resource_state.hlod_streamer->get_pressure_eviction_events();
        stats["hlod_stream_gate_measured"] = t.gate_measured;
        stats["hlod_stream_pending_count"] = t.gate_measured ? int64_t(t.pending_count) : -1;
        stats["hlod_stream_ready_count"] = t.gate_measured ? int64_t(t.ready_count) : -1;
        stats["hlod_stream_loading_count"] = t.gate_measured ? int64_t(t.loading) : -1;
        stats["hlod_stream_live_reservations"] = t.gate_measured ? int64_t(t.live_reservations) : -1;
        stats["hlod_stream_oversized_reservation_bytes"] = t.gate_measured ? int64_t(t.oversized_reservation_bytes) : -1;
        stats["hlod_stream_oversized_latch"] = t.gate_measured ? int64_t(t.oversized_latch) : -1;
        stats["hlod_stream_oversized_wait_live"] = t.gate_measured ? int64_t(t.oversized_wait_live) : -1;
        stats["hlod_stream_cancelled_running_jobs_measured"] = t.cancelled_running_jobs_measured;
        stats["hlod_stream_cancelled_running_jobs"] = -1; // Worker TaskIDs carry no cancellation state.
        stats["hlod_stream_refusing_gate"] = t.gate_measured ? int64_t(t.refusing_gate) : -1;
        const char *gate_names[] = { "none", "allocation_refused", "oversized_latch", "transport_budget",
            "oversized_wait_live", "retained_budget", "worker_permit", "metadata_clear", "request_budget", "failed_dependency" };
        static_assert(sizeof(gate_names) / sizeof(gate_names[0]) == HlodNodeStreamer::REFUSING_GATE_COUNT, "Every refusing gate needs a report name");
        for (uint32_t gate = 0; gate < HlodNodeStreamer::REFUSING_GATE_COUNT; ++gate) {
            stats[String("hlod_stream_gate_") + gate_names[gate] + "_frames_total"] = t.gate_measured ? int64_t(t.gate_frames_total[gate]) : -1;
        }
        // Package E1: V4 paged package reads (0 for a resident snapshot).
        stats["hlod_stream_paged"] = resource_state.hlod_snapshot.is_valid() && resource_state.hlod_snapshot->is_paged();
        stats["hlod_stream_payload_reads_total"] = int64_t(t.payload_reads_total);
        stats["hlod_stream_payload_bytes_read_total"] = int64_t(t.payload_bytes_read_total);
        stats["hlod_stream_payload_read_failures_total"] = int64_t(t.payload_read_failures_total);
        stats["hlod_stream_payload_reads_in_flight"] = t.payload_reads_in_flight;
        stats["hlod_stream_payload_in_flight_bytes_peak"] = int64_t(t.payload_in_flight_bytes_peak);
        stats["hlod_stream_payload_largest_read_bytes"] = int64_t(t.payload_largest_read_bytes);
        stats["hlod_stream_payload_ready_bytes_peak"] = int64_t(t.payload_ready_bytes_peak);
    }
    // Package F1: editable regions.
    stats["hlod_edit_event"] = resource_state.hlod_edit_event;
    stats["hlod_edit_probe"] = resource_state.hlod_edit_probe_result;
    stats["hlod_edit_forced_frames"] = int64_t(resource_state.hlod_edit_forced_frames);
    stats["hlod_edit_legacy_bootstrap_attempts"] = int64_t(resource_state.hlod_edit_legacy_bootstrap_attempts);
    stats["hlod_edit_rebuilds"] = int64_t(resource_state.hlod_edit_rebuilds);
    stats["hlod_edit_blank_frames"] = int64_t(resource_state.hlod_edit_blank_frames);
    stats["hlod_edit_committed_revision"] = resource_state.hlod_committed_edit.is_valid() ? int64_t(resource_state.hlod_committed_edit->edit_revision) : int64_t(0);
    if (resource_state.hlod_streaming && resource_state.hlod_streamer.is_valid()) {
        const HlodNodeStreamer::Telemetry &et = resource_state.hlod_streamer->get_telemetry();
        stats["hlod_edit_staged"] = et.edit_staged;
        stats["hlod_edit_waiting_for_space"] = et.edit_waiting_for_space;
        stats["hlod_edit_shadow_ready"] = et.edit_shadow_ready;
        stats["hlod_edit_commits_total"] = int64_t(et.edits_committed_total);
        stats["hlod_edit_rejected_total"] = int64_t(et.edits_rejected_total);
        stats["hlod_edit_rejected_infeasible_total"] = int64_t(et.edits_rejected_infeasible_total);
        stats["hlod_edit_timeouts_total"] = int64_t(et.edit_timeouts_total);
        stats["hlod_edit_commit_failures_total"] = int64_t(et.edit_commit_failures_total);
        stats["hlod_edit_stale_nodes"] = et.stale_nodes;
    }
    // PR1b: world + node instances on the HLOD route (one draw list, one sort, one ledger). Draw records per producer and
    // the budget rule's outcome of the last main view (renderer frame hlod_instance_view_frame).
    stats["hlod_instance_rows"] = int64_t(resource_state.hlod_instance_rows);
    stats["hlod_instance_assets"] = int64_t(resource_state.hlod_instance_region.assets.size());
    stats["hlod_instance_region_records"] = int64_t(resource_state.hlod_instance_region.records);
    stats["hlod_world_draw_records"] = int64_t(resource_state.hlod_world_draw_records);
    // The P0-absent mode (ADR one-route section 12.7, PR-1): the prepared bundle holds node instances only, and why a
    // submitted world draws nothing next to them (empty: no world was submitted, or the world has its cut).
    stats["hlod_objects_only"] = resource_state.hlod_objects_only;
    stats["hlod_world_producer_reason"] = resource_state.hlod_world_producer_reason;
    stats["hlod_world_producer_dropped_frames"] = int64_t(resource_state.hlod_world_producer_dropped_frames);
    // PR-11a-3c1 (one-route ADR section 13.1): frames of a world with a snapshot that drew no world record; the object admission
    // at registration (refusals, the last key, its CPU time); the streamed candidates prepared next to the kept bundle until
    // their root was resident (committed primes, their wait in wall time and frames, cancelled ones, and whether one is pending).
    stats["hlod_world_absent_frames"] = int64_t(resource_state.hlod_world_absent_frames);
    // #1719: the world node is hidden in the tree (latched by the last main view) and the main views that drew no world for it.
    stats["hlod_world_hidden"] = resource_state.hlod_world_hidden;
    stats["hlod_world_hidden_frames"] = int64_t(resource_state.hlod_world_hidden_frames);
    // Owner decision 16: objects-only bundles built beside the retiring bytes of a re-pricing (within the 5 % margin of G), the
    // strict refusals over it, the largest such bundle, and the brakes that left a scene's objects dark.
    stats["hlod_objects_only_margin_builds"] = int64_t(resource_state.hlod_objects_only_margin_builds);
    stats["hlod_objects_only_margin_refusals"] = int64_t(resource_state.hlod_objects_only_margin_refusals);
    stats["hlod_objects_only_margin_bytes_max"] = int64_t(resource_state.hlod_objects_only_margin_bytes_max);
    stats["hlod_objects_dark_frames"] = int64_t(resource_state.hlod_objects_dark_frames);
    // PR-11a-3c3 (one-route ADR section 13.2): the route budget G, the installed world's admission against it (kind, key, classes,
    // CPU time), the route's own bytes (live, retiring, peak and the foreign bytes next to the peak, samples, measuring time)
    // and the device guard.
    {
        const auto &classes = resource_state.hlod_budget_classes;
        const RouteOwnedLedger &route = resource_state.hlod_route_ledger;
        stats["hlod_budget_g_bytes"] = int64_t(resource_state.hlod_budget_g_bytes);
        stats["hlod_budget_g_source"] = gs_hlod_budget::budget_source_name(resource_state.hlod_budget_g_source);
        stats["hlod_budget_admission"] = gs_hlod_budget::world_admission_name(resource_state.hlod_world_admission);
        stats["hlod_budget_admission_reason"] = resource_state.hlod_world_admission_reason;
        stats["hlod_budget_admission_last_refusal"] = resource_state.hlod_world_admission_last_refusal;
        stats["hlod_budget_admissions"] = int64_t(resource_state.hlod_world_admissions);
        stats["hlod_budget_admission_refusals"] = int64_t(resource_state.hlod_world_admission_refusals);
        stats["hlod_budget_admission_usec"] = int64_t(resource_state.hlod_world_admission_usec);
        stats["hlod_budget_admission_usec_max"] = int64_t(resource_state.hlod_world_admission_usec_max);
        stats["hlod_budget_class_o_bytes"] = int64_t(classes.o);
        stats["hlod_budget_class_f_bytes"] = int64_t(classes.f);
        stats["hlod_budget_class_w_bytes"] = int64_t(classes.w);
        stats["hlod_budget_class_overlap_bytes"] = int64_t(classes.overlap);
        stats["hlod_route_owned_bytes"] = int64_t(route.total());
        stats["hlod_route_live_bytes"] = int64_t(route.live_bytes());
        stats["hlod_route_retiring_bytes"] = int64_t(route.retiring_bytes());
        stats["hlod_route_peak_bytes"] = int64_t(route.peak_bytes());
        stats["hlod_route_peak_foreign_bytes"] = int64_t(route.peak_foreign_bytes());
        stats["hlod_route_peak_samples"] = int64_t(route.peak_samples());
        stats["hlod_route_device_bytes"] = int64_t(resource_state.hlod_device_bytes_last);
        stats["hlod_route_measure_usec_last"] = int64_t(resource_state.hlod_route_measure_usec_last);
        stats["hlod_route_measure_usec_max"] = int64_t(resource_state.hlod_route_measure_usec_max);
        stats["hlod_route_measure_frame_usec"] = int64_t(resource_state.hlod_route_measure_prev_frame_usec);
        stats["hlod_route_measure_frame_calls"] = int64_t(resource_state.hlod_route_measure_prev_frame_calls);
        stats["hlod_device_guard_grid_resizes"] = int64_t(resource_state.hlod_device_guard_grid_resizes);
        stats["hlod_route_measure_frame_usec_max"] = int64_t(resource_state.hlod_route_measure_frame_usec_max);
        Dictionary sources;
        for (uint32_t i = 0; i < RouteOwnedLedger::SOURCE_COUNT; ++i) {
            sources[RouteOwnedLedger::source_name(RouteOwnedLedger::Source(i))] = int64_t(route.live_bytes(RouteOwnedLedger::Source(i)));
        }
        stats["hlod_route_live_bytes_by_source"] = sources;
        Dictionary source_peaks;
        for (uint32_t i = 0; i < RouteOwnedLedger::SOURCE_COUNT; ++i) {
            source_peaks[RouteOwnedLedger::source_name(RouteOwnedLedger::Source(i))] = int64_t(route.peak_live_bytes(RouteOwnedLedger::Source(i)));
        }
        stats["hlod_route_peak_bytes_by_source"] = source_peaks;
        // #1709: who freed the retiring bytes. The values add up to hlod_route_retiring_bytes; "unnamed" is what no source claims.
        // The freed totals never expire, so two samples further apart than the retire window still show a free between them.
        Dictionary source_retiring;
        Dictionary source_freed;
        for (uint32_t i = 0; i < RouteOwnedLedger::SOURCE_COUNT; ++i) {
            const RouteOwnedLedger::Source source = RouteOwnedLedger::Source(i);
            source_retiring[RouteOwnedLedger::source_name(source)] = int64_t(route.retiring_bytes(source));
            source_freed[RouteOwnedLedger::source_name(source)] = int64_t(route.freed_bytes(source));
        }
        source_retiring["unnamed"] = int64_t(route.retiring_bytes(RouteOwnedLedger::SOURCE_COUNT));
        stats["hlod_route_retiring_bytes_by_source"] = source_retiring;
        stats["hlod_route_freed_bytes_by_source"] = source_freed;
        // The terms F was summed from (PR-11a-3c3), each set against the measured peak of the sources it bounds.
        Dictionary f_terms;
        f_terms["view"] = int64_t(classes.inputs.view_bytes);
        f_terms["sort"] = int64_t(classes.inputs.sort_bytes);
        f_terms["fixed_scratch"] = int64_t(classes.inputs.fixed_scratch_bytes);
        f_terms["overlap"] = int64_t(classes.overlap);
        f_terms["overlap_records"] = int64_t(classes.inputs.overlap_records);
        f_terms["shadow_caster"] = int64_t(classes.inputs.shadow_caster_bytes);
        f_terms["cpu_view"] = int64_t(classes.inputs.cpu_view_bytes);
        f_terms["view_pixels"] = int64_t(classes.inputs.view_pixels);
        f_terms["splat_reserve"] = int64_t(classes.inputs.splat_reserve);
        stats["hlod_budget_f_terms"] = f_terms;
        stats["hlod_device_guard_frames"] = int64_t(resource_state.hlod_device_guard_frames);
        stats["hlod_capacity_mismatch_frames"] = int64_t(resource_state.hlod_capacity_mismatch_frames);
        // PR-11a-3c4: G at run time, the FRAME_OVER_BUDGET brake, its backoff latch and the pool hysteresis.
        stats["hlod_budget_readmissions"] = int64_t(resource_state.hlod_budget_readmissions);
        stats["hlod_budget_change_refusals"] = int64_t(resource_state.hlod_budget_change_refusals);
        // Review P-m6: R_F from the measured overlap demand (re-admissions), and the frames it still bounded the storage.
        stats["hlod_overlap_readmissions"] = int64_t(resource_state.hlod_overlap_readmissions);
        stats["hlod_overlap_window_fallbacks"] = int64_t(resource_state.hlod_overlap_window_fallbacks);
        stats["hlod_overlap_readmission_refusals"] = int64_t(resource_state.hlod_overlap_readmission_refusals);
        stats["hlod_overlap_rf_bound_frames"] = int64_t(resource_state.hlod_overlap_rf_bound_frames);
        stats["hlod_route_multi_view_frames"] = int64_t(resource_state.hlod_route_multi_view_frames); // Review H2: unpriced second views.
        stats["hlod_budget_change_last_refusal"] = resource_state.hlod_budget_change_last_refusal;
        stats["hlod_frame_over_budget_frames"] = int64_t(resource_state.hlod_frame_over_budget_frames);
        stats["hlod_frame_over_budget_held_frames"] = int64_t(resource_state.hlod_frame_over_budget_held_frames);
        stats["hlod_frame_over_budget_repriced_frames"] = int64_t(resource_state.hlod_frame_over_budget_repriced_frames);
        stats["hlod_repriced_grid_releases"] = int64_t(resource_state.hlod_repriced_grid_releases);
        stats["hlod_repriced_refines"] = int64_t(resource_state.hlod_repriced_refines);
        stats["hlod_repriced_root_prime_usec_last"] = int64_t(resource_state.hlod_repriced_root_prime_usec_last);
        stats["hlod_repriced_root_prime_usec_max"] = int64_t(resource_state.hlod_repriced_root_prime_usec_max);
        stats["hlod_view_need_refusals"] = int64_t(resource_state.hlod_view_need_refusals);
        stats["hlod_view_need_refusal_usec_last"] = int64_t(resource_state.hlod_view_need_refusal_usec_last);
        stats["hlod_view_need_refusal_usec_max"] = int64_t(resource_state.hlod_view_need_refusal_usec_max);
        stats["hlod_view_need_refusal_usec_total"] = int64_t(resource_state.hlod_view_need_refusal_usec_total);
        stats["hlod_scratch_sizes_released"] = int64_t(resource_state.hlod_scratch_sizes_released);
        stats["hlod_view_growth_repriced_frames"] = int64_t(resource_state.hlod_view_growth_repriced_frames);
        stats["hlod_view_growth_refused_frames"] = int64_t(resource_state.hlod_view_growth_refused_frames);
        stats["hlod_brake_retry_skipped_frames"] = int64_t(resource_state.hlod_brake_retry_skipped_frames);
        stats["hlod_brake_retry_attempts"] = int64_t(resource_state.hlod_brake_retry_attempts);
        stats["hlod_brake_candidate_attempts"] = int64_t(resource_state.hlod_brake_candidate_attempts);
        stats["hlod_brake_latch_streak"] = int64_t(resource_state.hlod_brake_retry.streak());
        stats["hlod_pool_reserve_bytes"] = resource_state.hlod_pool_reserve_bytes == UINT64_MAX ? int64_t(-1) : int64_t(resource_state.hlod_pool_reserve_bytes);
    }
    stats["hlod_object_admission_refusals"] = int64_t(resource_state.hlod_object_admission_refusals);
    stats["hlod_last_object_admission_refusal"] = resource_state.hlod_last_object_admission_refusal;
    stats["hlod_object_admission_usec_last"] = int64_t(resource_state.hlod_object_admission_usec_last);
    stats["hlod_object_admission_usec_max"] = int64_t(resource_state.hlod_object_admission_usec_max);
    stats["hlod_candidate_root_primes"] = int64_t(resource_state.hlod_candidate_root_primes);
    stats["hlod_candidate_root_prime_failures"] = int64_t(resource_state.hlod_candidate_root_prime_failures);
    stats["hlod_candidate_root_prime_usec_last"] = int64_t(resource_state.hlod_candidate_root_prime_usec_last);
    stats["hlod_candidate_root_prime_usec_max"] = int64_t(resource_state.hlod_candidate_root_prime_usec_max);
    stats["hlod_candidate_root_prime_frames_last"] = int64_t(resource_state.hlod_candidate_root_prime_frames_last);
    stats["hlod_candidate_root_prime_frames_max"] = int64_t(resource_state.hlod_candidate_root_prime_frames_max);
    stats["hlod_candidate_pending"] = resource_state.hlod_pending_candidate.active;
    stats["hlod_candidate_poll_usec_last"] = int64_t(resource_state.hlod_candidate_poll_usec_last);
    stats["hlod_candidate_poll_usec_max"] = int64_t(resource_state.hlod_candidate_poll_usec_max);
    stats["hlod_candidate_blocking_waits"] = int64_t(resource_state.hlod_candidate_blocking_waits);
    stats["hlod_candidate_build_usec_last"] = int64_t(resource_state.hlod_candidate_build_usec_last);
    // One-route PR-8: world submissions refused the HLOD route for a transform it cannot place (non-uniform scale, shear,
    // reflection; hlod_world_transform_unsupported or hlod_paged_non_rigid_world_transform). Process-wide, all worlds.
    stats["hlod_world_transform_refusals_total"] = int64_t(gs_hlod_world_placement::transform_refusals().load(std::memory_order_relaxed));
    // One-route PR-6 (OD-1): automatic in-core trees of resident worlds without a tree, baked and refused (over the budget,
    // a failed bake or snapshot, an edited source; hlod_auto_tree_* keys), and the wall time of the last bake. Process-wide.
    stats["hlod_auto_tree_builds_total"] = int64_t(gs_hlod_resident_auto_tree::builds().load(std::memory_order_relaxed));
    stats["hlod_auto_tree_refusals_total"] = int64_t(gs_hlod_resident_auto_tree::refusals().load(std::memory_order_relaxed));
    stats["hlod_auto_tree_last_build_usec"] = int64_t(gs_hlod_resident_auto_tree::last_build_usec().load(std::memory_order_relaxed));
    // N1 (#1549): world submissions whose HLOD tree is over a file-backed payload (hlod_file_backed_tree_needs_paged_bake;
    // they draw on route_policy's route until saved as a V4 paged package). Process-wide, all worlds.
    stats["hlod_file_backed_tree_refusals_total"] = int64_t(gs_hlod_auto_route::file_backed_tree_refusals().load(std::memory_order_relaxed));
    // The same for a file-backed world without a tree (hlod_file_backed_world_needs_paged_package).
    stats["hlod_file_backed_world_refusals_total"] = int64_t(gs_hlod_auto_route::file_backed_world_refusals().load(std::memory_order_relaxed));
    stats["hlod_instance_draw_records"] = int64_t(resource_state.hlod_instance_draw_records);
    stats["hlod_instance_visible_objects"] = int64_t(resource_state.hlod_instance_visible_objects);
    stats["hlod_instance_admitted_objects"] = int64_t(resource_state.hlod_instance_admitted_objects);
    stats["hlod_instance_refused_objects"] = int64_t(resource_state.hlod_instance_refused_objects);
    stats["hlod_instance_reserve_refusal_frames"] = int64_t(resource_state.hlod_instance_reserve_refusal_frames);
    stats["hlod_instance_reserve_splats"] = int64_t(resource_state.hlod_instance_reserve_splats);
    stats["hlod_instance_reserve_records"] = resource_state.hlod_instance_reserve_records;
    stats["hlod_instance_view_frame"] = int64_t(resource_state.hlod_instance_view_frame.value());
    stats["hlod_overlap_capacity_records"] = int64_t(resource_state.hlod_overlap_capacity_records);
    stats["hlod_instance_overlap_growths"] = int64_t(resource_state.hlod_instance_overlap_growths);
    {
        // #1313 (GS-COMBINED-1 A1-A3): the per-source counters of the latest main view, from the draw list the HLOD route
        // uploaded for it (renderer/hlod_source_counters.h). Published only when that view reached the route: a renderer on
        // another route, or a view the route never saw, publishes none of them (absent, never a zero).
        const gs_hlod_sources::ViewCounters &counters = resource_state.hlod_view_counters;
        if (counters.main_view_sequence != 0 && counters.main_view_sequence == resource_state.hlod_main_view_sequence) {
            stats["route_skip_reason"] = counters.skip_reason;
            stats["world_drawn_splats"] = int64_t(counters.world_drawn_splats);
            stats["dropped_sources"] = int64_t(counters.dropped_sources);
            // The producers in the one list the one depth sort consumed, for a view that drew that list (A2 also reads
            // sort_dispatches_frame); empty for a view that was refused or lost, even when its sort had run.
            Array sources;
            if (counters.world_records > 0) { sources.push_back("world"); }
            if (counters.object_records > 0) { sources.push_back("objects"); }
            stats["sort_input_sources"] = sources;
            if (counters.object_splats_valid) {
                // Keyed by the node's instance id (ObjectID), every submitted object row: 0 = not drawn in this view.
                Dictionary by_instance;
                for (uint32_t row = 1; row < counters.row_drawn_splats.size() && row < counters.row_keys.size(); ++row) {
                    by_instance[int64_t(counters.row_keys[row])] = int64_t(counters.row_drawn_splats[row]);
                }
                stats["object_drawn_splats_by_instance"] = by_instance;
            }
        }
    }
    {
        // #1313 (A2): splat composites executed into the latest main view's viewport during its server frame, by any renderer.
        const int64_t composites = resource_state.main_view_viewport_id != 0
                ? gs_hlod_sources::splat_composites().count(resource_state.main_view_viewport_id, resource_state.main_view_server_frame)
                : int64_t(-1);
        if (composites >= 0) { stats["splat_composite_passes_frame"] = composites; }
        // #1313 (L3): lights the latest main view's raster did not bind.
        if (resource_state.lights_dropped_main_view_sequence != 0 &&
                resource_state.lights_dropped_main_view_sequence == resource_state.hlod_main_view_sequence) {
            stats["lights_dropped"] = int64_t(resource_state.lights_dropped);
        }
    }
    stats["hlod_world_overlap_growths"] = int64_t(resource_state.hlod_world_overlap_growths);
    stats["hlod_overlap_growth_failures"] = int64_t(resource_state.hlod_overlap_growth_failures);
    stats["hlod_bundle_builds"] = int64_t(resource_state.hlod_bundle_builds);
    // PR-11a-3c2 (plan section 2.2): the route's splat reserve K_res (0 off the route), how it was fixed, the max_splats
    // values refused (and the last key), and what the validation against the world's real cut cost.
    stats["hlod_route_splat_reserve"] = int64_t(resource_state.hlod_route_splat_reserve);
    // The world's floor the last frame's object share used (its validated coarsest cut); -1 for the half floor of an
    // unvalidated world or a frame without a world.
    stats["hlod_world_min_splats"] = resource_state.hlod_world_min_frame == gs_hlod_bundle::WORLD_MIN_UNKNOWN
            ? int64_t(-1)
            : int64_t(resource_state.hlod_world_min_frame);
    // The splat capacity of the bundle the route draws (review D2: the capacity transition is read from it).
    stats["hlod_relative_capacity"] = int64_t(resource_state.hlod_relative_capacity);
    stats["hlod_route_splat_reserve_admissions"] = int64_t(resource_state.hlod_route_splat_reserve_admissions);
    stats["hlod_route_splat_reserve_regrowths"] = int64_t(resource_state.hlod_route_splat_reserve_regrowths);
    stats["hlod_route_splat_reserve_beside_builds"] = int64_t(resource_state.hlod_route_splat_reserve_beside_builds);
    stats["max_splats_refusals"] = int64_t(resource_state.max_splats_refusals);
    stats["max_splats_last_refusal"] = resource_state.max_splats_last_refusal;
    stats["hlod_budget_validations"] = int64_t(resource_state.hlod_budget_validations);
    stats["hlod_budget_validation_cache_hits"] = int64_t(resource_state.hlod_budget_validation_cache_hits);
    stats["hlod_budget_validation_usec"] = int64_t(resource_state.hlod_budget_validation_usec_last);
    stats["hlod_budget_validation_usec_max"] = int64_t(resource_state.hlod_budget_validation_usec_max);
    // PR-11a-3b-1: publications that rebuilt once in the same frame after the bundle's identity or readiness changed.
    stats["hlod_same_frame_rebuilds"] = int64_t(resource_state.hlod_same_frame_rebuilds);
    // PR-11a-3b-2 (renderer/hlod_route_exit.h): the emergency brake of a route-owned frame, the frames refused for want of a
    // render target (owner decision 9), and the edited world's F-2 frames drawn objects-only.
    stats["hlod_emergency_brake_reason"] = resource_state.hlod_emergency_brake_reason;
    stats["hlod_emergency_brake_frames"] = int64_t(resource_state.hlod_emergency_brake_frames);
    stats["hlod_emergency_brake_action"] = resource_state.hlod_emergency_brake_action;
    stats["hlod_view_no_render_target_frames"] = int64_t(resource_state.hlod_view_no_render_target_frames);
    stats["hlod_edit_objects_only_frames"] = int64_t(resource_state.hlod_edit_objects_only_frames);
    // Why the last bundle build happened ("<ContractChangeReason>:<branch>" of the stale-contract check that released the
    // previous bundle, or "no_prepared_bundle") and its renderer frame.
    stats["hlod_last_rebuild_reason"] = resource_state.hlod_last_rebuild_reason;
    stats["hlod_last_rebuild_frame"] = int64_t(resource_state.hlod_last_rebuild_frame.value());
    stats["hlod_instance_row_reuploads"] = int64_t(resource_state.hlod_instance_row_reuploads);
    // Splat shadow casters (#1095, #1163; renderer/hlod_shadow_caster_plan.h), per renderer frame shadow_caster_frame (the
    // shadow passes of a frame run before its main view, so a fresh value is frame_count - 1). shadow_casters_rastered:
    // splats submitted to the light-view raster draws of that frame, summed over its cast passes (one per cascade); a CPU
    // count of what was drawn, not a GPU fragment count. Refused passes (other light types, no active HLOD view) count
    // in shadow_caster_passes_refused with shadow_caster_last_refusal. The scalar remains HLOD-only.
    // Per-light accounting covers every hook exit on every route, keyed by the scene instance RID's id
    // (Light3D.get_instance().get_id()). Only successful atlas writes add casters. Zero-total lights count once in
    // shadow_no_caster_rastered; unsubmitted lights are absent.
    // Reset on the RS frame, not the renderer counter (before one-route PR-2, canonical shadow rasterization advanced it).
    // shadow_light_frame is the renderer counter at the first identified pass: frame_count - 1 for fresh HLOD data,
    // the counter at the first refused pass off the HLOD route, or -1 before any identified light pass.
    // Invalid light RIDs are ignored. At the per-frame light cap, omitted new-light passes increment the overflow stat.
    // Every hook exit publishes a mutex-protected value snapshot; main-thread callers never read the live recorder.
    // shadow_light_pass_kinds records explicit RS type/mode, pass counts and actual projection orthogonality, so an
    // identity omni camera cannot be mistaken for directional eligibility. last_pass is Godot's last pass index.
    {
        const gs_shadow_caster::FrameStats &sc = resource_state.hlod_shadow_caster_stats;
        stats["shadow_caster_frame"] = sc.frame == UINT64_MAX ? int64_t(-1) : int64_t(sc.frame);
        stats["shadow_casters_rastered"] = int64_t(sc.casters);
        stats["shadow_caster_instance_slots"] = int64_t(sc.instance_slots);
        stats["shadow_caster_passes_cast"] = int64_t(sc.passes_cast);
        stats["shadow_caster_passes_refused"] = int64_t(sc.passes_refused);
        stats["shadow_caster_last_refusal"] = String(gs_shadow_caster::refusal_reason(sc.last_refusal));
        stats["shadow_caster_total_passes_cast"] = int64_t(sc.total_passes_cast);
        stats["shadow_caster_total_passes_refused"] = int64_t(sc.total_passes_refused);
        // Per-view caster lists (renderer/hlod_shadow_face_cull.h): cast passes drawn from a view list vs the whole list,
        // and the records those view lists kept out of the records available to them.
        stats["shadow_caster_view_list_passes"] = int64_t(sc.view_list_passes);
        stats["shadow_caster_whole_list_passes"] = int64_t(sc.whole_list_passes);
        stats["shadow_caster_view_list_records"] = int64_t(sc.view_list_records);
        stats["shadow_caster_view_list_available"] = int64_t(sc.view_list_available);
        // S1 per light face (PR-3): cast passes whose view list proved the face empty (0 casters, own outcome).
        stats["shadow_caster_faces_proven_empty"] = int64_t(sc.faces_proven_empty);
        stats["shadow_caster_total_faces_proven_empty"] = int64_t(sc.total_faces_proven_empty);
        // A7b (#1593): cast passes that read a quantized payload (the quantized caster variant), this frame and lifetime.
        stats["shadow_caster_quantized_passes"] = int64_t(sc.quantized_passes);
        stats["shadow_caster_total_quantized_passes"] = int64_t(sc.total_quantized_passes);
        // Indirect caster draws (gs_shadow_caster_args.glsl): passes drawn indirectly, silent fallbacks to the direct draw
        // with the last one's reason, and the slots issued (hlod_shadow_caster_plan.h FrameStats).
        stats["shadow_caster_indirect_passes"] = int64_t(sc.indirect_passes);
        stats["shadow_caster_total_indirect_passes"] = int64_t(sc.total_indirect_passes);
        stats["shadow_caster_indirect_fallbacks"] = int64_t(sc.indirect_fallbacks);
        stats["shadow_caster_total_indirect_fallbacks"] = int64_t(sc.total_indirect_fallbacks);
        stats["shadow_caster_last_indirect_fallback"] = String(GsSplatShadowCaster::indirect_route_name(GsSplatShadowCaster::IndirectRoute(sc.last_indirect_fallback)));
        stats["shadow_caster_issued_slots"] = int64_t(sc.issued_slots);
        // Light-view demand (renderer/hlod_shadow_light_view.h, one-route PR-4): where the last pass's object casters came
        // from, and over this frame's passes the objects the per-light-view caps admitted, refused (with their splats) and
        // the admitted objects the previous main view did not draw. Refusals are also counted over the lifetime.
        stats["shadow_caster_source"] = String(gs_shadow_caster::caster_source_name(sc.source));
        stats["shadow_caster_light_view_objects"] = int64_t(sc.light_view_objects);
        stats["shadow_caster_light_view_objects_refused"] = int64_t(sc.light_view_objects_refused);
        stats["shadow_caster_light_view_splats_refused"] = int64_t(sc.light_view_splats_refused);
        stats["shadow_caster_light_view_objects_off_main"] = int64_t(sc.light_view_objects_off_main);
        stats["shadow_caster_total_light_view_objects_refused"] = int64_t(sc.total_light_view_objects_refused);
        // Light-view world cut (one-route PR-5b, renderer/hlod_light_view_cut.h), over this frame's directional passes of a
        // world: passes, the world records and splats they cast from their own cascade's cut, passes whose world part cast
        // nothing (with the reason of the last one) and passes whose light box left their cut's selection volume
        // (coverage misses; each refused the pass). Lifetime counts as *_total.
        stats["shadow_caster_world_cut_passes"] = int64_t(sc.world_cut_passes);
        stats["shadow_caster_world_cut_records"] = int64_t(sc.world_cut_records);
        stats["shadow_caster_world_cut_splats"] = int64_t(sc.world_cut_splats);
        stats["shadow_caster_world_cut_refused"] = int64_t(sc.world_cut_refused);
        stats["shadow_caster_world_cut_refused_total"] = int64_t(sc.total_world_cut_refused);
        stats["shadow_caster_world_cut_last_refusal"] = String(gs_light_view_cut::world_refusal_name(gs_light_view_cut::WorldRefusal(sc.last_world_refusal)));
        stats["hlod_light_view_coverage_miss"] = int64_t(sc.coverage_miss);
        stats["hlod_light_view_coverage_miss_total"] = int64_t(sc.total_coverage_miss);
        {
            // The frame-boundary commits of the light-view cuts (prepare_hlod_light_views): the last RS frame's views and
            // their outcomes, per cascade in cull order, and lifetime counts.
            const auto &lv = resource_state.hlod_light_view_stats;
            stats["hlod_light_view_frame"] = lv.server_frame.is_set() ? int64_t(lv.server_frame.value()) : int64_t(-1);
            stats["hlod_light_views"] = int64_t(lv.views);
            stats["hlod_light_views_ready"] = int64_t(lv.ready);
            stats["hlod_light_views_loading"] = int64_t(lv.loading);
            stats["hlod_light_views_refused"] = int64_t(lv.refused);
            stats["hlod_light_views_budget_bound"] = int64_t(lv.budget_bound);
            stats["hlod_light_view_records"] = int64_t(lv.records);
            stats["hlod_light_view_record_splats"] = int64_t(lv.record_splats);
            stats["hlod_light_view_commits_total"] = int64_t(lv.total_commits);
            stats["hlod_light_views_refused_total"] = int64_t(lv.total_refused);
            stats["hlod_light_views_budget_bound_total"] = int64_t(lv.total_budget_bound);
            stats["hlod_light_views_retired_total"] = int64_t(lv.total_retired);
            stats["hlod_light_view_nonresident_drawn"] = int64_t(lv.total_nonresident_drawn);
            stats["hlod_light_view_last_refusal"] = lv.last_refusal;
            Array cascade_splats, cascade_records;
            for (uint64_t value : lv.cascade_selected_splats) { cascade_splats.push_back(int64_t(value)); }
            for (uint32_t value : lv.cascade_records) { cascade_records.push_back(int64_t(value)); }
            stats["hlod_light_view_cascade_selected_splats"] = cascade_splats;
            stats["hlod_light_view_cascade_records"] = cascade_records;
            Array digests, needs, targets, reserves, desired;
            for (const auto &plan : lv.cascade_plans) {
                digests.push_back(plan.ready ? Variant(String::num_uint64(plan.digest, 16).lpad(16, "0")) : Variant());
                // A joining cascade can need pages still held by a submitted
                // view. Publish the claim separately until the cut is ready.
                needs.push_back(plan.target_pages >= 0 ? Variant(plan.target_pages) : Variant());
                targets.push_back(plan.ready && plan.target_pages >= 0 ? Variant(plan.target_pages) : Variant());
                reserves.push_back(plan.reserve_pages >= 0 ? Variant(plan.reserve_pages) : Variant());
                desired.push_back(plan.desired >= 0 ? Variant(plan.desired) : Variant());
            }
            stats["hlod_light_view_cascade_drawn_digest"] = digests;
            stats["hlod_light_view_cascade_needed_pages"] = needs;
            stats["hlod_light_view_cascade_target_pages"] = targets;
            stats["hlod_light_view_cascade_reserve_pages"] = reserves;
            stats["hlod_light_view_cascade_desired"] = desired;
        }
        // Off-screen route (owner decision 34): passes handed to this renderer while none of its on-screen instances casts,
        // grouped by RenderingServer frame (shadow_offscreen_frame, -1 before the first): cast, and skipped because no
        // casting row reaches the view. The rest refused (and are in shadow_caster_passes_refused).
        const gs_shadow_caster::OffscreenPassStats &off = resource_state.hlod_shadow_offscreen_stats;
        stats["shadow_offscreen_frame"] = off.server_frame == UINT64_MAX ? int64_t(-1) : int64_t(off.server_frame);
        stats["shadow_offscreen_passes"] = int64_t(off.passes);
        stats["shadow_offscreen_passes_cast"] = int64_t(off.passes_cast);
        stats["shadow_offscreen_passes_no_reach"] = int64_t(off.passes_no_reach);
        stats["shadow_offscreen_total_passes"] = int64_t(off.total_passes);
        stats["shadow_offscreen_total_passes_cast"] = int64_t(off.total_passes_cast);
        stats["shadow_offscreen_total_passes_no_reach"] = int64_t(off.total_passes_no_reach);
        gs_shadow_caster::RowSyncSnapshot rows;
        GaussianRenderFacadeState::ResourceState::ShadowLastPass last_pass;
        uint64_t route_not_hlod_passes = 0;
        String route_not_hlod_reason;
        {
            MutexLock lock(resource_state.shadow_light_snapshot_mutex);
            rows = resource_state.hlod_shadow_rows_snapshot;
            last_pass = resource_state.shadow_last_pass;
            route_not_hlod_passes = resource_state.shadow_route_not_hlod_passes;
            route_not_hlod_reason = resource_state.shadow_route_not_hlod_reason;
        }
        // Shadow passes off the HLOD route (one-route PR-2): no canonical shadow pass exists, so each refuses, writes
        // nothing and is counted, with the cause of the last one (docs/reference/hlod_refusal_owners.json).
        stats["shadow_route_not_hlod_passes"] = int64_t(route_not_hlod_passes);
        stats["shadow_route_not_hlod_reason"] = route_not_hlod_reason;
        // The last shadow hook exit of any route (route label, rastered splats, written depth size, requested atlas rect).
        stats["shadow_last_pass_valid"] = last_pass.valid;
        stats["shadow_last_route_label"] = last_pass.route_label;
        stats["shadow_last_rastered_splats"] = int64_t(last_pass.rastered_splats);
        stats["shadow_last_depth_size"] = Vector2i(last_pass.depth_width, last_pass.depth_height);
        stats["shadow_last_atlas_size"] = Vector2i(last_pass.atlas_width, last_pass.atlas_height);
        stats["shadow_last_renderer_frame"] = int64_t(last_pass.renderer_frame);
        stats["shadow_caster_rows_current"] = rows.current;
        // #1545: shadow rows that refused to latch over a pending contract rebuild (commit before latch), and every
        // latched-contract refusal of a publication with its site and the pending change (lifetime counts).
        stats["hlod_shadow_rows_commit_pending_refusals"] = int64_t(resource_state.hlod_shadow_rows_commit_pending_refusals);
        stats["hlod_shadow_rows_contract_refusals"] = int64_t(resource_state.hlod_shadow_rows_contract_refusals);
        stats["hlod_shadow_rows_gave_way_frames"] = int64_t(resource_state.hlod_shadow_rows_gave_way_frames);
        stats["hlod_shadow_rows_contract_refusal_site"] = resource_state.hlod_shadow_rows_contract_refusal_site;
        stats["shadow_caster_rows_observed_server_frame"] = rows.observed_server_frame == UINT64_MAX ? int64_t(-1) : int64_t(rows.observed_server_frame);
        stats["shadow_caster_rows_server_frame"] = rows.synced_server_frame == UINT64_MAX ? int64_t(-1) : int64_t(rows.synced_server_frame);
        stats["shadow_caster_rows_generation"] = int64_t(rows.generation);
        stats["shadow_caster_rows_refusal"] = String(gs_shadow_caster::refusal_reason(rows.refusal));
        stats["rows_entered_this_frame_not_cast"] = int64_t(rows.entered);
        stats["rows_entered_view_frame"] = rows.entry_renderer_frame == UINT64_MAX ? int64_t(-1) : int64_t(rows.entry_renderer_frame);
    }
    {
        gs_shadow_caster::LightFrameStats::Snapshot sl;
        {
            MutexLock lock(resource_state.shadow_light_snapshot_mutex);
            sl = resource_state.shadow_light_snapshot;
        }
        Dictionary per_light;
        Dictionary pass_kinds;
        for (const gs_shadow_caster::LightFrameStats::Light &light : sl.lights) {
            per_light[int64_t(light.id)] = int64_t(light.casters);
            Dictionary kind;
            kind["type"] = String(gs_shadow_caster::light_kind_name(light.kind));
            kind["passes"] = int64_t(light.passes);
            kind["cast_passes"] = int64_t(light.cast_passes);
            kind["ortho_passes"] = int64_t(light.ortho_passes);
            // Per face (PR-3): no_caster_passes - proven_empty_passes passes rastered nothing without proof (dropped).
            kind["no_caster_passes"] = int64_t(light.no_caster_passes);
            kind["proven_empty_passes"] = int64_t(light.proven_empty_passes);
            kind["last_pass"] = light.last_pass.pass_index;
            kind["light_type"] = light.last_pass.light_type;
            kind["omni_shadow_mode"] = light.last_pass.omni_shadow_mode;
            if (light.last_refusal != gs_shadow_caster::Refusal::NONE) {
                kind["refusal_reason"] = String(gs_shadow_caster::refusal_reason(light.last_refusal));
            }
            pass_kinds[int64_t(light.id)] = kind;
        }
        stats["shadow_casters_rastered_per_light"] = per_light;
        stats["shadow_light_pass_kinds"] = pass_kinds;
        stats["shadow_no_caster_rastered"] = int64_t(sl.no_caster_count);
        stats["shadow_light_frame"] = sl.renderer_frame == UINT64_MAX ? int64_t(-1) : int64_t(sl.renderer_frame);
        stats["shadow_light_overflow_passes"] = int64_t(sl.overflow_passes);
    }
    stats["hlod_reason"] = resource_state.hlod_reason;
    stats["hlod_last_refusal_reason"] = resource_state.hlod_last_refusal_reason;
    stats["hlod_refused_views"] = int64_t(resource_state.hlod_refused_views);
    // PR-11a-1: every refused main view per reason key (each also counted above), and the multi-view (XR) refusals.
    Dictionary hlod_refused_by_reason;
    for (const KeyValue<String, uint64_t> &entry : resource_state.hlod_refused_views_by_reason) {
        hlod_refused_by_reason[entry.key] = int64_t(entry.value);
    }
    stats["hlod_refused_views_by_reason"] = hlod_refused_by_reason;
    stats["hlod_multiview_refused_views"] = int64_t(resource_state.hlod_multiview_refused_views);
    stats["hlod_lod_off_not_admitted_frames"] = int64_t(resource_state.hlod_lod_off_not_admitted_frames);
    // Current submitted world's tie layout; no world means no folding. The
    // full baked node ID remains available to history and quantized addressing.
    const auto world_tie = resource_state.hlod_snapshot.is_valid()
            ? gs_splat_identity::world_layout(resource_state.hlod_snapshot->nodes.size(), resource_state.hlod_snapshot->max_node_payload_count)
            : gs_splat_identity::WorldLayout{};
    world_tie.append_stats(stats);
    stats["hlod_auto_route_demotions"] = int64_t(resource_state.hlod_auto_route_demotions);
    stats["hlod_auto_route_demotion_cause"] = resource_state.hlod_auto_route_demotion.cause;
    stats["hlod_owned_byte_upper_bound"] = int64_t(ledger_snapshot.admitted_device_bytes);
    stats["hlod_selected_nodes"] = resource_state.hlod_selected_nodes;
    const auto &resize = resource_state.hlod_resize;
    stats["hlod_resize_target"] = resource_state.hlod_requested_view_size;
    stats["hlod_resize_raster"] = resize.raster == Vector2i() ? resource_state.hlod_requested_view_size : resize.raster;
    stats["hlod_resize_scaled"] = resize.raster != Vector2i();
    stats["hlod_resize_composited"] = resize.composite;
    stats["hlod_resize_scaled_frames"] = int64_t(resize.scaled_frames);
    stats["hlod_resize_root_transfers"] = int64_t(resize.roots);
    stats["hlod_resize_shadow_transfers"] = int64_t(resize.shadow_transfers);
    stats["hlod_resize_cancelled"] = int64_t(resize.cancelled);
    {
        const HlodCutTelemetry &cut = resource_state.hlod_cut_telemetry;
        // A failed publication/tile refusal must not label an undrawn selection as drawn.
        const bool drawn_valid = cut.valid && resource_state.hlod_frame_active &&
                uint32_t(cut.drawn_ids.size()) == resource_state.hlod_selected_nodes;
        cut.append_stats(stats, drawn_valid);
        stats["hlod_world_overlap_target_records"] = drawn_valid ? resource_state.hlod_world_overlap_target_records : int64_t(-1);
        stats["hlod_world_overlap_budget_records"] = drawn_valid ? resource_state.hlod_world_overlap_budget_records : -1.0;
        stats["hlod_world_overlap_refinement_limit"] = drawn_valid ? resource_state.hlod_world_overlap_refinement_limit : int64_t(-1);
        stats["hlod_world_overlap_seed_records"] = drawn_valid ? resource_state.hlod_world_overlap_seed_records : int64_t(-1);
        stats["hlod_world_overlap_admitted_records"] = drawn_valid ? resource_state.hlod_world_overlap_admitted_records : int64_t(-1);
        stats["hlod_world_overlap_demand_records"] = drawn_valid && resource_state.hlod_world_overlap_admitted_records >= 0
                ? int64_t(resource_state.hlod_world_overlap_demand_records) : int64_t(-1);
    }
    stats["hlod_selected_parents"] = resource_state.hlod_selected_parents;
    stats["hlod_selected_splats"] = int64_t(resource_state.hlod_selected_splats);
    // BV-04b: records per splat per HLOD level. Slot i = level (node height) i, slot
    // GS_HLOD_LEVEL_STAT_DEEPEST_SLOT = that level and above, the last slot = object (instance) records.
    // GPU (tile_binning EMIT, last SAMPLED HLOD frame hlod_level_stats_frame_serial; 0 = never sampled):
    // records emitted and splats that reached the emit loop. CPU (last main view): world draw records
    // and their payload splats. records_per_emitted_splat is -1 where no splat reached the emit loop.
    {
        const GaussianSplatting::HlodLevelRecordSample &level_sample = perf.gpu_hlod_level_records;
        Array level_records;
        Array level_emitted_splats;
        Array level_records_per_splat;
        Array level_drawn_nodes;
        Array level_drawn_splats;
        for (uint32_t i = 0; i < GS_HLOD_LEVEL_STAT_SLOTS; i++) {
            level_records.push_back(int64_t(level_sample.records[i]));
            level_emitted_splats.push_back(int64_t(level_sample.splats[i]));
            level_records_per_splat.push_back(level_sample.splats[i] > 0
                            ? double(level_sample.records[i]) / double(level_sample.splats[i])
                            : -1.0);
            level_drawn_nodes.push_back(int64_t(resource_state.hlod_level_drawn_nodes[i]));
            level_drawn_splats.push_back(int64_t(resource_state.hlod_level_drawn_splats[i]));
        }
        stats["hlod_level_stat_slots"] = int64_t(GS_HLOD_LEVEL_STAT_SLOTS);
        stats["hlod_level_stats_frame_serial"] = int64_t(level_sample.frame_serial);
        stats["hlod_level_stats_samples"] = int64_t(level_sample.sample_count);
        stats["hlod_level_records"] = level_records;
        stats["hlod_level_emitted_splats"] = level_emitted_splats;
        stats["hlod_level_records_per_emitted_splat"] = level_records_per_splat;
        stats["hlod_level_drawn_nodes"] = level_drawn_nodes;
        stats["hlod_level_drawn_splats"] = level_drawn_splats;
    }
    stats["hlod_visited_nodes"] = resource_state.hlod_visited_nodes;
    stats["hlod_cpu_cut_usec"] = int64_t(resource_state.hlod_cpu_cut_usec);
    stats["hlod_cpu_prepare_usec"] = int64_t(resource_state.hlod_cpu_prepare_usec);
    stats["hlod_cpu_prepare_timing_scope"] = "cpu_view_admission_selection_draw_upload";
    stats["hlod_preparation_usec"] = resource_state.hlod_prepared_snapshot.is_valid() ? int64_t(resource_state.hlod_prepared_snapshot->preparation_usec) : int64_t(0);
    stats["hlod_budget_bound_frames"] = int64_t(resource_state.hlod_budget_bound_frames);
    stats["hlod_object_tail_overflow_rebuilds"] = int64_t(resource_state.hlod_object_tail_overflow_rebuilds);
    stats["hlod_object_tail_reserved_records"] = int64_t(resource_state.hlod_instance_region.reserved_records);
    stats["hlod_root_dropped_frames"] = int64_t(resource_state.hlod_root_dropped_frames);
    stats["hlod_estimated_records"] = resource_state.hlod_estimated_records;
    stats["hlod_gpu_byte_upper_bound"] = int64_t(ledger_snapshot.admitted_device_bytes);
    stats["hlod_gpu_byte_accounting"] = "buffer_device_superset_plus_owned_textures";
    stats["hlod_source_generation"] = resource_state.hlod_prepared_snapshot.is_valid() ? int64_t(resource_state.hlod_prepared_snapshot->get_instance_id()) : int64_t(0);
    stats["hlod_content_generation"] = int64_t(resource_state.hlod_content_serial);
    stats["hlod_origin_revision"] = int64_t(resource_state.hlod_origin_revision);
    stats["hlod_view_epoch"] = int64_t(resource_state.hlod_view_epoch);
    // Actual post-pass bindings, not admission-success proxies. ObjectID/RID
    // bit patterns may be negative when exposed through Variant's signed int.
    const auto &hlod_bound = const_renderer->get_instance_pipeline_buffers();
    const RID hlod_bound_atlas = hlod_bound.atlas_gaussian_buffer;
    // PR-11a-1: the route's one bundle (the canonical whole-tree bundle of path (c) is gone with its stats).
    const RID hlod_relative_atlas = resource_state.hlod_relative.buffers.atlas_gaussian_buffer;
    stats["hlod_bound_atlas_valid"] = hlod_bound_atlas.is_valid();
    stats["hlod_relative_atlas_valid"] = hlod_relative_atlas.is_valid();
    stats["hlod_bound_atlas_rid"] = int64_t(hlod_bound_atlas.get_id());
    stats["hlod_relative_atlas_rid"] = int64_t(hlod_relative_atlas.get_id());
    stats["hlod_bound_relative"] = hlod_bound.hlod_relative;
    stats["hlod_bound_source_generation"] = int64_t(hlod_bound.hlod_source_generation);
    stats["hlod_relative_world_submission_active"] = resource_state.hlod_relative.buffers.world_submission_active;
    stats["renderer_device_object_id"] = rendering_device ? int64_t(rendering_device->get_instance_id()) : int64_t(0);
    stats["stage_cull_route_uid"] = debug_state.last_stage_metrics_valid ? debug_state.last_stage_metrics.cull_result.route_uid : String();
	stats["resident_atlas_reduced"] = resource_state.resident_atlas_reduced;
	stats["resident_atlas_source_count"] = static_cast<int64_t>(resource_state.resident_atlas_source_count);
	stats["resident_atlas_packed_count"] = static_cast<int64_t>(resource_state.resident_atlas_gaussian_count);
	stats["resident_direct_entries"] = static_cast<int64_t>(resource_state.resident_direct_entries);
	stats["resident_direct_last_reason"] = resource_state.resident_direct_last_reason;
	stats["resident_atlas_keep_ratio"] = resource_state.resident_atlas_keep_ratio;
	stats["instance_backend_policy"] = debug_state.instance_backend_policy;
	stats["backend_selection_reason"] = debug_state.backend_selection_reason;
	stats["backend_selection_reason_label"] =
			GaussianRenderRouteLabels::describe_backend_selection_reason(debug_state.backend_selection_reason);
	stats["instance_contract_shape"] = debug_state.instance_contract_shape;
	stats["instance_contract_ready"] = debug_state.instance_contract_ready;
	stats["cull_route_reason"] = perf.cull_route_reason;
	stats["cull_route_reason_label"] =
			GaussianRenderRouteLabels::describe_cull_route_reason(perf.cull_route_reason);
	if (debug_state.last_stage_metrics_valid) {
		const GaussianSplatRenderer::StageMetrics &stage_metrics = debug_state.last_stage_metrics;
		stats["selected_route_uid"] = stage_metrics.route_uid;
		stats["selected_route_backend"] = stage_metrics.selected_route_backend;
		stats["stage_first_failure"] = stage_metrics.first_failure_stage;
		stats["stage_skip_cause"] = stage_metrics.skip_cause_stage;
		stats["stage_first_failure_instance_index"] = static_cast<int64_t>(stage_metrics.first_failure_instance_index);
		stats["stage_first_skipped_instance_index"] = static_cast<int64_t>(stage_metrics.first_skipped_instance_index);
		stats["stage_has_degradation"] = stage_metrics.has_degradation;
		stats["stage_degradation_reason"] = stage_metrics.degradation_reason;
		stats["stage_composite_depth_test_honored"] = stage_metrics.composite_depth_test_honored;
	}
	Dictionary effective_config_snapshot = g_sh_config.get_effective_config_snapshot();
	GaussianEffectiveConfig::merge_into(effective_config_snapshot, g_pipeline_feature_set.get_effective_config_snapshot());
	GaussianEffectiveConfig::set_entry(effective_config_snapshot,
			StringName("requested_route_policy"),
			debug_state.requested_route_policy,
			debug_state.requested_route_policy_source,
			GaussianEffectiveConfig::describe_route_policy_source(debug_state.requested_route_policy_source));
	GaussianEffectiveConfig::set_entry(effective_config_snapshot,
			StringName("instance_backend_policy"),
			debug_state.instance_backend_policy,
			debug_state.backend_selection_reason,
			GaussianRenderRouteLabels::describe_backend_selection_reason(debug_state.backend_selection_reason));
	GaussianEffectiveConfig::set_entry(effective_config_snapshot,
			StringName("payload_mode"),
			payload_mode,
			payload_resident_only_reason,
			payload_source_active ? String("out-of-core source-backed reads active") : String("resident-only payload"));
	String active_route_display = String(stats["route_label"]);
	if (!normalized_route_uid.is_empty()) {
		active_route_display += " [" + normalized_route_uid + "]";
	}
	GaussianEffectiveConfig::set_entry(effective_config_snapshot,
			StringName("active_route"),
			normalized_route_uid,
			debug_state.backend_selection_reason,
			GaussianRenderRouteLabels::describe_backend_selection_reason(debug_state.backend_selection_reason),
			active_route_display);
	stats["effective_config_snapshot"] = effective_config_snapshot;
	stats["route_uid_missing"] = RenderRouteUID::is_route_uid_missing(normalized_route_uid);
	stats["sort_route_uid_missing"] = RenderRouteUID::is_sort_route_uid_missing(normalized_sort_route_uid);
	stats["cull_route_uid_missing"] = RenderRouteUID::is_route_uid_missing(normalized_cull_route_uid);
	stats["cull_route_reason_missing"] = perf.cull_route_reason.is_empty();
	stats["instance_pipeline_content_generation"] =
			static_cast<int64_t>(resource_state.instance_pipeline_content_generation);
	stats["cached_render_reuse_enabled"] = renderer->is_cached_render_reuse_enabled();
	if (gpu_culler) {
		const auto &cull_state = gpu_culler->get_state();
		stats["cull_static_chunk_total"] = static_cast<int64_t>(cull_state.static_chunks.size());
		stats["cull_visible_static_chunks"] = static_cast<int64_t>(cull_state.visible_static_chunk_indices.size());
		stats["cull_gpu_visible_count"] = static_cast<int64_t>(cull_state.gpu_visible_indices_count);
		stats["cull_cpu_visible_count"] = static_cast<int64_t>(cull_state.culled_indices.size());
		stats["cull_total_splats_pre_cull"] = static_cast<int64_t>(cull_state.total_splats_pre_cull);
	} else {
		stats["cull_static_chunk_total"] = static_cast<int64_t>(0);
		stats["cull_visible_static_chunks"] = static_cast<int64_t>(0);
		stats["cull_gpu_visible_count"] = static_cast<int64_t>(0);
		stats["cull_cpu_visible_count"] = static_cast<int64_t>(0);
		stats["cull_total_splats_pre_cull"] = static_cast<int64_t>(0);
	}
	stats["debug_overlay_version"] = debug_state.overlay_version;
	stats["debug_hud_version"] = debug_state.hud_version;
	stats["debug_tile_density_peak"] = (int)(overlay_system ? overlay_query.get_tile_density_peak() : debug_state.tile_density_peak);
	stats["debug_tile_density_average"] = overlay_system ? overlay_query.get_tile_density_average() : debug_state.tile_density_average;
	stats["debug_tile_density_size"] =
			overlay_system
					? Vector2i(overlay_query.get_tile_density_width(), overlay_query.get_tile_density_height())
					: Vector2i(debug_state.tile_density_width, debug_state.tile_density_height);

	Array hud_lines_array;
	const Vector<String> &hud_lines = overlay_system ? overlay_query.get_hud_lines() : debug_state.hud_lines;
	for (const String &line : hud_lines) {
		hud_lines_array.push_back(line);
	}
	stats["performance_hud_lines"] = hud_lines_array;
	stats["debug_preview_mode"] = debug_state.preview_mode;
	stats["telemetry"] = telemetry;
	stats["production_metrics"] = diagnostics_state.last_production_metrics.duplicate(true);
	stats["production_metrics_validation"] = diagnostics_state.last_production_metrics_validation.duplicate(true);
	stats["production_metrics_invalid_count"] = static_cast<int64_t>(diagnostics_state.production_metrics_invalid_count);
	stats["perf_gate"] = diagnostics_state.last_perf_gate_result.duplicate(true);
	return stats;
}

float RenderDiagnosticsOrchestrator::get_sort_time_ms_internal() const {
	GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
	return state_provider.get_frame_state_view().sort_time_ms;
}

float RenderDiagnosticsOrchestrator::get_render_time_ms_internal() const {
	GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
	return state_provider.get_frame_state_view().render_time_ms;
}

Dictionary RenderDiagnosticsOrchestrator::get_last_sort_metrics_internal() const {
	Dictionary metrics;
	GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
	const auto &performance_state = state_provider.get_performance_state_view();
	const auto &sorting_state = state_provider.get_sorting_state_view();
	GPUSortingPipeline *sorting_pipeline = state_provider.get_sorting_pipeline();
	SortingStrategyConfig config = SortingStrategyConfig::load_from_project_settings();
	if (!performance_state.sort_metrics_history.is_empty()) {
		const GaussianSplatRenderer::SortFrameMetrics &sample =
				performance_state.sort_metrics_history[performance_state.sort_metrics_history.size() - 1];
		metrics["frame"] = sample.frame_index;
		metrics["elements"] = sample.element_count;
		metrics["total_ms"] = sample.total_ms;
		metrics["gpu_ms"] = sample.gpu_ms;
		metrics["cpu_ms"] = sample.cpu_ms;
		metrics["cpu_selection_ms"] = sample.cpu_selection_ms;
		metrics["algorithm"] = String(sample.algorithm);
		metrics["used_gpu"] = sample.used_gpu;
		metrics["presort_omitted"] = sample.presort_omitted;
		metrics["cpu_fallback"] = sample.used_cpu_fallback;
		metrics["hybrid"] = sample.used_hybrid;
	}
	metrics["target_ms"] = config.target_sort_time_ms;
	metrics["active_algorithm"] = sorting_state.active_sort_algorithm;
	metrics["switch_reason"] = sorting_state.sort_switch_reason;
	metrics["override_force_cpu"] = sorting_state.override_force_cpu;
	metrics["force_cpu_refused_reason"] = sorting_state.force_cpu_refused_reason;
	metrics["override_force_algorithm"] = sorting_state.override_force_algorithm;
	metrics["override_forced_algorithm"] = sorting_state.override_forced_algorithm;
	if (sorting_state.gpu_sorter.is_valid()) {
		const SortingMetrics sorter_metrics = sorting_state.gpu_sorter->get_metrics();
		metrics["sorter_last_element_count"] = (int64_t)sorter_metrics.last_element_count;
		metrics["sorter_last_element_count_known"] = sorter_metrics.last_element_count_known;
		metrics["sorter_last_key_bits"] = (int64_t)sorter_metrics.last_key_bits;
		metrics["sorter_last_radix_bits"] = (int64_t)sorter_metrics.last_radix_bits;
		metrics["sorter_last_pass_count"] = (int64_t)sorter_metrics.last_pass_count;
		metrics["sorter_last_sort_indirect"] = sorter_metrics.last_sort_indirect;
		metrics["sorter_last_sort_async"] = sorter_metrics.last_sort_async;
	}
	if (sorting_pipeline) {
		const SortingMetrics pipeline_metrics = sorting_pipeline->get_metrics();
		metrics["sorting_pipeline_sorter_last_element_count"] = (int64_t)pipeline_metrics.last_element_count;
		metrics["sorting_pipeline_sorter_last_element_count_known"] = pipeline_metrics.last_element_count_known;
		metrics["sorting_pipeline_sorter_last_key_bits"] = (int64_t)pipeline_metrics.last_key_bits;
		metrics["sorting_pipeline_sorter_last_radix_bits"] = (int64_t)pipeline_metrics.last_radix_bits;
		metrics["sorting_pipeline_sorter_last_pass_count"] = (int64_t)pipeline_metrics.last_pass_count;
		metrics["sorting_pipeline_sorter_last_sort_indirect"] = pipeline_metrics.last_sort_indirect;
		metrics["sorting_pipeline_sorter_last_sort_async"] = pipeline_metrics.last_sort_async;
	}
	return metrics;
}

Array RenderDiagnosticsOrchestrator::get_sort_metrics_history_internal() const {
	Array history;
	GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
	for (const GaussianSplatRenderer::SortFrameMetrics &sample : state_provider.get_performance_state_view().sort_metrics_history) {
		Dictionary entry;
		entry["frame"] = sample.frame_index;
		entry["elements"] = sample.element_count;
		entry["total_ms"] = sample.total_ms;
		entry["gpu_ms"] = sample.gpu_ms;
		entry["cpu_ms"] = sample.cpu_ms;
		entry["cpu_selection_ms"] = sample.cpu_selection_ms;
		entry["algorithm"] = String(sample.algorithm);
		entry["used_gpu"] = sample.used_gpu;
		entry["presort_omitted"] = sample.presort_omitted;
		entry["cpu_fallback"] = sample.used_cpu_fallback;
		entry["hybrid"] = sample.used_hybrid;
		history.push_back(entry);
	}
	return history;
}

void RenderDiagnosticsOrchestrator::record_sort_sample(const GaussianSplatRenderer::SortFrameMetrics &p_sample) {
	SortingStrategyConfig config = SortingStrategyConfig::load_from_project_settings();
	uint32_t history_limit = config.history_size > 0 ? config.history_size : 120;
	GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
	GaussianSplatRenderer::PerformanceState &performance_state = state_provider.get_performance_state_mut();

	performance_state.sort_metrics_history.push_back(p_sample);
	while (performance_state.sort_metrics_history.size() > history_limit) {
		performance_state.sort_metrics_history.remove_at(0);
	}

	if (config.log_metrics && config.log_interval_frames > 0) {
		if (p_sample.frame_index % config.log_interval_frames == 0) {
			GS_LOG_GPU_SORT_INFO(vformat("[Sort Metrics] frame=%d elements=%d total=%.2f ms gpu=%.2f ms cpu=%.2f ms",
					p_sample.frame_index,
					p_sample.element_count,
					p_sample.total_ms,
					p_sample.gpu_ms,
					p_sample.cpu_ms));
		}
	}
}

static void _append_stage_result_keys(Dictionary &r_metrics, const GaussianSplatRenderer::StageMetrics &p_stage_metrics,
		bool p_stage_valid) {
	_append_production_stage_contract_metrics(r_metrics, p_stage_metrics, p_stage_valid);
	const GaussianSplatRenderer::StageResult *results[4] = { &p_stage_metrics.cull_result, &p_stage_metrics.sort_result,
		&p_stage_metrics.raster_result, &p_stage_metrics.composite_result };
	const char *names[4] = { "cull", "sort", "raster", "composite" };
	for (int i = 0; i < 4; ++i) {
		r_metrics[vformat("stage_%s_reason", names[i])] = results[i]->reason;
		r_metrics[vformat("stage_%s_is_error", names[i])] = results[i]->is_error;
	}
	r_metrics["stage_sort_executed"] = p_stage_metrics.sort.did_sort;
	r_metrics["stage_raster_cached"] = p_stage_metrics.raster.reused_cached_render;
	r_metrics["stage_composite_executed"] = p_stage_metrics.composite_executed;
}

void RenderDiagnosticsOrchestrator::overlay_skipped_frame_stage_results() {
	GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
	const GaussianSplatRenderer::IFrameStateView &state_view = state_provider;
	const auto &debug_state = state_view.get_debug_state_view();
	const bool valid = debug_state.last_stage_metrics_valid;
	const GaussianSplatRenderer::StageMetrics metrics = valid ? debug_state.last_stage_metrics : GaussianSplatRenderer::StageMetrics();
	if (!diagnostics_state.last_telemetry_snapshot.is_empty()) {
		_append_stage_result_keys(diagnostics_state.last_telemetry_snapshot, metrics, valid);
		diagnostics_state.last_telemetry_snapshot["route_uid"] = debug_state.route_uid;
	}
	if (!diagnostics_state.last_production_metrics.is_empty()) {
		_append_production_stage_contract_metrics(diagnostics_state.last_production_metrics, metrics, valid);
		diagnostics_state.last_production_metrics["route_uid"] = debug_state.route_uid;
	}
}

void RenderDiagnosticsOrchestrator::finalize_frame_metrics(uint64_t p_frame_start_usec) {
	GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
	GaussianSplatRenderer::IFrameMutationAccess &state_mut = state_provider;
	const GaussianSplatRenderer::IFrameStateView &state_view = state_provider;
	const auto &frame_state = state_view.get_frame_state_view();
	const auto &debug_state = state_view.get_debug_state_view();
	const auto &subsystem_state = state_view.get_subsystem_state_view();
	GaussianSplatRenderer::PerformanceState &performance_state = state_mut.get_performance_state_mut();

	debug_state_orchestrator->update_frame_times(frame_state.render_time_ms, frame_state.sort_time_ms);
	const Ref<DebugOverlaySystem> &overlay_system_ref = subsystem_state.debug_overlay_system;
	DebugOverlaySystem *overlay_system = overlay_system_ref.is_valid() ? overlay_system_ref.ptr() : nullptr;
	const DebugOverlayOptions overlay_options = overlay_system
			? overlay_system->build_query_view(renderer).get_options()
			: DebugOverlayOptions();
	if ((overlay_system ? (overlay_options.show_performance_hud || overlay_options.show_residency_hud)
			: (debug_state.show_performance_hud || debug_state.show_residency_hud))) {
		if (overlay_system) {
			overlay_system->build_command_sink(renderer).invalidate_hud(false);
		}
	}

	// Update performance metrics
	uint64_t frame_end = OS::get_singleton()->get_ticks_usec();
	float frame_time_ms = (frame_end - p_frame_start_usec) / 1000.0f;

	// Frame-to-frame timing (measures actual throughput including GPU wait)
	if (performance_state.metrics.last_frame_start_usec > 0) {
		performance_state.metrics.frame_to_frame_time_ms =
				(p_frame_start_usec - performance_state.metrics.last_frame_start_usec) / 1000.0f;
	}
	performance_state.metrics.last_frame_start_usec = p_frame_start_usec;

	performance_state.metrics.total_frames_rendered++;
	performance_state.metrics.rendered_splat_count = frame_state.visible_splat_count.load(std::memory_order_acquire);
	performance_state.metrics.rendered_splat_count_source_frame = frame_state.visible_splat_count_source_frame;

	// Update rolling average frame time (use frame-to-frame for true FPS)
	float alpha = 0.1f; // Smoothing factor
	float timing_for_avg = performance_state.metrics.frame_to_frame_time_ms > 0.0f
			? performance_state.metrics.frame_to_frame_time_ms
			: frame_time_ms;
	if (performance_state.metrics.total_frames_rendered <= 2) {
		performance_state.metrics.avg_frame_time_ms = timing_for_avg;
		performance_state.metrics.avg_frame_to_frame_ms = timing_for_avg;
	} else {
		performance_state.metrics.avg_frame_time_ms =
				performance_state.metrics.avg_frame_time_ms * (1.0f - alpha) + frame_time_ms * alpha;
		performance_state.metrics.avg_frame_to_frame_ms =
				performance_state.metrics.avg_frame_to_frame_ms * (1.0f - alpha) + timing_for_avg * alpha;
	}

	performance_state.metrics.peak_frame_time_ms =
			MAX(performance_state.metrics.peak_frame_time_ms, performance_state.metrics.frame_to_frame_time_ms);

	// Ensure GPU metrics are up to date before logging
	(renderer->*runtime_ports.update_gpu_pass_metrics_from_tile_renderer)();

	ProductionMetricsConfig metrics_config = _load_production_metrics_config();
	const bool stage_metrics_valid = debug_state.last_stage_metrics_valid;
	GaussianSplatRenderer::StageMetrics stage_metrics = stage_metrics_valid
			? debug_state.last_stage_metrics
			: GaussianSplatRenderer::StageMetrics();
	Dictionary production_metrics = _build_production_metrics_snapshot(
			*renderer, stage_metrics, stage_metrics_valid, frame_time_ms);
	Dictionary telemetry_snapshot = production_metrics.duplicate();
	_append_telemetry_extras(*renderer, stage_metrics, stage_metrics_valid, frame_time_ms, telemetry_snapshot);
	diagnostics_state.last_production_metrics = production_metrics;
	diagnostics_state.last_telemetry_snapshot = telemetry_snapshot;

	if (metrics_config.validate_metrics) {
		diagnostics_state.last_production_metrics_validation =
				_validate_production_metrics(diagnostics_state.last_production_metrics);
		if (!bool(diagnostics_state.last_production_metrics_validation.get("valid", true))) {
			diagnostics_state.production_metrics_invalid_count++;
		}
	} else {
		Dictionary validation;
		validation["valid"] = true;
		validation["disabled"] = true;
		validation["frame"] = diagnostics_state.last_production_metrics.get("frame", int64_t(0));
		diagnostics_state.last_production_metrics_validation = validation;
	}

	diagnostics_state.last_perf_gate_result =
			_evaluate_perf_gate(metrics_config, diagnostics_state.last_production_metrics);

	_update_production_summary(diagnostics_state, metrics_config, diagnostics_state.last_production_metrics,
			diagnostics_state.last_perf_gate_result, frame_end);
}

Dictionary RenderDiagnosticsOrchestrator::get_runtime_diagnostic_snapshot() const {
	Dictionary snapshot;
	GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
	const GaussianSplatRenderer::IFrameStateView &state_view = state_provider;
	const auto &frame_state = state_view.get_frame_state_view();
	const auto &performance_state = state_view.get_performance_state_view();
	const auto &subsystem_state = state_view.get_subsystem_state_view();

	snapshot["frame"] = static_cast<int64_t>(frame_state.frame_counter);
	snapshot["device_capability_report"] = build_device_capability_report();
	snapshot["texture_allocation_trace"] = serialize_texture_trace();
	snapshot["cross_device_operation_log"] = serialize_cross_device_operations();
	snapshot["frame_timing_analysis"] = serialize_frame_timing();
	snapshot["error_statistics"] = serialize_error_statistics();
	snapshot["production_metrics_contract"] = _production_metrics_contract();
	// Copies, as in build_render_stats().
	snapshot["production_metrics"] = diagnostics_state.last_production_metrics.duplicate(true);
	snapshot["production_metrics_validation"] = diagnostics_state.last_production_metrics_validation.duplicate(true);
	snapshot["production_metrics_invalid_count"] = static_cast<int64_t>(diagnostics_state.production_metrics_invalid_count);
	snapshot["perf_gate"] = diagnostics_state.last_perf_gate_result.duplicate(true);
	snapshot["telemetry"] = diagnostics_state.last_telemetry_snapshot.duplicate(true);

	Array summaries;
	for (const Dictionary &summary : diagnostics_state.production_metrics_summaries) {
		summaries.push_back(summary.duplicate(true));
	}
	snapshot["production_metrics_summaries"] = summaries;

	// Read debug modes from DebugOverlaySystem (1b.3 debug seam)
	Dictionary debug_modes;
	const Ref<DebugOverlaySystem> &overlay_system_ref = subsystem_state.debug_overlay_system;
	if (overlay_system_ref.is_valid()) {
		const DebugOverlaySystem *overlay_system = overlay_system_ref.ptr();
		const DebugOverlayOptions overlay_options = overlay_system->build_query_view(renderer).get_options();
		debug_modes["tile_bounds"] = overlay_options.show_tile_bounds;
		debug_modes["splat_coverage"] = overlay_options.show_splat_coverage;
		debug_modes["overflow_tiles"] = overlay_options.show_overflow_tiles;
		debug_modes["projection_issues"] = overlay_options.show_projection_issues;
		debug_modes["tile_grid"] = overlay_options.show_tile_grid;
		debug_modes["density_heatmap"] = overlay_options.show_density_heatmap;
		debug_modes["shadow_opacity"] = overlay_options.show_shadow_opacity;
		debug_modes["performance_hud"] = overlay_options.show_performance_hud;
		debug_modes["residency_hud"] = overlay_options.show_residency_hud;
		debug_modes["device_boundaries"] = overlay_options.show_device_boundaries;
		debug_modes["texture_states"] = overlay_options.show_texture_states;
		debug_modes["resolve_input"] = overlay_options.show_resolve_input;
		debug_modes["resolve_output"] = overlay_options.show_resolve_output;
		debug_modes["dump_gpu_counters"] = overlay_options.dump_gpu_counters;
	}
	snapshot["debug_modes"] = debug_modes;

	Dictionary gpu_performance;
	const auto &perf = performance_state.metrics;
	gpu_performance["utilization_percent"] = perf.gpu_utilization;
	gpu_performance["frame_gpu_ms"] = perf.gpu_frame_time_ms;
	gpu_performance["frame_gpu_valid"] = perf.gpu_frame_time_valid;
	gpu_performance["overlap_count_gpu_ms"] = perf.gpu_tile_overlap_count_time_ms;
	gpu_performance["overlap_count_gpu_valid"] = perf.gpu_tile_overlap_count_time_valid;
	gpu_performance["binning_gpu_ms"] = perf.gpu_tile_binning_time_ms;
	gpu_performance["binning_gpu_valid"] = perf.gpu_tile_binning_time_valid;
	gpu_performance["overlap_emit_gpu_ms"] = perf.gpu_tile_overlap_emit_time_ms;
	gpu_performance["overlap_emit_gpu_valid"] = perf.gpu_tile_overlap_emit_time_valid;
	gpu_performance["overlap_sort_gpu_ms"] = perf.gpu_tile_overlap_sort_time_ms;
	gpu_performance["overlap_sort_gpu_valid"] = perf.gpu_tile_overlap_sort_time_valid;
	gpu_performance["overlap_sort_cpu_dispatch_ms"] = perf.tile_overlap_sort_cpu_dispatch_ms;
	gpu_performance["overlap_sort_cpu_dispatch_valid"] = perf.tile_overlap_sort_cpu_dispatch_valid;
	gpu_performance["raster_gpu_ms"] = perf.gpu_tile_raster_time_ms;
	gpu_performance["raster_gpu_valid"] = perf.gpu_tile_raster_time_valid;
	gpu_performance["prefix_gpu_ms"] = perf.gpu_tile_prefix_time_ms;
	gpu_performance["prefix_gpu_valid"] = perf.gpu_tile_prefix_time_valid;
	gpu_performance["prefix_cpu_sync_fallback_ms"] = perf.tile_prefix_cpu_sync_fallback_ms;
	gpu_performance["prefix_cpu_sync_fallback_valid"] = perf.tile_prefix_cpu_sync_fallback_valid;
	gpu_performance["resolve_gpu_ms"] = perf.gpu_tile_resolve_time_ms;
	gpu_performance["resolve_gpu_valid"] = perf.gpu_tile_resolve_time_valid;
	gpu_performance["timing_frame_serial"] = (int64_t)perf.gpu_timing_frame_serial;
	gpu_performance["timing_frames_behind"] = (int64_t)perf.gpu_timing_frames_behind;
	gpu_performance["timeline_inflight_frames"] = (int64_t)perf.gpu_timeline_inflight_frames;
	gpu_performance["timeline_completed_frames"] = (int64_t)perf.gpu_timeline_completed_frames;
	gpu_performance["timeline_stall_count"] = (int64_t)perf.gpu_timeline_stall_count;
	gpu_performance["timeline_stall_ms"] = perf.gpu_timeline_stall_ms;
	gpu_performance["timeline_last_value"] = (int64_t)perf.gpu_timeline_last_value;
	snapshot["gpu_performance"] = gpu_performance;

	Dictionary raster_profile;
	raster_profile["raster_path"] = perf.raster_path;
	_append_raster_specialization_metrics(perf, raster_profile);
	snapshot["raster_profile"] = raster_profile;

	return snapshot;
}

Dictionary GaussianSplatRenderer::get_render_stats() const {
	GaussianSplatSceneDirector::rest_render_thread(); // A frame that is being drawn writes what this reads (#1030).
	ERR_FAIL_NULL_V(diagnostics_orchestrator, Dictionary());
	return diagnostics_orchestrator->build_render_stats();
}

float GaussianSplatRenderer::get_sort_time_ms() const {
	ERR_FAIL_NULL_V(diagnostics_orchestrator, 0.0f);
	return diagnostics_orchestrator->get_sort_time_ms_internal();
}

float GaussianSplatRenderer::get_render_time_ms() const {
	ERR_FAIL_NULL_V(diagnostics_orchestrator, 0.0f);
	return diagnostics_orchestrator->get_render_time_ms_internal();
}

Dictionary GaussianSplatRenderer::get_last_sort_metrics() const {
	GaussianSplatSceneDirector::rest_render_thread(); // A frame that is being drawn writes what this reads (#1030).
	ERR_FAIL_NULL_V(diagnostics_orchestrator, Dictionary());
	return diagnostics_orchestrator->get_last_sort_metrics_internal();
}

Array GaussianSplatRenderer::get_sort_metrics_history() const {
	GaussianSplatSceneDirector::rest_render_thread(); // A frame that is being drawn writes what this reads (#1030).
	ERR_FAIL_NULL_V(diagnostics_orchestrator, Array());
	return diagnostics_orchestrator->get_sort_metrics_history_internal();
}

void GaussianSplatRenderer::record_sort_sample(const SortFrameMetrics &p_sample) {
	ERR_FAIL_NULL(diagnostics_orchestrator);
	diagnostics_orchestrator->record_sort_sample(p_sample);
}

Dictionary GaussianSplatRenderer::get_runtime_diagnostic_snapshot() const {
	GaussianSplatSceneDirector::rest_render_thread(); // A frame that is being drawn writes what this reads (#1030).
	return diagnostics_orchestrator->get_runtime_diagnostic_snapshot();
}

GaussianSplatRenderer::MonitorStreamingSnapshot GaussianSplatRenderer::get_monitor_streaming_snapshot() const {
	GaussianSplatSceneDirector::rest_render_thread(); // A frame that is being drawn writes what this reads (#1030).
	MonitorStreamingSnapshot snapshot;
	FrameStateProvider state_provider(static_cast<const GaussianSplatRenderer *>(this));
	const IFrameStateView &state_view = state_provider;
	const DebugState &debug_state = state_view.get_debug_state_view();
	const SceneState &scene_state = state_view.get_scene_state();
	const FrameState &frame_state = state_view.get_frame_state_view();
	const PerformanceMetrics &metrics = state_view.get_performance_state_view().metrics;

	snapshot.route_uid = debug_state.route_uid;
	snapshot.sort_route_uid = debug_state.sort_route_uid;
	snapshot.stage_metrics_valid = debug_state.last_stage_metrics_valid;
	if (debug_state.last_stage_metrics_valid) {
		snapshot.stage_cull_time_ms = debug_state.last_stage_metrics.cull.cull_time_ms;
		snapshot.stage_sort_time_ms = debug_state.last_stage_metrics.sort.sort_time_ms;
	}
	snapshot.frame_sort_time_ms = frame_state.sort_time_ms;
	snapshot.metrics_gpu_frame_time_ms = metrics.gpu_frame_time_ms;
	snapshot.metrics_culling_time_ms = metrics.culling_time_ms;
	snapshot.metrics_gpu_tile_binning_time_ms = metrics.gpu_tile_binning_time_ms;
	snapshot.metrics_gpu_tile_prefix_time_ms = metrics.gpu_tile_prefix_time_ms;
	snapshot.metrics_gpu_tile_raster_time_ms = metrics.gpu_tile_raster_time_ms;
	snapshot.metrics_gpu_tile_resolve_time_ms = metrics.gpu_tile_resolve_time_ms;
	snapshot.metrics_visible_after_culling = metrics.visible_after_culling;
	snapshot.metrics_rendered_splat_count = metrics.rendered_splat_count;
	snapshot.frame_visible_splat_count = frame_state.visible_splat_count.load(std::memory_order_acquire);
	snapshot.has_streaming_data = (scene_state.gaussian_data.is_valid() && scene_state.gaussian_data->get_count() > 0) ||
			scene_state.payload_source_splat_count > 0 ||
			scene_state.active_asset.is_valid();

	const StreamingState &streaming_state = state_view.get_streaming_state();
	if (!streaming_state.current_streaming_system.is_valid()) {
		return snapshot;
	}

	Ref<GaussianStreamingSystem> streaming_system = streaming_state.current_streaming_system;
	snapshot.has_streaming_system = true;
	snapshot.runtime_ready = streaming_system->is_runtime_ready();
	snapshot.streaming_analytics = streaming_system->get_streaming_analytics();
	snapshot.vram_debug_stats = streaming_system->get_vram_debug_stats();
	snapshot.chunk_culling_stats = streaming_system->get_chunk_culling_stats();
	snapshot.lod_debug_stats = streaming_system->get_lod_debug_stats();
	snapshot.vram_usage_bytes = streaming_system->get_vram_usage();
	snapshot.chunks_loaded_this_frame = streaming_system->get_chunks_loaded_this_frame();
	snapshot.chunks_evicted_this_frame = streaming_system->get_chunks_evicted_this_frame();
	snapshot.visible_splat_count = streaming_system->get_visible_count();
	snapshot.buffer_capacity_splats = streaming_system->get_buffer_capacity_splats();
	snapshot.effective_splat_count = streaming_system->get_effective_splat_count();
	snapshot.visible_chunk_change_ratio = streaming_system->get_visible_chunk_change_ratio();
	snapshot.global_lod_blend_factor = streaming_system->get_global_lod_blend_factor();
	snapshot.global_sh_band_level = streaming_system->get_global_sh_band_level();
	snapshot.lod_hysteresis_zone = streaming_system->get_lod_hysteresis_zone();
	snapshot.lod_blend_distance = streaming_system->get_lod_blend_distance();
	snapshot.sh_compression_metrics_valid = true;
	snapshot.sh_compression_metrics = streaming_system->get_total_sh_metrics();

	Ref<VRAMBudgetRegulator> regulator = streaming_system->get_vram_regulator();
	if (regulator.is_valid()) {
		snapshot.lod_distance_multiplier = regulator->get_lod_distance_multiplier();
	}

	return snapshot;
}
