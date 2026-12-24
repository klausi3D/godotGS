#include "render_debug_state_orchestrator.h"

#include "../core/gaussian_splat_scene_director.h"
#include "../core/gs_project_settings.h"
#include "core/config/project_settings.h"
#include "core/error/error_macros.h"
#include "core/io/file_access.h"
#include "core/io/image.h"
#include "core/math/math_defs.h"
#include "core/math/math_funcs.h"
#include "core/variant/variant.h"
#include "core/io/json.h"
#include "../logger/gs_debug_trace.h"
#include "../interfaces/debug_overlay_system.h"
#include "../interfaces/gpu_sorting_pipeline.h"
#include "../interfaces/sync_policy.h"
#include "../interfaces/output_compositor.h"

namespace {

// Project settings helpers provided by gs_project_settings.h (gs::settings namespace).
static bool _get_bool_setting(ProjectSettings *ps, const StringName &name, bool fallback) {
	return gs::settings::get_bool(ps, name, fallback);
}

static int _get_int_setting(ProjectSettings *ps, const StringName &name, int fallback) {
	return static_cast<int>(gs::settings::get_uint(ps, name, static_cast<uint32_t>(fallback)));
}

static float _get_float_setting(ProjectSettings *ps, const StringName &name, float fallback) {
	return gs::settings::get_float(ps, name, fallback);
}


static bool _default_pipeline_trace_enabled() {
#if 0 // Disabled for perf baseline
	return true;
#else
	return false;
#endif
}

static constexpr uint32_t kAnomalyDropDivisor = 4;
static constexpr uint32_t kAnomalyDropMinCount = 128;
static constexpr uint64_t kAnomalyDumpCooldownFrames = 30;

static bool _is_drop(uint32_t p_previous, uint32_t p_current, uint32_t p_min_count, uint32_t p_divisor) {
	if (p_previous < p_min_count) {
		return false;
	 }
	return p_current * p_divisor < p_previous;
}

static uint64_t _hash_combine(uint64_t p_seed, uint64_t p_value) {
	// 64-bit hash combine (boost-style).
	return p_seed ^ (p_value + 0x9e3779b97f4a7c15ULL + (p_seed << 6) + (p_seed >> 2));
}

static int64_t _quantize_float(float p_value, float p_inverse_step) {
	if (p_inverse_step <= 0.0f) {
		return 0;
	}
	return static_cast<int64_t>(Math::round(p_value * p_inverse_step));
}

static uint64_t _hash_camera_pose(const Transform3D &p_transform, float p_pos_step, float p_rot_step) {
	if (p_pos_step <= 0.0f || p_rot_step <= 0.0f) {
		return 0;
	}

	Vector3 pos = p_transform.origin;
	Quaternion rot = p_transform.basis.get_rotation_quaternion();
	if (rot.w < 0.0f) {
		rot = Quaternion(-rot.x, -rot.y, -rot.z, -rot.w);
	}
	const float inv_pos_step = 1.0f / p_pos_step;
	const float inv_rot_step = 1.0f / p_rot_step;

	uint64_t seed = 1469598103934665603ULL;
	seed = _hash_combine(seed, static_cast<uint64_t>(_quantize_float(pos.x, inv_pos_step)));
	seed = _hash_combine(seed, static_cast<uint64_t>(_quantize_float(pos.y, inv_pos_step)));
	seed = _hash_combine(seed, static_cast<uint64_t>(_quantize_float(pos.z, inv_pos_step)));
	seed = _hash_combine(seed, static_cast<uint64_t>(_quantize_float(rot.x, inv_rot_step)));
	seed = _hash_combine(seed, static_cast<uint64_t>(_quantize_float(rot.y, inv_rot_step)));
	seed = _hash_combine(seed, static_cast<uint64_t>(_quantize_float(rot.z, inv_rot_step)));
	seed = _hash_combine(seed, static_cast<uint64_t>(_quantize_float(rot.w, inv_rot_step)));
	return seed;
}

static String _normalize_route_uid_for_snapshot(const String &p_route_uid) {
	if (p_route_uid.is_empty()) {
		return RenderRouteUID::COMMON_UNKNOWN_ROUTE;
	}
	return p_route_uid;
}

static String _normalize_sort_route_uid_for_snapshot(const String &p_sort_route_uid) {
	if (p_sort_route_uid.is_empty()) {
		return RenderRouteUID::COMMON_UNKNOWN_SORT_ROUTE;
	}
	return p_sort_route_uid;
}

static void _record_debug_pipeline_event(GaussianSplatRenderer *p_renderer, bool p_trace_enabled, const String &p_message,
		uint32_t p_input_count, uint32_t p_output_count, bool p_is_error) {
	if (!p_renderer || !p_trace_enabled) {
		return;
	}
	GaussianSplatRenderer::FrameStateProvider state_provider(p_renderer);
	auto &debug_state = state_provider.get_debug_state_mut();
	if (!debug_state.pipeline_events_valid) {
		debug_state.pipeline_events_frame = state_provider.get_frame_state_view().frame_counter;
		debug_state.pipeline_events_valid = true;
	}
	GaussianSplatRenderer::PipelineEvent event;
	event.stage = "debug";
	event.message = p_message;
	event.route_uid = debug_state.route_uid;
	event.input_count = p_input_count;
	event.output_count = p_output_count;
	event.is_error = p_is_error;
	debug_state.pipeline_events.push_back(event);
}

static Error _save_texture_snapshot(RenderingDevice *p_device, const RID &p_texture, const String &p_path) {
	if (!p_device || !p_texture.is_valid()) {
		return ERR_INVALID_PARAMETER;
	}

	RenderingDevice::TextureFormat format = p_device->texture_get_format(p_texture);
	Image::Format image_format = Image::FORMAT_MAX;
	switch (format.format) {
		case RD::DATA_FORMAT_R8G8B8A8_UNORM:
		case RD::DATA_FORMAT_R8G8B8A8_SRGB:
			image_format = Image::FORMAT_RGBA8;
			break;
		case RD::DATA_FORMAT_R16G16B16A16_SFLOAT:
			image_format = Image::FORMAT_RGBAH;
			break;
		case RD::DATA_FORMAT_R32G32B32A32_SFLOAT:
			image_format = Image::FORMAT_RGBAF;
			break;
		default:
			return ERR_UNAVAILABLE;
	}

	Vector<uint8_t> data = gs_device_utils::safe_texture_get_data(p_device, p_texture, 0);
	if (data.is_empty()) {
		return ERR_CANT_ACQUIRE_RESOURCE;
	}

	Ref<Image> image = Image::create_from_data(format.width, format.height, false, image_format, data);
	if (!image.is_valid()) {
		return ERR_CANT_CREATE;
	}
	if (image_format != Image::FORMAT_RGBA8) {
		image->convert(Image::FORMAT_RGBA8);
	}

	return image->save_png(p_path);
}

static Dictionary _stage_io_to_dict(const GaussianSplatRenderer::StageIO &p_io) {
	Dictionary out;
	out["frame"] = static_cast<int64_t>(p_io.frame_id);
	out["input_count"] = static_cast<int64_t>(p_io.input_count);
	out["output_count"] = static_cast<int64_t>(p_io.output_count);
	out["input_buffer"] = p_io.input_buffer.is_valid() ? static_cast<int64_t>(p_io.input_buffer.get_id()) : int64_t(0);
	out["output_buffer"] = p_io.output_buffer.is_valid() ? static_cast<int64_t>(p_io.output_buffer.get_id()) : int64_t(0);
	out["validated"] = p_io.validated;
	out["validation_failed"] = p_io.validation_failed;
	out["validation_error"] = p_io.validation_error;
	return out;
}

static String _fallback_reason_to_string(GaussianSplatRenderer::RenderFallbackReason p_reason);

static Dictionary _pipeline_event_to_dict(const GaussianSplatRenderer::PipelineEvent &p_event) {
	Dictionary out;
	out["stage"] = p_event.stage;
	out["message"] = p_event.message;
	out["route_uid"] = p_event.route_uid;
	out["input_count"] = static_cast<int64_t>(p_event.input_count);
	out["output_count"] = static_cast<int64_t>(p_event.output_count);
	out["is_error"] = p_event.is_error;
	out["fallback_reason"] = _fallback_reason_to_string(p_event.fallback_reason);
	out["fallback_reason_code"] = static_cast<int64_t>(p_event.fallback_reason);
	return out;
}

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

static String _fallback_reason_to_string(GaussianSplatRenderer::RenderFallbackReason p_reason) {
	switch (p_reason) {
		case GaussianSplatRenderer::RenderFallbackReason::NONE:
			return "none";
		case GaussianSplatRenderer::RenderFallbackReason::DATA_UNAVAILABLE:
			return "data_unavailable";
		case GaussianSplatRenderer::RenderFallbackReason::STREAMING_DATA_UNAVAILABLE:
			return "streaming_data_unavailable";
		case GaussianSplatRenderer::RenderFallbackReason::GPU_CULLER_UNAVAILABLE:
			return "gpu_culler_unavailable";
		case GaussianSplatRenderer::RenderFallbackReason::NO_VISIBLE_SPLATS:
			return "no_visible_splats";
		case GaussianSplatRenderer::RenderFallbackReason::RENDERING_DEVICE_UNAVAILABLE:
			return "rendering_device_unavailable";
		case GaussianSplatRenderer::RenderFallbackReason::RASTER_REUSED_CACHED_RENDER:
			return "raster_reused_cached_render";
		case GaussianSplatRenderer::RenderFallbackReason::TILE_FALLBACK_FAILED:
			return "tile_fallback_failed";
		case GaussianSplatRenderer::RenderFallbackReason::OUTPUT_COMPOSITOR_UNAVAILABLE:
			return "output_compositor_unavailable";
	}
	return "unknown";
}

static Dictionary _stage_result_to_dict(const GaussianSplatRenderer::StageResult &p_result) {
	Dictionary out;
	out["status"] = _stage_status_to_string(p_result.status);
	out["is_error"] = p_result.is_error;
	out["reason"] = p_result.reason;
	out["fallback_reason"] = _fallback_reason_to_string(p_result.fallback_reason);
	return out;
}

static Dictionary _cull_output_to_dict(const GaussianSplatRenderer::CullStageOutput &p_output) {
	Dictionary out;
	out["has_visible"] = p_output.has_visible;
	out["visible_count"] = static_cast<int64_t>(p_output.visible_count);
	out["candidate_count"] = static_cast<int64_t>(p_output.candidate_count);
	out["time_ms"] = p_output.cull_time_ms;
	out["visible_domain"] = GaussianRenderState::index_domain_to_string(p_output.visible_domain);
	return out;
}

static Dictionary _sort_output_to_dict(const GaussianSplatRenderer::SortStageOutput &p_output) {
	Dictionary out;
	out["did_sort"] = p_output.did_sort;
	out["input_count"] = static_cast<int64_t>(p_output.input_count);
	out["sorted_count"] = static_cast<int64_t>(p_output.sorted_count);
	out["time_ms"] = p_output.sort_time_ms;
	out["input_domain"] = GaussianRenderState::index_domain_to_string(p_output.input_domain);
	out["output_domain"] = GaussianRenderState::index_domain_to_string(p_output.output_domain);
	return out;
}

static Dictionary _raster_output_to_dict(const GaussianSplatRenderer::RasterStageOutput &p_output) {
	Dictionary out;
	out["color"] = p_output.color.is_valid() ? static_cast<int64_t>(p_output.color.get_id()) : int64_t(0);
	out["depth"] = p_output.depth.is_valid() ? static_cast<int64_t>(p_output.depth.get_id()) : int64_t(0);
	out["internal_width"] = p_output.internal_size.x;
	out["internal_height"] = p_output.internal_size.y;
	out["reused_cached_render"] = p_output.reused_cached_render;
	out["render_time_ms"] = p_output.render_time_ms;
	out["raster_path"] = p_output.raster_path;
	out["sorted_splat_count"] = static_cast<int64_t>(p_output.sorted_splat_count);
	out["content_generation"] = static_cast<int64_t>(p_output.content_generation);
	out["shader_defines_hash"] = static_cast<int64_t>(p_output.shader_defines_hash);
	return out;
}

static Dictionary _splat_audit_to_dict(const GaussianSplatRenderer::SplatAuditSummary &p_summary) {
	Dictionary out;
	out["valid"] = p_summary.valid;
	out["sample_count"] = static_cast<int64_t>(p_summary.sample_count);
	out["projected_count"] = static_cast<int64_t>(p_summary.projected_count);
	out["in_viewport_count"] = static_cast<int64_t>(p_summary.in_viewport_count);
	out["iterated_count"] = static_cast<int64_t>(p_summary.iterated_count);
	out["contributed_count"] = static_cast<int64_t>(p_summary.contributed_count);
	out["alpha_skipped_count"] = static_cast<int64_t>(p_summary.alpha_skipped_count);
	out["missing_iterated_count"] = static_cast<int64_t>(p_summary.missing_iterated_count);
	out["missing_contrib_count"] = static_cast<int64_t>(p_summary.missing_contrib_count);
	if (p_summary.first_mismatch_flags != 0u) {
		Dictionary mismatch;
		mismatch["global_idx"] = static_cast<int64_t>(p_summary.first_mismatch_global_idx);
		mismatch["expected_x"] = static_cast<int64_t>(p_summary.first_mismatch_expected_x);
		mismatch["expected_y"] = static_cast<int64_t>(p_summary.first_mismatch_expected_y);
		mismatch["flags"] = static_cast<int64_t>(p_summary.first_mismatch_flags);
		out["first_mismatch"] = mismatch;
	}
	return out;
}

} // namespace

RenderDebugStateOrchestrator::RenderDebugStateOrchestrator(const Dependencies &p_dependencies) :
		renderer(p_dependencies.renderer),
		tile_renderer(p_dependencies.tile_renderer),
		debug_overlay_system(p_dependencies.debug_overlay_system),
		jacobian_debug(p_dependencies.jacobian_debug),
		runtime_ports(p_dependencies.runtime_ports) {
	ERR_FAIL_NULL(renderer);
	ERR_FAIL_NULL(tile_renderer);
	ERR_FAIL_NULL(debug_overlay_system);
	ERR_FAIL_NULL(jacobian_debug);
	ERR_FAIL_COND_MSG(!runtime_ports.dump_pipeline_trace_to_file,
			"RenderDebugStateOrchestrator requires a pipeline trace dump callback.");
	ERR_FAIL_COND_MSG(!runtime_ports.resolve_resource_owner,
			"RenderDebugStateOrchestrator requires a resource-owner callback.");

	const bool default_trace = _default_pipeline_trace_enabled();
	if (ProjectSettings *ps = ProjectSettings::get_singleton()) {
		debug_config.enable_all_debug = _get_bool_setting(ps,
				"rendering/gaussian_splatting/debug/enable_all_debug", false);
		debug_config.enable_pipeline_trace = _get_bool_setting(ps,
				"rendering/gaussian_splatting/debug/enable_pipeline_trace", default_trace);
		debug_config.enable_splat_audit = _get_bool_setting(ps,
				"rendering/gaussian_splatting/debug/enable_splat_audit", false);
		debug_config.enable_frame_logging = _get_bool_setting(ps,
				"rendering/gaussian_splatting/debug/enable_frame_logging", false);
		debug_config.enable_frame_logging_verbose = _get_bool_setting(ps,
				"rendering/gaussian_splatting/debug/enable_frame_logging_verbose", false);
		debug_config.frame_log_frequency = _get_int_setting(ps,
				"rendering/gaussian_splatting/debug/frame_log_frequency", debug_config.frame_log_frequency);
		debug_config.enable_sort_path_logs = _get_bool_setting(ps,
				"rendering/gaussian_splatting/debug/enable_sort_path_logs", false);
		debug_config.enable_tile_logs = _get_bool_setting(ps,
				"rendering/gaussian_splatting/debug/enable_tile_logs", false);
		debug_config.enable_tile_pipeline_logs = _get_bool_setting(ps,
				"rendering/gaussian_splatting/debug/enable_tile_pipeline_logs", false);
		debug_config.enable_tile_dispatch_logs = _get_bool_setting(ps,
				"rendering/gaussian_splatting/debug/enable_tile_dispatch_logs", false);
		debug_config.enable_gpu_counter_logs = _get_bool_setting(ps,
				"rendering/gaussian_splatting/debug/enable_gpu_counter_logs", false);
		debug_config.enable_binning_counters = _get_bool_setting(ps,
				"rendering/gaussian_splatting/debug/enable_binning_counters", false);
		debug_config.enable_cull_counters = _get_bool_setting(ps,
				"rendering/gaussian_splatting/debug/enable_cull_counters", false);
		debug_config.enable_cull_guardrails = _get_bool_setting(ps,
				"rendering/gaussian_splatting/debug/enable_cull_guardrails", false);
		debug_config.enable_autotune_logs = _get_bool_setting(ps,
				"rendering/gaussian_splatting/debug/enable_autotune_logs", false);
		debug_config.enable_data_logging = _get_bool_setting(ps,
				"rendering/gaussian_splatting/debug/enable_data_logging", false);
		debug_config.cull_guardrail_position_epsilon = _get_float_setting(ps,
				"rendering/gaussian_splatting/debug/cull_guardrail_position_epsilon",
				debug_config.cull_guardrail_position_epsilon);
		debug_config.cull_guardrail_rotation_epsilon = _get_float_setting(ps,
				"rendering/gaussian_splatting/debug/cull_guardrail_rotation_epsilon",
				debug_config.cull_guardrail_rotation_epsilon);
		debug_config.cull_guardrail_drop_ratio = _get_float_setting(ps,
				"rendering/gaussian_splatting/debug/cull_guardrail_drop_ratio",
				debug_config.cull_guardrail_drop_ratio);
		debug_config.cull_guardrail_min_visible = _get_int_setting(ps,
				"rendering/gaussian_splatting/debug/cull_guardrail_min_visible",
				debug_config.cull_guardrail_min_visible);
		const int default_samples = debug_config.splat_audit_sample_count;
		const int configured_samples = _get_int_setting(ps,
				"rendering/gaussian_splatting/debug/splat_audit_sample_count", default_samples);
		debug_config.splat_audit_sample_count = CLAMP(configured_samples, 1,
				static_cast<int>(TileRenderer::DEBUG_SPLAT_AUDIT_MAX_SAMPLES));
		if (debug_config.enable_all_debug) {
			debug_config.enable_pipeline_trace = true;
			debug_config.enable_splat_audit = true;
			debug_config.enable_frame_logging = true;
			debug_config.enable_frame_logging_verbose = true;
			debug_config.enable_sort_path_logs = true;
			debug_config.enable_tile_logs = true;
			debug_config.enable_tile_pipeline_logs = true;
			debug_config.enable_tile_dispatch_logs = true;
			debug_config.enable_gpu_counter_logs = true;
			debug_config.enable_binning_counters = true;
			debug_config.enable_cull_counters = true;
			debug_config.enable_cull_guardrails = true;
			debug_config.enable_autotune_logs = true;
			debug_config.enable_data_logging = true;
			debug_config.dump_gpu_counters = true;
			if (debug_config.frame_log_frequency <= 0) {
				debug_config.frame_log_frequency = 1;
			}
		}
	} else {
		debug_config.enable_all_debug = false;
		debug_config.enable_pipeline_trace = default_trace;
		debug_config.enable_splat_audit = false;
		debug_config.enable_frame_logging = false;
		debug_config.enable_frame_logging_verbose = false;
		debug_config.frame_log_frequency = debug_config.frame_log_frequency > 0 ? debug_config.frame_log_frequency : 300;
		debug_config.enable_sort_path_logs = false;
		debug_config.enable_tile_logs = false;
		debug_config.enable_tile_pipeline_logs = false;
		debug_config.enable_tile_dispatch_logs = false;
		debug_config.enable_gpu_counter_logs = false;
		debug_config.enable_binning_counters = false;
		debug_config.enable_cull_counters = false;
		debug_config.enable_cull_guardrails = false;
		debug_config.enable_autotune_logs = false;
		debug_config.enable_data_logging = false;
		debug_config.splat_audit_sample_count = CLAMP(debug_config.splat_audit_sample_count, 1,
				static_cast<int>(TileRenderer::DEBUG_SPLAT_AUDIT_MAX_SAMPLES));
	}

	if (debug_config.enable_frame_logging_verbose && !debug_config.enable_all_debug) {
		debug_config.enable_sort_path_logs = true;
		debug_config.enable_tile_logs = true;
		debug_config.enable_tile_pipeline_logs = true;
		debug_config.enable_tile_dispatch_logs = true;
		debug_config.enable_gpu_counter_logs = true;
		debug_config.enable_autotune_logs = true;
	}

	if (debug_config.enable_gpu_counter_logs) {
		debug_config.dump_gpu_counters = true;
	}

	debug_config.cull_guardrail_drop_ratio = CLAMP(debug_config.cull_guardrail_drop_ratio, 0.1f, 0.99f);
	debug_config.cull_guardrail_min_visible = MAX(1, debug_config.cull_guardrail_min_visible);
}

void RenderDebugStateOrchestrator::set_debug_preview_mode(GaussianSplatRenderer::DebugPreviewMode p_mode) {
	if (debug_state.preview_mode == p_mode) {
		return;
	}

	debug_state.preview_mode = p_mode;
}

Dictionary RenderDebugStateOrchestrator::get_binning_debug_counters() const {
	Dictionary out;
	if (!tile_renderer->is_valid()) {
		return out;
	}
	TileRenderer *tr = tile_renderer->ptr();
	TileRenderer::DebugCounterSnapshot counters = tr->get_debug_counters();
	out["total_processed"] = (int64_t)counters.total_processed;
	out["near_far_reject"] = (int64_t)counters.near_far_reject;
	out["view_distance_reject"] = (int64_t)counters.view_distance_reject;
	out["quaternion_reject"] = (int64_t)counters.quaternion_reject;
	out["scale_reject"] = (int64_t)counters.scale_reject;
	out["clip_w_reject"] = (int64_t)counters.clip_w_reject;
	out["clip_bounds_reject"] = (int64_t)counters.clip_bounds_reject;
	out["screen_nan_reject"] = (int64_t)counters.screen_nan_reject;
	out["focal_length_reject"] = (int64_t)counters.focal_length_reject;
	out["z_inverse_reject"] = (int64_t)counters.z_inverse_reject;
	out["covariance_nan_reject"] = (int64_t)counters.covariance_nan_reject;
	out["determinant_reject"] = (int64_t)counters.determinant_reject;
	out["radius_reject"] = (int64_t)counters.radius_reject;
	out["distance_cull_reject"] = (int64_t)counters.distance_cull_reject;
	out["viewport_bounds_reject"] = (int64_t)counters.viewport_bounds_reject;
	out["bbox_integrity_reject"] = (int64_t)counters.bbox_integrity_reject;
	out["tile_extent_reject"] = (int64_t)counters.tile_extent_reject;
	out["success_count"] = (int64_t)counters.success_count;
	out["extreme_conic_count"] = (int64_t)counters.extreme_conic_count;
	out["index_mismatch_count"] = (int64_t)counters.index_mismatch_count;
	// Diagnostic counters for radial stretching investigation
	out["depth_discrepancy_count"] = (int64_t)counters.depth_discrepancy_count;
	out["depth_discrepancy_sum_q8"] = (int64_t)counters.depth_discrepancy_sum_q8;
	out["high_aspect_ratio_count"] = (int64_t)counters.high_aspect_ratio_count;
	out["max_aspect_q8"] = (int64_t)counters.max_aspect_q8;
	// New diagnostic counters
	out["max_aspect_preclamp_q8"] = (int64_t)counters.max_aspect_preclamp_q8;
	out["j_col2_clamp_count"] = (int64_t)counters.j_col2_clamp_count;
	out["sh_cache_hits"] = (int64_t)counters.sh_cache_hits;
	out["sh_cache_updates"] = (int64_t)counters.sh_cache_updates;
	out["sh_cache_forced_updates"] = (int64_t)counters.sh_cache_forced_updates;
	// Subpixel culling diagnostics (Q8.8 fixed-point)
	out["tiny_splat_param_q8"] = (int64_t)counters.tiny_splat_param_q8;
	out["min_allowed_radius_q8"] = (int64_t)counters.min_allowed_radius_q8;
	out["min_radius_min_q8_inv"] = (int64_t)counters.min_radius_min_q8_inv;
	out["sh_unknown_encoding_count"] = (int64_t)counters.sh_unknown_encoding_count;
	out["color_nonfinite_count"] = (int64_t)counters.color_nonfinite_count;
	// Computed averages for easier debugging
	if (counters.depth_discrepancy_count > 0) {
		out["avg_depth_discrepancy"] = double(counters.depth_discrepancy_sum_q8) / 256.0 / double(counters.depth_discrepancy_count);
	} else {
		out["avg_depth_discrepancy"] = 0.0;
	}
	out["max_aspect_ratio"] = double(counters.max_aspect_q8) / 256.0;
	out["max_aspect_preclamp"] = double(counters.max_aspect_preclamp_q8) / 256.0;
	out["tiny_splat_param_px"] = double(counters.tiny_splat_param_q8) / 256.0;
	out["min_allowed_radius_px"] = double(counters.min_allowed_radius_q8) / 256.0;
	if (counters.min_radius_min_q8_inv != 0u) {
		const uint32_t min_radius_q8 = 0xFFFFFFFFu - counters.min_radius_min_q8_inv;
		out["min_radius_min_px"] = double(min_radius_q8) / 256.0;
	} else {
		out["min_radius_min_px"] = -1.0;
	}
	const uint32_t sh_cache_total = counters.sh_cache_hits + counters.sh_cache_updates;
	out["sh_cache_hit_rate"] = sh_cache_total > 0
			? (double(counters.sh_cache_hits) / double(sh_cache_total))
			: 0.0;

	TileRenderer::OverflowStatsSnapshot overflow = tr->get_overflow_stats();
	out["overflow_tile_count"] = (int64_t)overflow.overflow_tile_count;
	out["overflow_splats_clamped"] = (int64_t)overflow.overflow_splats_clamped;
	out["overflow_splats_aggregated"] = (int64_t)overflow.overflow_splats_aggregated;
	out["raster_sample_count"] = (int64_t)overflow.raster_sample_count;
	out["raster_splats_iterated"] = (int64_t)overflow.raster_splats_iterated;
	out["raster_splats_contributed"] = (int64_t)overflow.raster_splats_contributed;
	out["raster_reject_sorted_idx_oob"] = (int64_t)overflow.raster_reject_sorted_idx_oob;
	out["raster_reject_gaussian_idx_oob"] = (int64_t)overflow.raster_reject_gaussian_idx_oob;
	out["raster_reject_base_opacity"] = (int64_t)overflow.raster_reject_base_opacity;
	out["raster_reject_nan_inf"] = (int64_t)overflow.raster_reject_nan_inf;
	out["raster_reject_weight"] = (int64_t)overflow.raster_reject_weight;
	out["raster_reject_alpha"] = (int64_t)overflow.raster_reject_alpha;
	out["raster_break_remaining_alpha"] = (int64_t)overflow.raster_break_remaining_alpha;
	out["raster_break_final_alpha"] = (int64_t)overflow.raster_break_final_alpha;
	out["raster_has_depth"] = (int64_t)overflow.raster_has_depth;
	out["raster_alpha_sum_q10"] = (int64_t)overflow.raster_alpha_sum_q10;
	double raster_avg_alpha = 0.0;
	if (overflow.raster_sample_count > 0) {
		raster_avg_alpha = double(overflow.raster_alpha_sum_q10) / (double(overflow.raster_sample_count) * 1024.0);
	}
	out["raster_avg_alpha"] = raster_avg_alpha;

	// Opt-in 32-bit sort-key telemetry (C4a, "no silent degradation"):
	// config-resolution engage flag + runtime execution counter.
	out["sort_key_32bit_engaged"] = tr->is_sort_key_32bit_engaged();
	out["total_32bit_sorts"] = (int64_t)tr->get_sorter_metrics().total_32bit_sorts;

	// Unsorted global-composite telemetry (#586, "no silent degradation"): persistent count
	// of frames rasterized in UNSORTED order — sorter unavailable, sync sort dispatch
	// failed, or async sort not submitted — across both CPU-counted and GPU-driven/indirect
	// work. Non-zero => INCORRECT alpha compositing was presented on that many frames.
	// The reason code is the last GaussianSplatting::UnsortedCompositeReason (0 == NONE).
	out["unsorted_composite_frames"] = (int64_t)tr->get_unsorted_composite_frames();
	out["unsorted_composite_last_reason"] = (int64_t)tr->get_unsorted_composite_last_reason();
	// #586 FIX: frames the global-composite path REFUSED to publish (nothing presented)
	// rather than composite translucent splats unsorted. Partition with the pair above:
	// a degraded frame is counted in exactly one of them.
	out["global_composite_rejected_frames"] = (int64_t)tr->get_global_composite_rejected_frames();
	out["global_composite_last_reject_reason"] = (int64_t)tr->get_global_composite_last_reject_reason();
	// #586 PR 2: the tile sorter's retry state (shared GPU-003 policy). A non-zero
	// failure count with a rising rejected-frames counter is "retrying on backoff";
	// recoveries counts episodes that ended with a SORTED FRAME PUBLISHED by the
	// renderer's own retry -- not merely a sorter or buffers rebuilt.
	out["global_sort_sorter_init_failures"] = (int64_t)tr->get_global_sort_sorter_init_failure_count();
	out["global_sort_sorter_recoveries"] = (int64_t)tr->get_global_sort_sorter_recoveries();
	// #586 PR 3: a pending grow that keeps failing while the working sorter renders at
	// its old budget (frames publish, overflow-drop telemetry counts the clamped
	// records), and how many such episodes ended with the grow succeeding.
	out["global_sort_sorter_grow_failures"] = (int64_t)tr->get_global_sort_sorter_grow_failure_count();
	out["global_sort_sorter_grow_recoveries"] = (int64_t)tr->get_global_sort_sorter_grow_recoveries();

	// Overflow-drop telemetry (C4b, "no silent degradation"). Channel A: overlap-record drops
	// in the tile-binning EMIT pass, surfaced via the always-on resident-signal readback.
	// Channel B: instance-count clamp overflow in the GPU sorting pipeline.
	out["overflow_drop_events"] = (int64_t)tr->get_overflow_drop_events();
	// #1137: the per-tile raster cap channel of the same resident signal.
	out["raster_tile_cap_drop_events"] = (int64_t)tr->get_raster_tile_cap_drop_events();
	int64_t instance_count_overflow_events = 0;
	if (renderer) {
		const Ref<GPUSortingPipeline> &sorting_pipeline = renderer->get_subsystem_state().sorting_pipeline;
		if (sorting_pipeline.is_valid()) {
			instance_count_overflow_events = (int64_t)sorting_pipeline->get_instance_count_overflow_events();
		}
	}
	out["instance_count_overflow_events"] = instance_count_overflow_events;

	return out;
}

void RenderDebugStateOrchestrator::store_stage_metrics(const GaussianSplatRenderer::StageMetrics &p_metrics) {
	debug_state.last_stage_metrics = p_metrics;
	debug_state.last_stage_metrics_valid = true;
}

void RenderDebugStateOrchestrator::clear_stage_metrics() {
	debug_state.last_stage_metrics = GaussianSplatRenderer::StageMetrics();
	debug_state.last_stage_metrics_valid = false;
}

void RenderDebugStateOrchestrator::update_frame_times(float p_render_ms, float p_sort_ms) {
	debug_state.last_render_time_ms = p_render_ms;
	debug_state.last_sort_time_ms = p_sort_ms;
}

bool RenderDebugStateOrchestrator::_check_cull_guardrails(uint64_t p_frame_id, uint32_t p_visible_count, String &r_message) {
	if (!debug_config.enable_cull_guardrails || !renderer) {
		return false;
	}
	GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
	const GaussianSplatRenderer::IFrameStateView &state_view = state_provider;

	const float pos_step = debug_config.cull_guardrail_position_epsilon;
	const float rot_step = debug_config.cull_guardrail_rotation_epsilon;
	uint64_t pose_key = _hash_camera_pose(renderer->get_camera_transform(), pos_step, rot_step);
	if (pose_key == 0) {
		return false;
	}

	uint32_t static_visible = 0;
	uint32_t static_total = 0;
	uint32_t gpu_visible = 0;
	uint32_t cpu_visible = 0;
	GPUCuller *gpu_culler = state_view.get_gpu_culler();
	if (gpu_culler) {
		const auto &cull_state = gpu_culler->get_state();
		static_visible = static_cast<uint32_t>(cull_state.visible_static_chunk_indices.size());
		static_total = static_cast<uint32_t>(cull_state.static_chunks.size());
		gpu_visible = cull_state.gpu_visible_indices_count;
		cpu_visible = static_cast<uint32_t>(cull_state.culled_indices.size());
	}

	bool streaming_active = false;
	uint32_t streaming_visible = 0;
	const auto &streaming_state = state_view.get_streaming_state();
	if (streaming_state.current_streaming_system.is_valid()) {
		streaming_active = true;
		streaming_visible = streaming_state.current_streaming_system->get_visible_count();
	}

	CullGuardrailSample *match = nullptr;
	for (CullGuardrailSample &sample : cull_guardrail_samples) {
		if (sample.valid && sample.key == pose_key) {
			match = &sample;
			break;
		}
	}

	bool triggered = false;
	const uint32_t min_visible = static_cast<uint32_t>(debug_config.cull_guardrail_min_visible);
	if (match && match->visible_count >= min_visible) {
		float ratio = match->visible_count > 0
				? float(p_visible_count) / float(match->visible_count)
				: 1.0f;
		if (ratio < debug_config.cull_guardrail_drop_ratio) {
			triggered = true;
			r_message = vformat(" cull_guardrail_drop=%u->%u ratio=%.3f static_chunks=%u/%u->%u/%u stream_visible=%u->%u gpu_visible=%u->%u cpu_visible=%u->%u",
					match->visible_count, p_visible_count, ratio,
					match->static_visible_chunks, match->static_chunk_total,
					static_visible, static_total,
					match->streaming_visible, streaming_visible,
					match->gpu_visible, gpu_visible,
					match->cpu_visible, cpu_visible);
		}
	}

	CullGuardrailSample &slot = match ? *match : cull_guardrail_samples[cull_guardrail_cursor++ % kCullGuardrailSamples];
	slot.valid = true;
	slot.key = pose_key;
	slot.visible_count = p_visible_count;
	slot.static_visible_chunks = static_visible;
	slot.static_chunk_total = static_total;
	slot.streaming_visible = streaming_visible;
	slot.streaming_active = streaming_active;
	slot.gpu_visible = gpu_visible;
	slot.cpu_visible = cpu_visible;
	slot.frame_id = static_cast<uint32_t>(p_frame_id);

	return triggered;
}

void RenderDebugStateOrchestrator::reset_debug_overlay_metrics(float p_sort_ms) {
	debug_state.last_render_time_ms = 0.0f;
	debug_state.last_sort_time_ms = p_sort_ms;
	debug_state.tile_density_cache.clear();
	debug_state.tile_density_width = 0;
	debug_state.tile_density_height = 0;
	debug_state.tile_density_peak = 0;
	debug_state.tile_density_average = 0.0f;
	debug_state.last_tile_assignment_ms = 0.0f;
	debug_state.last_tile_rasterization_ms = 0.0f;
	clear_overlay_dirty_flags();
}

void RenderDebugStateOrchestrator::update_raster_metrics(const RasterPerformance &p_perf, const RasterStats &p_stats) {
	GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
	const GaussianSplatRenderer::IFrameStateView &state_view = state_provider;
	debug_state.last_tile_assignment_ms = p_perf.tile_assignment_ms;
	debug_state.last_tile_rasterization_ms = p_perf.rasterization_ms;
	debug_state.tile_density_peak = p_stats.max_splats_in_tile;
	debug_state.tile_density_average = p_stats.average_splats_per_tile;

	uint64_t frame_id = state_view.get_frame_state_view().frame_counter;
	uint32_t visible_count = state_view.get_frame_state_view().visible_splat_count.load(std::memory_order_acquire);
	const bool trace_enabled = debug_config.enable_pipeline_trace;
	const bool audit_enabled = debug_config.enable_splat_audit;
	if (!trace_enabled && !audit_enabled) {
		last_visible_count = visible_count;
		has_prev_visible = true;
		has_prev_contrib = false;
		debug_state.splat_audit.valid = false;
		return;
	}

	uint32_t contrib_count = 0;
	uint32_t idx_mismatch = 0;
	bool has_overflow_stats = false;
	GaussianSplatRenderer::SplatAuditSummary audit_summary;
	audit_summary.valid = false;
	if (tile_renderer && tile_renderer->is_valid()) {
		TileRenderer *tr = tile_renderer->ptr();
		const TileRenderer::DebugCounterSnapshot counters = tr->get_debug_counters();
		idx_mismatch = counters.index_mismatch_count;
		const TileRenderer::OverflowStatsSnapshot overflow = tr->get_overflow_stats();
		contrib_count = overflow.raster_splats_contributed;
		has_overflow_stats = overflow.raster_sample_count > 0 ||
				overflow.raster_has_depth > 0 ||
				overflow.raster_splats_contributed > 0;
		if (audit_enabled) {
			const TileRenderer::SplatAuditSnapshot audit = tr->get_splat_audit_snapshot();
			if (audit.valid) {
				audit_summary.valid = true;
				audit_summary.sample_count = audit.sample_count;
				audit_summary.projected_count = audit.projected_count;
				audit_summary.in_viewport_count = audit.in_viewport_count;
				audit_summary.iterated_count = audit.iterated_count;
				audit_summary.contributed_count = audit.contributed_count;
				audit_summary.alpha_skipped_count = audit.alpha_skipped_count;
				audit_summary.missing_iterated_count = audit.missing_iterated_count;
				audit_summary.missing_contrib_count = audit.missing_contrib_count;
				audit_summary.first_mismatch_global_idx = audit.first_mismatch_global_idx;
				audit_summary.first_mismatch_expected_x = audit.first_mismatch_expected_x;
				audit_summary.first_mismatch_expected_y = audit.first_mismatch_expected_y;
				audit_summary.first_mismatch_flags = audit.first_mismatch_flags;
			}
		}
	}
	debug_state.splat_audit = audit_summary;

	const bool visible_drop = has_prev_visible &&
			_is_drop(last_visible_count, visible_count, kAnomalyDropMinCount, kAnomalyDropDivisor);
	const bool contrib_drop = has_prev_contrib && has_overflow_stats &&
			_is_drop(last_contrib_count, contrib_count, kAnomalyDropMinCount, kAnomalyDropDivisor);
	const bool audit_missing_iterated = audit_summary.valid && audit_summary.missing_iterated_count > 0;
	const bool audit_missing_contrib = audit_summary.valid && audit_summary.missing_contrib_count > 0;
	String guardrail_message;
	const bool cull_guardrail_drop = _check_cull_guardrails(frame_id, visible_count, guardrail_message);
	const bool anomaly_detected = (idx_mismatch > 0 || visible_drop || contrib_drop ||
			audit_missing_iterated || audit_missing_contrib || cull_guardrail_drop);

	if (anomaly_detected) {
		String message = "anomaly";
		message += " idx_mismatch=" + String::num_uint64(idx_mismatch);
		if (visible_drop) {
			message += " visible_drop=" + String::num_uint64(last_visible_count) + "->" + String::num_uint64(visible_count);
		}
		if (contrib_drop) {
			message += " contrib_drop=" + String::num_uint64(last_contrib_count) + "->" + String::num_uint64(contrib_count);
		}
		if (audit_missing_iterated) {
			message += " audit_missing_iterated=" + String::num_uint64(audit_summary.missing_iterated_count);
		}
		if (audit_missing_contrib) {
			message += " audit_missing_contrib=" + String::num_uint64(audit_summary.missing_contrib_count);
		}
		if (cull_guardrail_drop) {
			message += guardrail_message;
		}
		if (audit_summary.valid && audit_summary.first_mismatch_flags != 0u) {
			message += " audit_first_idx=" + String::num_uint64(audit_summary.first_mismatch_global_idx);
			message += " audit_first_px=" + String::num_uint64(audit_summary.first_mismatch_expected_x) + "," +
					String::num_uint64(audit_summary.first_mismatch_expected_y);
		}
		_record_debug_pipeline_event(renderer, trace_enabled, message, last_visible_count, visible_count, true);

		const bool dump_ready = !has_anomaly_dump_frame ||
				frame_id >= last_anomaly_dump_frame + kAnomalyDumpCooldownFrames;
		// Artifact writes are opt-in to keep the runtime render path side-effect free by default.
		const bool artifact_writes_enabled = debug_config.enable_data_logging || debug_config.enable_all_debug;
		if (dump_ready && artifact_writes_enabled) {
			const String trace_path = "user://gs_pipeline_trace_" + String::num_uint64(frame_id) + ".json";
			(renderer->*runtime_ports.dump_pipeline_trace_to_file)(trace_path);

			OutputCompositor *output_compositor = state_view.get_output_compositor();
			if (output_compositor) {
				RID final_texture = output_compositor->get_final_render_texture();
				if (final_texture.is_valid()) {
					RenderingDevice *device = (renderer->*runtime_ports.resolve_resource_owner)(
							final_texture, state_view.get_rendering_device());
					const String image_path = "user://gs_anomaly_frame_" + String::num_uint64(frame_id) + ".png";
					_save_texture_snapshot(device, final_texture, image_path);
				}
			}

			has_anomaly_dump_frame = true;
			last_anomaly_dump_frame = frame_id;
		}
	}

	last_visible_count = visible_count;
	has_prev_visible = true;
	if (has_overflow_stats) {
		last_contrib_count = contrib_count;
		has_prev_contrib = true;
	} else {
		has_prev_contrib = false;
	}
}

void RenderDebugStateOrchestrator::clear_overlay_dirty_flags() {
	debug_state.overlay_dirty = false;
	debug_state.hud_dirty = false;
}

void RenderDebugStateOrchestrator::apply_debug_options_to_render_params(TileRenderer::RenderParams &r_params) const {
	// Phase 8: Centralized debug options setup for render params
	// Used by _render_tile_fallback
	if (tile_renderer->is_valid()) {
		tile_renderer->ptr()->set_debug_binning_counters_enabled(debug_config.enable_binning_counters);
	}
	const bool depth_visualization = (debug_state.preview_mode == GaussianSplatRenderer::DEBUG_PREVIEW_DEPTH);
	if (debug_overlay_system->is_valid()) {
		DebugOverlaySystem *overlay = debug_overlay_system->ptr();
		const DebugOverlayQueryView overlay_view = overlay->build_query_view(renderer);
		const DebugOverlayOptions overlay_options = overlay_view.get_options();
		r_params.debug_show_tile_bounds = overlay_options.show_tile_bounds;
		r_params.debug_show_splat_coverage = overlay_options.show_splat_coverage;
		r_params.debug_show_overflow_tiles = overlay_options.show_overflow_tiles;
		r_params.debug_show_projection_issues = overlay_options.show_projection_issues;
		r_params.debug_show_white_albedo = overlay_options.show_white_albedo;
		r_params.debug_show_hlod_level_tint = overlay_options.show_hlod_level_tint;
		r_params.debug_show_shadow_opacity = overlay_options.show_shadow_opacity;
		r_params.debug_show_tile_grid = overlay_options.show_tile_grid;
		r_params.debug_show_density_heatmap = overlay_options.show_density_heatmap;
		r_params.debug_show_performance_hud = overlay_options.show_performance_hud;
		r_params.debug_show_depth_visualization = depth_visualization;
		r_params.debug_overlay_opacity = overlay_options.overlay_opacity;
		r_params.debug_dump_gpu_counters = overlay_options.dump_gpu_counters || debug_config.enable_gpu_counter_logs;
		r_params.debug_enable_tile_logs = debug_config.enable_tile_logs;
		r_params.debug_enable_tile_pipeline_logs = debug_config.enable_tile_pipeline_logs;
		r_params.debug_enable_tile_dispatch_logs = debug_config.enable_tile_dispatch_logs;
		r_params.debug_enable_gpu_counter_logs = debug_config.enable_gpu_counter_logs;
		r_params.debug_frame_log_frequency = debug_config.frame_log_frequency;
		r_params.debug_enable_splat_audit = debug_config.enable_splat_audit;
		r_params.debug_splat_audit_sample_count = debug_config.splat_audit_sample_count;
		r_params.perf_capture_force_runtime_statistics = debug_config.perf_capture_force_runtime_statistics;
		r_params.perf_capture_raster_shader_counters = debug_config.perf_capture_raster_shader_counters;
	} else {
		r_params.debug_show_tile_bounds = debug_state.show_tile_bounds;
		r_params.debug_show_splat_coverage = debug_state.show_splat_coverage;
		r_params.debug_show_overflow_tiles = debug_state.show_overflow_tiles;
		r_params.debug_show_projection_issues = debug_state.show_projection_issues;
		r_params.debug_show_white_albedo = debug_state.show_white_albedo;
		r_params.debug_show_hlod_level_tint = debug_state.show_hlod_level_tint;
		r_params.debug_show_shadow_opacity = debug_state.show_shadow_opacity;
		r_params.debug_show_tile_grid = debug_state.show_tile_grid;
		r_params.debug_show_density_heatmap = debug_state.show_density_heatmap;
		r_params.debug_show_performance_hud = debug_state.show_performance_hud;
		r_params.debug_show_depth_visualization = depth_visualization;
		r_params.debug_overlay_opacity = debug_config.overlay_opacity;
		r_params.debug_dump_gpu_counters = debug_config.dump_gpu_counters || debug_config.enable_gpu_counter_logs;
		r_params.debug_enable_tile_logs = debug_config.enable_tile_logs;
		r_params.debug_enable_tile_pipeline_logs = debug_config.enable_tile_pipeline_logs;
		r_params.debug_enable_tile_dispatch_logs = debug_config.enable_tile_dispatch_logs;
		r_params.debug_enable_gpu_counter_logs = debug_config.enable_gpu_counter_logs;
		r_params.debug_frame_log_frequency = debug_config.frame_log_frequency;
		r_params.debug_enable_splat_audit = debug_config.enable_splat_audit;
		r_params.debug_splat_audit_sample_count = debug_config.splat_audit_sample_count;
		r_params.perf_capture_force_runtime_statistics = debug_config.perf_capture_force_runtime_statistics;
		r_params.perf_capture_raster_shader_counters = debug_config.perf_capture_raster_shader_counters;
	}

	if (debug_config.compute_raster_policy_override != GaussianSplatting::ComputeRasterPolicy::Default) {
		r_params.compute_raster_policy = debug_config.compute_raster_policy_override;
	}
}

int RenderDebugStateOrchestrator::get_overflow_tile_count() const {
	if (!tile_renderer || !tile_renderer->is_valid()) {
		return 0;
	}
	return tile_renderer->ptr()->get_overflow_tile_count();
}

int RenderDebugStateOrchestrator::get_clamped_records() const {
	if (!tile_renderer || !tile_renderer->is_valid()) {
		return 0;
	}
	return tile_renderer->ptr()->get_clamped_records();
}

int RenderDebugStateOrchestrator::get_aggregated_count() const {
	if (!tile_renderer || !tile_renderer->is_valid()) {
		return 0;
	}
	return tile_renderer->ptr()->get_aggregated_count();
}

Dictionary RenderDebugStateOrchestrator::get_overflow_stats() const {
	Dictionary out;
	if (!tile_renderer || !tile_renderer->is_valid()) {
		return out;
	}

	const TileRenderer::OverflowStatsSnapshot overflow = tile_renderer->ptr()->get_overflow_stats();
	out["overflow_tile_count"] = static_cast<int64_t>(overflow.overflow_tile_count);
	out["clamped_records"] = static_cast<int64_t>(overflow.overflow_splats_clamped);
	out["aggregated_records"] = static_cast<int64_t>(overflow.overflow_splats_aggregated);
	out["raster_sample_count"] = static_cast<int64_t>(overflow.raster_sample_count);
	out["raster_splats_iterated"] = static_cast<int64_t>(overflow.raster_splats_iterated);
	out["raster_splats_contributed"] = static_cast<int64_t>(overflow.raster_splats_contributed);
	// #1137: production (always-on) drop telemetry, independent of the debug-gated readback
	// above, for the most recently sampled frame: sampled_dropped_records counts records dropped
	// on every channel; sampled_raster_truncated_tiles counts only tiles the rasterizer truncated
	// (raster cap, or the whole range beyond the overlap budget), not tiles that lost records in
	// binning (see TileDiagnosticsState). raster_tile_cap_drop_events counts read-intervals in
	// which the per-tile raster cap truncated a tile; raster_tile_cap is the cap in force.
	const TileRenderer *tr = tile_renderer->ptr();
	out["sampled_dropped_records"] = static_cast<int64_t>(tr->get_sampled_dropped_records());
	out["sampled_raster_truncated_tiles"] = static_cast<int64_t>(tr->get_sampled_raster_truncated_tiles());
	out["sampled_drop_frame_serial"] = static_cast<int64_t>(tr->get_sampled_drop_frame_serial());
	out["overflow_drop_events"] = static_cast<int64_t>(tr->get_overflow_drop_events());
	out["raster_tile_cap_drop_events"] = static_cast<int64_t>(tr->get_raster_tile_cap_drop_events());
	out["raster_tile_cap"] = static_cast<int64_t>(tr->get_raster_tile_cap());
	append_drop_telemetry(out);
	return out;
}

void RenderDebugStateOrchestrator::append_drop_telemetry(Dictionary &r_stats) const {
	if (!tile_renderer || !tile_renderer->is_valid()) {
		return;
	}
	// #1393: cumulative, per renderer, from the always-on drop-signal readback. Event counts are
	// read-intervals with at least one drop (binning_drop_events splits into the tile-range and
	// budget sites; raster_tile_cap_drop_events is the raster cap). The sampled_*_total sums cover
	// the sampled frames only. drop_signal_samples counts completed readbacks: a consumer may read a
	// zero drop count as evidence only over a window in which it advanced.
	const TileRenderer *tr = tile_renderer->ptr();
	r_stats["drop_signal_samples"] = static_cast<int64_t>(tr->get_drop_signal_samples());
	r_stats["overlap_sync_cut_count"] = static_cast<int64_t>(tr->get_overlap_sync_cut_count());
	r_stats["overlap_sync_cut_last_frame"] = static_cast<int64_t>(tr->get_overlap_sync_cut_last_frame());
	r_stats["overlap_sync_cut_readback_cpu_wall_ms"] = tr->get_overlap_sync_cut_readback_cpu_wall_ms();
	r_stats["overlap_sync_cut_transform"] = tr->get_overlap_sync_cut_transform();
	r_stats["overflow_drop_events"] = static_cast<int64_t>(tr->get_overflow_drop_events());
	r_stats["binning_drop_events"] = static_cast<int64_t>(tr->get_binning_drop_events());
	r_stats["binning_tile_range_drop_events"] = static_cast<int64_t>(tr->get_binning_tile_range_drop_events());
	r_stats["binning_budget_drop_events"] = static_cast<int64_t>(tr->get_binning_budget_drop_events());
	r_stats["raster_tile_cap_drop_events"] = static_cast<int64_t>(tr->get_raster_tile_cap_drop_events());
	r_stats["sampled_dropped_records_total"] = static_cast<int64_t>(tr->get_sampled_dropped_records_total());
	r_stats["sampled_overlap_records_total"] = static_cast<int64_t>(tr->get_sampled_overlap_records_total());
	r_stats["sampled_overlap_splats_total"] = static_cast<int64_t>(tr->get_sampled_overlap_splats_total());
	// #1457/#1461: the sampled frames that lost records (per-tile record maximum, its tile, the
	// record allocation). Values that were not measured are the string "not_measured", never 0.
	tr->append_drop_frame_telemetry(r_stats);
}

void RenderDebugStateOrchestrator::append_sort_order_telemetry(Dictionary &r_stats, const GPUSortingPipeline *p_pipeline) const {
	const String not_measured = "not_measured";
	GaussianSplatting::SortStageReport overlap_report;
	const TileRenderer *tr = (tile_renderer && tile_renderer->is_valid()) ? tile_renderer->ptr() : nullptr;
	if (tr) {
		overlap_report = tr->get_overlap_sort_report();
		uint64_t sample_frame = 0;
		const GaussianSplatting::TileOrderStatsGPU order = tr->get_tile_order_stats_sample(&sample_frame);
		const bool sampled = sample_frame != 0u;
		r_stats["tile_order_stats_sample_frame"] = static_cast<int64_t>(sample_frame);
		r_stats["tile_order_key_overflow"] = sampled ? Variant(static_cast<int64_t>(order.key_overflow)) : Variant(not_measured);
		r_stats["tile_order_longest_run"] = sampled ? Variant(static_cast<int64_t>(order.longest_run)) : Variant(not_measured);
		r_stats["tile_order_runs_resolved"] = sampled ? Variant(static_cast<int64_t>(order.runs_resolved)) : Variant(not_measured);
		r_stats["tile_order_runs_reordered"] = sampled ? Variant(static_cast<int64_t>(order.runs_reordered)) : Variant(not_measured);
		r_stats["tile_order_sort_equal_key_adjacent_pairs"] = sampled ? Variant(static_cast<int64_t>(order.equal_key_pairs)) : Variant(not_measured);
		r_stats["tile_order_equal_depth_adjacent_pairs"] = sampled ? Variant(static_cast<int64_t>(order.equal_depth_pairs)) : Variant(not_measured);
		r_stats["tile_order_passes"] = sampled ? Variant(static_cast<int64_t>(order.passes)) : Variant(not_measured);
		r_stats["tile_order_pass_missing_frames"] = static_cast<int64_t>(tr->get_tile_order_pass_missing_frames());
		r_stats["overlap_sort_stability"] = String(GaussianSplatting::sort_stability_state_name(overlap_report.state));
		r_stats["overlap_sort_algorithm_ran"] = overlap_report.algorithm;
		r_stats["overlap_sort_runs"] = static_cast<int64_t>(overlap_report.sorts);
		r_stats["overlap_sort_not_stable_runs"] = static_cast<int64_t>(overlap_report.not_stable_sorts);
	}
	GaussianSplatting::SortStageReport depth_report;
	if (p_pipeline) {
		depth_report = p_pipeline->get_depth_sort_report();
		uint64_t samples = 0;
		const GaussianSplatting::DepthSortOrderStatsGPU audit = p_pipeline->get_depth_order_audit_sample(&samples);
		const bool sampled = samples != 0u;
		const bool omitted = depth_report.state == GaussianSplatting::SortStabilityState::OMITTED;
		const String audit_absent = omitted ? "omitted" : not_measured;
		r_stats["depth_sort_stability"] = String(GaussianSplatting::sort_stability_state_name(depth_report.state));
		r_stats["depth_sort_algorithm_ran"] = depth_report.algorithm;
		r_stats["depth_sort_runs"] = static_cast<int64_t>(depth_report.sorts);
		r_stats["depth_sort_omitted_frames"] = static_cast<int64_t>(depth_report.omissions);
		r_stats["depth_sort_not_stable_runs"] = static_cast<int64_t>(depth_report.not_stable_sorts);
		r_stats["depth_sort_order_audit_samples"] = static_cast<int64_t>(samples);
		r_stats["depth_sort_equal_key_pairs"] = sampled && !omitted ? Variant(static_cast<int64_t>(audit.equal_key_pairs)) : Variant(audit_absent);
		r_stats["depth_sort_order_audit_passes"] = sampled && !omitted ? Variant(static_cast<int64_t>(audit.passes)) : Variant(audit_absent);
		r_stats["depth_sort_order_audit_missing_sorts"] = static_cast<int64_t>(p_pipeline->get_depth_order_audit_missing_sorts());
	}
	// The refusing contract (ADR §9.3): placements do not exist yet, so nothing is withheld and the base
	// world draws as before; an unstable stage is still reported.
	const GaussianSplatting::SortOrderContractVerdict verdict = GaussianSplatting::evaluate_sort_order_contract(
			depth_report, overlap_report, GaussianSplatting::kPlacementsInCutBeforeInstancing);
	r_stats["sort_order_contract"] = String(GaussianSplatting::sort_stability_state_name(verdict.state));
	r_stats["instanced_sort_not_stable"] = verdict.instanced_sort_not_stable;
	r_stats["withheld_order_contract"] = static_cast<int64_t>(verdict.withheld_order_contract);
}

Dictionary RenderDebugStateOrchestrator::get_pipeline_trace_snapshot() const {
	GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
	const GaussianSplatRenderer::IFrameStateView &state_view = state_provider;
	const GaussianSplatRenderer::DebugState &debug_state = get_state();
	const GaussianSplatRenderer::DebugConfig &debug_config = get_config();

	Dictionary snapshot;
	const uint64_t frame_id = debug_state.pipeline_events_valid
			? debug_state.pipeline_events_frame
			: state_view.get_frame_state_view().frame_counter;
	const bool trace_fresh = debug_state.pipeline_events_valid;
	String route_uid = debug_state.route_uid;
	if (trace_fresh && RenderRouteUID::is_route_uid_missing(route_uid) && !debug_state.pipeline_events.is_empty()) {
		for (int i = debug_state.pipeline_events.size() - 1; i >= 0; --i) {
			const String &event_uid = debug_state.pipeline_events[i].route_uid;
			if (!RenderRouteUID::is_route_uid_missing(event_uid)) {
				route_uid = event_uid;
				break;
			}
		}
	}
	route_uid = _normalize_route_uid_for_snapshot(route_uid);
	snapshot["frame"] = static_cast<int64_t>(frame_id);
	snapshot["dump_frame"] = static_cast<int64_t>(state_view.get_frame_state_view().frame_counter);
	snapshot["trace_enabled"] = debug_config.enable_pipeline_trace;
	snapshot["events_valid"] = debug_state.pipeline_events_valid;
	snapshot["trace_fresh"] = trace_fresh;
	snapshot["trace_generation"] = static_cast<int64_t>(debug_state.pipeline_trace_generation);
	snapshot["route_uid"] = route_uid;
	snapshot["sort_route_uid"] = _normalize_sort_route_uid_for_snapshot(debug_state.sort_route_uid);

	Array events;
	if (trace_fresh) {
		const int event_count = debug_state.pipeline_events.size();
		events.resize(event_count);
		for (int i = 0; i < event_count; i++) {
			events[i] = _pipeline_event_to_dict(debug_state.pipeline_events[i]);
		}
	}
	snapshot["events"] = events;

	snapshot["stage_metrics_valid"] = debug_state.last_stage_metrics_valid;
	if (debug_state.last_stage_metrics_valid) {
		Dictionary stage_results;
		stage_results["cull"] = _stage_result_to_dict(debug_state.last_stage_metrics.cull_result);
		stage_results["sort"] = _stage_result_to_dict(debug_state.last_stage_metrics.sort_result);
		stage_results["raster"] = _stage_result_to_dict(debug_state.last_stage_metrics.raster_result);
		stage_results["composite"] = _stage_result_to_dict(debug_state.last_stage_metrics.composite_result);
		snapshot["stage_results"] = stage_results;

		Dictionary stage_metrics;
		stage_metrics["cull"] = _cull_output_to_dict(debug_state.last_stage_metrics.cull);
		stage_metrics["sort"] = _sort_output_to_dict(debug_state.last_stage_metrics.sort);
		stage_metrics["raster"] = _raster_output_to_dict(debug_state.last_stage_metrics.raster);
		Dictionary composite_metrics;
		composite_metrics["executed"] = debug_state.last_stage_metrics.composite_executed;
		composite_metrics["time_ms"] = debug_state.last_stage_metrics.composite_time_ms;
		stage_metrics["composite"] = composite_metrics;
		snapshot["stage_metrics"] = stage_metrics;

		Dictionary stage_io;
		stage_io["cull"] = _stage_io_to_dict(debug_state.last_stage_metrics.cull_io);
		stage_io["sort"] = _stage_io_to_dict(debug_state.last_stage_metrics.sort_io);
		stage_io["raster"] = _stage_io_to_dict(debug_state.last_stage_metrics.raster_io);
		stage_io["composite"] = _stage_io_to_dict(debug_state.last_stage_metrics.composite_io);
		snapshot["stage_io"] = stage_io;
	}

	if (debug_state.splat_audit.valid || debug_config.enable_splat_audit) {
		snapshot["splat_audit"] = _splat_audit_to_dict(debug_state.splat_audit);
	}

	if (debug_config.enable_pipeline_trace) {
		Dictionary data_flow = GaussianSplatting::debug_trace_get_data_flow_snapshot();
		if (!data_flow.is_empty()) {
			snapshot["data_flow"] = data_flow;
		}
		Array debug_events = GaussianSplatting::debug_trace_get_recent_events();
		if (!debug_events.is_empty()) {
			snapshot["debug_events"] = debug_events;
		}
	}

	return snapshot;
}

String RenderDebugStateOrchestrator::get_pipeline_trace_json() const {
	return JSON::stringify(get_pipeline_trace_snapshot(), String::utf8("  "));
}

Error RenderDebugStateOrchestrator::dump_pipeline_trace_to_file(const String &p_path) const {
	if (p_path.is_empty()) {
		return ERR_INVALID_PARAMETER;
	}
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::WRITE); // GS_CI_ALLOW_RENDER_PATH_FS_WRITE
	if (!file.is_valid()) {
		return FileAccess::get_open_error();
	}
	file->store_string(get_pipeline_trace_json()); // GS_CI_ALLOW_RENDER_PATH_FS_WRITE
	return OK;
}

// Orchestrator setters - delegate to DebugOverlaySystem if available, otherwise update debug state directly.
void RenderDebugStateOrchestrator::set_debug_show_tile_grid(bool p_enabled) {
	if (debug_overlay_system->is_valid()) {
		debug_overlay_system->ptr()->build_command_sink(renderer).set_show_tile_grid(p_enabled);
		return;
	}
	if (debug_state.show_tile_grid == p_enabled) {
		return;
	}
	debug_state.show_tile_grid = p_enabled;
}

void RenderDebugStateOrchestrator::set_debug_show_density_heatmap(bool p_enabled) {
	if (debug_overlay_system->is_valid()) {
		debug_overlay_system->ptr()->build_command_sink(renderer).set_show_density_heatmap(p_enabled);
		return;
	}
	if (debug_state.show_density_heatmap == p_enabled) {
		return;
	}
	debug_state.show_density_heatmap = p_enabled;
}

void RenderDebugStateOrchestrator::set_debug_show_shadow_opacity(bool p_enabled) {
	if (debug_overlay_system->is_valid()) {
		debug_overlay_system->ptr()->build_command_sink(renderer).set_show_shadow_opacity(p_enabled);
		return;
	}
	if (debug_state.show_shadow_opacity == p_enabled) {
		return;
	}
	debug_state.show_shadow_opacity = p_enabled;
}

void RenderDebugStateOrchestrator::set_debug_show_performance_hud(bool p_enabled) {
	if (debug_overlay_system->is_valid()) {
		debug_overlay_system->ptr()->build_command_sink(renderer).set_show_performance_hud(p_enabled);
		return;
	}
	if (debug_state.show_performance_hud == p_enabled) {
		return;
	}
	debug_state.show_performance_hud = p_enabled;
}

void RenderDebugStateOrchestrator::set_debug_show_residency_hud(bool p_enabled) {
	if (debug_overlay_system->is_valid()) {
		debug_overlay_system->ptr()->build_command_sink(renderer).set_show_residency_hud(p_enabled);
		return;
	}
	if (debug_state.show_residency_hud == p_enabled) {
		return;
	}
	debug_state.show_residency_hud = p_enabled;
}

void RenderDebugStateOrchestrator::set_debug_show_device_boundaries(bool p_enabled) {
	if (debug_overlay_system->is_valid()) {
		debug_overlay_system->ptr()->build_command_sink(renderer).set_show_device_boundaries(p_enabled);
		return;
	}
	if (debug_state.show_device_boundaries == p_enabled) {
		return;
	}
	debug_state.show_device_boundaries = p_enabled;
}

void RenderDebugStateOrchestrator::set_debug_show_texture_states(bool p_enabled) {
	if (debug_overlay_system->is_valid()) {
		debug_overlay_system->ptr()->build_command_sink(renderer).set_show_texture_states(p_enabled);
		return;
	}
	if (debug_state.show_texture_states == p_enabled) {
		return;
	}
	debug_state.show_texture_states = p_enabled;
}

void RenderDebugStateOrchestrator::set_debug_overlay_opacity(float p_opacity) {
	float clamped = CLAMP(p_opacity, 0.0f, 1.0f);
	if (debug_overlay_system->is_valid()) {
		debug_overlay_system->ptr()->build_command_sink(renderer).set_overlay_opacity(clamped);
		return;
	}

	if (Math::is_equal_approx(debug_config.overlay_opacity, clamped)) {
		return;
	}

	debug_config.overlay_opacity = clamped;
}

void RenderDebugStateOrchestrator::set_debug_compute_raster_policy(int p_policy) {
	int clamped = CLAMP(p_policy, 0, 2);
	debug_config.compute_raster_policy_override =
			static_cast<GaussianSplatting::ComputeRasterPolicy>(clamped);
}

int RenderDebugStateOrchestrator::get_debug_compute_raster_policy() const {
	return static_cast<int>(debug_config.compute_raster_policy_override);
}

void RenderDebugStateOrchestrator::set_debug_dump_gpu_counters(bool p_enabled) {
	debug_config.dump_gpu_counters = p_enabled;
	if (debug_overlay_system->is_valid()) {
		debug_overlay_system->ptr()->build_command_sink(renderer).set_dump_gpu_counters(p_enabled);
	}
}

bool RenderDebugStateOrchestrator::get_debug_dump_gpu_counters() const {
	if (debug_overlay_system->is_valid()) {
		return debug_overlay_system->ptr()->build_query_view(renderer).get_options().dump_gpu_counters;
	}
	return debug_config.dump_gpu_counters;
}

void RenderDebugStateOrchestrator::set_debug_binning_counters_enabled(bool p_enabled) {
	debug_config.enable_binning_counters = p_enabled;
}

bool RenderDebugStateOrchestrator::get_debug_binning_counters_enabled() const {
	return debug_config.enable_binning_counters;
}

void RenderDebugStateOrchestrator::set_debug_pipeline_trace_enabled(bool p_enabled) {
	debug_config.enable_pipeline_trace = p_enabled;
}

bool RenderDebugStateOrchestrator::get_debug_pipeline_trace_enabled() const {
	return debug_config.enable_pipeline_trace;
}

void RenderDebugStateOrchestrator::set_perf_capture_force_runtime_statistics(bool p_enabled) {
	debug_config.perf_capture_force_runtime_statistics = p_enabled;
}

bool RenderDebugStateOrchestrator::get_perf_capture_force_runtime_statistics() const {
	return debug_config.perf_capture_force_runtime_statistics;
}

void RenderDebugStateOrchestrator::set_perf_capture_raster_shader_counters(bool p_enabled) {
	debug_config.perf_capture_raster_shader_counters = p_enabled;
}

bool RenderDebugStateOrchestrator::get_perf_capture_raster_shader_counters() const {
	return debug_config.perf_capture_raster_shader_counters;
}

void RenderDebugStateOrchestrator::set_debug_cull_guardrails_enabled(bool p_enabled) {
	debug_config.enable_cull_guardrails = p_enabled;
}

bool RenderDebugStateOrchestrator::get_debug_cull_guardrails_enabled() const {
	return debug_config.enable_cull_guardrails;
}

void RenderDebugStateOrchestrator::set_debug_splat_audit_enabled(bool p_enabled) {
	debug_config.enable_splat_audit = p_enabled;
}

bool RenderDebugStateOrchestrator::get_debug_splat_audit_enabled() const {
	return debug_config.enable_splat_audit;
}

void RenderDebugStateOrchestrator::set_debug_splat_audit_sample_count(int p_count) {
	debug_config.splat_audit_sample_count = CLAMP(p_count, 1,
			static_cast<int>(TileRenderer::DEBUG_SPLAT_AUDIT_MAX_SAMPLES));
}

int RenderDebugStateOrchestrator::get_debug_splat_audit_sample_count() const {
	return debug_config.splat_audit_sample_count;
}

void RenderDebugStateOrchestrator::set_jacobian_bypass_radius_depth_floor(bool p_enabled) {
	jacobian_debug->bypass_radius_depth_floor = p_enabled;
}

void RenderDebugStateOrchestrator::set_jacobian_bypass_j_col2_clamp(bool p_enabled) {
	jacobian_debug->bypass_j_col2_clamp = p_enabled;
}

void RenderDebugStateOrchestrator::set_jacobian_invert_j_col2_sign(bool p_enabled) {
	jacobian_debug->invert_j_col2_sign = p_enabled;
}

void RenderDebugStateOrchestrator::set_max_conic_aspect(float p_aspect) {
	jacobian_debug->max_conic_aspect = CLAMP(p_aspect, 1.0f, 100.0f);
}

void GaussianSplatRenderer::set_debug_preview_mode(DebugPreviewMode p_mode) {
	debug_state_orchestrator->set_debug_preview_mode(p_mode);
}

Dictionary GaussianSplatRenderer::get_binning_debug_counters() const {
	GaussianSplatSceneDirector::rest_render_thread(); // A frame that is being drawn writes what this reads (#1030).
	return debug_state_orchestrator->get_binning_debug_counters();
}

int GaussianSplatRenderer::get_overflow_tile_count() const {
	return debug_state_orchestrator->get_overflow_tile_count();
}

int GaussianSplatRenderer::get_clamped_records() const {
	return debug_state_orchestrator->get_clamped_records();
}

int GaussianSplatRenderer::get_aggregated_count() const {
	return debug_state_orchestrator->get_aggregated_count();
}

Dictionary GaussianSplatRenderer::get_overflow_stats() const {
	GaussianSplatSceneDirector::rest_render_thread(); // A frame that is being drawn writes what this reads (#1030).
	return debug_state_orchestrator->get_overflow_stats();
}

Dictionary GaussianSplatRenderer::get_pipeline_trace_snapshot() const {
	GaussianSplatSceneDirector::rest_render_thread(); // A frame that is being drawn writes what this reads (#1030).
	return debug_state_orchestrator->get_pipeline_trace_snapshot();
}

String GaussianSplatRenderer::get_pipeline_trace_json() const {
	GaussianSplatSceneDirector::rest_render_thread(); // A frame that is being drawn writes what this reads (#1030).
	return debug_state_orchestrator->get_pipeline_trace_json();
}

Error GaussianSplatRenderer::dump_pipeline_trace_to_file(const String &p_path) const {
	GaussianSplatSceneDirector::rest_render_thread(); // A frame that is being drawn writes what this reads (#1030).
	return debug_state_orchestrator->dump_pipeline_trace_to_file(p_path);
}

void GaussianSplatRenderer::update_debug_raster_metrics(const RasterPerformance &p_perf, const RasterStats &p_stats) {
	ERR_FAIL_NULL(debug_state_orchestrator);
	debug_state_orchestrator->update_raster_metrics(p_perf, p_stats);
}

void GaussianSplatRenderer::clear_debug_overlay_dirty_flags() {
	ERR_FAIL_NULL(debug_state_orchestrator);
	debug_state_orchestrator->clear_overlay_dirty_flags();
}

void GaussianSplatRenderer::apply_debug_options_to_render_params(TileRenderer::RenderParams &r_params) const {
	ERR_FAIL_NULL(debug_state_orchestrator);
	debug_state_orchestrator->apply_debug_options_to_render_params(r_params);
}

void GaussianSplatRenderer::set_debug_show_tile_grid(bool p_enabled) {
	debug_state_orchestrator->set_debug_show_tile_grid(p_enabled);
}

void GaussianSplatRenderer::set_debug_show_density_heatmap(bool p_enabled) {
	debug_state_orchestrator->set_debug_show_density_heatmap(p_enabled);
}

// #839 round 3, thread C: the four setters that can flip
// is_debug_hud_source_active().
//
// All four are bound to script (gaussian_splat_renderer_bindings.cpp:139-141,
// :251-252), so `node.get_renderer().set_debug_show_device_boundaries(true)` is a
// supported way to turn a HUD line on. Before this, that write landed in the
// renderer's DebugState and stopped there: the node -- which is the thing that
// creates the GaussianSplatDebugHUDLayer -- was never told. Its per-frame apply
// would have reconciled eventually, but UPDATE_MODE_MANUAL never runs one, so the
// flag stayed on with nothing on screen.
//
// Gated on the PREDICATE flipping, not on the individual flag, so enabling a
// second HUD source while one is already on costs nothing. See
// GaussianSplatRenderer::is_debug_hud_source_active() for why the predicate is
// shared with the node rather than restated here.
void GaussianSplatRenderer::set_debug_show_performance_hud(bool p_enabled) {
	const bool hud_active_before = is_debug_hud_source_active();
	debug_state_orchestrator->set_debug_show_performance_hud(p_enabled);
	if (is_debug_hud_source_active() != hud_active_before) {
		GaussianSplatSceneDirector::notify_renderer_debug_hud_sources_changed(this);
	}
}

void GaussianSplatRenderer::set_debug_show_residency_hud(bool p_enabled) {
	const bool hud_active_before = is_debug_hud_source_active();
	debug_state_orchestrator->set_debug_show_residency_hud(p_enabled);
	if (is_debug_hud_source_active() != hud_active_before) {
		GaussianSplatSceneDirector::notify_renderer_debug_hud_sources_changed(this);
	}
}

void GaussianSplatRenderer::set_debug_show_device_boundaries(bool p_enabled) {
	const bool hud_active_before = is_debug_hud_source_active();
	debug_state_orchestrator->set_debug_show_device_boundaries(p_enabled);
	if (is_debug_hud_source_active() != hud_active_before) {
		GaussianSplatSceneDirector::notify_renderer_debug_hud_sources_changed(this);
	}
}

void GaussianSplatRenderer::set_debug_show_texture_states(bool p_enabled) {
	const bool hud_active_before = is_debug_hud_source_active();
	debug_state_orchestrator->set_debug_show_texture_states(p_enabled);
	if (is_debug_hud_source_active() != hud_active_before) {
		GaussianSplatSceneDirector::notify_renderer_debug_hud_sources_changed(this);
	}
}

void GaussianSplatRenderer::set_debug_compute_raster_policy(int p_policy) {
	debug_state_orchestrator->set_debug_compute_raster_policy(p_policy);
}

int GaussianSplatRenderer::get_debug_compute_raster_policy() const {
	return debug_state_orchestrator->get_debug_compute_raster_policy();
}

void GaussianSplatRenderer::set_debug_overlay_opacity(float p_opacity) {
	debug_state_orchestrator->set_debug_overlay_opacity(p_opacity);
}

void GaussianSplatRenderer::set_debug_dump_gpu_counters(bool p_enabled) {
	debug_state_orchestrator->set_debug_dump_gpu_counters(p_enabled);
}

bool GaussianSplatRenderer::get_debug_dump_gpu_counters() const {
	return debug_state_orchestrator->get_debug_dump_gpu_counters();
}

void GaussianSplatRenderer::set_debug_binning_counters_enabled(bool p_enabled) {
	debug_state_orchestrator->set_debug_binning_counters_enabled(p_enabled);
}

bool GaussianSplatRenderer::get_debug_binning_counters_enabled() const {
	return debug_state_orchestrator->get_debug_binning_counters_enabled();
}

void GaussianSplatRenderer::set_debug_pipeline_trace_enabled(bool p_enabled) {
	debug_state_orchestrator->set_debug_pipeline_trace_enabled(p_enabled);
}

bool GaussianSplatRenderer::get_debug_pipeline_trace_enabled() const {
	return debug_state_orchestrator->get_debug_pipeline_trace_enabled();
}

void GaussianSplatRenderer::set_perf_capture_force_runtime_statistics(bool p_enabled) {
	debug_state_orchestrator->set_perf_capture_force_runtime_statistics(p_enabled);
}

bool GaussianSplatRenderer::get_perf_capture_force_runtime_statistics() const {
	return debug_state_orchestrator->get_perf_capture_force_runtime_statistics();
}

void GaussianSplatRenderer::set_perf_capture_raster_shader_counters(bool p_enabled) {
	debug_state_orchestrator->set_perf_capture_raster_shader_counters(p_enabled);
}

bool GaussianSplatRenderer::get_perf_capture_raster_shader_counters() const {
	return debug_state_orchestrator->get_perf_capture_raster_shader_counters();
}

void GaussianSplatRenderer::set_debug_cull_guardrails_enabled(bool p_enabled) {
	debug_state_orchestrator->set_debug_cull_guardrails_enabled(p_enabled);
}

bool GaussianSplatRenderer::get_debug_cull_guardrails_enabled() const {
	return debug_state_orchestrator->get_debug_cull_guardrails_enabled();
}

void GaussianSplatRenderer::set_debug_splat_audit_enabled(bool p_enabled) {
	debug_state_orchestrator->set_debug_splat_audit_enabled(p_enabled);
}

bool GaussianSplatRenderer::get_debug_splat_audit_enabled() const {
	return debug_state_orchestrator->get_debug_splat_audit_enabled();
}

void GaussianSplatRenderer::set_debug_splat_audit_sample_count(int p_count) {
	debug_state_orchestrator->set_debug_splat_audit_sample_count(p_count);
}

int GaussianSplatRenderer::get_debug_splat_audit_sample_count() const {
	return debug_state_orchestrator->get_debug_splat_audit_sample_count();
}

void GaussianSplatRenderer::reload_pipeline_feature_set() {
	g_pipeline_feature_set.load_from_project_settings();
	pipeline_features_warning_cache = String();
	update_pipeline_features(get_device_state().rd);
}

void GaussianSplatRenderer::set_jacobian_bypass_radius_depth_floor(bool p_enabled) {
	debug_state_orchestrator->set_jacobian_bypass_radius_depth_floor(p_enabled);
}

void GaussianSplatRenderer::set_jacobian_bypass_j_col2_clamp(bool p_enabled) {
	debug_state_orchestrator->set_jacobian_bypass_j_col2_clamp(p_enabled);
}

void GaussianSplatRenderer::set_jacobian_invert_j_col2_sign(bool p_enabled) {
	debug_state_orchestrator->set_jacobian_invert_j_col2_sign(p_enabled);
}

void GaussianSplatRenderer::set_max_conic_aspect(float p_aspect) {
	debug_state_orchestrator->set_max_conic_aspect(p_aspect);
}
