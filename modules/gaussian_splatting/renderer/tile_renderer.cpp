#include "tile_renderer.h"
#include "route_retire_scope.h"
#include "splat_identity_test_control.h"

#include "../core/gs_vector_alloc.h"
#include "overlap_bootstrap_policy.h"
#include "resident_atlas_budget.h"

#include "core/error/error_macros.h"
#include "core/os/os.h"
#include "core/math/vector3.h"
#include "core/math/vector4.h"
#include "core/math/math_funcs.h"
#include "core/object/class_db.h"
#include "core/object/callable_method_pointer.h"
#include "core/config/project_settings.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/renderer_rd/storage_rd/light_storage.h"
#include "servers/rendering/rendering_server_globals.h"
#include "core/templates/hash_map.h"
#include "core/templates/hashfuncs.h"

#include "gaussian_gpu_layout.h"
#include "gpu_debug_utils.h"
#include "gpu_performance_monitor.h"
#include "gpu_sorting_config.h"
#include "gpu_sorting_constants.h"
#include "instance_pipeline_contract.h"
#include "quantization_config.h"
#include "resource_owner_mismatch_contract.h"
#include "sh_config.h"
#include "shader_compilation_helper.h"
#include "sort_fallback_policy.h"
#include "tile_order_contract.h"
#include "../logger/gs_logger.h"
#include "../interfaces/gs_raster_thresholds.h"
#include "../interfaces/render_device_manager.h"
#include "../interfaces/sync_policy.h"
#include "../core/performance_monitors.h"
#include "../shaders/tile_binning.glsl.gen.h"
#include "../shaders/tile_prefix_scan.glsl.gen.h"
#include "../shaders/tile_rasterizer.glsl.gen.h"
#include "../shaders/tile_rasterizer_compute.glsl.gen.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#ifndef VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
#define VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT 0x00000080
#endif
#ifndef VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
#define VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT 0x00000800
#endif

namespace {

// RAII guard to ensure render() function cleans up state on all exit paths.
// This prevents "poisoned" renderer state from early returns leaving dirty counters,
// orphaned timestamps, or stale flags that affect subsequent frames.
class RenderScopeGuard {
public:
    RenderScopeGuard() = default;

    ~RenderScopeGuard() {
        // Emit end timestamp if begin was captured (ensures paired markers)
        if (timestamp_device && !timestamp_label.is_empty()) {
            timestamp_device->capture_timestamp(timestamp_label + String("_End"));
        }
    }

    // Call after successfully capturing begin timestamp
    void set_timestamp_context(RenderingDevice *p_device, const String &p_label) {
        timestamp_device = p_device;
        timestamp_label = p_label;
    }

    // Call when render completes successfully to prevent cleanup actions
    // (the normal path already emits end timestamp)
    void mark_success() {
        // Clear timestamp context so destructor doesn't emit duplicate _End
        timestamp_device = nullptr;
        timestamp_label = String();
    }

private:
    RenderingDevice *timestamp_device = nullptr;
    String timestamp_label;
};

bool _resolve_compute_raster_policy(GaussianSplatting::ComputeRasterPolicy p_policy) {
	switch (p_policy) {
		case GaussianSplatting::ComputeRasterPolicy::Default:
			return g_gpu_sorting_config.enable_compute_raster;
		case GaussianSplatting::ComputeRasterPolicy::ForceOn:
			return true;
		case GaussianSplatting::ComputeRasterPolicy::ForceOff:
			return false;
	}
	return g_gpu_sorting_config.enable_compute_raster;
}

bool _is_srgb_format(RD::DataFormat p_format) {
	switch (p_format) {
		case RD::DATA_FORMAT_R8G8B8A8_SRGB:
		case RD::DATA_FORMAT_B8G8R8A8_SRGB:
		case RD::DATA_FORMAT_A8B8G8R8_SRGB_PACK32:
			return true;
		default:
			return false;
	}
}

RD::DataFormat _resolve_storage_compatible_color_format(RD::DataFormat p_format) {
	switch (p_format) {
		case RD::DATA_FORMAT_R8G8B8A8_UNORM:
		case RD::DATA_FORMAT_R16G16B16A16_SFLOAT:
		case RD::DATA_FORMAT_R32G32B32A32_SFLOAT:
			return p_format;
		case RD::DATA_FORMAT_R8G8B8A8_SRGB:
		case RD::DATA_FORMAT_B8G8R8A8_UNORM:
		case RD::DATA_FORMAT_B8G8R8A8_SRGB:
		case RD::DATA_FORMAT_A8B8G8R8_UNORM_PACK32:
		case RD::DATA_FORMAT_A8B8G8R8_SRGB_PACK32:
			return RD::DATA_FORMAT_R8G8B8A8_UNORM;
		default:
			return RD::DATA_FORMAT_R8G8B8A8_UNORM;
	}
}

uint64_t _hash_shader_defines(const Vector<String> &p_defines) {
	String combined;
	for (int i = 0; i < p_defines.size(); i++) {
		combined += p_defines[i];
	}
	return combined.hash64();
}

static constexpr uint32_t ADAPTIVE_OVERLAP_BUDGET_RECENT_RAW_WINDOW = 16u;

static bool _is_adaptive_overlap_budget_enabled() {
	return g_gpu_sorting_config.adaptive_overlap_budget_enabled;
}

static uint32_t _get_adaptive_overlap_budget_hard_cap() {
	return g_gpu_sorting_config.get_overlap_records_hard_cap();
}

static uint32_t _get_adaptive_overlap_budget_min() {
	return MAX<uint32_t>(g_gpu_sorting_config.get_overlap_records_adaptive_min(), 1u);
}

static uint32_t _compute_overlap_budget_with_headroom(uint32_t p_raw_records) {
	const uint64_t raw = uint64_t(MAX<uint32_t>(p_raw_records, 1u));
	// +20% headroom (ceil) to avoid repeated clipping spikes.
	return uint32_t(MIN<uint64_t>((raw * 6u + 4u) / 5u, uint64_t(UINT32_MAX)));
}

static void _record_adaptive_overlap_raw_usage(TileRenderer::AdaptiveOverlapBudgetRuntimeState &r_state, uint32_t p_raw_records) {
	r_state.recent_raw_usage_records[r_state.recent_raw_usage_write_index] = p_raw_records;
	r_state.recent_raw_usage_write_index = (r_state.recent_raw_usage_write_index + 1u) % ADAPTIVE_OVERLAP_BUDGET_RECENT_RAW_WINDOW;
	if (r_state.recent_raw_usage_count < ADAPTIVE_OVERLAP_BUDGET_RECENT_RAW_WINDOW) {
		r_state.recent_raw_usage_count++;
	}

	uint32_t peak = 0u;
	for (uint32_t i = 0u; i < r_state.recent_raw_usage_count; i++) {
		peak = MAX(peak, r_state.recent_raw_usage_records[i]);
	}
	r_state.recent_raw_usage_peak = peak;
}

static bool _adaptive_overlap_budget_has_history(const TileRenderer *p_renderer) {
	const TileRenderer::AdaptiveOverlapBudgetRuntimeState *state =
			p_renderer->get_adaptive_overlap_budget_runtime_state_ptr();
	return state && state->recent_raw_usage_count > 0u;
}

static void _log_adaptive_overlap_budget_change(uint32_t p_previous_budget, uint32_t p_new_budget,
		uint32_t p_raw_basis, bool p_hard_cap_clamped, const char *p_reason) {
	if (p_previous_budget == p_new_budget) {
		return;
	}
	GS_LOG_GPU_SORT_INFO(vformat("[TileRenderer] Adaptive overlap budget %s: %s -> %s (raw_basis=%s hard_cap_clamped=%s)",
			String(p_reason),
			String::num_uint64(p_previous_budget),
			String::num_uint64(p_new_budget),
			String::num_uint64(p_raw_basis),
			p_hard_cap_clamped ? "yes" : "no"));
}

static uint32_t _get_adaptive_overlap_budget_suggestion(const TileRenderer *p_renderer) {
	if (!_is_adaptive_overlap_budget_enabled()) {
		return 0u;
	}
	const TileRenderer::AdaptiveOverlapBudgetRuntimeState *state =
			p_renderer->get_adaptive_overlap_budget_runtime_state_ptr();
	if (!state || state->suggested_budget_records == 0u) {
		return 0u;
	}
	const uint32_t hard_cap = _get_adaptive_overlap_budget_hard_cap();
	const uint32_t min_budget = _get_adaptive_overlap_budget_min();
	return CLAMP(state->suggested_budget_records, min_budget, hard_cap);
}

static uint32_t _get_adaptive_overlap_budget_floor(TileRenderer *p_renderer) {
	if (!_is_adaptive_overlap_budget_enabled()) {
		return 0u;
	}
	const uint32_t hard_cap = _get_adaptive_overlap_budget_hard_cap();
	const uint32_t min_budget = _get_adaptive_overlap_budget_min();
	TileRenderer::AdaptiveOverlapBudgetRuntimeState &state =
			p_renderer->access_adaptive_overlap_budget_runtime_state();
	if (state.suggested_budget_records == 0u) {
		state.suggested_budget_records = min_budget;
	}
	state.suggested_budget_records = CLAMP(state.suggested_budget_records, min_budget, hard_cap);
	return state.suggested_budget_records;
}

static uint32_t _update_adaptive_overlap_budget(TileRenderer *p_renderer, uint32_t p_raw_records) {
	constexpr uint32_t SHRINK_TRIGGER_UTILIZATION_PERCENT = 55u;
	constexpr uint32_t SHRINK_HYSTERESIS_FRAMES = 120u;
	constexpr uint32_t SHRINK_STEP_PERCENT = 90u; // shrink by at most 10% per hysteresis window

	if (!_is_adaptive_overlap_budget_enabled()) {
		p_renderer->clear_adaptive_overlap_budget_runtime_state();
		return 0u;
	}

	const uint32_t hard_cap = _get_adaptive_overlap_budget_hard_cap();
	const uint32_t min_budget = _get_adaptive_overlap_budget_min();
	TileRenderer::AdaptiveOverlapBudgetRuntimeState &state =
			p_renderer->access_adaptive_overlap_budget_runtime_state();
	_record_adaptive_overlap_raw_usage(state, p_raw_records);

	const uint32_t raw_budget_basis = MAX(p_raw_records, state.recent_raw_usage_peak);
	const uint32_t desired_budget_unclamped = _compute_overlap_budget_with_headroom(raw_budget_basis);
	const bool hard_cap_clamped = hard_cap != UINT32_MAX && desired_budget_unclamped > hard_cap;
	const uint32_t desired_budget = CLAMP(desired_budget_unclamped, min_budget, hard_cap);
	const uint32_t previous_budget = state.suggested_budget_records;

	if (state.suggested_budget_records == 0u) {
		state.suggested_budget_records = desired_budget;
		_log_adaptive_overlap_budget_change(0u, state.suggested_budget_records, raw_budget_basis, hard_cap_clamped, "init");
		return state.suggested_budget_records;
	}

	if (desired_budget > state.suggested_budget_records) {
		state.suggested_budget_records = desired_budget;
		state.low_utilization_frames = 0u;
		_log_adaptive_overlap_budget_change(previous_budget, state.suggested_budget_records, raw_budget_basis, hard_cap_clamped, "grow");
		return state.suggested_budget_records;
	}

	const uint64_t shrink_trigger = uint64_t(previous_budget) * SHRINK_TRIGGER_UTILIZATION_PERCENT / 100u;
	if (uint64_t(raw_budget_basis) <= shrink_trigger) {
		state.low_utilization_frames++;
		if (state.low_utilization_frames >= SHRINK_HYSTERESIS_FRAMES) {
			const uint32_t shrink_step_budget = uint32_t(MAX<uint64_t>(
					(uint64_t(previous_budget) * SHRINK_STEP_PERCENT + 99u) / 100u,
					uint64_t(min_budget)));
			uint32_t new_budget = MAX(shrink_step_budget, desired_budget);
				new_budget = CLAMP(new_budget, min_budget, hard_cap);
				state.low_utilization_frames = 0u;
				if (new_budget < previous_budget) {
					state.suggested_budget_records = new_budget;
					_log_adaptive_overlap_budget_change(previous_budget, state.suggested_budget_records, raw_budget_basis, false, "shrink");
				}
			}
		} else {
		state.low_utilization_frames = 0u;
	}

	return state.suggested_budget_records;
}

} // namespace

// #643: a color format can back a STORAGE image only if it is already storage-compatible,
// i.e. it maps to itself under the storage-compatible coercion. sRGB and BGRA color formats
// coerce to R8G8B8A8_UNORM, so they do NOT support storage and must use the fragment raster
// path. Single source of truth: the file-local _resolve_storage_compatible_color_format().
bool TileRenderer::output_format_supports_storage(RD::DataFormat p_format) {
	return p_format == _resolve_storage_compatible_color_format(p_format);
}

class TileRenderer::RenderFrameExecutor {
public:
	RenderFrameExecutor(TileRenderer &p_renderer, RenderingDevice *p_rendering_device, const RenderParams &p_params, RenderingDevice *p_resource_device)
			: renderer(p_renderer),
			  rendering_device(p_rendering_device),
			  params(p_params),
			  resource_device(p_resource_device) {}

	~RenderFrameExecutor() {
		_prepare_next_tile_counts_if_needed();
	}

	RID run() {
		// Clear debug counters FIRST to ensure clean state for this frame regardless of early returns.
		// This prevents "poisoned" state from affecting subsequent frames.
		renderer._clear_debug_counters();
		renderer._reset_timestamp_tracking();

		if (!_validate_and_configure_settings()) {
			return RID();
		}
		_setup_frame_timestamps();
		if (!_validate_viewport_and_resources()) {
			return RID();
		}
		if (!_setup_diagnostics_and_params()) {
			return RID();
		}
		// A rejected pass can exit before the poll consumes its scan context.
		renderer.diagnostics.last_prefix_scan_capacity = 0u;
		renderer.diagnostics.last_overlap_binning_splats = 0u;
		if (!_execute_global_sort_pipeline()) {
			return RID();
		}
		RasterDispatchResult raster_result = RasterDispatchResult::EMPTY;
		if (_has_dispatch_work()) {
			if (!_select_and_prepare_raster_path()) {
				return RID();
			}
			raster_result = _dispatch_rasterization();
		} else {
			// Ensure no-work frames don't report stale raster mode from prior frames.
			renderer.perf_metrics.last_raster_used_compute = false;
			renderer.perf_metrics.last_raster_choice_initialized = true;
			renderer.perf_metrics.last_raster_choice_compute = false;
			renderer.perf_metrics.last_raster_choice_reason = "No raster work";
			renderer.perf_metrics.sorted_indices_blend_fallback_active = false;
			renderer.perf_metrics.sorted_indices_blend_fallback_reason = String();
		}
		if (raster_result == RasterDispatchResult::FAILED) {
			renderer.perf_metrics.last_raster_used_compute = false;
			renderer.perf_metrics.last_raster_choice_reason = "Frame rejected: raster dispatch failed";
			ERR_PRINT_ONCE("[TileRenderer] Raster dispatch failed; frame not published");
			return RID();
		}
		const RID output = _finalize_frame();
		// #586 PR 2: a sorter-failure episode ends only here -- a frame whose translucent
		// content was sorted by the (re)built sorter has been PUBLISHED. Every earlier point
		// (sorter creation, buffer allocation, the choke point itself) precedes stages that
		// can still fail, so closing there would report a recovery the user never saw
		// (#977 review rounds 1-3).
		if (output.is_valid() && sorted_composite_dispatched) {
			renderer.global_sort_resources.note_sorted_frame_published();
		}
		return output;
	}

private:
	// #586 FIX. The one place a global-composite frame stops being published because the
	// sorted path is not available. Two jobs:
	//
	// 1. ACCOUNT for the reject: global_composite_rejected_frames + the last reason, plus a
	//    throttled WARN (the individual failure sites log once per process, so a degradation
	//    that starts on frame 50000 and never ends would otherwise be one log line and a flat
	//    counter). unsorted_composite_frames is deliberately NOT touched: it means "wrong
	//    pixels were SHIPPED", and nothing is shipped here. A degraded frame lands in exactly
	//    one of the two counters.
	//
	// 2. Keep the per-frame telemetry HONEST about what this frame did (renderer/AGENTS.md,
	//    "timing honesty"). Two different things must not be conflated:
	//
	//    * The assignment stage RAN up to this exit -- resource setup on both exits, and at the
	//      choke point also the count, prefix/range and emit dispatches -- so its CPU cost is
	//      real and is PRESERVED (measured here from the same start the success path uses).
	//      A rejected frame that reported 0 ms would hide the fact that the degraded path burns
	//      that work on every frame; the consumers (TileRasterizer::get_performance(), the CPU
	//      setup monitor) would read "free" while the renderer re-bins and re-emits per frame.
	//
	//    * Stages that did NOT run must not keep describing the last SUCCESSFUL frame:
	//      rasterization never runs on a rejected frame (zero + "Frame rejected", the same
	//      convention as the zero-work branch of _finalize_frame()), and on the pre-binning
	//      exit the prefix and sort CPU pairs -- which are reset by their producing stage, not
	//      at the top of run() -- would otherwise carry the previous frame's values. At the
	//      choke point both pairs already hold THIS frame's values (the sort site resets its
	//      pair before deciding, the prefix stage resets/sets its own at entry), so they are
	//      left alone there.
	//
	//    "Did the renderer run at all this frame" is answered by the reject counter, not by a
	//    timing.
	//
	// SCOPE, stated plainly: this covers the two exits of the global-sort pipeline that refuse
	// a frame carrying translucent work because the sorted path is unavailable — the
	// pre-binning resource check and the choke point. The pipeline's other early exits
	// (uniform-set acquisition, tile-range build) are unrelated setup failures that already
	// log an ERROR and return an invalid RID; they are NOT counted here, and this counter does
	// not claim to be a superset of every frame render() refuses. The invalidation field list
	// is hand-maintained; there is no guard deriving it.
	bool _reject_global_composite_frame(GaussianSplatting::UnsortedCompositeReason p_reason, int p_dispatch_error,
			uint64_t p_assignment_start_usec, bool p_binning_stages_ran) {
		const uint64_t rejected_frames = ++renderer.perf_metrics.global_composite_rejected_frames;
		renderer.perf_metrics.global_composite_last_reject_reason = uint8_t(p_reason);
		if (GaussianSplatting::should_warn_unsorted_composite(rejected_frames)) {
			GS_LOG_WARN_DEFAULT(vformat(
					"[TileRenderer] Global composite frame REJECTED (nothing presented) rather than compositing translucent splats UNSORTED: %s (err=%d) — %d frame(s) so far",
					GaussianSplatting::unsorted_composite_reason_name(p_reason), p_dispatch_error, int(rejected_frames)));
		}

		// The assignment stage ran; report what it cost (same measurement as finish_assignment_metrics).
		const uint64_t assignment_end_usec = OS::get_singleton()->get_ticks_usec();
		renderer.perf_metrics.tile_assignment_ms = float(assignment_end_usec - p_assignment_start_usec) / 1000.0f;
		renderer.timing_state.last_setup_cpu_ms = renderer.perf_metrics.tile_assignment_ms;
		if (!p_binning_stages_ran) {
			// Pre-binning exit: neither the prefix stage nor the sort site ran this frame.
			renderer.timing_state.last_overlap_sort_cpu_dispatch_ms = 0.0f;
			renderer.timing_state.overlap_sort_cpu_dispatch_valid = false;
			renderer.timing_state.last_prefix_cpu_sync_fallback_ms = 0.0f;
			renderer.timing_state.prefix_cpu_sync_fallback_valid = false;
		}
		// Rasterization never runs on a rejected frame.
		renderer.perf_metrics.rasterization_ms = 0.0f;
		renderer.perf_metrics.last_raster_used_compute = false;
		renderer.perf_metrics.last_raster_choice_initialized = true;
		renderer.perf_metrics.last_raster_choice_compute = false;
		renderer.perf_metrics.last_raster_choice_reason = "Frame rejected: global composite sort unavailable";
		renderer.perf_metrics.sorted_indices_blend_fallback_active = false;
		renderer.perf_metrics.sorted_indices_blend_fallback_reason = String();
		return false;
	}

	bool _has_dispatch_work() const {
		// Only consider actual splat/element counts as work. Buffer existence
		// alone (e.g. an indirect dispatch buffer with a GPU-written count of 0)
		// should not prevent the zero-work clear path from running.
		return params.splat_count > 0 || effective_visible_splats > 0;
	}

	void _prepare_next_tile_counts_if_needed() {
		if (!tile_counts_buffer_advanced || tile_counts_buffer_prepared) {
			return;
		}
		if (!renderer.render_settings.global_sort_enabled) {
			return;
		}
		renderer.global_sort_resources.prepare_next_tile_counts_buffer(resource_device);
		tile_counts_buffer_prepared = true;
	}

	bool _validate_and_configure_settings() {
		if (rendering_device && rendering_device != resource_device) {
			ERR_PRINT_ONCE("[TileRenderer] Render called with mismatched RenderingDevice instance");
			return false;
		}

		if (!params.gaussian_buffer.is_valid() || !params.sorted_indices.is_valid()) {
			ERR_PRINT_ONCE("[TileRenderer] Invalid buffers passed to tile renderer");
			return false;
		}

		renderer._update_instance_pipeline_bindings(params);

		const bool quantization_required = renderer.instance_pipeline_buffers.quantization_required;
		const GaussianSplatting::InstancePipelineContract::InvariantViolationReason invariant_reason =
				GaussianSplatting::InstancePipelineContract::first_tile_runtime_violation(
						renderer.instance_pipeline_buffers.instance_buffer,
						renderer.instance_pipeline_buffers.instance_grading_buffer,
						renderer.instance_pipeline_buffers.splat_ref_buffer,
						renderer.instance_pipeline_buffers.indirect_count_buffer,
						renderer.instance_pipeline_buffers.indirect_dispatch_buffer,
						quantization_required,
						renderer.instance_pipeline_buffers.quantization_buffer,
						renderer.instance_pipeline_buffers.chunk_meta_buffer);
		if (invariant_reason != GaussianSplatting::InstancePipelineContract::InvariantViolationReason::NONE) {
			const char *route = GaussianSplatting::InstancePipelineContract::get_violation_route(invariant_reason);
			const char *violation_class_name = GaussianSplatting::InstancePipelineContract::get_violation_class_name(
					GaussianSplatting::InstancePipelineContract::get_violation_class(invariant_reason));
			const char *reason_name = GaussianSplatting::InstancePipelineContract::get_violation_reason_name(invariant_reason);
#if defined(DEBUG_ENABLED) || defined(TESTS_ENABLED)
			ERR_FAIL_V_MSG(false, vformat("[TileRenderer] Hard-fail: impossible instance pipeline activation invariant violation route=%s class=%s reason=%s",
					route, violation_class_name, reason_name));
#else
			ERR_PRINT_ONCE(vformat("[TileRenderer] Instance pipeline enabled but required buffers are missing route=%s class=%s reason=%s",
					route, violation_class_name, reason_name));
			return false;
#endif
		}

		if (params.splat_count == 0 && params.sorted_indices.is_valid() && params.total_gaussians > 0 &&
				!(params.hlod_relative && params.instance_indirect_dispatch_buffer.is_valid() && params.max_visible_splats > 0)) {
			WARN_PRINT_ONCE(vformat("[TileRenderer] Zero splat_count with non-empty sorted indices (total_gaussians=%d, buffer_id=%d)",
					params.total_gaussians, params.sorted_indices.get_id()));
		}

		if (renderer.device_context.performance_monitor) {
			RenderingDevice *submission_device = renderer._get_submission_device();
			renderer.device_context.performance_monitor->set_rendering_device(submission_device ? submission_device : resource_device);
			renderer.device_context.performance_monitor->record_submission(renderer.frame_state.current_frame_serial, renderer.frame_state.current_frame_serial);
		}

		// Enable the runtime statistics readback path when (a) HUD or density
		// overlays are active, or (b) the perf-capture harness asked us to
		// produce raster_* stats without forcing visual overlays. Without
		// this gate, raster_total_tiles / overlap_records / max_splats_per_tile
		// would stay zero in offline benchmark captures (see
		// tile_renderer.cpp:_collect_render_statistics, which short-circuits
		// to RenderStats() when this flag is false).
		renderer.diagnostics.runtime_statistics_enabled = params.debug_show_performance_hud ||
				params.debug_show_tile_grid || params.debug_show_density_heatmap ||
				params.perf_capture_force_runtime_statistics;
		// Toggle raster shader counters via the setter so a flag flip triggers
		// a shader recompile (the GS_COLLECT_RASTER_STATS define is compile-
		// time). The setter is a no-op if the value is unchanged.
		renderer.set_perf_capture_raster_shader_counters_enabled(
				params.perf_capture_raster_shader_counters);
		renderer.perf_metrics.sorted_indices_blend_fallback_active = false;
		renderer.perf_metrics.sorted_indices_blend_fallback_reason = String();

		// Use caller's frame_serial if provided, otherwise auto-increment.
		// A non-zero frame_serial is required for async GPU counter readback.
		// BV-04b: the serial comes from the shared GpuPassTiming counter, so the tile passes carry the
		// same serial as the cull / projection / pre-sort / composite markers of this pipeline pass
		// (RenderPipelineStages passes it in), and serials stay unique across renderers.
		if (params.frame_serial > 0) {
			renderer.frame_state.current_frame_serial = params.frame_serial;
			GaussianSplatting::GpuPassTiming::note_external_frame_serial(params.frame_serial);
		} else {
			renderer.frame_state.current_frame_serial = GaussianSplatting::GpuPassTiming::allocate_frame_serial();
		}

		renderer.render_settings.global_sort_enabled = true;
		const uint32_t current_effective_visible_splats = _resolve_effective_visible_splats();
		effective_visible_splats = current_effective_visible_splats;
		const uint32_t effective_splat_floor = MAX(params.splat_count, current_effective_visible_splats);
		initial_overlap_record_count = (params.overlap_record_count > 0) ? params.overlap_record_count : effective_splat_floor;
		resolved_total_gaussians = params.total_gaussians;
		renderer.render_settings.allow_compute_raster = _resolve_compute_raster_policy(params.compute_raster_policy);
		bool packed_stage_requested = params.request_packed_stage_data;
		uint32_t packed_stage_count = resolved_total_gaussians > 0 ? resolved_total_gaussians : effective_splat_floor;
		// 65535 is the structural ceiling: GS_PACKED_STAGE_DATA truncates global_idx to
		// 16 bits in gs_pack_conic_y_and_index() (shaders/includes/tile_projection_common.glsl),
		// and the rasterizer's stored_global_idx == sorted_idx equality check will silently
		// reject any visible splat whose true global_idx exceeds UINT16_MAX. This gate IS the
		// runtime enforcement: it has the scene-actual splat count and disables the flag when
		// over budget. PipelineFeatureSet only carries the shared PACKED_STAGE_MAX_TOTAL_SPLATS
		// capability constant (header) and the validation helper at
		// renderer/pipeline_feature_set.cpp:167-181 — but `initialize_pipeline_feature_set()`
		// (pipeline_feature_set.cpp:337) calls `validate()` with the default p_total_gaussians = 0,
		// so init-time validation can never trip the > 65535 check. Do not rely on it for
		// the splat-count contract.
		if (packed_stage_requested && packed_stage_count > UINT16_MAX) {
			WARN_PRINT_ONCE("[TileRenderer] Packed stage data requires <= 65535 total splats; disabling packed projection payloads.");
			packed_stage_requested = false;
		}
		bool packed_stage_changed = (renderer.render_settings.enable_packed_stage_data != packed_stage_requested);
		if (params.hlod_relative && packed_stage_changed) {
			renderer.last_hlod_refusal = "projection_layout";
			ERR_PRINT_ONCE("[TileRenderer] HLOD projection layout differs from its admitted scratch layout.");
			return false;
		}
		renderer.render_settings.enable_packed_stage_data = packed_stage_requested;

		bool tighter_bounds_requested = params.request_tighter_bounds;
		bool tighter_bounds_changed = (renderer.render_settings.enable_tighter_bounds != tighter_bounds_requested);
		if (params.hlod_relative && tighter_bounds_changed) {
			renderer.last_hlod_refusal = "bounds_mode";
			ERR_PRINT_ONCE("[TileRenderer] HLOD bounds mode differs from its admitted scratch mode.");
			return false;
		}
		renderer.render_settings.enable_tighter_bounds = tighter_bounds_requested;

		// Per-splat scene-depth clip (slice D): latch the scene depth for the raster
		// set-0 binding. Only overwrite on valid input — depth-less passes (shadow)
		// keep the previous RID so the bound texture stays stable across passes.
		if (params.scene_depth_texture.is_valid()) {
			renderer.scene_depth_clip_texture = params.scene_depth_texture;
		}

		bool sh_amortization_requested = params.request_sh_amortization;
		uint32_t sh_divisor = params.sh_amortization_divisor;
		if (sh_amortization_requested && resolved_total_gaussians == 0) {
			WARN_PRINT_ONCE("[TileRenderer] SH amortization requires total_gaussians; disabling for this frame.");
			sh_amortization_requested = false;
		}
		if (!sh_amortization_requested || sh_divisor <= 1u) {
			sh_amortization_requested = false;
			sh_divisor = 1u;
		}
		if (params.hlod_relative && (renderer.render_settings.enable_sh_amortization != sh_amortization_requested ||
				renderer.render_settings.sh_amortization_divisor != sh_divisor)) {
			renderer.last_hlod_refusal = "sh_mode";
			ERR_PRINT_ONCE("[TileRenderer] HLOD SH mode differs from its admitted scratch mode.");
			return false;
		}
		bool sh_cache_resized = false;
		if (sh_amortization_requested && resolved_total_gaussians > 0) {
			if (params.hlod_relative) {
				if (!renderer.sh_cache_buffers.sh_color_cache.is_valid() ||
						renderer.sh_cache_buffers.sh_color_cache_size < uint64_t(resolved_total_gaussians) * sizeof(uint32_t)) {
					renderer.last_hlod_refusal = "sh_cache_capacity";
					ERR_PRINT_ONCE("[TileRenderer] HLOD SH cache differs from its admitted scratch capacity.");
					return false;
				}
			} else {
				sh_cache_resized = renderer.sh_cache_buffers.ensure_color_cache(resolved_total_gaussians);
			}
			if (!renderer.sh_cache_buffers.sh_color_cache.is_valid()) {
				WARN_PRINT_ONCE("[TileRenderer] SH amortization cache allocation failed; disabling for this frame.");
				sh_amortization_requested = false;
				sh_divisor = 1u;
			}
		}
		bool sh_amortization_changed = (renderer.render_settings.enable_sh_amortization != sh_amortization_requested);
		bool sh_divisor_changed = (renderer.render_settings.sh_amortization_divisor != sh_divisor);
		renderer.render_settings.enable_sh_amortization = sh_amortization_requested;
		renderer.render_settings.sh_amortization_divisor = sh_divisor;
		if (sh_cache_resized) {
			renderer.sh_cache_needs_full_update = true;
		}
		if (sh_amortization_changed || sh_divisor_changed) {
			renderer.sh_cache_needs_full_update = sh_amortization_requested;
		}

		const uint32_t subpixel_history_entries = MAX(resolved_total_gaussians, effective_splat_floor);
		if (subpixel_history_entries > 0) {
			if (!params.hlod_relative) {
				renderer.subpixel_history_buffers.ensure_history_buffer(subpixel_history_entries);
			} else if (renderer.subpixel_history_buffers.subpixel_history_size < uint64_t(subpixel_history_entries) * sizeof(uint32_t)) {
				renderer.last_hlod_refusal = "history_capacity";
				ERR_PRINT_ONCE("[TileRenderer] HLOD history exceeds its admitted scratch capacity.");
				return false;
			}
			if (!renderer.subpixel_history_buffers.subpixel_history_buffer.is_valid()) {
				ERR_PRINT_ONCE("[TileRenderer] Failed to allocate subpixel history buffer for hysteresis.");
				return false;
			}
		}

		if (packed_stage_changed || tighter_bounds_changed || sh_amortization_changed) {
			renderer._release_compiled_shaders();
			if (packed_stage_changed) {
				if (resource_device) {
					renderer.projection_buffers.release(resource_device);
				} else {
					renderer.projection_buffers.reset_state();
				}
			}
			renderer._invalidate_descriptor_cache();
		}

		return true;
	}

	void _setup_frame_timestamps() {
		if (!renderer.is_gpu_timestamp_capture_enabled()) {
			return;
		}
		// Bracket the whole render for coarse GPU timing. Only pre-flush markers survive on main RD;
		// post-flush markers may be discarded (see docs/GPU_TIMESTAMP_PROFILING.md).
		frame_timestamp_device = renderer._get_submission_device();
		if (!frame_timestamp_device) {
			frame_timestamp_device = resource_device;
		}
		if (frame_timestamp_device) {
			timestamp_label = "GaussianSplat_" + String::num_uint64(renderer.frame_state.current_frame_serial);
			frame_timestamp_device->capture_timestamp(timestamp_label + String("_Begin"));
			// Register with guard so early returns emit matching "_End" marker.
			scope_guard.set_timestamp_context(frame_timestamp_device, timestamp_label);
		}

		// NOTE: GaussianSplat_Begin/End timestamps are NOT captured because buffer_get_data()
		// in the prefix sum forces a flush that resets the timestamp buffer. Only TileOverlapCount
		// markers (pre-flush) can be read. See docs/GPU_TIMESTAMP_PROFILING.md.
	}

	uint32_t _resolve_effective_visible_splats() {
		// When using GPU-indirect dispatch, the actual visible splat count is
		// determined by the GPU and may exceed the CPU's stale readback value
		// (params.splat_count). The projection_buffer and other per-splat buffers
		// must be large enough for the maximum the GPU can produce, otherwise the
		// EMIT pass writes out-of-bounds causing tile corruption.
		return GaussianSplatting::overlap_effective_visible_splats(params.splat_count, params.max_visible_splats,
				renderer.instance_pipeline_buffers.indirect_dispatch_buffer.is_valid());
	}

	bool _validate_viewport_and_resources() {
		target_viewport = params.viewport_size;
		if (target_viewport.x <= 0 || target_viewport.y <= 0) {
			target_viewport = renderer.grid_state.viewport_size;
		}

		if (target_viewport.x <= 0 || target_viewport.y <= 0) {
			ERR_PRINT_ONCE("[TileRenderer] Invalid viewport size for tile renderer");
			return false;
		}

		requested_tile_size = params.tile_size > 0 ? params.tile_size : renderer.config_state.tile_size;
		if (renderer._ensure_resources(target_viewport, requested_tile_size, renderer.config_state.desired_output_format, params.grid_size) != OK) {
			GS_LOG_ERROR_DEFAULT("[TileRenderer] Failed to prepare GPU resources for rendering");
			return false;
		}

		effective_visible_splats = _resolve_effective_visible_splats();
		if (!params.hlod_relative) { renderer._ensure_global_projection_buffer(effective_visible_splats); }
		if (!params.hlod_relative) {
			renderer.subpixel_visibility_buffers.ensure_visibility_buffer(effective_visible_splats);
		} else if (renderer.subpixel_visibility_buffers.subpixel_visibility_size < uint64_t(MAX(effective_visible_splats, 1u)) * sizeof(uint32_t)) {
			renderer.last_hlod_refusal = "visibility_capacity";
			ERR_PRINT_ONCE("[TileRenderer] HLOD visibility exceeds its admitted scratch capacity.");
			return false;
		}

		if (!renderer.projection_buffers.projection_buffer.is_valid() ||
				!renderer.subpixel_visibility_buffers.subpixel_visibility_buffer.is_valid() ||
				!renderer.render_targets.output_texture.is_valid() || !renderer.get_output_texture().is_valid() ||
				!renderer.render_targets.normal_texture.is_valid()) {
			ERR_PRINT_ONCE("[TileRenderer] Tile renderer resources are not valid after initialization");
			return false;
		}

		if (!renderer._validate_tile_grid("render")) {
			return false;
		}

#ifdef DEV_ENABLED
		renderer._validate_resource_owner(renderer.projection_buffers.projection_buffer, renderer.projection_buffers.projection_buffer_owner, resource_device, "projection_buffer");
		renderer._validate_resource_owner(renderer.subpixel_visibility_buffers.subpixel_visibility_buffer, renderer.subpixel_visibility_buffers.subpixel_visibility_owner, resource_device, "subpixel_visibility_buffer");
		renderer._validate_resource_owner(renderer.debug_stats.debug_counter_buffer, renderer.debug_stats.debug_counter_owner, resource_device, "debug_counter_buffer");
		renderer._validate_resource_owner(renderer.debug_stats.overflow_statistics_buffer, renderer.debug_stats.overflow_stats_owner, resource_device, "overflow_statistics_buffer");
		renderer._validate_resource_owner(renderer.debug_stats.debug_splat_audit_buffer, renderer.debug_stats.debug_splat_audit_owner, resource_device, "debug_splat_audit_buffer");
		if (renderer.render_settings.global_sort_enabled) {
			renderer._validate_resource_owner(renderer.global_sort_resources.keys_buffer, renderer.global_sort_resources.buffer_owner, resource_device, "global_sort_buffers");
		}
		renderer._validate_local_owner(renderer.render_targets.output_texture, renderer.render_targets.output_texture_local_owner, resource_device, "output_texture");
		renderer._validate_local_owner(renderer.render_targets.depth_texture, renderer.render_targets.depth_texture_local_owner, resource_device, "depth_texture");
		renderer._validate_local_owner(renderer.render_targets.normal_texture, renderer.render_targets.normal_texture_local_owner, resource_device, "normal_texture");
		renderer._validate_local_owner(renderer.render_targets.resolved_texture, renderer.render_targets.resolved_texture_local_owner, resource_device, "resolved_texture");
		renderer._validate_local_owner(renderer.render_targets.resolved_depth_texture, renderer.render_targets.resolved_depth_texture_local_owner,
				resource_device, "resolved_depth_texture");
		renderer._validate_resource_owner(renderer.render_targets.output_texture_external, renderer.render_targets.output_texture_owner,
				renderer.render_targets.output_texture_owner.device, "output_texture_external");
		renderer._validate_resource_owner(renderer.render_targets.depth_texture_external, renderer.render_targets.depth_texture_owner,
				renderer.render_targets.depth_texture_owner.device, "depth_texture_external");
		renderer._validate_resource_owner(renderer.render_targets.resolved_texture_external, renderer.render_targets.resolved_texture_owner,
				renderer.render_targets.resolved_texture_owner.device, "resolved_texture_external");
		renderer._validate_resource_owner(renderer.render_targets.resolved_depth_texture_external, renderer.render_targets.resolved_depth_texture_owner,
				renderer.render_targets.resolved_depth_texture_owner.device, "resolved_depth_texture_external");
		if (renderer.shader_resources.shader_device) {
			uint64_t actual_device_id = renderer.shader_resources.shader_device->get_device_instance_id();
			if (renderer.shader_resources.shader_device_instance != actual_device_id) {
				ERR_PRINT(vformat("[TileRenderer] Shader device instance mismatch (expected=%s actual=%s)",
						String::num_uint64(renderer.shader_resources.shader_device_instance), String::num_uint64(actual_device_id)));
				DEV_ASSERT(renderer.shader_resources.shader_device_instance == actual_device_id);
			}
		}
#endif

		return true;
	}

	void _setup_diagnostics_state() {
		renderer.diagnostics.debug_dump_gpu_counters = params.debug_dump_gpu_counters;
		renderer.diagnostics.debug_gpu_counter_logs_enabled = params.debug_enable_gpu_counter_logs;
		renderer.diagnostics.debug_tile_logs_enabled = params.debug_enable_tile_logs;
		renderer.diagnostics.debug_tile_pipeline_logs_enabled = params.debug_enable_tile_pipeline_logs;
		renderer.diagnostics.debug_tile_dispatch_logs_enabled = params.debug_enable_tile_dispatch_logs;
		renderer.diagnostics.debug_frame_log_frequency = params.debug_frame_log_frequency;
		renderer.diagnostics.last_overlap_record_budget_effective = 0;
		renderer.diagnostics.last_overlap_keep_ratio = 1.0f;

		// Note: _clear_debug_counters() already called at function entry for clean state.
		// The second call in the global sort path is intentional to reset
		// counters before emit+raster passes for per-stage diagnostics.

		log_interval = renderer.diagnostics.debug_frame_log_frequency;
		tile_logs_enabled = renderer.diagnostics.debug_tile_logs_enabled && log_interval > 0;

#ifdef DEV_ENABLED
		static uint64_t render_entry_count = 0;
		render_entry_count++;
		if (tile_logs_enabled && (render_entry_count % static_cast<uint64_t>(log_interval) == 0)) {
			GS_LOG_RENDERER_DEBUG(vformat("[TileRenderer::render] ENTRY #%d buf_id=%d", render_entry_count,
					renderer.debug_stats.overflow_statistics_buffer.get_id()));
		}
#endif

	}

	bool _upload_param_buffer(float p_overlap_keep_ratio) {
		TileRenderParamsGPU params_gpu = renderer.params_builder.build_params(params, initial_overlap_record_count,
				resolved_total_gaussians, resource_device, p_overlap_keep_ratio);
#ifdef TESTS_ENABLED
		// GS-GAME-1 C1 names the frame whose SH cache it reads by this record.
		renderer.test_sh_frame.valid = true;
		renderer.test_sh_frame.serial = renderer.frame_state.current_frame_serial;
		renderer.test_sh_frame.bands = uint32_t(params_gpu.sh_config[0]);
		renderer.test_sh_frame.divisor = uint32_t(params_gpu.sh_config[1]);
		renderer.test_sh_frame.phase = uint32_t(params_gpu.sh_config[2]);
		renderer.test_sh_frame.force = params_gpu.sh_config[3] != 0.0f;
#endif

		uint32_t param_hash = hash_murmur3_buffer(&params_gpu, int(sizeof(TileRenderParamsGPU)));
		const RID param_buffer = renderer.uniform_buffers.param_uniform_buffer;
		const bool needs_update = !renderer.last_param_hash_valid ||
				renderer.last_param_hash != param_hash ||
				renderer.last_param_uniform_buffer != param_buffer;
		if (!needs_update) {
			return true;
		}

		Vector<uint8_t> param_data;
		// #798: unchecked by the compile-time-constant-count rule (gs_vector_alloc.h).
		param_data.resize(sizeof(TileRenderParamsGPU));
		std::memcpy(param_data.ptrw(), &params_gpu, sizeof(TileRenderParamsGPU));

		RenderingDevice *param_device = renderer.uniform_buffers.param_uniform_buffer_owner.device
				? renderer.uniform_buffers.param_uniform_buffer_owner.device
				: uniform_device;
		if (!param_device) {
			param_device = resource_device;
		}
		ERR_FAIL_NULL_V_MSG(param_device, false, "[TileRenderer] No RenderingDevice available to update parameter buffer contents");
		param_device->buffer_update(param_buffer, 0, param_data.size(), param_data.ptr());
		renderer.last_param_hash = param_hash;
		renderer.last_param_hash_valid = true;
		renderer.last_param_uniform_buffer = param_buffer;
		return true;
	}

	bool _build_and_upload_params() {
		uniform_device = renderer._acquire_submission_device();
		if (!uniform_device) {
			uniform_device = resource_device;
		}

		if (!uniform_device) {
			ERR_PRINT_ONCE("[TileRenderer] Unable to determine RenderingDevice for uniform updates");
			return false;
		}

#ifdef DEBUG_ENABLED
		// Pipeline debug logging disabled for performance (was gated by kLogPipelineDebug).
#endif

		if (!renderer._ensure_param_uniform_buffer(uniform_device)) {
			ERR_PRINT_ONCE("[TileRenderer] Failed to allocate parameter buffer");
			return false;
		}
		if (!_upload_param_buffer(overlap_keep_ratio)) {
			return false;
		}
		renderer._update_splat_audit_buffer(params);
		return true;
	}

	bool _setup_diagnostics_and_params() {
		_setup_diagnostics_state();
		return _build_and_upload_params();
	}

	bool _execute_global_sort_pipeline() {
		uint64_t assignment_start = OS::get_singleton()->get_ticks_usec();
		auto finish_assignment_metrics = [&]() {
			uint64_t assignment_end = OS::get_singleton()->get_ticks_usec();
			renderer.perf_metrics.tile_assignment_ms = (assignment_end - assignment_start) / 1000.0f;
			renderer.timing_state.last_setup_cpu_ms = renderer.perf_metrics.tile_assignment_ms;
		};

			if (renderer.render_settings.global_sort_enabled) {
				if (!_has_dispatch_work()) {
					renderer.diagnostics.last_overlap_binning_splats = 0u; // #1393: nothing binned
					renderer.diagnostics.last_overlap_record_count = 0;
					renderer.diagnostics.last_overlap_record_budget_effective = renderer._get_effective_overlap_capacity();
					renderer.diagnostics.last_overlap_keep_ratio = 1.0f;
					finish_assignment_metrics();
					return true;
				}

				bool debug_sync_requested = false;
#ifdef DEBUG_ENABLED
					debug_sync_requested = (g_gpu_sorting_config.enable_prefix_readback || g_gpu_sorting_config.debug_validate_prefix) &&
							!g_gpu_sorting_config.profiling_preserve_gpu_timestamps;
#endif
				const gs_sort_policy::ReadbackPolicy readback_policy =
						gs_sort_policy::resolve_readback_policy(debug_sync_requested,
								g_gpu_sorting_config.profiling_preserve_gpu_timestamps);
				const bool allow_sync_readback = readback_policy.allow_sync_readback;

				// Async auto-resize: If the previous frame detected overflow via async readback,
				// proactively resize buffers BEFORE the count pass. This allows disabling sync
				// readback for a pure GPU-driven pipeline with no CPU stalls.
				const auto overflow_recovery = GaussianSplatting::overlap_overflow_recovery_plan(params.hlod_relative,
						renderer.async_readback.overflow_state.first_frame_complete, renderer.async_readback.overflow_state.overflow_detected,
						renderer.async_readback.overflow_state.last_unclamped_total);
				if (overflow_recovery.handle_overflow) {
					const uint32_t needed = overflow_recovery.requested_records;
					if (needed > renderer.global_sort_resources.capacity) {
						if (renderer.diagnostics.debug_tile_logs_enabled) {
							GS_LOG_GPU_SORT_DEBUG(vformat("[TileRenderer] Async auto-resize: overflow detected (unclamped=%d, capacity=%d), resizing to %d",
									renderer.async_readback.overflow_state.last_unclamped_total, renderer.global_sort_resources.capacity, needed));
						}
						renderer._ensure_global_sort_resources(needed);
					}
					// Clear the overflow flag after handling to prevent repeated resizes.
					renderer.async_readback.overflow_state.overflow_detected = false;
				}
				// Demand-driven sizing (BV-10 E3): visible * measured records/splat, or a small seed
				// before the first measurement. A close-up can cover 100+ tiles per splat, which is
				// why the seed is not trusted: the first frame takes one synchronous overlap sample
				// below and grows in the same frame, so the seed never drops a record.
				// Use effective_visible_splats (accounts for max_visible_splats from instance pipeline)
				// to avoid undersized initial allocation when CPU readback is stale.
				GaussianSplatting::OverlapFrameSizingInput sizing_input;
				sizing_input.splat_count = params.splat_count;
				sizing_input.effective_visible_splats = effective_visible_splats;
				sizing_input.current_cpu_draw_domain_count = params.hlod_relative ? 0u : params.current_cpu_draw_domain_count;
				sizing_input.sampled_records = renderer.async_readback.overflow_state.sampled_records;
				sizing_input.sampled_cpu_draw_domain_count = renderer.async_readback.overflow_state.sampled_cpu_draw_domain_count;
				sizing_input.total_gaussians = params.total_gaussians;
				sizing_input.capacity = renderer.global_sort_resources.capacity;
				sizing_input.measured_records_per_splat_q8 = renderer.global_sort_resources.measured_records_per_splat_q8;
				sizing_input.adaptive_overlap_floor = _get_adaptive_overlap_budget_floor(&renderer);
				sizing_input.adaptive_has_history = sizing_input.adaptive_overlap_floor > 0u && _adaptive_overlap_budget_has_history(&renderer);
				const auto sizing_plan = GaussianSplatting::overlap_frame_sizing_plan(sizing_input);
				const uint32_t overlap_base_count = sizing_plan.overlap_base_count;
				if (sizing_plan.bootstrap_floor_applied && renderer.diagnostics.debug_tile_logs_enabled) {
					GS_LOG_GPU_SORT_DEBUG(vformat("[TileRenderer] Bootstrap overlap estimate: splat_count=%u total_gaussians=%u estimate=%u",
							params.splat_count, params.total_gaussians, sizing_plan.bootstrap_estimate));
				}
					if (!params.hlod_relative) { renderer._ensure_global_sort_resources(sizing_plan.requested_records, true); }
					else if (renderer.global_sort_resources.capacity != 0u) {
						// The HLOD route sizes this storage itself and grows it only on demand, so a key-layout change (the
						// binning shaders are already rebuilt for it) must rebuild it here, at the same capacity: kept at the
						// old layout it would receive keys written in the new one.
						const SortKeyConfig desired = renderer._get_effective_sort_key_config();
						const SortKeyConfig &held = renderer.global_sort_resources.key_config;
						// The same for the tile buffers (16 bytes a tile): a frame that replaced the grid without them would otherwise be
						// followed by refused ones for as long as the size stays (#1844).
						if (desired.key_bits != held.key_bits || desired.tile_bits != held.tile_bits || desired.depth_bits != held.depth_bits ||
								desired.enable_tie_breaker != held.enable_tie_breaker ||
								renderer.global_sort_resources.tile_buffer_tiles != renderer.grid_state.allocated_tiles) {
							renderer._ensure_global_sort_resources(renderer.global_sort_resources.capacity);
						}
					}
					// The one synchronous overlap sample of the bootstrap (policy allow_sync_bootstrap,
					// same rule as the instance-count bootstrap): it gives the prefix pass a real total
					// so the same-frame grow below runs. STRICT_ASYNC profiling keeps its timestamps
					// instead and grows from the async overflow path a few frames later.
					const bool camera_cut = !params.hlod_relative && params.track_camera_cuts &&
							renderer.camera_cut_detector.update(params.world_to_camera_transform.affine_inverse(),
									params.projection, params.viewport_size, params.camera_cut_hint_generation);
					const auto measurement = GaussianSplatting::overlap_measurement_decision(params.hlod_relative,
							overlap_base_count > 0u, allow_sync_readback, readback_policy.allow_sync_bootstrap,
							renderer.global_sort_resources.overlap_bootstrap_sampled, camera_cut);
					// Owner-approved #1444 exception: one blocking demand sample on a cut,
					// including timestamp-preserving profiling. Continuous frames stay async.
					const bool overlap_cut_sample = measurement.cut;
					const bool overlap_sync_measurement = measurement.sync;
					double cut_readback_cpu_wall_ms = 0.0;
				renderer.global_sort_resources.advance_tile_counts_buffer();
			tile_counts_buffer_advanced = true;
			if (renderer.global_sort_resources.capacity == 0 ||
					!renderer.global_sort_resources.keys_buffer.is_valid() || !renderer.global_sort_resources.values_buffer.is_valid() ||
					!renderer.global_sort_resources.get_tile_counts_buffer().is_valid() || !renderer.global_sort_resources.tile_ranges_buffer.is_valid() ||
					!renderer.global_sort_resources.indirect_dispatch_buffer.is_valid() ||
					!renderer.shader_resources.tile_binning_count_pipeline.is_valid()) {
				GS_LOG_ERROR_DEFAULT("[TileRenderer] Global composite sort enabled but resources are unavailable");
				// #586: this exit REJECTS the frame (run() returns an invalid RID, nothing is
				// presented), so it is accounted like the choke-point reject below. It is the
				// exit a VRAM-pressure sorter failure takes: ensure_resources() sets
				// sorter_recreated on every disable_sorter(), which frees the key/value/tile
				// buffers, and the same pressure that failed create_sorter() then fails their
				// reallocation, so the frame lands here rather than at the choke point.
				return _reject_global_composite_frame(
						GaussianSplatting::UnsortedCompositeReason::GLOBAL_SORT_RESOURCES_UNAVAILABLE, 0,
						assignment_start, /* p_binning_stages_ran = */ false);
			}
			// NOTE: The UNSORTED-output accounting (unsorted_composite_frames + its throttled
			// WARN) lives at the SINGLE CHOKE POINT below (search "SINGLE CHOKE POINT"), NOT
			// here. This pre-binning point is BEFORE several early-returns (uniform-set
			// acquisition, tile-range build), so a missing sorter here does not yet imply the
			// frame would have rasterized unsorted content — and nothing is rasterized at all
			// when the check above fires, so there are no wrong pixels to count. The root
			// cause is already logged once at sorter-enable time by
			// TileGlobalSortResources::ensure_resources/disable_sorter.

			// Pass 1: count overlaps per tile.
			renderer.binning_stage.clear_tile_counts(resource_device);
			// Zero the subpixel_visibility buffer so EMIT cannot read a stale
			// "visible=1" from a previous frame when COUNT took an early
			// return (conic invalid, distance cull, eigen reject, etc.) and
			// never wrote its decision for this splat. A stale visible=1 made
			// EMIT process tiles that COUNT had not counted, which exceeded
			// the per-tile prefix-scan allocation (range.y) and was the
			// primary source of per-tile clamp spikes on the corridor proof.
			if (renderer.subpixel_visibility_buffers.subpixel_visibility_buffer.is_valid() &&
					renderer.subpixel_visibility_buffers.subpixel_visibility_size > 0 &&
					resource_device) {
				resource_device->buffer_clear(
						renderer.subpixel_visibility_buffers.subpixel_visibility_buffer,
						0, renderer.subpixel_visibility_buffers.subpixel_visibility_size);
			}

			TileBinningStage::BinningUniformSets count_sets;
			renderer.binning_stage.prepare_count_uniform_sets(uniform_device, params.gaussian_buffer, params.sorted_indices, params, count_sets);
			if (!count_sets.param_uniform_set.is_valid()) {
				GS_LOG_ERROR_DEFAULT("[TileRenderer] Failed to acquire binning parameter uniform set (count pass)");
				return false;
			}

			if (!count_sets.buffer_uniform_set.is_valid()) {
				GS_LOG_ERROR_DEFAULT("[TileRenderer] Failed to acquire binning buffer uniform set (count pass)");
				return false;
			}

			// Sync only when prefix readback/validation is enabled.
			renderer.async_readback.overflow_state.count_cpu_draw_domain_count = sizing_input.current_cpu_draw_domain_count;
			renderer._dispatch_tile_binning_count(params.splat_count, count_sets.buffer_uniform_set, count_sets.param_uniform_set,
					count_sets.lighting_uniform_set,
					uniform_device, allow_sync_readback);

			uint32_t overlap_record_count = 0;
			uint32_t raw_overlap_record_count = 0;
			if (!renderer._update_global_tile_ranges(params.gaussian_buffer, params.sorted_indices, uniform_device, overlap_record_count,
						raw_overlap_record_count, overlap_sync_measurement,
						overlap_cut_sample ? &cut_readback_cpu_wall_ms : nullptr)) {
				GS_LOG_ERROR_DEFAULT("[TileRenderer] Failed to build global tile ranges for rasterization");
				return false;
			}
			if (overlap_sync_measurement) {
				renderer.global_sort_resources.overlap_bootstrap_sampled = true;
				if (!params.hlod_relative && params.track_camera_cuts) {
					renderer.camera_cut_detector.measurement_completed();
				}
			}
			if (overlap_cut_sample) {
				++renderer.overlap_sync_cut_count;
				renderer.overlap_sync_cut_last_frame = renderer.frame_state.current_frame_serial;
				renderer.overlap_sync_cut_readback_cpu_wall_ms = cut_readback_cpu_wall_ms;
				renderer.overlap_sync_cut_transform = params.world_to_camera_transform.affine_inverse();
			}
			// Feed the adaptive budget only REAL overlap measurements. On the default
			// async path the first frames report raw_overlap_record_count = effective
			// capacity (a sizing fallback, not a measurement) until the one-frame-late
			// readback lands; folding that spike into the budget peak would inflate it
			// and, because the budget only decays ~10%/120 frames, the shrink could not
			// converge for ~1-2k frames. Sync readback always yields a real value; in
			// async, wait for the first completed readback. Until then keep the existing
			// suggestion (frame-start estimate stays on the demand-driven seed).
			const bool have_real_overlap_measurement =
					overlap_sync_measurement || renderer.async_readback.overflow_state.first_frame_complete;
			auto note_measured_overlap_rate = [&](uint32_t p_raw_records) {
				const uint32_t rate_q8 = GaussianSplatting::overlap_records_per_splat_q8(p_raw_records, overlap_base_count);
				if (rate_q8 > 0u) {
					renderer.global_sort_resources.measured_records_per_splat_q8 = rate_q8;
				}
			};
			if (have_real_overlap_measurement) {
				note_measured_overlap_rate(raw_overlap_record_count);
			}
			const uint32_t adaptive_overlap_budget_suggested = have_real_overlap_measurement
					? _update_adaptive_overlap_budget(&renderer, raw_overlap_record_count)
					: _get_adaptive_overlap_budget_suggestion(&renderer);
#ifdef DEV_ENABLED
			if (renderer.diagnostics.debug_tile_pipeline_logs_enabled) {
				static int overlap_debug_log_counter = 0;
					if (++overlap_debug_log_counter == 1 || (overlap_debug_log_counter % MAX(1, renderer.diagnostics.debug_frame_log_frequency) == 0)) {
						GS_LOG_GPU_SORT_DEBUG(vformat("[OVERLAP] frame=%d splats=%d overlap=%d raw=%d capacity=%d adaptive_suggested=%d adaptive_enabled=%s",
								int(renderer.frame_state.current_frame_serial), params.splat_count,
								overlap_record_count, raw_overlap_record_count, renderer.global_sort_resources.capacity,
								adaptive_overlap_budget_suggested,
								g_gpu_sorting_config.adaptive_overlap_budget_enabled ? "yes" : "no"));
					}
				}
#endif

			// Ensure sort buffers can hold the actual overlap count from prefix scan.
			// Without this, the initial estimate (splat_count * 50) may be too small
			// for close-up views where splats cover 100+ tiles each, causing the
				// prefix scan to clamp and truncate tile allocations.
				uint32_t overlap_capacity_request = MAX(overlap_record_count, raw_overlap_record_count);
				if (adaptive_overlap_budget_suggested > 0u) {
					overlap_capacity_request = MAX(overlap_capacity_request, adaptive_overlap_budget_suggested);
				}
				// Record the MEASURED overlap demand for the next frame's bounded-shrink
				// hysteresis. Use raw_overlap_record_count (the unclamped overlap total —
				// the real prefix sum in the sync path, the async last_unclamped_total
				// otherwise) plus any adaptive suggestion, but NOT overlap_record_count:
				// on the default async path that field is the effective CAPACITY (a sizing
				// value), so folding it in here would pin last_observed_demand >= capacity
				// and the shrink gate (capacity > effective_demand) could never open. Until
				// the first real measurement lands, raw falls back to capacity, which keeps
				// the shrink correctly disabled rather than firing on a guess.
				const uint32_t measured_overlap_demand_raw = raw_overlap_record_count;
				uint32_t measured_overlap_demand = raw_overlap_record_count;
				if (adaptive_overlap_budget_suggested > 0u) {
					measured_overlap_demand = MAX(measured_overlap_demand, adaptive_overlap_budget_suggested);
				}
				renderer.global_sort_resources.last_observed_demand = measured_overlap_demand;
			if (!params.hlod_relative && overlap_capacity_request > renderer.global_sort_resources.capacity) {
				const uint64_t gen_before = renderer.descriptor_generation;
				renderer._ensure_global_sort_resources(overlap_capacity_request, true);

				if (renderer.descriptor_generation > gen_before) {
					// Descriptor cache was invalidated: buffers were reallocated.
					// Re-run COUNT + PREFIX so the new buffers contain valid data.
					renderer.global_sort_resources.advance_tile_counts_buffer();
					renderer.binning_stage.clear_tile_counts(resource_device);
					// Same stale-visibility guard as the initial COUNT dispatch.
					if (renderer.subpixel_visibility_buffers.subpixel_visibility_buffer.is_valid() &&
							renderer.subpixel_visibility_buffers.subpixel_visibility_size > 0 &&
							resource_device) {
						resource_device->buffer_clear(
								renderer.subpixel_visibility_buffers.subpixel_visibility_buffer,
								0, renderer.subpixel_visibility_buffers.subpixel_visibility_size);
					}

					renderer.binning_stage.prepare_count_uniform_sets(uniform_device,
							params.gaussian_buffer, params.sorted_indices, params, count_sets);
					if (!count_sets.param_uniform_set.is_valid() || !count_sets.buffer_uniform_set.is_valid()) {
						GS_LOG_ERROR_DEFAULT("[TileRenderer] Failed to re-acquire binning uniform sets after resize");
						return false;
					}

					renderer.async_readback.overflow_state.count_cpu_draw_domain_count = sizing_input.current_cpu_draw_domain_count;
					renderer._dispatch_tile_binning_count(params.splat_count,
							count_sets.buffer_uniform_set, count_sets.param_uniform_set,
							count_sets.lighting_uniform_set, uniform_device, allow_sync_readback);

					overlap_record_count = 0;
					raw_overlap_record_count = 0;
					if (!renderer._update_global_tile_ranges(params.gaussian_buffer, params.sorted_indices,
								uniform_device, overlap_record_count, raw_overlap_record_count,
								overlap_cut_sample ? false : overlap_sync_measurement)) {
						GS_LOG_ERROR_DEFAULT("[TileRenderer] Failed to rebuild tile ranges after buffer resize");
						return false;
					}
					if (overlap_cut_sample) {
						// COUNT is unchanged; PREFIX rebuilt GPU ranges/indirect dispatch for
						// the new capacity. Keep the real sample, without a second sync wait.
						raw_overlap_record_count = measured_overlap_demand_raw;
						overlap_record_count = MIN(raw_overlap_record_count, renderer._get_effective_overlap_capacity());
					}
					_update_adaptive_overlap_budget(&renderer, raw_overlap_record_count);
					if (have_real_overlap_measurement) {
						note_measured_overlap_rate(raw_overlap_record_count);
					}
				}
			}

			const uint32_t effective_overlap_capacity = renderer._get_effective_overlap_capacity();
			if (effective_overlap_capacity == 0) {
				GS_LOG_ERROR_DEFAULT("[TileRenderer] Effective overlap capacity is zero in global sort mode");
				return false;
			}

			renderer.diagnostics.last_overlap_record_count = overlap_record_count;
			// #1393: the frame's splat count for tile binning (on the GPU-indirect instance route the
			// last read-back visible count), paired with the frame's overflow_splats_aggregated by the
			// drop-signal poll: records per splat.
			renderer.diagnostics.last_overlap_binning_splats = params.splat_count;

			// NOTE: GaussianSplat_Begin/End markers are NOT captured here because they would
			// be in the post-flush timestamp buffer and cannot be read back. Only TileOverlapCount
			// markers (pre-flush) are accessible. See docs/GPU_TIMESTAMP_PROFILING.md.

			renderer.diagnostics.last_overlap_record_budget_effective = effective_overlap_capacity;
			renderer.diagnostics.last_overlap_keep_ratio = overlap_keep_ratio;

			renderer.global_sort_resources.mark_tile_counts_dirty();

			// Reset debug counters so diagnostics reflect emit+raster passes only.
			renderer._clear_debug_counters();

			// Overlap count is read from global_sort_resources.indirect_dispatch_buffer in emit/raster shaders.

			// Pass 2: emit overlap records into the global key/value arrays.
			// Clear tile_counts before EMIT - the shader reuses it as a per-tile cursor (starting from 0)
			// to track write offsets within each tile's range. Without this clear, the cursor would
			// start at the count value from the COUNT pass instead of 0.
			renderer.binning_stage.clear_tile_counts(resource_device);

			TileBinningStage::BinningUniformSets emit_sets;
			renderer.binning_stage.prepare_emit_uniform_sets(uniform_device, params.gaussian_buffer, params.sorted_indices, params, emit_sets);
			if (!emit_sets.param_uniform_set.is_valid()) {
				GS_LOG_ERROR_DEFAULT("[TileRenderer] Failed to acquire binning parameter uniform set (emit pass)");
				return false;
			}

			if (!emit_sets.buffer_uniform_set.is_valid()) {
				GS_LOG_ERROR_DEFAULT("[TileRenderer] Failed to acquire binning buffer uniform set (emit pass)");
				return false;
			}

			renderer._dispatch_tile_binning(params.splat_count, emit_sets.buffer_uniform_set, emit_sets.param_uniform_set,
					emit_sets.lighting_uniform_set,
					uniform_device, allow_sync_readback);

			// GPU-driven sorting: shaders read element_count directly from indirect buffer.
			// No CPU readback needed - the GPU wrote the count during prefix scan.
			// In async mode overlap_record_count can be stale, so allow indirect-backed
			// paths to proceed even when CPU splat_count transiently reports zero.
			const bool has_instance_indirect = renderer.instance_pipeline_buffers.indirect_dispatch_buffer.is_valid();
			// SINGLE source of truth for "there is translucent content to composite this
			// frame". The sort gate below AND the unsorted-output counter at the choke
			// point both derive from this one value, so the counter's notion of "work"
			// can never drift from the sort's (#586: an earlier revision re-derived it and
			// dropped the indirect term, silently missing every GPU-driven frame).
			const bool has_translucent_work = GaussianSplatting::global_composite_has_translucent_work(
					allow_sync_readback, overlap_record_count, params.splat_count, has_instance_indirect);
			const bool should_attempt_sort = renderer.global_sort_resources.sorter.is_valid() && has_translucent_work;
			// What happened at the dispatch site; classified once, below.
			GaussianSplatting::GlobalSortAttemptOutcome sort_outcome =
					GaussianSplatting::GlobalSortAttemptOutcome::NOT_ATTEMPTED;
			int sort_dispatch_error = 0;
			// Reset only CPU dispatch and timestamp range — leave the GPU
			// timing fields alone, since the standard timestamp resolution
			// path (_resolve_timestamp_range / async parser) populates them
			// when the sort actually runs.
			renderer.timing_state.last_overlap_sort_cpu_dispatch_ms = 0.0f;
			renderer.timing_state.overlap_sort_cpu_dispatch_valid = false;
			renderer.timing_state.overlap_sort_timestamp.reset();
			// PERF: Use sort_indirect_async to avoid blocking CPU on GPU sort completion.
			if (should_attempt_sort) {
#ifdef DEV_ENABLED
				if (!allow_sync_readback && overlap_record_count == 0 && params.splat_count > 0 && renderer.diagnostics.debug_tile_logs_enabled) {
					static uint64_t stale_overlap_sort_log_counter = 0;
					stale_overlap_sort_log_counter++;
					const int stale_log_interval = MAX(1, renderer.diagnostics.debug_frame_log_frequency);
					if (stale_overlap_sort_log_counter == 1 || (stale_overlap_sort_log_counter % uint64_t(stale_log_interval) == 0)) {
						GS_LOG_GPU_SORT_DEBUG(vformat("[TileRenderer] Async overlap estimate is zero (splats=%d), still dispatching indirect sort",
								params.splat_count));
					}
				}
#endif
				const uint64_t sort_dispatch_start_usec = OS::get_singleton()->get_ticks_usec();
				renderer.global_sort_resources.sorter->set_pending_frame_label_serial(
						renderer.frame_state.current_frame_serial);
				// #1544: the total-order pass runs inside the sort's compute list, after its last pass.
				renderer.debug_stats.tile_order_pass_recorded = false;
				TileRenderer *order_owner = &renderer;
				renderer.global_sort_resources.sorter->set_post_sort_recorder(
						[order_owner](RenderingDevice *p_device, RD::ComputeListID p_list) {
							return order_owner->_record_tile_order_pass(p_device, p_list);
						});
				uint64_t sort_timeline = renderer.global_sort_resources.sorter->sort_indirect_async(
						renderer.global_sort_resources.keys_buffer,
						renderer.global_sort_resources.values_buffer,
						renderer.global_sort_resources.indirect_dispatch_buffer);
				const LastSortGpuTimestamp sort_ts = renderer.global_sort_resources.sorter->get_last_sort_gpu_timestamp();
				if (sort_ts.valid && sort_ts.device != nullptr) {
					renderer.timing_state.overlap_sort_timestamp.device = sort_ts.device;
					renderer.timing_state.overlap_sort_timestamp.start_index = sort_ts.start_index;
					renderer.timing_state.overlap_sort_timestamp.end_index = sort_ts.end_index;
					renderer.timing_state.overlap_sort_timestamp.label = "TileOverlapSort";
				}
				sort_outcome = GaussianSplatting::GlobalSortAttemptOutcome::SUBMITTED;
				if (sort_timeline == 0) {
					if (readback_policy.allow_sync_sort_fallback) {
						renderer.perf_metrics.sort_sync_fallback_count++;
						Error sort_err = renderer.global_sort_resources.sorter->sort_indirect(
								renderer.global_sort_resources.keys_buffer,
								renderer.global_sort_resources.values_buffer,
								renderer.global_sort_resources.indirect_dispatch_buffer);
						// Record the outcome only; the unsorted-output accounting (counter +
						// throttled WARN) is owned by the single choke point after this block,
						// so this failure mode cannot be added without being counted.
						sort_outcome = (sort_err == OK)
								? GaussianSplatting::GlobalSortAttemptOutcome::SYNC_FALLBACK_OK
								: GaussianSplatting::GlobalSortAttemptOutcome::SYNC_FALLBACK_FAILED;
						sort_dispatch_error = int(sort_err);
					} else {
						sort_outcome = GaussianSplatting::GlobalSortAttemptOutcome::NOT_SUBMITTED;
					}
				}
				renderer.global_sort_resources.sorter->set_post_sort_recorder(nullptr);
				// #1544: a sorted frame whose sorter did not run the total-order pass is counted and
				// warned about, never passed off as ordered.
				const bool sort_ran = sort_outcome == GaussianSplatting::GlobalSortAttemptOutcome::SUBMITTED ||
						sort_outcome == GaussianSplatting::GlobalSortAttemptOutcome::SYNC_FALLBACK_OK;
				// #1544 (A2b-1): the sort order contract reads the stability of the sorter that ran.
				if (sort_ran) {
					const bool overlap_stable = renderer.global_sort_resources.sorter->is_stable_sort();
					renderer.debug_stats.overlap_sort_report.record(overlap_stable,
							renderer.global_sort_resources.sorter->get_algorithm_name());
					if (!overlap_stable && renderer.debug_stats.overlap_sort_report.not_stable_sorts == 1u) {
						GS_LOG_WARN_DEFAULT(vformat("[TileRenderer] #1544: the overlap sort ran on an unstable sorter (%s); the sort order contract reports instanced_sort_not_stable",
								renderer.global_sort_resources.sorter->get_algorithm_name()));
					}
				}
				if (sort_ran && !renderer.debug_stats.tile_order_pass_recorded) {
					const uint64_t missing = ++renderer.debug_stats.tile_order_pass_missing_frames;
					if (missing == 1u) {
						GS_LOG_WARN_DEFAULT("[TileRenderer] #1544: the overlap sort ran without its total-order pass; equal-key records keep their emit order this frame (tile_order_pass_missing_frames)");
					}
				}
				if (allow_sync_readback) {
					renderer._flush_pending_submission(true);
				}
				const uint64_t sort_dispatch_end_usec = OS::get_singleton()->get_ticks_usec();
				renderer.timing_state.last_overlap_sort_cpu_dispatch_ms = float(sort_dispatch_end_usec - sort_dispatch_start_usec) / 1000.0f;
				renderer.timing_state.overlap_sort_cpu_dispatch_valid = true;
			}

			// ---------------------------------------------------------------------
			// SINGLE CHOKE POINT for the unsorted-output decision (#586).
			//
			// Every way this frame can end up compositing translucent splats in the
			// wrong order funnels through here, because the decision is derived from
			// the one `has_translucent_work` value and the one `sort_outcome` value
			// rather than being re-tested at each failure site. Do NOT add an
			// increment anywhere else: add a GlobalSortAttemptOutcome instead, which
			// classify_unsorted_composite() then forces you to classify.
			//
			// #586 FIX: a FATAL reason (the "no sorter exists" class, see
			// unsorted_composite_must_reject_frame in sort_fallback_policy.h) now
			// REJECTS the frame: we return false, run() returns an invalid RID and the
			// caller presents nothing this frame — the same "output is disabled for this
			// frame" contract the output-ownership reject in TileRasterizer already uses.
			// Presenting nothing is honest; presenting wrong alpha ordering dressed as a
			// normal render is not. Non-fatal (transient) reasons keep the previous
			// behaviour: counter + throttled WARN, frame still presented.
			//
			// The reject happens HERE rather than before binning on purpose: this is the
			// only point where the authoritative `has_translucent_work` predicate exists
			// (in sync-readback mode it needs the post-count overlap-record total).
			// Bailing earlier would need a second, drifting copy of that predicate — the
			// exact defect the choke-point design exists to prevent. The cost is one
			// wasted count/emit dispatch on a frame that is not presented, only in the
			// already-degraded state; an early exit after a queued binning dispatch is an
			// established pattern in this function (the tile-range failures above).
			//
			// sorter_missing_logged is deliberately untouched: it belongs to
			// disable_sorter as the one-shot guard for the ROOT-CAUSE line emitted at
			// sorter-enable time.
			// ---------------------------------------------------------------------
			const GaussianSplatting::UnsortedCompositeReason unsorted_reason =
					GaussianSplatting::classify_unsorted_composite(has_translucent_work, sort_outcome);
			if (GaussianSplatting::unsorted_composite_must_reject_frame(unsorted_reason)) {
				return _reject_global_composite_frame(unsorted_reason, sort_dispatch_error,
						assignment_start, /* p_binning_stages_ran = */ true);
			}
			// A correctly ORDERED composite was dispatched for this frame's translucent
			// content; if the frame goes on to publish, run() closes any open sorter-failure
			// episode (#586 PR 2). Derived from the same two inputs as the reject decision.
			sorted_composite_dispatched = has_translucent_work &&
					(sort_outcome == GaussianSplatting::GlobalSortAttemptOutcome::SUBMITTED ||
							sort_outcome == GaussianSplatting::GlobalSortAttemptOutcome::SYNC_FALLBACK_OK);
			if (unsorted_reason != GaussianSplatting::UnsortedCompositeReason::NONE) {
				const uint64_t unsorted_frames = ++renderer.perf_metrics.unsorted_composite_frames;
				renderer.perf_metrics.unsorted_composite_last_reason = uint8_t(unsorted_reason);
				if (GaussianSplatting::should_warn_unsorted_composite(unsorted_frames)) {
					if (sort_dispatch_error != 0) {
						GS_LOG_WARN_DEFAULT(vformat(
								"[TileRenderer] Global composite rasterizing UNSORTED tiles (INCORRECT alpha order): %s (err=%d) — %d frame(s) so far",
								GaussianSplatting::unsorted_composite_reason_name(unsorted_reason),
								sort_dispatch_error, int(unsorted_frames)));
					} else {
						GS_LOG_WARN_DEFAULT(vformat(
								"[TileRenderer] Global composite rasterizing UNSORTED tiles (INCORRECT alpha order): %s (policy=%s) — %d frame(s) so far",
								GaussianSplatting::unsorted_composite_reason_name(unsorted_reason),
								gs_sort_policy::mode_name(readback_policy.mode), int(unsorted_frames)));
					}
				}
			}

			// GPU-driven: sort reads element_count directly from global_sort_resources.indirect_dispatch_buffer.
		}

		finish_assignment_metrics();

		// Note: On main RD, compute→raster synchronization is handled automatically by command ordering.
		// sync() only works on local devices and isn't needed here since compute_list_end() ensures
		// compute work completes before subsequent draw list operations.

		return true;
	}

	bool _select_and_prepare_raster_path() {
		RID state_uniform = params.interactive_state_uniform.is_valid() ? params.interactive_state_uniform : renderer._get_default_state_uniform(uniform_device);
		const bool blend_dependent_path = !params.force_solid_coverage && params.splat_count > 0;
		const bool valid_sorted_indices_for_blend = params.sorted_indices.is_valid() && resolved_total_gaussians > 0;
		if (blend_dependent_path && !valid_sorted_indices_for_blend) {
			use_compute_raster = false;
			raster_reason = "Fragment fallback: blend-dependent raster requires valid sorted indices";
			renderer.perf_metrics.sorted_indices_blend_fallback_active = true;
			renderer.perf_metrics.sorted_indices_blend_fallback_reason = raster_reason;
		} else {
			RasterDecision raster_decision = renderer._evaluate_raster_path(uniform_device);
			use_compute_raster = raster_decision.use_compute;
			raster_reason = raster_decision.reason;
			renderer.perf_metrics.sorted_indices_blend_fallback_active = false;
			renderer.perf_metrics.sorted_indices_blend_fallback_reason = String();
		}
		raster_sets = TileRasterizerStage::RasterUniformSets{};
		if (use_compute_raster) {
			if (!renderer.raster_stage.prepare_compute_uniform_sets(uniform_device, state_uniform, params.gaussian_buffer,
						params.sorted_indices, raster_sets)) {
				use_compute_raster = false;
				raster_reason = "Compute raster fallback: uniform set acquisition failed";
			}
		}
		if (!use_compute_raster) {
			renderer.raster_stage.prepare_fragment_uniform_sets(uniform_device, state_uniform, params.gaussian_buffer,
					params.sorted_indices, raster_sets);
			if (!raster_sets.param_uniform_set.is_valid()) {
				GS_LOG_ERROR_DEFAULT("[TileRenderer] Failed to acquire raster parameter uniform set");
				return false;
			}
			if (!raster_sets.buffer_uniform_set.is_valid()) {
				GS_LOG_ERROR_DEFAULT("[TileRenderer] Failed to acquire raster buffer uniform set");
				return false;
			}
		}

		renderer._log_raster_path_decision({ use_compute_raster, raster_reason });
		renderer.perf_metrics.last_raster_used_compute = use_compute_raster;
		return true;
	}

	RasterDispatchResult _dispatch_rasterization() {
		RasterDispatchResult result = RasterDispatchResult::FAILED;
		uint64_t raster_start = OS::get_singleton()->get_ticks_usec();
		RID buffer_uniform_set = raster_sets.buffer_uniform_set;
#ifdef TESTS_ENABLED
		const int failure_mode = renderer.test_fail_next_raster_dispatch;
		renderer.test_fail_next_raster_dispatch = 0;
		const RID saved_compute_pipeline = renderer.shader_resources.tile_raster_compute_pipeline;
		const RID saved_fragment_shader = renderer.shader_resources.tile_raster_shader;
		const uint64_t saved_generation = renderer.shader_resources.shader_device_instance;
		if (failure_mode == 1) {
			buffer_uniform_set = RID();
		} else if (failure_mode == 2) {
			renderer.shader_resources.tile_raster_compute_pipeline = RID();
			renderer.shader_resources.tile_raster_shader = RID();
		} else if (failure_mode == 3) {
			renderer.shader_resources.shader_device_instance++;
		}
#endif
		if (use_compute_raster) {
#ifdef DEV_ENABLED
			static uint64_t compute_raster_log_counter = 0;
			compute_raster_log_counter++;
			if (renderer.diagnostics.debug_tile_logs_enabled &&
					(compute_raster_log_counter == 1 ||
							(log_interval > 0 && (compute_raster_log_counter % static_cast<uint64_t>(log_interval) == 0)))) {
				GS_LOG_RENDERER_DEBUG(vformat("[TileRenderer] Using COMPUTE rasterizer: tiles=%dx%d splats=%d format=%d",
						renderer.grid_state.tiles_x, renderer.grid_state.tiles_y, params.splat_count, int(renderer.config_state.output_format)));
			}
#endif
			result = renderer._dispatch_tile_rasterizer_compute(params.splat_count, buffer_uniform_set, raster_sets.param_uniform_set,
					raster_sets.image_uniform_set, uniform_device);
		} else {
			// Fragment shader path: uses render pipeline with framebuffer attachments.
			result = renderer._dispatch_tile_rasterizer(params.splat_count, buffer_uniform_set, raster_sets.param_uniform_set, uniform_device);
		}
#ifdef TESTS_ENABLED
		renderer.debug_stats.membership_after_raster(uniform_device, buffer_uniform_set, raster_sets.param_uniform_set,
		                                             result == RasterDispatchResult::RECORDED);
		renderer.shader_resources.tile_raster_compute_pipeline = saved_compute_pipeline;
		renderer.shader_resources.tile_raster_shader = saved_fragment_shader;
		renderer.shader_resources.shader_device_instance = saved_generation;
#endif
		uint64_t raster_end = OS::get_singleton()->get_ticks_usec();
		renderer.perf_metrics.rasterization_ms = (raster_end - raster_start) / 1000.0f;
		if (result == RasterDispatchResult::RECORDED) {
			if (use_compute_raster) {
				renderer.perf_metrics.compute_raster_frames++;
			} else {
				renderer.perf_metrics.fragment_raster_frames++;
			}
		}

		// Note: On main RD, raster→compute synchronization is handled automatically by command ordering.
		// draw_list_end() ensures fragment work completes before subsequent compute list operations.
		return result;
	}

	RID _finalize_frame() {
		bool skip_resolve_dispatch = false;
		if (!_has_dispatch_work()) {
			renderer.perf_metrics.rasterization_ms = 0.0f;
			auto clear_texture = [](RenderingDevice *p_owner, const RID &p_texture, const Color &p_clear) {
				if (!p_owner || !p_texture.is_valid() || !p_owner->texture_is_valid(p_texture)) {
					return;
				}
				RD::TextureFormat fmt = p_owner->texture_get_format(p_texture);
				uint32_t mipmaps = MAX<uint32_t>(1, fmt.mipmaps);
				uint32_t layers = MAX<uint32_t>(1, fmt.array_layers);
				p_owner->texture_clear(p_texture, p_clear, 0, mipmaps, 0, layers);
			};

			RenderingDevice *raw_color_owner = renderer.render_targets.output_texture_owner.device
					? renderer.render_targets.output_texture_owner.device
					: resource_device;
			RenderingDevice *raw_depth_owner = renderer.render_targets.depth_texture_owner.device
					? renderer.render_targets.depth_texture_owner.device
					: resource_device;
			RenderingDevice *resolve_color_owner = renderer.render_targets.resolved_texture_owner.device
					? renderer.render_targets.resolved_texture_owner.device
					: resource_device;
			RenderingDevice *resolve_depth_owner = renderer.render_targets.resolved_depth_texture_owner.device
					? renderer.render_targets.resolved_depth_texture_owner.device
					: resource_device;
			RID raw_color = renderer.render_targets.output_texture_external.is_valid()
					? renderer.render_targets.output_texture_external
					: renderer.render_targets.output_texture;
			RID raw_depth = renderer.render_targets.depth_texture_external.is_valid()
					? renderer.render_targets.depth_texture_external
					: renderer.render_targets.depth_texture;
			RID resolve_color = renderer.render_targets.resolved_texture_external.is_valid()
					? renderer.render_targets.resolved_texture_external
					: renderer.render_targets.resolved_texture;
			RID resolve_depth = renderer.render_targets.resolved_depth_texture_external.is_valid()
					? renderer.render_targets.resolved_depth_texture_external
					: renderer.render_targets.resolved_depth_texture;
			clear_texture(raw_color_owner, raw_color, Color(0.0f, 0.0f, 0.0f, 0.0f));
			clear_texture(raw_depth_owner, raw_depth, Color(1.0f, 0.0f, 0.0f, 0.0f));
			if (resolve_color != raw_color || resolve_color_owner != raw_color_owner) {
				clear_texture(resolve_color_owner, resolve_color, Color(0.0f, 0.0f, 0.0f, 0.0f));
			}
			if (resolve_depth != raw_depth || resolve_depth_owner != raw_depth_owner) {
				clear_texture(resolve_depth_owner, resolve_depth, Color(1.0f, 0.0f, 0.0f, 0.0f));
			}
			skip_resolve_dispatch = true;
			if (renderer.diagnostics.debug_log_resolve) {
				GS_LOG_EVERY_N(gs_logger::Category::RENDERER, gs_logger::Level::DEBUG,
						tile_resolve_clear_log_counter, renderer.diagnostics.debug_log_resolve_interval_frames,
						vformat("[TileResolve] frame=%s splats=0 mode=%d outputs cleared (color=%s depth=%s)",
								String::num_uint64(renderer.frame_state.current_frame_serial),
								int(renderer.render_settings.resolve_debug_mode),
								renderer.render_targets.resolved_texture.is_valid()
										? String::num_uint64(renderer.render_targets.resolved_texture.get_id())
										: String("0"),
								renderer.render_targets.resolved_depth_texture.is_valid()
										? String::num_uint64(renderer.render_targets.resolved_depth_texture.get_id())
										: String("0")));
			}
		}

		if (!skip_resolve_dispatch &&
				renderer.render_targets.resolved_texture.is_valid() && renderer.render_targets.resolved_depth_texture.is_valid()) {
			renderer._dispatch_tile_resolve(target_viewport, requested_tile_size, params.output_is_premultiplied, params);
		}

		// Debug counter readback is now on-demand via get_debug_counters()/get_overflow_stats().

		if (renderer.diagnostics.debug_log_resolve) {
			RID raw_color = renderer.render_targets.output_texture_external.is_valid()
					? renderer.render_targets.output_texture_external
					: renderer.render_targets.output_texture;
			RID resolved_color = renderer.render_targets.resolved_texture_external.is_valid()
					? renderer.render_targets.resolved_texture_external
					: renderer.render_targets.resolved_texture;
			bool using_resolved = resolved_color.is_valid() && (renderer.render_settings.resolve_debug_mode != RESOLVE_DEBUG_INPUT);
			GS_LOG_EVERY_N(gs_logger::Category::RENDERER, gs_logger::Level::DEBUG,
					tile_resolve_status_log_counter, renderer.diagnostics.debug_log_resolve_interval_frames,
					vformat("[TileResolve] frame=%s splats=%d mode=%d using_resolved=%s raw=%s resolved=%s depth_raw=%s depth_resolved=%s",
							String::num_uint64(renderer.frame_state.current_frame_serial),
							int(params.splat_count),
							int(renderer.render_settings.resolve_debug_mode),
							using_resolved ? "yes" : "no",
							raw_color.is_valid() ? String::num_uint64(raw_color.get_id()) : String("0"),
							resolved_color.is_valid() ? String::num_uint64(resolved_color.get_id()) : String("0"),
							renderer.render_targets.depth_texture.is_valid()
									? String::num_uint64(renderer.render_targets.depth_texture.get_id())
									: String("0"),
							renderer.render_targets.resolved_depth_texture.is_valid()
									? String::num_uint64(renderer.render_targets.resolved_depth_texture.get_id())
									: String("0")));
		}

		// Collect rendering statistics and validate results.
		renderer._collect_render_statistics();

		// Dump GPU debug counters for diagnosing splat disappearance.
		renderer._dump_gpu_debug_counters(params);

		// C4b (exit criterion G4, "no silent degradation"): always-on overlap-record drop
		// telemetry. Polled on every rendered frame: since #1137 the rasterizers write the
		// resident drop signal too (per-tile raster cap), not only the global-sort EMIT pass.
		renderer._poll_overflow_drop_telemetry();

		if (renderer.render_settings.global_sort_enabled) {
			renderer.global_sort_resources.prepare_next_tile_counts_buffer(resource_device);
			tile_counts_buffer_prepared = true;
		}

		if (renderer.render_settings.enable_sh_amortization && renderer.sh_cache_needs_full_update) {
			renderer.sh_cache_needs_full_update = false;
		}

		RID final_output = renderer.get_output_texture();

		if (frame_timestamp_device && renderer.is_gpu_timestamp_capture_enabled()) {
			frame_timestamp_device->capture_timestamp(timestamp_label + String("_End"));
		}

		// Mark success so the RAII guard doesn't emit duplicate "_End" timestamp.
		scope_guard.mark_success();

		return final_output;
	}

	TileRenderer &renderer;
	RenderingDevice *rendering_device = nullptr;
	const RenderParams &params;
	RenderingDevice *resource_device = nullptr;
	RenderScopeGuard scope_guard;
	RenderingDevice *uniform_device = nullptr;
	RenderingDevice *frame_timestamp_device = nullptr;
	String timestamp_label;
	Vector2i target_viewport;
	int requested_tile_size = 0;
	uint32_t initial_overlap_record_count = 0;
	uint32_t resolved_total_gaussians = 0;
	uint32_t effective_visible_splats = 0;
	int log_interval = 0;
	bool tile_logs_enabled = false;
	float overlap_keep_ratio = 1.0f; // GPU handles overflow via prefix scan clamping.
	bool tile_counts_buffer_advanced = false;
	bool tile_counts_buffer_prepared = false;
	// #586 PR 2: set at the choke point when this frame's translucent content was sorted
	// (SUBMITTED / SYNC_FALLBACK_OK); consumed once by run() after a valid publish.
	bool sorted_composite_dispatched = false;
	bool use_compute_raster = false;
	String raster_reason;
	TileRasterizerStage::RasterUniformSets raster_sets{};
};

GaussianSplatting::TileRenderParams::TileRenderParams() {
	viewport_size = Vector2i();
	world_to_camera_transform = Transform3D();
	projection = Projection();
	render_projection = projection;
	tile_size = TileRenderer::DEFAULT_TILE_SIZE;
	gaussian_buffer = RID();
	sorted_indices = RID();
	instance_buffer = RID();
	splat_ref_buffer = RID();
	quantization_buffer = RID();
	instance_indirect_count_buffer = RID();
	instance_indirect_dispatch_buffer = RID();
	interactive_state_uniform = RID();
	scene_uniform_buffer = RID();
	directional_light_buffer = RID();
	cluster_buffer = RID();
	shadow_atlas = RID();
	total_gaussians = 0;
	frame_serial = 0;
	omni_light_count = 0;
	spot_light_count = 0;
	cluster_size = 0;
	cluster_max_elements = 0;
	light_mask = 0xFFFFFFFFu;
	debug_splat_audit_sample_count = TileRenderer::DEBUG_SPLAT_AUDIT_MAX_SAMPLES;
	debug_enable_tile_logs = false;
	debug_enable_tile_pipeline_logs = false;
	debug_enable_tile_dispatch_logs = false;
	debug_enable_gpu_counter_logs = false;
	debug_frame_log_frequency = 0;
	compute_raster_policy = ComputeRasterPolicy::Default;
	request_packed_stage_data = false;
	request_tighter_bounds = false;
	request_sh_amortization = false;
	sh_amortization_divisor = 1;
	alpha_floor = 0.0f;
	force_solid_coverage = false;
	opacity_multiplier = 1.0f;
	direct_light_scale = 1.0f;
	indirect_sh_scale = 1.0f;
	shadow_strength = 1.0f;
	shadow_receiver_bias_scale = 0.2f;
	shadow_receiver_bias_min = 0.0f;
	shadow_receiver_bias_max = 0.0f;
	enable_direct_lighting = true;
	normal_mode = 0;
	direct_lighting_mode = 0;
	cull_far_tolerance = 0.05f;
	tiny_splat_screen_radius = 0.3f;  // Drop subpixel splats to prevent tile overflow (#797)
	max_conic_aspect = 10.0f;
	low_pass_filter = gs::RASTER_LOW_PASS_FILTER_DEFAULT;
	jacobian_bypass_radius_depth_floor = false;
	jacobian_bypass_j_col2_clamp = false;
	jacobian_invert_j_col2_sign = false;
	// Opacity-aware bounding (FlashGS optimization) - enabled by default
	opacity_aware_culling = true;
	visibility_threshold = gs::RASTER_ALPHA_THRESHOLD;
		// Optional per-splat hard cull at projection.
		alpha_clip = 0.0f;
	// Distance-based culling - enabled by default
	// Uses probabilistic culling to prevent per-tile overflow at distance
	distance_cull_enabled = true;
	distance_cull_start = 30.0f;
	distance_cull_max_rate = 0.5f;
	// LOD blending (LODGE technique) - enabled by default
	lod_blend_enabled = true;
	lod_blend_factor = 1.0f;
	lod_blend_distance = 5.0f;
}

TileRenderer::TileRenderer() : debug_stats(*this), params_builder(*this), prefix_scan_stage(*this), binning_stage(*this), raster_stage(*this),
        resolve_stage(*this), adaptive_controller(*this), async_readback(*this), global_sort_resources(*this),
        uniform_buffers(*this), projection_buffers(*this), sh_cache_buffers(*this), subpixel_history_buffers(*this),
        subpixel_visibility_buffers(*this), shader_resources(*this), resource_controller(*this), render_targets(*this) {
    adaptive_controller.reset_state(config_state.tile_size);
    device_context.resource_rd = nullptr;
    device_context.submission_rd = nullptr;
    device_context.warned_missing_submission_device = false;
    device_context.performance_monitor = nullptr;
    frame_state = TileFrameState();
    shader_compilation_manager = std::make_unique<ShaderCompilationManager>(*this);

    // Register with performance monitors for editor debugger
    if (GaussianSplattingPerformanceMonitors *monitors = GaussianSplattingPerformanceMonitors::get_singleton()) {
        monitors->register_renderer(this);
    }
}

void TileRenderer::_bind_methods() {
    ClassDB::bind_method(D_METHOD("set_debug_log_resolve", "enabled"), &TileRenderer::set_debug_log_resolve);
    ClassDB::bind_method(D_METHOD("get_debug_log_resolve"), &TileRenderer::get_debug_log_resolve);
    ClassDB::bind_method(D_METHOD("set_resolve_debug_visualize_tiles", "enabled"), &TileRenderer::set_resolve_debug_visualize_tiles);
    ClassDB::bind_method(D_METHOD("is_resolve_debug_visualize_tiles_enabled"), &TileRenderer::is_resolve_debug_visualize_tiles_enabled);
    ClassDB::bind_method(D_METHOD("set_resolve_use_texel_fetch", "enabled"), &TileRenderer::set_resolve_use_texel_fetch);
    ClassDB::bind_method(D_METHOD("is_resolve_use_texel_fetch_enabled"), &TileRenderer::is_resolve_use_texel_fetch_enabled);
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "debug_log_resolve"), "set_debug_log_resolve", "get_debug_log_resolve");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "resolve_debug_visualize_tiles"), "set_resolve_debug_visualize_tiles", "is_resolve_debug_visualize_tiles_enabled");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "resolve_use_texel_fetch"), "set_resolve_use_texel_fetch", "is_resolve_use_texel_fetch_enabled");
}

void TileRenderer::set_debug_log_resolve(bool p_enabled) {
    diagnostics.debug_log_resolve = p_enabled;
    // Throttle resolve logging aggressively to avoid per-frame spam in performance runs.
    // Default: log every 120 frames when enabled.
    diagnostics.debug_log_resolve_interval_frames = 120;
}

void TileRenderer::set_resolve_debug_visualize_tiles(bool p_enabled) {
    diagnostics.resolve_debug_visualize_tiles = p_enabled;
}

void TileRenderer::set_resolve_use_texel_fetch(bool p_enabled) {
    diagnostics.resolve_use_texel_fetch_sampling = p_enabled;
}

void TileRenderer::set_debug_binning_counters_enabled(bool p_enabled) {
	if (diagnostics.debug_binning_counters_enabled == p_enabled) {
		return;
	}
	diagnostics.debug_binning_counters_enabled = p_enabled;
	_release_compiled_shaders();
	_invalidate_descriptor_cache();
}

void TileRenderer::set_perf_capture_raster_shader_counters_enabled(bool p_enabled) {
	if (diagnostics.perf_capture_raster_shader_counters_enabled == p_enabled) {
		return;
	}
	diagnostics.perf_capture_raster_shader_counters_enabled = p_enabled;
	// Recompile raster shaders when this flag flips, since GS_COLLECT_RASTER_STATS
	// is a compile-time define toggle. Without reset_state(), the cached shader
	// without the stats path would keep being used.
	_release_compiled_shaders();
	_invalidate_descriptor_cache();
}

void TileRenderer::_on_overflow_flag_readback(const Vector<uint8_t> &p_data, int64_t p_request_frame_serial) {
    const uint64_t frame_serial = p_request_frame_serial > 0 ? uint64_t(p_request_frame_serial) : 0;
    async_readback.overflow_state.on_readback(p_data, frame_serial);
}

void TileRenderer::_on_debug_counters_readback(const Vector<uint8_t> &p_data) {
    debug_stats.on_debug_counters_readback(p_data);
}

void TileRenderer::_on_overflow_stats_readback(const Vector<uint8_t> &p_data) {
    debug_stats.on_overflow_stats_readback(p_data);
}

void TileRenderer::_on_overflow_signal_readback(const Vector<uint8_t> &p_data) {
    debug_stats.on_overflow_signal_readback(p_data);
}

void TileRenderer::_on_hlod_level_stats_readback(const Vector<uint8_t> &p_data) {
    debug_stats.on_hlod_level_stats_readback(p_data);
}

#ifdef TESTS_ENABLED
void TileRenderer::_on_membership_readback(const Vector<uint8_t> &p_data, int64_t p_nonce)
{
	debug_stats.membership_readback(p_data, uint64_t(p_nonce));
}
#endif

void TileRenderer::_on_splat_audit_readback(const Vector<uint8_t> &p_data) {
    debug_stats.on_splat_audit_readback(p_data);
}

void TileRenderer::_on_tile_counts_readback(const Vector<uint8_t> &p_data, int64_t p_request_frame_serial) {
    const uint64_t frame_serial = p_request_frame_serial > 0 ? uint64_t(p_request_frame_serial) : 0;
    async_readback.on_tile_counts_readback(p_data, frame_serial);
}

RID TileRenderer::get_output_texture() const {
    const bool force_resolved = (render_settings.resolve_debug_mode == RESOLVE_DEBUG_OUTPUT);
    const bool prefer_raw = (render_settings.resolve_debug_mode == RESOLVE_DEBUG_INPUT) || (!shader_resources.resolve_pipeline_initialized && !force_resolved);
    return render_targets.get_output_texture(prefer_raw, force_resolved);
}

RID TileRenderer::get_depth_texture() const {
    const bool force_resolved = (render_settings.resolve_debug_mode == RESOLVE_DEBUG_OUTPUT);
    const bool resolved_depth_unavailable = !render_targets.depth_texture_copy_compatible;
    const bool prefer_raw = (render_settings.resolve_debug_mode == RESOLVE_DEBUG_INPUT) ||
            (!shader_resources.resolve_pipeline_initialized && !force_resolved) ||
            (!force_resolved && resolved_depth_unavailable);
    return render_targets.get_depth_texture(prefer_raw, force_resolved);
}

RenderingDevice *TileRenderer::get_output_texture_owner() const {
    const bool force_resolved = (render_settings.resolve_debug_mode == RESOLVE_DEBUG_OUTPUT);
    const bool prefer_raw = (render_settings.resolve_debug_mode == RESOLVE_DEBUG_INPUT) || (!shader_resources.resolve_pipeline_initialized && !force_resolved);
    return render_targets.get_output_texture_owner(prefer_raw, force_resolved);
}

RenderingDevice *TileRenderer::get_depth_texture_owner() const {
    const bool force_resolved = (render_settings.resolve_debug_mode == RESOLVE_DEBUG_OUTPUT);
    const bool resolved_depth_unavailable = !render_targets.depth_texture_copy_compatible;
    const bool prefer_raw = (render_settings.resolve_debug_mode == RESOLVE_DEBUG_INPUT) ||
            (!shader_resources.resolve_pipeline_initialized && !force_resolved) ||
            (!force_resolved && resolved_depth_unavailable);
    return render_targets.get_depth_texture_owner(prefer_raw, force_resolved);
}

bool TileRenderer::_is_main_rendering_device(RenderingDevice *p_device) {
    if (!p_device) {
        return false;
    }

    if (RenderingDevice *singleton = RenderingDevice::get_singleton()) {
        return p_device == singleton;
    }

    return false;
}

TileRenderer::~TileRenderer() {
    clear_adaptive_overlap_budget_runtime_state();
    // Unregister from performance monitors
    if (GaussianSplattingPerformanceMonitors *monitors = GaussianSplattingPerformanceMonitors::get_singleton()) {
        monitors->unregister_renderer(this);
    }
    cleanup();
}

Error TileRenderer::initialize(RenderingDevice *p_rendering_device, const Vector2i &p_initial_viewport, int p_tile_size,
        RD::DataFormat p_format, RenderingDevice *p_submission_device,
        const Size2i &p_init_target_size, RD::DataFormat p_init_color_format) {
    ERR_FAIL_NULL_V_MSG(p_rendering_device, ERR_INVALID_PARAMETER, "[TileRenderer] Rendering device is required for initialization");

    device_context.resource_rd = p_rendering_device;
    device_context.submission_rd = p_submission_device ? p_submission_device : p_rendering_device;
    device_context.warned_missing_submission_device = false;

    RenderingDevice *device = _get_resource_device();
    ERR_FAIL_NULL_V_MSG(device, ERR_UNCONFIGURED, "[TileRenderer] Unable to acquire rendering device for initialization");
    config_state.tile_size = p_tile_size > 0 ? p_tile_size : DEFAULT_TILE_SIZE;
    adaptive_controller.reset_state(config_state.tile_size);

    if (p_format != RD::DATA_FORMAT_MAX) {
        config_state.desired_output_format = p_format;
    } else {
        config_state.desired_output_format = RD::DATA_FORMAT_R8G8B8A8_UNORM;
    }
    config_state.output_format = RD::DATA_FORMAT_MAX;
    render_settings.allow_compute_raster = false;

    Error err = _compile_tile_shaders();
    if (err != OK) {
        GS_LOG_ERROR_DEFAULT("[TileRenderer] Failed to compile tile renderer shaders");
        // #643 fail-closed: tear the object fully back down so a retained renderer reports
        // is_initialized() == false and holds no GPU resources (all-or-nothing).
        cleanup();
        return err;
    }

    if (p_initial_viewport.x > 0 && p_initial_viewport.y > 0) {
        err = _ensure_resources(p_initial_viewport, config_state.tile_size, config_state.desired_output_format);
        if (err != OK) {
            // #643 fail-closed: _ensure_resources released the resources it allocated, but
            // initialize() also bound the device (is_initialized() keys on device_context.resource_rd)
            // and compiled shaders above. Fully tear the object back down so a retained renderer
            // reports is_initialized() == false and holds no GPU resources (all-or-nothing).
            cleanup();
            return err;
        }
    } else {
        grid_state = GaussianSplatting::TileGridState();
    }

    // Eager graphics raster pipeline pre-create (Phase 4): runs AFTER _ensure_resources()
    // because _ensure_resources() takes the recreate path on first init (config_state.output_format
    // starts as DATA_FORMAT_MAX) and TileRenderTargets::destroy_output_textures() frees
    // owner.shader_resources.tile_raster_pipeline. Pre-creating before that would simply
    // discard the eager pipeline and re-introduce the first-frame hitch.
    //
    // Format selection: if _ensure_resources() built a real framebuffer, reuse that
    // framebuffer_format directly so the pipeline is bound to the EXACT format the
    // renderer will draw against (no reformat on frame 1). Otherwise fall back to a
    // probable framebuffer-format descriptor built from p_init_color_format + R32/R16G16B16A16.
    // If the descriptor guess turns out wrong on the first frame, the lazy reformat path
    // in dispatch_tile_rasterizer() will free this pipeline and rebuild it.
    const bool eager_enabled = GLOBAL_GET("rendering/gaussian_splatting/init/eager_raster_pipeline");
    if (eager_enabled && shader_resources.tile_raster_shader.is_valid()) {
        RenderingDevice *pipeline_device = _get_submission_device();
        if (!pipeline_device) {
            pipeline_device = device;
        }
        if (pipeline_device) {
            RD::FramebufferFormatID target_fb_format = RD::INVALID_ID;
            if (render_targets.tile_framebuffer.is_valid() &&
                    render_targets.tile_framebuffer_format != RD::INVALID_ID) {
                // _ensure_resources() built a real framebuffer; bind directly to its format.
                target_fb_format = render_targets.tile_framebuffer_format;
            } else if (p_init_target_size.x > 0 && p_init_target_size.y > 0 &&
                    p_init_color_format != RD::DATA_FORMAT_MAX) {
                // Fall back to the caller-provided hint.
                Vector<RD::AttachmentFormat> attachment_formats;
                RD::AttachmentFormat af_color;
                af_color.format = p_init_color_format;
                af_color.usage_flags = RD::TEXTURE_USAGE_STORAGE_BIT |
                        RD::TEXTURE_USAGE_SAMPLING_BIT |
                        RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT |
                        RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT |
                        RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
                attachment_formats.push_back(af_color);

                RD::AttachmentFormat af_depth;
                af_depth.format = RD::DATA_FORMAT_R32_SFLOAT;
                af_depth.usage_flags = RD::TEXTURE_USAGE_STORAGE_BIT |
                        RD::TEXTURE_USAGE_SAMPLING_BIT |
                        RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT |
                        RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT |
                        RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
                attachment_formats.push_back(af_depth);

                RD::AttachmentFormat af_normal;
                af_normal.format = RD::DATA_FORMAT_R16G16B16A16_SFLOAT;
                af_normal.usage_flags = RD::TEXTURE_USAGE_STORAGE_BIT |
                        RD::TEXTURE_USAGE_SAMPLING_BIT |
                        RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT |
                        RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT |
                        RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
                attachment_formats.push_back(af_normal);

                target_fb_format = pipeline_device->framebuffer_format_create(attachment_formats);
            }

            // Defensive: if a stale pipeline survived (e.g. initialize() re-entered without
            // cleanup()), free it before overwriting the slot.
            if (shader_resources.tile_raster_pipeline.is_valid()) {
                if (pipeline_device->render_pipeline_is_valid(shader_resources.tile_raster_pipeline)) {
                    pipeline_device->free(shader_resources.tile_raster_pipeline);
                }
                shader_resources.tile_raster_pipeline = RID();
                shader_resources.cached_raster_framebuffer_format = RD::INVALID_ID;
            }

            if (target_fb_format != RD::INVALID_ID) {
                RD::PipelineRasterizationState raster_state;
                raster_state.cull_mode = RD::POLYGON_CULL_DISABLED;
                RD::PipelineMultisampleState ms_state;
                RD::PipelineDepthStencilState depth_state;
                depth_state.enable_depth_test = false;
                depth_state.enable_depth_write = false;

                RD::PipelineColorBlendState blend_state;
                // #794: deliberately left unchecked. The count is the literal 3, so the
                // index can never exceed what a successful resize produced; a failure
                // here means the allocator could not serve 3 small structs, at which
                // point the process is already gone. Excluded from the sweep by that
                // rule -- literal-constant count -- not by being individually judged
                // safe, so the runtime-sized class stays mechanically enforceable.
                blend_state.attachments.resize(3);

                blend_state.attachments.write[0] = RD::PipelineColorBlendState::Attachment();
                blend_state.attachments.write[0].enable_blend = true;
                blend_state.attachments.write[0].src_color_blend_factor = RD::BLEND_FACTOR_ONE;
                blend_state.attachments.write[0].dst_color_blend_factor = RD::BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                blend_state.attachments.write[0].color_blend_op = RD::BLEND_OP_ADD;
                blend_state.attachments.write[0].src_alpha_blend_factor = RD::BLEND_FACTOR_ONE;
                blend_state.attachments.write[0].dst_alpha_blend_factor = RD::BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                blend_state.attachments.write[0].alpha_blend_op = RD::BLEND_OP_ADD;

                blend_state.attachments.write[1] = RD::PipelineColorBlendState::Attachment();
                blend_state.attachments.write[1].enable_blend = false;

                blend_state.attachments.write[2] = RD::PipelineColorBlendState::Attachment();
                blend_state.attachments.write[2].enable_blend = true;
                blend_state.attachments.write[2].src_color_blend_factor = RD::BLEND_FACTOR_ONE;
                blend_state.attachments.write[2].dst_color_blend_factor = RD::BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                blend_state.attachments.write[2].color_blend_op = RD::BLEND_OP_ADD;
                blend_state.attachments.write[2].src_alpha_blend_factor = RD::BLEND_FACTOR_ONE;
                blend_state.attachments.write[2].dst_alpha_blend_factor = RD::BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                blend_state.attachments.write[2].alpha_blend_op = RD::BLEND_OP_ADD;

                RID eager_pipeline = pipeline_device->render_pipeline_create(shader_resources.tile_raster_shader,
                        target_fb_format, RD::INVALID_ID, RD::RENDER_PRIMITIVE_TRIANGLES, raster_state,
                        ms_state, depth_state, blend_state, 0);
                if (eager_pipeline.is_valid()) {
                    shader_resources.tile_raster_pipeline = eager_pipeline;
                    shader_resources.cached_raster_framebuffer_format = target_fb_format;
                } else {
                    // Log once per process: repeated init calls (e.g. device change) must not
                    // flood the log when the pre-create consistently fails.
                    static bool s_warned_pipeline_create = false;
                    if (!s_warned_pipeline_create) {
                        GS_LOG_WARN_DEFAULT("[TileRenderer] Eager raster pipeline pre-create failed; lazy path will run on first frame.");
                        s_warned_pipeline_create = true;
                    }
                }
            } else if (p_init_target_size.x > 0 && p_init_target_size.y > 0 &&
                    p_init_color_format != RD::DATA_FORMAT_MAX) {
                // Only warn when a hint was provided but framebuffer_format_create rejected it;
                // a hint-less init with no viewport is a normal "skip eager create" case.
                static bool s_warned_fb_format = false;
                if (!s_warned_fb_format) {
                    GS_LOG_WARN_DEFAULT("[TileRenderer] Eager raster pipeline pre-create: framebuffer_format_create returned invalid; lazy path will run.");
                    s_warned_fb_format = true;
                }
            }
        }
    }

    return OK;
}

void TileRenderer::cleanup() {
    neutral_region_overrides.clear();
	clear_output_resource_tracking();
	clear_adaptive_overlap_budget_runtime_state();
	async_readback.overflow_state = TileAsyncReadback::AsyncOverflowState();
    RenderingDevice *device = _get_resource_device();
    if (device) {
        projection_buffers.release(device);
        sh_cache_buffers.release(device);
		subpixel_history_buffers.release(device);
		subpixel_visibility_buffers.release(device);
        debug_stats.free_buffers(device);
        global_sort_resources.release(device);
        render_settings.global_sort_enabled = false;
        if (render_targets.tile_framebuffer.is_valid() &&
                device->framebuffer_is_valid(render_targets.tile_framebuffer)) {
            device->free(render_targets.tile_framebuffer);
            render_targets.tile_framebuffer = RID();
        } else {
            render_targets.tile_framebuffer = RID();
        }
        if (resolve_stage.resolve_sampler.is_valid()) {
            RenderingDevice *sampler_device = resolve_stage.resolve_sampler_owner.device
                    ? resolve_stage.resolve_sampler_owner.device
                    : device;
            if (sampler_device) {
                sampler_device->free(resolve_stage.resolve_sampler);
            }
            resolve_stage.resolve_sampler = RID();
            resolve_stage.resolve_sampler_owner.clear();
        }
        if (resolve_stage.shadow_sampler.is_valid()) {
            RenderingDevice *shadow_sampler_device = resolve_stage.shadow_sampler_owner.device
                    ? resolve_stage.shadow_sampler_owner.device
                    : device;
            if (shadow_sampler_device) {
                shadow_sampler_device->free(resolve_stage.shadow_sampler);
            }
            resolve_stage.shadow_sampler = RID();
            resolve_stage.shadow_sampler_owner.clear();
        }
        resolve_stage.free_fallback_lighting_buffers(device);
        uniform_buffers.release(device);
    } else {
        uniform_buffers.reset_state();
    }

    // Free the compiled shaders/pipelines on their own (shader_device) owner,
    // independent of the resource device. Gating this on `device` (resource_rd)
    // and then unconditionally reset_state()'ing the RIDs would drop the handles
    // without freeing whenever resource_rd is gone but shader_device is still
    // valid -- the same leak class the recompile path closes. release() resets
    // the RID state, so no separate reset is needed below.
    _release_compiled_shaders();

    _invalidate_descriptor_cache();

	projection_buffers.reset_state();
	sh_cache_buffers.reset_state();
	subpixel_history_buffers.reset_state();
	subpixel_visibility_buffers.reset_state();
	render_settings.global_sort_enabled = true;
    render_settings.enable_sh_amortization = false;
    render_settings.sh_amortization_divisor = 1;
    sh_cache_needs_full_update = false;
	if (!device) {
		global_sort_resources.reset_state(true);
	}
	_destroy_output_textures();
    render_targets.depth_texture_copy_compatible = false;
    render_targets.tile_framebuffer = RID();
    render_targets.tile_framebuffer_format = RD::INVALID_ID;
    grid_state = TileGridState();
    perf_metrics = TilePerformanceMetrics();
    diagnostics = TileDiagnosticsState();
    config_state = TileConfigState();
    adaptive_controller.reset_state(config_state.tile_size);
	camera_cut_detector = GaussianSplatting::CameraCutDetector();
	overlap_sync_cut_count = 0;
	overlap_sync_cut_last_frame = 0;
	overlap_sync_cut_readback_cpu_wall_ms = 0.0;
	overlap_sync_cut_transform = Transform3D();

    device_context.resource_rd = nullptr;
    device_context.submission_rd = nullptr;
    device_context.warned_missing_submission_device = false;
    device_context.performance_monitor = nullptr;
    frame_state = TileFrameState();
}

Error TileRenderer::resize(const Vector2i &p_size, RD::DataFormat p_format) {
    if (p_size.x <= 0 || p_size.y <= 0) {
        return ERR_INVALID_PARAMETER;
    }

    if (p_format != RD::DATA_FORMAT_MAX) {
        config_state.desired_output_format = p_format;
    }

    return _ensure_resources(p_size, config_state.tile_size, config_state.desired_output_format);
}

void TileRenderer::set_output_format(RD::DataFormat p_format) {
    if (p_format == RD::DATA_FORMAT_MAX) {
        p_format = RD::DATA_FORMAT_R8G8B8A8_UNORM;
    }

    if (p_format == config_state.desired_output_format) {
        return;
    }

    config_state.desired_output_format = p_format;

    RenderingDevice *device = _get_resource_device();
    if (device && grid_state.viewport_size.x > 0 && grid_state.viewport_size.y > 0) {
        _ensure_resources(grid_state.viewport_size, config_state.tile_size, config_state.desired_output_format, grid_state.allocated_size);
    }
}

void TileRenderer::set_output_invalidation_callback(std::function<void()> p_callback) {
    output_invalidation_callback = p_callback;
}

void TileRenderer::clear_output_invalidation_callback() {
    output_invalidation_callback = nullptr;
}

void TileRenderer::set_adaptive_settings(const AdaptiveSettings &p_settings) {
    adaptive_controller.set_settings(p_settings, config_state.tile_size);
}

TileRenderer::AdaptiveOverlapBudgetRuntimeState &TileRenderer::access_adaptive_overlap_budget_runtime_state() {
	adaptive_overlap_budget_runtime_state_initialized = true;
	return adaptive_overlap_budget_runtime_state;
}

const TileRenderer::AdaptiveOverlapBudgetRuntimeState *TileRenderer::get_adaptive_overlap_budget_runtime_state_ptr() const {
	return adaptive_overlap_budget_runtime_state_initialized ? &adaptive_overlap_budget_runtime_state : nullptr;
}

void TileRenderer::clear_adaptive_overlap_budget_runtime_state() {
	adaptive_overlap_budget_runtime_state = AdaptiveOverlapBudgetRuntimeState();
	adaptive_overlap_budget_runtime_state_initialized = false;
}

Error TileRenderer::_ensure_resources(const Vector2i &p_size, int p_tile_size, RD::DataFormat p_format, const Vector2i &p_allocated) {
    RenderingDevice *device = _get_resource_device();
    ERR_FAIL_NULL_V(device, ERR_UNCONFIGURED);

    if (p_size.x <= 0 || p_size.y <= 0) {
        return ERR_INVALID_PARAMETER;
    }

    const Vector2i allocated(MAX(p_size.x, p_allocated.x), MAX(p_size.y, p_allocated.y));
    const AdaptiveSettings &settings = adaptive_controller.get_settings();
    int requested_tile_size = p_tile_size > 0 ? p_tile_size : config_state.tile_size;
    int adaptive_tile_size = _compute_adaptive_tile_size(requested_tile_size, allocated); // Another tile size is another grid.
    adaptive_tile_size = CLAMP(adaptive_tile_size, settings.min_tile_size, settings.max_tile_size);
    if (settings.clamp_to_power_of_two && adaptive_tile_size > 0) {
        int lower = 1;
        while ((lower << 1) <= adaptive_tile_size) {
            lower <<= 1;
        }
        int upper = lower << 1;
        if (lower < settings.min_tile_size) {
            lower = settings.min_tile_size;
        }
        if (upper < lower) {
            upper = lower;
        }
        if (upper > settings.max_tile_size) {
            upper = settings.max_tile_size;
        }
        int lower_diff = std::abs(adaptive_tile_size - lower);
        int upper_diff = std::abs(adaptive_tile_size - upper);
        adaptive_tile_size = (upper_diff < lower_diff) ? upper : lower;
    }

    bool tile_size_changed = adaptive_tile_size != config_state.tile_size;
    int previous_tile_size = config_state.tile_size;
    if (tile_size_changed) {
        config_state.tile_size = adaptive_tile_size;
        adaptive_controller.on_tile_size_applied(config_state.tile_size, true);
    } else {
        adaptive_controller.on_tile_size_applied(config_state.tile_size, false);
    }

    RD::DataFormat requested_format = p_format;
    if (requested_format == RD::DATA_FORMAT_MAX) {
        requested_format = config_state.desired_output_format;
    }
    if (requested_format == RD::DATA_FORMAT_MAX) {
        requested_format = RD::DATA_FORMAT_R8G8B8A8_UNORM;
    }

    config_state.desired_output_format = requested_format;
    bool format_changed = requested_format != config_state.output_format || !render_targets.output_texture.is_valid();

    // Check if viewport size actually changed (not just initial difference)
    bool size_changed = grid_state.allocated_size.x > 0 && grid_state.allocated_size.y > 0 && grid_state.allocated_size != allocated;

    Error err = _compile_tile_shaders();
    if (err != OK) {
        return err;
    }

	bool recreate_buffers = tile_size_changed || format_changed || size_changed;
	// Debug/diagnostic buffers are required in both modes.
	// #1544 (Codex P1 on #1570): the total-order counters buffer is required too. Without it the
	// order pass cannot run, so a missing buffer is re-created (retried) on every frame.
	recreate_buffers = recreate_buffers || !debug_stats.debug_counter_buffer.is_valid() ||
            !debug_stats.overflow_statistics_buffer.is_valid() || !debug_stats.debug_splat_audit_buffer.is_valid() ||
            !debug_stats.tile_order_stats_buffer.is_valid();

	if (recreate_buffers) {
		// The projection buffer stays: its size follows the splat count, not the grid (#1716). Released here, its bytes retired
		// next to the new ones for the frame delay at every step of a window drag. What it holds is never read: a frame's COUNT and
		// EMIT write a splat's slot before any of its overlap records exist.
		debug_stats.free_buffers(device);
		// initialize() can pre-create the raster pipeline from a format hint
		// before any targets exist. The first grid has nothing to destroy.
		// Dispatch checks the real framebuffer format before using the hint.
		const bool first_grid = grid_state.allocated_size == Vector2i() && !render_targets.tile_framebuffer.is_valid() &&
				!render_targets.output_texture.is_valid() && !render_targets.depth_texture.is_valid() && !render_targets.normal_texture.is_valid() &&
				!render_targets.output_texture_external.is_valid() && !render_targets.depth_texture_external.is_valid() &&
				!render_targets.resolved_texture.is_valid() && !render_targets.resolved_depth_texture.is_valid() &&
				!render_targets.resolved_texture_external.is_valid() && !render_targets.resolved_depth_texture_external.is_valid();
		if (!first_grid || !shader_resources.tile_raster_pipeline.is_valid()) {
			_destroy_output_textures();
		}
		render_targets.depth_texture_copy_compatible = false;

        _update_tile_dimensions(p_size, allocated);
        if (!_validate_tile_grid("ensure_resources")) {
            return ERR_INVALID_PARAMETER;
        }
        _create_aux_buffers();
        _create_output_texture(allocated, config_state.desired_output_format);

		bool allocation_failed = !render_targets.output_texture.is_valid() || !debug_stats.debug_counter_buffer.is_valid() ||
                !debug_stats.overflow_statistics_buffer.is_valid() || !debug_stats.debug_splat_audit_buffer.is_valid() ||
                !debug_stats.tile_order_stats_buffer.is_valid();
        if (allocation_failed && tile_size_changed) {
            GS_LOG_WARN_DEFAULT("[TileRenderer] Adaptive tile size allocation failed, reverting to previous tile size");
            config_state.tile_size = previous_tile_size;
            adaptive_controller.on_allocation_failure(config_state.tile_size);
            _update_tile_dimensions(p_size, allocated);
            if (!_validate_tile_grid("ensure_resources_fallback")) {
                return ERR_INVALID_PARAMETER;
            }
            _create_aux_buffers();
            _create_output_texture(allocated, config_state.desired_output_format);
        }

        // #643: fail-closed. A partially-initialised TileRenderer must NOT be reported as ready --
        // returning OK here left initialize() handing back a renderer that renders nothing while
        // leaking the resources it did allocate. Release everything and report the failure.
        //
        // Required set: the color output, the per-frame diagnostic buffers, and -- for the fragment
        // raster path that init uses (allow_compute_raster starts false; sRGB output always uses it) --
        // the LOCAL depth/normal attachments and the framebuffer built from them. create_output_textures
        // always allocates these locally (depth falls back to a local texture even when the main-device
        // share fails), so under VRAM pressure any can fail independently; the fragment rasterizer's
        // dispatch silently no-ops when tile_framebuffer is invalid, so they must all be validated in
        // every configuration. This checks the LOCAL depth_texture, not depth_texture_external -- failure
        // to SHARE depth with the main device for painterly presentation is a separate, tolerated
        // degradation and does not gate initialization.
        if (!_has_required_grid_resources()) {
            if (!debug_stats.tile_order_stats_buffer.is_valid()) {
                // #1544: this frame cannot run the total-order pass; it is refused (not presented)
                // and counted, and the next frame retries the allocation.
                const uint64_t missing = ++debug_stats.tile_order_pass_missing_frames;
                if (missing == 1u) {
                    GS_LOG_WARN_DEFAULT("[TileRenderer] #1544: the total-order counters buffer could not be allocated; frames are refused until it is (tile_order_pass_missing_frames)");
                }
            }
            GS_LOG_ERROR_DEFAULT("[TileRenderer] Resource allocation failed during _ensure_resources; failing initialization instead of returning a partially-initialised renderer (#643)");
            projection_buffers.release(device);
            debug_stats.free_buffers(device);
            _destroy_output_textures();
            render_targets.depth_texture_copy_compatible = false;
            config_state.output_format = RD::DATA_FORMAT_MAX;
            return ERR_CANT_CREATE;
        }
    } else if (grid_state.viewport_size != p_size) {
        // Another view in the same grid: other tiles under the same numbers, so nothing that was counted per tile still holds.
        _update_tile_dimensions(p_size, allocated);
        if (!_validate_tile_grid("ensure_resources_drawn")) {
            return ERR_INVALID_PARAMETER;
        }
        global_sort_resources.forget_tile_counts(device);
        async_readback.forget_tile_counts();
    }

    return OK;
}

bool TileRenderer::_has_required_grid_resources() const {
    return render_targets.output_texture.is_valid() && render_targets.depth_texture.is_valid() &&
            render_targets.normal_texture.is_valid() && render_targets.tile_framebuffer.is_valid() &&
            debug_stats.debug_counter_buffer.is_valid() && debug_stats.overflow_statistics_buffer.is_valid() &&
            debug_stats.debug_splat_audit_buffer.is_valid() && debug_stats.tile_order_stats_buffer.is_valid();
}

void TileRenderer::release_hlod_route_grid(bool p_keep_projection) {
    // The same release as a refused _ensure_resources() (#643, #1619): deferred through the device like every grid resize.
    RenderingDevice *device = _get_resource_device();
    if (!device) { return; }
    // A view change does not resize the projection buffer. Reuse an unpacked one: otherwise
    // both it and its replacement occupy G until the released grid has retired.
    if (!p_keep_projection || render_settings.enable_packed_stage_data) { projection_buffers.release(device); }
    debug_stats.free_buffers(device);
    _destroy_output_textures();
    render_targets.depth_texture_copy_compatible = false;
    config_state.output_format = RD::DATA_FORMAT_MAX;
}

int TileRenderer::_compute_adaptive_tile_size(int p_requested_tile_size, const Vector2i &p_size) {
    return adaptive_controller.compute_tile_size(p_requested_tile_size, p_size);
}

void TileRenderer::_update_tile_dimensions(const Vector2i &p_size, const Vector2i &p_allocated) {
    grid_state.viewport_size = p_size;
    grid_state.allocated_size = p_allocated;
    if (config_state.tile_size <= 0) {
        grid_state.allocated_tiles = 0;
        grid_state.tiles_x = 0;
        grid_state.tiles_y = 0;
        grid_state.total_tiles = 0;
        grid_state.total_tiles_wide = 0;
        grid_state.tile_grid_overflow = false;
        return;
    }
    grid_state.tiles_x = (grid_state.viewport_size.x + config_state.tile_size - 1) / config_state.tile_size;
    grid_state.tiles_y = (grid_state.viewport_size.y + config_state.tile_size - 1) / config_state.tile_size;
    const uint64_t allocated_tiles = uint64_t((p_allocated.x + config_state.tile_size - 1) / config_state.tile_size) *
            uint64_t((p_allocated.y + config_state.tile_size - 1) / config_state.tile_size);
    grid_state.allocated_tiles = uint32_t(MIN<uint64_t>(allocated_tiles, UINT32_MAX));
    grid_state.total_tiles_wide = uint64_t(grid_state.tiles_x) * uint64_t(grid_state.tiles_y);
    grid_state.tile_grid_overflow = allocated_tiles > UINT32_MAX;
    grid_state.total_tiles = grid_state.tile_grid_overflow ? UINT32_MAX : static_cast<uint32_t>(grid_state.total_tiles_wide);
}

bool TileRenderer::_validate_tile_grid(const char *p_context) const {
    const char *context = p_context ? p_context : "unknown";
    if (config_state.tile_size <= 0) {
        ERR_PRINT(vformat("[TileRenderer] Invalid tile size in %s (config_state.tile_size=%d)", context, config_state.tile_size));
#ifdef DEV_ENABLED
        DEV_ASSERT(config_state.tile_size > 0);
#endif
        return false;
    }
    if (grid_state.viewport_size.x <= 0 || grid_state.viewport_size.y <= 0) {
        ERR_PRINT(vformat("[TileRenderer] Invalid viewport in %s (viewport=%d x %d)", context,
                grid_state.viewport_size.x, grid_state.viewport_size.y));
#ifdef DEV_ENABLED
        DEV_ASSERT(grid_state.viewport_size.x > 0 && grid_state.viewport_size.y > 0);
#endif
        return false;
    }
    if (grid_state.tiles_x == 0 || grid_state.tiles_y == 0) {
        ERR_PRINT(vformat("[TileRenderer] Invalid tile grid in %s (tiles=%d x %d)", context, grid_state.tiles_x, grid_state.tiles_y));
#ifdef DEV_ENABLED
        DEV_ASSERT(grid_state.tiles_x > 0 && grid_state.tiles_y > 0);
#endif
        return false;
    }
    if (grid_state.tile_grid_overflow || grid_state.total_tiles_wide > UINT32_MAX) {
        ERR_PRINT(vformat("[TileRenderer] Tile grid overflow in %s (tiles=%d x %d, total=%s)",
                context, grid_state.tiles_x, grid_state.tiles_y, String::num_uint64(grid_state.total_tiles_wide)));
#ifdef DEV_ENABLED
        DEV_ASSERT(!grid_state.tile_grid_overflow);
#endif
        return false;
    }
    if (grid_state.total_tiles == 0 || grid_state.total_tiles != grid_state.total_tiles_wide) {
        ERR_PRINT(vformat("[TileRenderer] Tile grid mismatch in %s (grid_state.total_tiles=%d, grid_state.total_tiles_wide=%s)",
                context, grid_state.total_tiles, String::num_uint64(grid_state.total_tiles_wide)));
#ifdef DEV_ENABLED
        DEV_ASSERT(grid_state.total_tiles == grid_state.total_tiles_wide);
#endif
        return false;
    }
    return true;
}

bool TileRenderer::_validate_resource_owner(const RID &p_resource, const BufferOwnership &p_owner, RenderingDevice *p_device,
        const char *p_label) const {
    if (!p_resource.is_valid()) {
        return true;
    }
    if (!p_owner.device) {
        ERR_PRINT(vformat("[TileRenderer] Resource owner missing (%s)", p_label ? p_label : "unknown"));
#ifdef DEV_ENABLED
        DEV_ASSERT(p_owner.device != nullptr);
#endif
        return false;
    }
    if (!p_device) {
        return true;
    }
    if (!p_owner.matches(p_device)) {
        uint64_t expected_id = p_owner.device_id;
        uint64_t actual_id = p_device->get_device_instance_id();
        ERR_PRINT(vformat("[TileRenderer] Resource owner mismatch (%s): expected_device_id=%s actual_device_id=%s",
                p_label ? p_label : "unknown", String::num_uint64(expected_id), String::num_uint64(actual_id)));
#ifdef DEV_ENABLED
        DEV_ASSERT(p_owner.matches(p_device));
#endif
        return false;
    }
    return true;
}

bool TileRenderer::_validate_local_owner(const RID &p_resource, RenderingDevice *p_owner_device, RenderingDevice *p_expected_device,
        const char *p_label) const {
    if (!p_resource.is_valid()) {
        return true;
    }
    if (!p_owner_device) {
        ERR_PRINT(vformat("[TileRenderer] Local resource owner missing (%s)", p_label ? p_label : "unknown"));
#ifdef DEV_ENABLED
        DEV_ASSERT(p_owner_device != nullptr);
#endif
        return false;
    }
    if (!p_expected_device) {
        return true;
    }
    if (p_owner_device != p_expected_device) {
        uint64_t expected_id = p_expected_device->get_device_instance_id();
        uint64_t actual_id = p_owner_device->get_device_instance_id();
        ERR_PRINT(vformat("[TileRenderer] Local resource owner mismatch (%s): expected_device_id=%s actual_device_id=%s",
                p_label ? p_label : "unknown", String::num_uint64(expected_id), String::num_uint64(actual_id)));
#ifdef DEV_ENABLED
        DEV_ASSERT(p_owner_device == p_expected_device);
#endif
        return false;
    }
    return true;
}

/* static */ bool TileRenderer::_verify_texture_device_ownership(RenderingDevice *p_rd, RID p_resource, const char *p_label) {
    return ResourceOwnerMismatchContract::verify_texture_device_ownership(p_rd, p_resource, p_label);
}

/* static */ bool TileRenderer::_verify_buffer_device_ownership(RenderingDevice *p_rd, RID p_resource, const char *p_label) {
    return ResourceOwnerMismatchContract::verify_buffer_device_ownership(p_rd, p_resource, p_label);
}

void TileRenderer::_create_aux_buffers() {
	debug_stats.create_buffers(_get_resource_device());
}

void TileRenderer::_destroy_output_textures() {
    clear_output_resource_tracking();
    if (output_invalidation_callback) {
        output_invalidation_callback();
    }
    render_targets.destroy_output_textures();
}

void TileRenderer::_create_output_texture(const Vector2i &p_size, RD::DataFormat p_format) {
    render_targets.create_output_textures(p_size, p_format);
}

Vector<String> TileRenderer::_build_common_shader_defines(bool p_include_dispatch_group) const {
    Vector<String> defines;
    if (instance_pipeline_buffers.presort_omitted) {
        defines.push_back("#define GS_TILE_IDENTITY_ORDER 1\n");
    }
    defines.push_back(vformat("#define GS_TILE_SIZE %d\n", config_state.tile_size));
    defines.push_back(vformat("#define GS_TILE_LOCAL_SIZE_X %d\n", config_state.tile_size));
    defines.push_back(vformat("#define GS_TILE_LOCAL_SIZE_Y %d\n", config_state.tile_size));
#ifdef TESTS_ENABLED
    defines.push_back("#define GS_TESTS_ENABLED 1\n#define GS_TEST_REGION_CONTROLS 1\n");
	{
		defines.push_back(GSSplatIdentityTestControl::shader_defines());
	}
	if (p_include_dispatch_group && debug_stats.membership_enabled()) {
		defines.push_back("#define GS_RECORD_LOSS_CAPTURE 1\n");
	}
#endif
	if (p_include_dispatch_group) {
        defines.push_back(vformat("#define GS_DISPATCH_LOCAL_SIZE_X %d\n", int(BINNING_GROUP_SIZE)));
    }
    // Enable subgroup optimizations if GPU supports them
    if (shader_resources.subgroups_available) {
        defines.push_back("#define GS_ENABLE_SUBGROUPS 1\n");
    }
    // Disable debug counters in production builds for significant performance gains
    // (eliminates ~20 atomic operations per splat that cause L2 cache thrashing)
	if (!diagnostics.debug_binning_counters_enabled) {
		defines.push_back("#define GS_DEBUG_COUNTERS_DISABLED 1\n");
	}
	if (render_settings.enable_packed_stage_data) {
		// Reaching this branch requires `enable_packed_stage_data` to have survived
		// the runtime gate at TileRenderer::_apply_render_params (~ line 415), which
		// flips it false whenever the packed-stage payload count exceeds UINT16_MAX.
		// The shader's gs_pack_conic_y_and_index() truncates global_idx to 16 bits
		// (shaders/includes/tile_projection_common.glsl), and the rasterizer rejects
		// stored_global_idx != sorted_idx silently — so this define must never be
		// emitted with a payload size above 65535.
		defines.push_back("#define GS_PACKED_STAGE_DATA 1\n");
	}
	if (render_settings.enable_tighter_bounds) {
		defines.push_back("#define GS_TIGHTER_BOUNDS 1\n");
	}
	if (render_settings.enable_sh_amortization) {
		defines.push_back("#define GS_SH_AMORTIZATION 1\n");
	}
		if (instance_pipeline_buffers.quantization_required) {
			defines.push_back("#define USE_QUANTIZED_GAUSSIANS 1\n");
		}
    if (instance_pipeline_buffers.hlod_relative) {
        defines.push_back("#define GS_HLOD_RELATIVE_PAYLOAD 1\n");
    }
	RendererRD::LightStorage *light_storage = RendererRD::LightStorage::get_singleton();
	uint32_t max_directional_lights = light_storage ? light_storage->get_max_directional_lights() : 1u;
	if (max_directional_lights == 0u) {
		max_directional_lights = 1u;
	}
	defines.push_back(vformat("#define MAX_DIRECTIONAL_LIGHT_DATA_STRUCTS %d\n", max_directional_lights));
	defines.push_back(vformat("#define GS_MAX_OMNI_LIGHTS %d\n", uint32_t(MAX_OMNI_LIGHTS)));
	defines.push_back(vformat("#define GS_MAX_SPOT_LIGHTS %d\n", uint32_t(MAX_SPOT_LIGHTS)));
	return defines;
}

static uint32_t _required_tile_bits(uint32_t p_total_tiles) {
    if (p_total_tiles <= 1u) {
        return 0u;
    }
    uint32_t bits = 0u;
    uint32_t value = p_total_tiles - 1u;
    while (value > 0u) {
        ++bits;
        value >>= 1u;
    }
    return bits;
}

SortKeyConfig TileRenderer::_get_effective_sort_key_config() const {
    SortKeyConfig cfg = SortKeyConfig::from_settings();
    if (!render_settings.global_sort_enabled) {
        // note: the non-global-sort path is intentionally not covered by the
        // 32-bit-engage warn/flag below (low-risk, out of scope for C4a).
        return cfg;
    }

	if (cfg.key_bits == 32) {
		uint32_t required_tile_bits = _required_tile_bits(grid_state.allocated_tiles); // As allocated: the sorter and the shaders are built for it.
		if (cfg.tile_bits + cfg.depth_bits > cfg.key_bits) {
			WARN_PRINT_ONCE(vformat("[TileRenderer] 32-bit sort keys require tile_bits + depth_bits <= 32 (got %d + %d); falling back to 64-bit keys",
					cfg.tile_bits, cfg.depth_bits));
			cfg.key_bits = 64;
			cfg.tile_bits = 32;
			cfg.depth_bits = 32;
			cfg.enable_tie_breaker = true;
		} else if (cfg.depth_bits >= cfg.key_bits && required_tile_bits > 0) {
			WARN_PRINT_ONCE("[TileRenderer] 32-bit multi-tile sort keys require depth_bits < 32 so tile_id remains encoded; falling back to 64-bit keys");
			cfg.key_bits = 64;
			cfg.tile_bits = 32;
			cfg.depth_bits = 32;
			cfg.enable_tie_breaker = true;
		} else if (required_tile_bits > cfg.tile_bits) {
			WARN_PRINT_ONCE(vformat("[TileRenderer] 32-bit sort keys require tile_bits>=%d (tile_count=%d); falling back to 64-bit keys",
					required_tile_bits, grid_state.allocated_tiles));
			cfg.key_bits = 64;
			cfg.tile_bits = 32;
			cfg.depth_bits = 32;
			cfg.enable_tie_breaker = true;
		} else if (cfg.depth_bits == 0) {
			WARN_PRINT_ONCE("[TileRenderer] 32-bit sort keys require depth_bits>0; falling back to 64-bit keys");
			cfg.key_bits = 64;
			cfg.tile_bits = 32;
			cfg.depth_bits = 32;
			cfg.enable_tie_breaker = true;
		}
	}

	if (cfg.key_bits == 32) {
		WARN_PRINT_ONCE("[TileRenderer] 32-bit sort keys ENGAGED (opt-in): 16-bit depth precision; expect banding/flicker on real-scan content. 64-bit is the only shippable config.");
		diagnostics.sort_key_32bit_engaged = true;
	}

    return cfg;
}

uint32_t TileRenderer::_get_sort_tie_bits() const {
	const SortKeyConfig key_config = _get_effective_sort_key_config();
	return GaussianSplatting::tile_order_tie_bits(key_config.key_bits, _required_tile_bits(grid_state.allocated_tiles));
}

Vector<String> TileRenderer::_build_binning_shader_defines() const {
	Vector<String> defines = _build_common_shader_defines(true);
	defines.push_back(vformat("#define GS_TILE_SPLAT_CAPACITY %d\n", MAX_SPLATS_PER_TILE));
	SortKeyConfig key_config = _get_effective_sort_key_config();
	defines.push_back(vformat("#define GS_SORT_KEY_BITS %d\n", key_config.key_bits));
	defines.push_back(vformat("#define GS_SORT_TILE_BITS %d\n", key_config.tile_bits));
	defines.push_back(vformat("#define GS_SORT_DEPTH_BITS %d\n", key_config.depth_bits));
	// #1544: one source for the tie width, shared with the total-order pass (tile_prefix_scan.glsl pass 4).
	const uint32_t tie_bits = _get_sort_tie_bits();
	defines.push_back(vformat("#define GS_SORT_TIE_BITS %d\n", tie_bits));
#ifdef TESTS_ENABLED
	{
		const String order_defines = GSTileOrderTestControl::binning_shader_defines();
		if (!order_defines.is_empty()) {
			defines.push_back(order_defines);
		}
	}
#endif
	if (render_settings.global_sort_enabled) {
		defines.push_back("#define GS_TILE_GLOBAL_SORT 1\n");
		defines.push_back("#define GS_TILE_GLOBAL_SORT_EMIT_PASS 1\n");
	}
	return defines;
}

uint32_t TileRenderer::_get_effective_raster_tile_cap() {
	return CLAMP<uint32_t>(g_gpu_sorting_config.max_raster_splats_per_tile, 256u, 131072u);
}

Vector<String> TileRenderer::_build_raster_shader_defines() const {
	Vector<String> defines = _build_common_shader_defines(false);
	defines.push_back(vformat("#define GS_TILE_SPLAT_CAPACITY %d\n", MAX_SPLATS_PER_TILE));
	defines.push_back(vformat("#define GS_MAX_RASTER_SPLATS_PER_TILE %d\n", _get_effective_raster_tile_cap()));
	// Per-splat scene-depth clip (slice D): the raster needs the sort key width to pick
	// break vs continue on the first behind-mesh splat. 64-bit keys pack the exact fp32
	// payload depth (traversal strictly non-decreasing in the compared value -> break is
	// sound); quantized keys are only bucket-monotonic -> continue. Same #425 single
	// source the binning defines use.
	const SortKeyConfig raster_key_config = _get_effective_sort_key_config();
	defines.push_back(vformat("#define GS_SORT_KEY_BITS %d\n", raster_key_config.key_bits));
	if (render_settings.global_sort_enabled) {
		defines.push_back("#define GS_TILE_GLOBAL_SORT 1\n");
	}
	// Enable compile-time raster stats collection when either:
	//   (a) debug binning counters are active (HUD / debug overlays), or
	//   (b) the perf-capture harness asked for shader counters explicitly.
	// Without this define, the rasterizer hot loop has zero counter variables
	// and zero stat branches, eliminating register pressure and warp
	// divergence. Both flags trigger a shader recompile when toggled, so
	// production runs with both flags off pay no atomic-counter cost.
	if (diagnostics.debug_binning_counters_enabled ||
			diagnostics.perf_capture_raster_shader_counters_enabled) {
		defines.push_back("#define GS_COLLECT_RASTER_STATS 1\n");
	}
	return defines;
}


void TileRenderer::_detect_subgroup_support(RenderingDevice *p_device) {
	if (!p_device) {
		return;
	}

	uint64_t device_id = p_device->get_device_instance_id();
	const bool *cached = subgroup_support_cache.getptr(device_id);
	if (cached) {
		shader_resources.subgroups_available = *cached;
		return;
	}

	uint64_t subgroup_ops = p_device->limit_get(RenderingDevice::LIMIT_SUBGROUP_OPERATIONS);
	uint64_t subgroup_stages = p_device->limit_get(RenderingDevice::LIMIT_SUBGROUP_IN_SHADERS);

	bool has_basic = (subgroup_ops & RenderingDevice::SUBGROUP_BASIC_BIT) != 0;
	bool has_ballot = (subgroup_ops & RenderingDevice::SUBGROUP_BALLOT_BIT) != 0;
	bool has_shuffle = (subgroup_ops & RenderingDevice::SUBGROUP_SHUFFLE_BIT) != 0;
	bool has_vote = (subgroup_ops & RenderingDevice::SUBGROUP_VOTE_BIT) != 0;
	bool has_compute = (subgroup_stages & RenderingDevice::SHADER_STAGE_COMPUTE_BIT) != 0;
	bool has_fragment = (subgroup_stages & RenderingDevice::SHADER_STAGE_FRAGMENT_BIT) != 0;

	shader_resources.subgroups_available = has_basic && has_ballot && has_shuffle && has_vote && has_compute && has_fragment;
	subgroup_support_cache.insert(device_id, shader_resources.subgroups_available);

	if (GaussianSplatting::is_debug_frame_logging_enabled()) {
		if (shader_resources.subgroups_available) {
			GS_LOG_INFO_DEFAULT(vformat("[TileRenderer] Subgroup operations available (basic=%d, ballot=%d, shuffle=%d, vote=%d, compute=%d, fragment=%d) - using optimized path",
					(int)has_basic, (int)has_ballot, (int)has_shuffle, (int)has_vote, (int)has_compute, (int)has_fragment));
		} else {
			GS_LOG_WARN_DEFAULT(vformat("[TileRenderer] Subgroup operations unavailable (basic=%d, ballot=%d, shuffle=%d, vote=%d, compute=%d, fragment=%d) - using atomicAdd fallback",
					(int)has_basic, (int)has_ballot, (int)has_shuffle, (int)has_vote, (int)has_compute, (int)has_fragment));
		}
	}
}

bool TileRenderer::_check_pipeline_validity(RenderingDevice *p_device, bool p_want_compute_raster) const {
	bool device_changed = shader_resources.shader_device != nullptr && shader_resources.shader_device != p_device;
	bool pipelines_valid = shader_resources.tile_binning_shader.is_valid() && shader_resources.tile_binning_pipeline.is_valid() &&
			shader_resources.tile_raster_shader.is_valid() && !device_changed;
	if (!p_want_compute_raster) {
		pipelines_valid = pipelines_valid && shader_resources.tile_raster_pipeline.is_valid();
	}
	if (render_settings.global_sort_enabled) {
		pipelines_valid = pipelines_valid && shader_resources.tile_binning_count_shader.is_valid() && shader_resources.tile_binning_count_pipeline.is_valid() &&
				shader_resources.tile_prefix_pipeline_pass1.is_valid() && shader_resources.tile_prefix_pipeline_pass2.is_valid() && shader_resources.tile_prefix_pipeline_pass3.is_valid() &&
				shader_resources.tile_prefix_pipeline_pass4.is_valid();
	}
	if (p_want_compute_raster) {
		pipelines_valid = pipelines_valid && shader_resources.tile_raster_compute_shader.is_valid() && shader_resources.tile_raster_compute_pipeline.is_valid();
	}
		pipelines_valid = pipelines_valid && shader_resources.quantized_storage_enabled == instance_pipeline_buffers.quantization_required;
	pipelines_valid = pipelines_valid && shader_resources.shader_defines_hash == _compute_shader_defines_hash();
	return pipelines_valid;
}

void TileRenderer::_initialize_shader_sources() {
	if (!shader_resources.tile_binning_shader_initialized) {
		ERR_FAIL_NULL(shader_resources.tile_binning_shader_source.get());
		Vector<String> variants;
		variants.push_back("");
		shader_resources.tile_binning_shader_source->initialize(variants);
		shader_resources.tile_binning_shader_initialized = true;
	}

	if (!shader_resources.tile_raster_shader_initialized) {
		ERR_FAIL_NULL(shader_resources.tile_raster_shader_source.get());
		Vector<String> variants;
		variants.push_back("");
		shader_resources.tile_raster_shader_source->initialize(variants);
		shader_resources.tile_raster_shader_initialized = true;
	}
	if (!shader_resources.tile_raster_compute_shader_initialized) {
		ERR_FAIL_NULL(shader_resources.tile_raster_compute_shader_source.get());
		Vector<String> variants;
		variants.push_back("");
		shader_resources.tile_raster_compute_shader_source->initialize(variants);
		shader_resources.tile_raster_compute_shader_initialized = true;
	}
	if (!shader_resources.tile_prefix_shader_initialized) {
		ERR_FAIL_NULL(shader_resources.tile_prefix_shader_source.get());
		Vector<String> variants;
		variants.push_back("");
		shader_resources.tile_prefix_shader_source->initialize(variants);
		shader_resources.tile_prefix_shader_initialized = true;
	}
}

void TileRenderer::_free_existing_pipelines(RenderingDevice *p_shader_owner) {
	if (shader_resources.tile_binning_pipeline.is_valid()) {
		if (p_shader_owner && p_shader_owner->compute_pipeline_is_valid(shader_resources.tile_binning_pipeline)) {
			p_shader_owner->free(shader_resources.tile_binning_pipeline);
		}
		shader_resources.tile_binning_pipeline = RID();
	}
	if (shader_resources.tile_binning_count_pipeline.is_valid()) {
		if (p_shader_owner && p_shader_owner->compute_pipeline_is_valid(shader_resources.tile_binning_count_pipeline)) {
			p_shader_owner->free(shader_resources.tile_binning_count_pipeline);
		}
		shader_resources.tile_binning_count_pipeline = RID();
	}
	if (shader_resources.tile_prefix_pipeline_pass1.is_valid()) {
		if (p_shader_owner && p_shader_owner->compute_pipeline_is_valid(shader_resources.tile_prefix_pipeline_pass1)) {
			p_shader_owner->free(shader_resources.tile_prefix_pipeline_pass1);
		}
		shader_resources.tile_prefix_pipeline_pass1 = RID();
	}
	if (shader_resources.tile_prefix_pipeline_pass2.is_valid()) {
		if (p_shader_owner && p_shader_owner->compute_pipeline_is_valid(shader_resources.tile_prefix_pipeline_pass2)) {
			p_shader_owner->free(shader_resources.tile_prefix_pipeline_pass2);
		}
		shader_resources.tile_prefix_pipeline_pass2 = RID();
	}
	if (shader_resources.tile_prefix_pipeline_pass3.is_valid()) {
		if (p_shader_owner && p_shader_owner->compute_pipeline_is_valid(shader_resources.tile_prefix_pipeline_pass3)) {
			p_shader_owner->free(shader_resources.tile_prefix_pipeline_pass3);
		}
		shader_resources.tile_prefix_pipeline_pass3 = RID();
	}
	if (shader_resources.tile_prefix_pipeline_pass4.is_valid()) {
		if (p_shader_owner && p_shader_owner->compute_pipeline_is_valid(shader_resources.tile_prefix_pipeline_pass4)) {
			p_shader_owner->free(shader_resources.tile_prefix_pipeline_pass4);
		}
		shader_resources.tile_prefix_pipeline_pass4 = RID();
	}
	if (shader_resources.tile_prefix_shader_pass2.is_valid()) {
		if (p_shader_owner) {
			p_shader_owner->free(shader_resources.tile_prefix_shader_pass2);
		}
		shader_resources.tile_prefix_shader_pass2 = RID();
	}
	if (shader_resources.tile_prefix_shader_pass3.is_valid()) {
		if (p_shader_owner) {
			p_shader_owner->free(shader_resources.tile_prefix_shader_pass3);
		}
		shader_resources.tile_prefix_shader_pass3 = RID();
	}
	if (shader_resources.tile_prefix_shader_pass4.is_valid()) {
		if (p_shader_owner) {
			p_shader_owner->free(shader_resources.tile_prefix_shader_pass4);
		}
		shader_resources.tile_prefix_shader_pass4 = RID();
	}
	if (shader_resources.tile_raster_pipeline.is_valid()) {
		if (p_shader_owner && p_shader_owner->render_pipeline_is_valid(shader_resources.tile_raster_pipeline)) {
			p_shader_owner->free(shader_resources.tile_raster_pipeline);
		}
		shader_resources.tile_raster_pipeline = RID();
	}
	shader_resources.cached_raster_framebuffer_format = RD::INVALID_ID;
	if (shader_resources.tile_raster_compute_pipeline.is_valid()) {
		if (p_shader_owner && p_shader_owner->compute_pipeline_is_valid(shader_resources.tile_raster_compute_pipeline)) {
			p_shader_owner->free(shader_resources.tile_raster_compute_pipeline);
		}
		shader_resources.tile_raster_compute_pipeline = RID();
	}

	if (shader_resources.tile_binning_shader.is_valid()) {
		if (p_shader_owner) {
			p_shader_owner->free(shader_resources.tile_binning_shader);
		}
		shader_resources.tile_binning_shader = RID();
	}
	if (shader_resources.tile_binning_count_shader.is_valid()) {
		if (p_shader_owner) {
			p_shader_owner->free(shader_resources.tile_binning_count_shader);
		}
		shader_resources.tile_binning_count_shader = RID();
	}
	if (shader_resources.tile_prefix_shader.is_valid()) {
		if (p_shader_owner) {
			p_shader_owner->free(shader_resources.tile_prefix_shader);
		}
		shader_resources.tile_prefix_shader = RID();
	}
	if (shader_resources.tile_raster_shader.is_valid()) {
		if (p_shader_owner) {
			p_shader_owner->free(shader_resources.tile_raster_shader);
		}
		shader_resources.tile_raster_shader = RID();
	}
	if (shader_resources.tile_raster_compute_shader.is_valid()) {
		if (p_shader_owner) {
			p_shader_owner->free(shader_resources.tile_raster_compute_shader);
		}
		shader_resources.tile_raster_compute_shader = RID();
	}
}

Error TileRenderer::_compile_binning_shaders(RenderingDevice *p_device) {
	ERR_FAIL_NULL_V(shader_compilation_manager, ERR_UNCONFIGURED);
	return shader_compilation_manager->compile_binning_shaders(p_device);
}

Error TileRenderer::_compile_prefix_shaders(RenderingDevice *p_device) {
	ERR_FAIL_NULL_V(shader_compilation_manager, ERR_UNCONFIGURED);
	return shader_compilation_manager->compile_prefix_shaders(p_device);
}

Error TileRenderer::_compile_raster_shaders(RenderingDevice *p_device, bool p_want_compute_raster) {
	ERR_FAIL_NULL_V(shader_compilation_manager, ERR_UNCONFIGURED);
	return shader_compilation_manager->compile_raster_shaders(p_device, p_want_compute_raster);
}

Error TileRenderer::_compile_tile_shaders() {
	ERR_FAIL_NULL_V(shader_compilation_manager, ERR_UNCONFIGURED);
#ifdef TESTS_ENABLED
	const bool force_address = GSSplatIdentityTestControl::get_force_address_keying();
	if (test_address_identity_enabled != force_address || test_game_shader_variant != GSSplatIdentityTestControl::shader_variant() ||
			test_tile_order_shader_variant != GSTileOrderTestControl::shader_variant()) {
		_release_compiled_shaders();
	}
#endif
	const Error result = shader_compilation_manager->compile_all_shaders(device_context.resource_rd);
#ifdef TESTS_ENABLED
	if (result == OK) {
		test_address_identity_enabled = force_address;
		test_game_shader_variant = GSSplatIdentityTestControl::shader_variant();
		test_tile_order_shader_variant = GSTileOrderTestControl::shader_variant();
	}
#endif
	return result;
}

uint64_t TileRenderer::_compute_shader_defines_hash() const {
	Vector<String> binning_defines = _build_binning_shader_defines();
	Vector<String> raster_defines = _build_raster_shader_defines();
	uint64_t seed = HASH_MURMUR3_SEED;
	seed = hash64_murmur3_64(_hash_shader_defines(binning_defines), seed);
	seed = hash64_murmur3_64(_hash_shader_defines(raster_defines), seed);
	return seed;
}

void TileRenderer::_clear_debug_counters() {
	debug_stats.clear_counters(_get_resource_device());
}

void TileRenderer::_update_splat_audit_buffer(const RenderParams &p_params) {
	debug_stats.update_splat_audit_buffer(_get_resource_device(), p_params, frame_state.current_frame_serial);
}

uint32_t TileRenderer::_get_projection_stride() const {
	return render_settings.enable_packed_stage_data ? TileProjectionLayout::STRIDE_PACKED : TileProjectionLayout::STRIDE_FULL;
}

uint64_t TileRenderer::_compute_projection_buffer_bytes(uint32_t p_visible_count, uint32_t &r_capacity, bool p_exact) {
	const uint32_t required_elements = MAX<uint32_t>(p_visible_count, 1u);

	uint32_t target_capacity = 1u;
	while (target_capacity < required_elements && target_capacity < (1u << 31)) {
		target_capacity <<= 1u;
	}
	if (p_exact || target_capacity < required_elements) {
		target_capacity = required_elements;
	}

	r_capacity = target_capacity;
	return uint64_t(target_capacity) * uint64_t(_get_projection_stride());
}

void TileRenderer::_ensure_global_projection_buffer(uint32_t p_visible_count) {
	projection_buffers.ensure_projection_buffer(p_visible_count);
}

void TileRenderer::_ensure_global_sort_resources(uint32_t p_visible_count, bool p_growth_headroom) {
	global_sort_resources.ensure_resources(p_visible_count, p_growth_headroom);
}
bool TileRenderer::_update_global_tile_ranges(const RID &p_gaussian_buffer, const RID &p_sorted_indices,
        RenderingDevice *p_device, uint32_t &r_record_count, uint32_t &r_raw_record_count, bool p_allow_sync_readback,
        double *r_readback_cpu_wall_ms) {
    return prefix_scan_stage.update_global_tile_ranges(p_gaussian_buffer, p_sorted_indices, p_device, r_record_count,
            r_raw_record_count, p_allow_sync_readback, r_readback_cpu_wall_ms);
}

void TileRenderer::_reset_timestamp_tracking() {
	timing_state.overlap_count_timestamp.reset();
	timing_state.binning_timestamp.reset();
	timing_state.overlap_emit_timestamp.reset();
	timing_state.overlap_sort_timestamp.reset();
	timing_state.raster_timestamp.reset();
	timing_state.prefix_timestamp.reset();
	timing_state.resolve_timestamp.reset();
	if (!gpu_timestamp_capture_enabled) {
		timing_state.last_overlap_count_gpu_ms = 0.0f;
		timing_state.last_binning_gpu_ms = 0.0f;
		timing_state.last_overlap_emit_gpu_ms = 0.0f;
		timing_state.last_overlap_sort_gpu_ms = 0.0f;
		timing_state.last_overlap_sort_cpu_dispatch_ms = 0.0f;
		timing_state.last_raster_gpu_ms = 0.0f;
		timing_state.last_prefix_gpu_ms = 0.0f;
		timing_state.last_prefix_cpu_sync_fallback_ms = 0.0f;
		timing_state.last_resolve_gpu_ms = 0.0f;
		timing_state.last_frame_gpu_ms = 0.0f;
		timing_state.overlap_count_gpu_timing_valid = false;
		timing_state.overlap_emit_gpu_timing_valid = false;
		timing_state.overlap_sort_gpu_timing_valid = false;
		timing_state.overlap_sort_cpu_dispatch_valid = false;
		timing_state.raster_gpu_timing_valid = false;
		timing_state.prefix_gpu_timing_valid = false;
		timing_state.prefix_cpu_sync_fallback_valid = false;
		timing_state.resolve_gpu_timing_valid = false;
		timing_state.frame_gpu_timing_valid = false;
		timing_state.gpu_timing_frame_serial = 0;
		timing_state.gpu_timing_frames_behind = 0;
		timing_state.pass_timing.reset();
		timing_state.frame_total_gate.drop_report();
		return;
	}
	// Keep last resolved values across frames. Timestamp availability can lag by
	// multiple frames on some backends; clearing every frame causes telemetry to
	// flap to zero and hides otherwise valid samples.
}

bool TileRenderer::_resolve_timestamp_range(TimestampRange &p_range, float &r_duration_ms) {
	r_duration_ms = 0.0f;
	if (!p_range.is_valid()) {
		return false;
	}

	RenderingDevice *device = p_range.device;
	if (!device) {
		p_range.reset();
		return false;
	}

	uint32_t timestamp_count = device->get_captured_timestamps_count();
	if (p_range.start_index >= timestamp_count || p_range.end_index >= timestamp_count) {
		p_range.reset();
		return false;
	}

	uint64_t start_gpu = device->get_captured_timestamp_gpu_time(p_range.start_index);
	uint64_t end_gpu = device->get_captured_timestamp_gpu_time(p_range.end_index);
	const bool valid_duration = end_gpu >= start_gpu;
	if (valid_duration) {
		r_duration_ms = (end_gpu - start_gpu) / 1000000.0f;
	}
#ifdef DEBUG_ENABLED
	if (!p_range.label.is_empty() && r_duration_ms > 0.0f) {
		GS_LOG_DEBUG(gs_logger::Category::GENERAL, vformat("[TileRenderer] %s GPU time: %.2f ms", p_range.label, r_duration_ms));
	}
#endif
	p_range.reset();
	return valid_duration;
}

void TileRenderer::_parse_timestamps_into_frame_map(RenderingDevice *p_device, uint32_t p_available,
        HashMap<uint64_t, GaussianSplatting::GpuPassTiming::FrameStages> &r_frames) const {
    if (!p_device) {
        return;
    }
    // Every pass marker is "<prefix><frame serial>_Begin|_End" (gpu_pass_timing.h). Since BV-04b this
    // includes cull, projection, pre-sort and composite, captured outside this renderer on the same
    // device under the frame serial RenderPipelineStages allocated for the pass.
    for (uint32_t i = 0; i < p_available; i++) {
        GaussianSplatting::GpuPassTiming::accumulate(r_frames, p_device->get_captured_timestamp_name(i),
                double(p_device->get_captured_timestamp_gpu_time(i)));
    }
}

void TileRenderer::_update_timing_metrics(const GaussianSplatting::GpuPassTiming::FrameDurations &p_frame,
		const GaussianSplatting::GpuPassTiming::FrameDurations &p_pipeline_frame) {
	using namespace GaussianSplatting::GpuPassTiming;
	// BV-04b: every pass (incl. cull / projection / pre-sort / composite), with frame serials and the
	// newest same-frame breakdown. p_pipeline_frame is the newest frame with ANY measured pass.
	timing_state.pass_timing.ingest(p_pipeline_frame, OS::get_singleton() ? OS::get_singleton()->get_ticks_usec() : 0,
			frame_dispatch_record(_get_submission_device(), p_pipeline_frame.serial));
	// Legacy tile-pass view. p_frame is the newest frame with a measured TILE pass (TILE_PASSES_MASK),
	// so these fields select their frame exactly as before BV-04b; semantics below are unchanged.
	struct LegacyDurations {
		uint64_t serial;
		bool has_data;
		double count_ms, bin_ms, overlap_sort_ms, raster_ms, prefix_ms, resolve_ms;
		bool count_valid, bin_valid, overlap_sort_valid, raster_valid, prefix_valid, resolve_valid;
	} p_durations = {
		p_frame.serial, p_frame.has_data,
		p_frame.ms[PASS_OVERLAP_COUNT], p_frame.ms[PASS_BINNING], p_frame.ms[PASS_OVERLAP_SORT],
		p_frame.ms[PASS_RASTER], p_frame.ms[PASS_PREFIX], p_frame.ms[PASS_RESOLVE],
		p_frame.has_data && p_frame.valid[PASS_OVERLAP_COUNT], p_frame.has_data && p_frame.valid[PASS_BINNING],
		p_frame.has_data && p_frame.valid[PASS_OVERLAP_SORT], p_frame.has_data && p_frame.valid[PASS_RASTER],
		p_frame.has_data && p_frame.valid[PASS_PREFIX], p_frame.has_data && p_frame.valid[PASS_RESOLVE],
	};

	// Runs on EVERY call, including the no-data frames resolve_gpu_timestamps_async() forwards
	// when a scene stops dispatching: per-pass ingestion self-skips without fresh data (all
	// *_valid are false), but the staleness pass below MUST still run so sticky timings age out
	// instead of reporting a previous scene's GPU cost forever.

	// Per-pass GPU timestamps resolve only INTERMITTENTLY: the mid-frame buffer_get_data flush
	// (prefix stage) wipes the main-submission markers on most frames, so only the sort — captured
	// in its own GPU submission — survives every frame; count/binning/raster/prefix/resolve resolve
	// only on frames where the flush timing happens to align. Therefore DON'T clobber a previously
	// resolved per-pass value with 0 on a frame where that pass didn't resolve: keep the last-known
	// GPU time and a sticky valid flag, so the monitors show stable real values instead of flickering
	// to 0. (_reset_timestamp_tracking() zeros these when timestamp capture is disabled.)
	// Age against a per-resolve counter, not the rasterizer frame serial (which freezes on the
	// empty/no-dispatch path), so sticky timings expire on an empty view (Codex follow-up on #397).
	const uint64_t cur_serial = ++timing_state.gpu_timing_age_serial;
	if (p_durations.count_valid) {
		timing_state.last_overlap_count_gpu_ms = (float)p_durations.count_ms;
		timing_state.overlap_count_gpu_timing_valid = true;
		timing_state.last_overlap_count_resolved_serial = cur_serial;
	}
	if (p_durations.bin_valid) {
		timing_state.last_overlap_emit_gpu_ms = (float)p_durations.bin_ms;
		timing_state.last_binning_gpu_ms = timing_state.last_overlap_emit_gpu_ms;
		timing_state.overlap_emit_gpu_timing_valid = true;
		timing_state.last_overlap_emit_resolved_serial = cur_serial;
	}
	if (p_durations.overlap_sort_valid) {
		timing_state.last_overlap_sort_gpu_ms = (float)p_durations.overlap_sort_ms;
		timing_state.overlap_sort_gpu_timing_valid = true;
		timing_state.last_overlap_sort_resolved_serial = cur_serial;
	}
	if (p_durations.raster_valid) {
		timing_state.last_raster_gpu_ms = (float)p_durations.raster_ms;
		timing_state.raster_gpu_timing_valid = true;
		timing_state.last_raster_resolved_serial = cur_serial;
	}
	if (p_durations.prefix_valid) {
		timing_state.last_prefix_gpu_ms = (float)p_durations.prefix_ms;
		timing_state.prefix_gpu_timing_valid = true;
		timing_state.last_prefix_resolved_serial = cur_serial;
	}
	if (p_durations.resolve_valid) {
		timing_state.last_resolve_gpu_ms = (float)p_durations.resolve_ms;
		timing_state.resolve_gpu_timing_valid = true;
		timing_state.last_resolve_resolved_serial = cur_serial;
	}
	// Staleness bound (per dual review): a pass that legitimately STOPS dispatching (raster
	// compute/fragment switch, skipped resolve, empty view) must not report a frozen value forever.
	// Clear a sticky per-pass valid flag once it has not resolved for GPU_PASS_STALE_FRAMES; passes
	// that keep resolving intermittently stay valid.
	constexpr uint64_t GPU_PASS_STALE_FRAMES = 120; // ~2s at 60fps
	auto expire_stale = [cur_serial](bool &r_valid, float &r_value, uint64_t p_resolved_serial) {
		if (r_valid && cur_serial > p_resolved_serial && (cur_serial - p_resolved_serial) > GPU_PASS_STALE_FRAMES) {
			r_valid = false;
			r_value = 0.0f;
		}
	};
	expire_stale(timing_state.overlap_count_gpu_timing_valid, timing_state.last_overlap_count_gpu_ms, timing_state.last_overlap_count_resolved_serial);
	expire_stale(timing_state.overlap_emit_gpu_timing_valid, timing_state.last_overlap_emit_gpu_ms, timing_state.last_overlap_emit_resolved_serial);
	if (!timing_state.overlap_emit_gpu_timing_valid) {
		timing_state.last_binning_gpu_ms = 0.0f; // binning mirrors emit
	}
	expire_stale(timing_state.overlap_sort_gpu_timing_valid, timing_state.last_overlap_sort_gpu_ms, timing_state.last_overlap_sort_resolved_serial);
	expire_stale(timing_state.raster_gpu_timing_valid, timing_state.last_raster_gpu_ms, timing_state.last_raster_resolved_serial);
	expire_stale(timing_state.prefix_gpu_timing_valid, timing_state.last_prefix_gpu_ms, timing_state.last_prefix_resolved_serial);
	expire_stale(timing_state.resolve_gpu_timing_valid, timing_state.last_resolve_gpu_ms, timing_state.last_resolve_resolved_serial);
	// #530: the frame total is ONE frame's sum, never a sum of sticky per-pass values from different frames (that sum was
	// reported valid with a serial that stayed fixed for tens of frames). It is the newest coherent frame of the pass table
	// (every pass its route dispatched, measured in that frame), reported valid only in the engine frame whose resolve
	// measured it (FrameTotalGate: every refresh of that engine frame, no later one). Otherwise the last coherent total stays readable but invalid, with its serial, so
	// gpu_timing_frames_behind shows its age; once that frame ages out of the table the total reads 0.
	const PassTimingSnapshot &coherent = timing_state.pass_timing.get_snapshot();
	const uint64_t resolved_serial = p_pipeline_frame.has_data ? p_pipeline_frame.serial : 0u;
	// RSG::rasterizer dangles after a RenderingServer finished; the server singleton gates the read (see gs_live_rasterizer).
	const uint64_t engine_frame = RenderingServer::get_singleton() && RSG::rasterizer ? RSG::rasterizer->get_frame_number() : 0u;
	if (timing_state.frame_total_gate.update(coherent, resolved_serial, engine_frame)) {
		timing_state.last_frame_gpu_ms = timing_state.frame_total_gate.total_ms;
		timing_state.frame_gpu_timing_valid = true;
		timing_state.gpu_timing_frame_serial = timing_state.frame_total_gate.serial;
	} else {
		timing_state.frame_gpu_timing_valid = false;
		if (coherent.coherent_pass_mask == 0u) { timing_state.last_frame_gpu_ms = 0.0f; }
	}
	if (timing_state.gpu_timing_frame_serial != 0) {
		timing_state.gpu_timing_frames_behind = (frame_state.current_frame_serial > timing_state.gpu_timing_frame_serial)
				? (frame_state.current_frame_serial - timing_state.gpu_timing_frame_serial)
				: 0;
	}
}

void TileRenderer::resolve_gpu_timestamps_async() {
    RenderingDevice *device = _get_submission_device();
    if (!device) {
        return;
    }

    if (device_context.performance_monitor) {
        device_context.performance_monitor->set_rendering_device(device);
    }

    // NOTE: Godot resets timestamps each frame. get_captured_timestamps_count() returns
    // the count from the PREVIOUS frame's submission. We must read ALL timestamps from
    // index 0 each time, not incrementally.
    const uint32_t available = device->get_captured_timestamps_count();
    if (available == 0) {
        if (timing_state.gpu_timing_frame_serial > 0 && frame_state.current_frame_serial > timing_state.gpu_timing_frame_serial) {
            timing_state.gpu_timing_frames_behind = frame_state.current_frame_serial - timing_state.gpu_timing_frame_serial;
        }
        // No fresh timestamps this frame (empty / no-dispatch view): still run the staleness pass
        // so the sticky per-pass timings age out instead of reporting the last scene's cost forever.
        _update_timing_metrics(GaussianSplatting::GpuPassTiming::FrameDurations(),
                GaussianSplatting::GpuPassTiming::FrameDurations());
        return;
    }

    HashMap<uint64_t, GaussianSplatting::GpuPassTiming::FrameStages> frame_times;
    _parse_timestamps_into_frame_map(device, available, frame_times);

    const GaussianSplatting::GpuPassTiming::FrameDurations durations =
            GaussianSplatting::GpuPassTiming::latest_frame(frame_times, GaussianSplatting::GpuPassTiming::TILE_PASSES_MASK);
    const GaussianSplatting::GpuPassTiming::FrameDurations pipeline_durations =
            GaussianSplatting::GpuPassTiming::latest_frame(frame_times);
    _update_timing_metrics(durations, pipeline_durations);
    if (!durations.has_data && timing_state.gpu_timing_frame_serial > 0 && frame_state.current_frame_serial > timing_state.gpu_timing_frame_serial) {
        timing_state.gpu_timing_frames_behind = frame_state.current_frame_serial - timing_state.gpu_timing_frame_serial;
    }

    if (device_context.performance_monitor) {
        if (durations.has_data) {
            device_context.performance_monitor->record_completion(durations.serial, durations.serial);
        }
        device_context.performance_monitor->detect_pipeline_stalls(RID());
    }
}

RID TileRenderer::render(RenderingDevice *p_rendering_device, const RenderParams &p_params) {
    RenderingDevice *resource_device = _get_resource_device();
    ERR_FAIL_NULL_V_MSG(resource_device, RID(), "[TileRenderer] Rendering device is required");

    last_hlod_refusal = String();
    RenderFrameExecutor executor(*this, p_rendering_device, p_params, resource_device);
    return executor.run();
}

uint64_t TileRenderer::_dispatch_tile_binning(uint32_t p_gaussian_count, RID p_buffer_uniform_set, RID p_param_uniform_set,
        RID p_lighting_uniform_set, RenderingDevice *p_submission_device, bool p_requires_sync) {
	return binning_stage.dispatch_tile_binning(p_gaussian_count, p_buffer_uniform_set, p_param_uniform_set, p_lighting_uniform_set, p_submission_device,
			p_requires_sync);
}

uint64_t TileRenderer::_dispatch_tile_binning_count(uint32_t p_gaussian_count, RID p_buffer_uniform_set, RID p_param_uniform_set,
        RID p_lighting_uniform_set, RenderingDevice *p_submission_device, bool p_requires_sync) {
	return binning_stage.dispatch_tile_binning_count(p_gaussian_count, p_buffer_uniform_set, p_param_uniform_set, p_lighting_uniform_set, p_submission_device,
			p_requires_sync);
}

TileRenderer::RasterDecision TileRenderer::_evaluate_raster_path(RenderingDevice *p_device) const {
    RasterDecision decision;
    decision.use_compute = false;

    if (!p_device) {
        decision.reason = "Render device unavailable";
        return decision;
    }
    if (!render_settings.allow_compute_raster) {
        decision.reason = "Compute raster disabled by pipeline settings";
        return decision;
    }
    if (!shader_resources.tile_raster_compute_shader.is_valid() || !shader_resources.tile_raster_compute_pipeline.is_valid()) {
        decision.reason = "Compute raster shader/pipeline not compiled";
        return decision;
    }

    if (config_state.tile_size <= 0) {
        decision.reason = "Tile size not set";
        return decision;
    }

    if (!render_targets.output_texture.is_valid() || !render_targets.depth_texture.is_valid()) {
        decision.reason = "Output/depth textures are not allocated";
        return decision;
    }
    if (!p_device->texture_is_valid(render_targets.output_texture) ||
            !p_device->texture_is_valid(render_targets.depth_texture)) {
        decision.reason = "Output/depth textures are invalid on the device";
        return decision;
    }

    RD::TextureFormat output_tex_format = p_device->texture_get_format(render_targets.output_texture);
    const RD::DataFormat actual_output_format = output_tex_format.format;
    if (_is_srgb_format(actual_output_format) || _is_srgb_format(config_state.output_format)) {
        decision.reason = vformat("Compute raster blocked for sRGB output (requested=%d actual=%d); using fragment path until explicit conversion exists",
                int(config_state.output_format), int(actual_output_format));
        return decision;
    }

    if (actual_output_format != _resolve_storage_compatible_color_format(actual_output_format)) {
        decision.reason = vformat("Compute raster requires storage-compatible output format; actual format %d uses fragment path",
                int(actual_output_format));
        return decision;
    }

    if (actual_output_format != RD::DATA_FORMAT_R8G8B8A8_UNORM) {
        decision.reason = vformat("Compute raster supports RGBA8 UNORM imageStore only; actual format %d uses fragment path",
                int(actual_output_format));
        return decision;
    }

    const uint64_t max_workgroup_x = MAX<uint64_t>(1u, p_device->limit_get(RenderingDevice::LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_X));
    const uint64_t max_workgroup_y = MAX<uint64_t>(1u, p_device->limit_get(RenderingDevice::LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_Y));
    const uint64_t max_invocations = MAX<uint64_t>(1u, p_device->limit_get(RenderingDevice::LIMIT_MAX_COMPUTE_WORKGROUP_INVOCATIONS));
    const uint64_t tile_size_u64 = uint64_t(config_state.tile_size);
    if (tile_size_u64 > max_workgroup_x || tile_size_u64 > max_workgroup_y) {
        decision.reason = vformat("Tile size %d exceeds device workgroup size limit (max_x=%s max_y=%s)",
                config_state.tile_size, String::num_uint64(max_workgroup_x), String::num_uint64(max_workgroup_y));
        return decision;
    }
    if (tile_size_u64 * tile_size_u64 > max_invocations) {
        decision.reason = vformat("Tile size %d exceeds device workgroup invocation limit (%s)",
                config_state.tile_size, String::num_uint64(max_invocations));
        return decision;
    }

    if (!p_device->compute_pipeline_is_valid(shader_resources.tile_raster_compute_pipeline)) {
        decision.reason = "Compute raster pipeline validation failed";
        return decision;
    }

    decision.use_compute = true;
    decision.reason = "Compute raster enabled";
    return decision;
}

void TileRenderer::_log_raster_path_decision(const RasterDecision &p_decision) {

    if (perf_metrics.last_raster_choice_initialized &&
            perf_metrics.last_raster_choice_compute == p_decision.use_compute &&
            perf_metrics.last_raster_choice_reason == p_decision.reason) {
        return;
    }

    perf_metrics.last_raster_choice_initialized = true;
    perf_metrics.last_raster_choice_compute = p_decision.use_compute;
    perf_metrics.last_raster_choice_reason = p_decision.reason;

    if (p_decision.use_compute) {
        GS_LOG_INFO_DEFAULT(vformat("[TileRenderer] Raster path: compute (%s)", p_decision.reason));
    } else {
        GS_LOG_INFO_DEFAULT(vformat("[TileRenderer] Raster path: fragment (%s)", p_decision.reason));
    }
}

TileRenderer::RasterDispatchResult TileRenderer::_dispatch_tile_rasterizer_compute(uint32_t p_gaussian_count, RID p_buffer_uniform_set, RID p_param_uniform_set,
        RID p_image_uniform_set, RenderingDevice *p_submission_device) {
    return raster_stage.dispatch_tile_rasterizer_compute(p_gaussian_count, p_buffer_uniform_set, p_param_uniform_set,
            p_image_uniform_set, p_submission_device);
}

TileRenderer::RasterDispatchResult TileRenderer::_dispatch_tile_rasterizer(uint32_t p_gaussian_count, RID p_buffer_uniform_set, RID p_param_uniform_set,
        RenderingDevice *p_submission_device) {
    return raster_stage.dispatch_tile_rasterizer(p_gaussian_count, p_buffer_uniform_set, p_param_uniform_set, p_submission_device);
}

void TileRenderer::_dispatch_tile_resolve(const Vector2i &p_viewport, int p_tile_size, bool p_output_is_premultiplied,
        const RenderParams &p_params) {
    resolve_stage.dispatch_tile_resolve(p_viewport, p_tile_size, p_output_is_premultiplied, p_params);
}

void TileRenderer::_queue_submission(RenderingDevice *p_device, bool p_requires_sync) {
    if (!p_device) {
        return;
    }

    // Use safe submit - only submits on local devices (main device syncs automatically)
    gs_device_utils::safe_submit(p_device);

    // NOTE: diagnostics.runtime_statistics_enabled no longer forces sync - we use async readback
    // for tile counts statistics (see _collect_render_statistics and _on_tile_counts_readback).
    // This avoids the 40ms GPU stall that was caused by synchronous buffer readback.
	bool needs_sync = p_requires_sync;
	if (needs_sync) {
		gs_device_utils::safe_sync(p_device);
		timing_state.overlap_count_gpu_timing_valid = _resolve_timestamp_range(timing_state.overlap_count_timestamp, timing_state.last_overlap_count_gpu_ms);
		timing_state.overlap_emit_gpu_timing_valid = _resolve_timestamp_range(timing_state.overlap_emit_timestamp, timing_state.last_overlap_emit_gpu_ms);
		if (!timing_state.overlap_emit_gpu_timing_valid) {
			timing_state.overlap_emit_gpu_timing_valid = _resolve_timestamp_range(timing_state.binning_timestamp, timing_state.last_overlap_emit_gpu_ms);
		} else {
			timing_state.binning_timestamp.reset();
		}
		timing_state.last_binning_gpu_ms = timing_state.last_overlap_emit_gpu_ms;
		timing_state.overlap_sort_gpu_timing_valid = _resolve_timestamp_range(timing_state.overlap_sort_timestamp, timing_state.last_overlap_sort_gpu_ms);
		timing_state.raster_gpu_timing_valid = _resolve_timestamp_range(timing_state.raster_timestamp, timing_state.last_raster_gpu_ms);
		timing_state.prefix_gpu_timing_valid = _resolve_timestamp_range(timing_state.prefix_timestamp, timing_state.last_prefix_gpu_ms);
		timing_state.resolve_gpu_timing_valid = _resolve_timestamp_range(timing_state.resolve_timestamp, timing_state.last_resolve_gpu_ms);
		timing_state.last_frame_gpu_ms = 0.0f;
		timing_state.last_frame_gpu_ms += timing_state.overlap_count_gpu_timing_valid ? timing_state.last_overlap_count_gpu_ms : 0.0f;
		timing_state.last_frame_gpu_ms += timing_state.prefix_gpu_timing_valid ? timing_state.last_prefix_gpu_ms : 0.0f;
		timing_state.last_frame_gpu_ms += timing_state.overlap_emit_gpu_timing_valid ? timing_state.last_overlap_emit_gpu_ms : 0.0f;
		timing_state.last_frame_gpu_ms += timing_state.overlap_sort_gpu_timing_valid ? timing_state.last_overlap_sort_gpu_ms : 0.0f;
		timing_state.last_frame_gpu_ms += timing_state.raster_gpu_timing_valid ? timing_state.last_raster_gpu_ms : 0.0f;
		timing_state.last_frame_gpu_ms += timing_state.resolve_gpu_timing_valid ? timing_state.last_resolve_gpu_ms : 0.0f;
		timing_state.frame_gpu_timing_valid = timing_state.overlap_count_gpu_timing_valid ||
				timing_state.prefix_gpu_timing_valid ||
				timing_state.overlap_emit_gpu_timing_valid ||
				timing_state.overlap_sort_gpu_timing_valid ||
				timing_state.raster_gpu_timing_valid ||
				timing_state.resolve_gpu_timing_valid;
	}
}

void TileRenderer::_flush_pending_submission(bool p_block) {
    RenderingDevice *device = _get_submission_device();
    if (!device) {
        return;
    }

	if (p_block) {
		// Use safe sync - only syncs on local devices (main device syncs automatically)
		gs_device_utils::safe_sync(device);
		timing_state.overlap_count_gpu_timing_valid = _resolve_timestamp_range(timing_state.overlap_count_timestamp, timing_state.last_overlap_count_gpu_ms);
		timing_state.overlap_emit_gpu_timing_valid = _resolve_timestamp_range(timing_state.overlap_emit_timestamp, timing_state.last_overlap_emit_gpu_ms);
		if (!timing_state.overlap_emit_gpu_timing_valid) {
			timing_state.overlap_emit_gpu_timing_valid = _resolve_timestamp_range(timing_state.binning_timestamp, timing_state.last_overlap_emit_gpu_ms);
		} else {
			timing_state.binning_timestamp.reset();
		}
		timing_state.last_binning_gpu_ms = timing_state.last_overlap_emit_gpu_ms;
		timing_state.overlap_sort_gpu_timing_valid = _resolve_timestamp_range(timing_state.overlap_sort_timestamp, timing_state.last_overlap_sort_gpu_ms);
		timing_state.raster_gpu_timing_valid = _resolve_timestamp_range(timing_state.raster_timestamp, timing_state.last_raster_gpu_ms);
		timing_state.prefix_gpu_timing_valid = _resolve_timestamp_range(timing_state.prefix_timestamp, timing_state.last_prefix_gpu_ms);
		timing_state.resolve_gpu_timing_valid = _resolve_timestamp_range(timing_state.resolve_timestamp, timing_state.last_resolve_gpu_ms);
		timing_state.last_frame_gpu_ms = 0.0f;
		timing_state.last_frame_gpu_ms += timing_state.overlap_count_gpu_timing_valid ? timing_state.last_overlap_count_gpu_ms : 0.0f;
		timing_state.last_frame_gpu_ms += timing_state.prefix_gpu_timing_valid ? timing_state.last_prefix_gpu_ms : 0.0f;
		timing_state.last_frame_gpu_ms += timing_state.overlap_emit_gpu_timing_valid ? timing_state.last_overlap_emit_gpu_ms : 0.0f;
		timing_state.last_frame_gpu_ms += timing_state.overlap_sort_gpu_timing_valid ? timing_state.last_overlap_sort_gpu_ms : 0.0f;
		timing_state.last_frame_gpu_ms += timing_state.raster_gpu_timing_valid ? timing_state.last_raster_gpu_ms : 0.0f;
		timing_state.last_frame_gpu_ms += timing_state.resolve_gpu_timing_valid ? timing_state.last_resolve_gpu_ms : 0.0f;
		timing_state.frame_gpu_timing_valid = timing_state.overlap_count_gpu_timing_valid ||
				timing_state.prefix_gpu_timing_valid ||
				timing_state.overlap_emit_gpu_timing_valid ||
				timing_state.overlap_sort_gpu_timing_valid ||
				timing_state.raster_gpu_timing_valid ||
				timing_state.resolve_gpu_timing_valid;
		resolve_gpu_timestamps_async();
	}
}

RenderingDevice *TileRenderer::_get_resource_device() const {
    return device_context.resource_rd;
}

RenderingDevice *TileRenderer::_get_submission_device() {
    if (device_context.submission_rd) {
        device_context.warned_missing_submission_device = false;
        return device_context.submission_rd;
    }

    if (RenderingDevice *resource = _get_resource_device()) {
        device_context.submission_rd = resource;
        device_context.warned_missing_submission_device = false;
        return device_context.submission_rd;
    }

    if (!device_context.warned_missing_submission_device) {
        GS_LOG_WARN_DEFAULT("[TileRenderer] Unable to acquire submission RenderingDevice");
        device_context.warned_missing_submission_device = true;
    }

    return nullptr;
}

RenderingDevice *TileRenderer::_acquire_submission_device() {
    return _get_submission_device();
}

void TileRenderer::_release_compiled_shaders() {
    // Thread-safety invariant: every caller runs on the render/submission thread
    // during render setup -- the config-change path (~line 485) and the
    // debug/perf toggles, which are only ever reached when render params are
    // synced to the tile renderer (tile_renderer.cpp:399 and
    // render_debug_state_orchestrator.cpp:767) -- or during teardown, never
    // concurrently with an in-flight render. The GaussianSplatRenderer-level
    // setters merely store flags in debug_config; they do not reach this method
    // off the render thread. So freeing the GPU objects synchronously here
    // cannot race a command list that still references them.
    //
    // Device ownership mirrors cleanup()'s long-standing semantics: shaders are
    // freed on the resource device, pipelines on shader_device (the device the
    // main set was compiled on). With a single device -- the shipped config and
    // the one issue #298 reproduces -- these are identical and every RID is freed
    // on its owner. A split resource/submission device is a PRE-EXISTING
    // limitation, not introduced here: tile_resolve_shader/tile_resolve_pipeline
    // are compiled lazily on whichever device dispatch_tile_resolve passed
    // (tile_render_resolve.cpp:1054 vs :1075), so no single
    // (p_device, p_pipeline_owner) pair frees a mixed-ownership set correctly.
    // Keeping the original semantics means this fix changes no device behavior --
    // only free-before-clear. Closing the split-device case fully needs per-RID
    // owner tracking in TileShaderResources::release() and is out of scope.
    RenderingDevice *resource = _get_resource_device();
    RenderingDevice *pipeline_owner = shader_resources.shader_device ? shader_resources.shader_device : resource;
    RenderingDevice *shader_owner = resource ? resource : pipeline_owner;
    // release() frees the pipelines + shaders and then resets the RID state, so
    // it fully replaces the previous bare reset_state() while closing the leak.
    shader_resources.release(shader_owner, pipeline_owner);
}

void TileRenderer::_invalidate_descriptor_cache(bool p_preserve_scene_depth) {
#ifdef TESTS_ENABLED
    debug_stats.membership_sets.clear();
#endif
    descriptor_generation++;

    // Release GPU uniform set objects. The generation counter will force
    // acquire_* functions to rebuild on next access.
    auto release_set = [](RID &p_rid, RenderingDevice *p_device) {
        if (p_rid.is_valid() && p_device && p_device->uniform_set_is_valid(p_rid)) {
            p_device->free(p_rid);
        }
        p_rid = RID();
    };

    // Binning stage
    release_set(binning_stage.cached_binning_buffer_uniform_set, binning_stage.cached_binning_buffer_device);
    release_set(binning_stage.cached_binning_buffer_uniform_set_alt, binning_stage.cached_binning_buffer_device);
    release_set(binning_stage.cached_binning_count_uniform_set, binning_stage.cached_binning_count_device);
    release_set(binning_stage.cached_binning_count_uniform_set_alt, binning_stage.cached_binning_count_device);
    release_set(binning_stage.cached_binning_param_uniform_set, binning_stage.cached_binning_param_device);
    binning_stage.cached_binning_buffer_device = nullptr;
    binning_stage.cached_binning_count_device = nullptr;
    binning_stage.cached_binning_param_device = nullptr;

    // Per-call params (vary per-frame).
    binning_stage.cached_binning_gaussian_buffer = RID();
    binning_stage.cached_binning_sorted_indices = RID();
    binning_stage.cached_binning_count_gaussian_buffer = RID();
    binning_stage.cached_binning_count_sorted_indices = RID();

    // Double-buffer tracking.
    binning_stage.cached_binning_tile_counts = RID();
    binning_stage.cached_binning_tile_counts_alt = RID();
    binning_stage.cached_binning_count_tile_counts = RID();
    binning_stage.cached_binning_count_tile_counts_alt = RID();

    // Prefix scan stage
    release_set(prefix_scan_stage.cached_binning_prefix_uniform_set, prefix_scan_stage.cached_binning_prefix_device);
    release_set(prefix_scan_stage.cached_binning_prefix_uniform_set_alt, prefix_scan_stage.cached_binning_prefix_device);
    prefix_scan_stage.cached_binning_prefix_device = nullptr;

    // Double-buffer tracking.
    prefix_scan_stage.cached_binning_prefix_tile_counts = RID();
    prefix_scan_stage.cached_binning_prefix_tile_counts_alt = RID();

    // Rasterizer stage
    release_set(raster_stage.cached_raster_buffer_uniform_set, raster_stage.cached_raster_buffer_device);
    release_set(raster_stage.cached_raster_param_uniform_set, raster_stage.cached_raster_param_device);
    release_set(raster_stage.cached_raster_compute_buffer_uniform_set, raster_stage.cached_raster_compute_buffer_device);
    release_set(raster_stage.cached_raster_compute_param_uniform_set, raster_stage.cached_raster_compute_param_device);
    release_set(raster_stage.cached_raster_image_uniform_set, raster_stage.cached_raster_image_device);
    raster_stage.cached_raster_buffer_device = nullptr;
    raster_stage.cached_raster_param_device = nullptr;
    raster_stage.cached_raster_compute_buffer_device = nullptr;
    raster_stage.cached_raster_compute_param_device = nullptr;
    raster_stage.cached_raster_image_device = nullptr;

    // Per-call params (vary per-frame).
    raster_stage.cached_raster_gaussian_buffer = RID();
    raster_stage.cached_raster_sorted_indices = RID();
    raster_stage.cached_raster_compute_gaussian_buffer = RID();
    raster_stage.cached_raster_compute_sorted_indices = RID();
    raster_stage.cached_state_uniform = RID();
    raster_stage.cached_raster_compute_state_uniform = RID();
    raster_stage.cached_raster_image_output = RID();
    raster_stage.cached_raster_image_depth = RID();
    raster_stage.cached_raster_image_normal = RID();
    // Per-splat scene-depth clip (slice D): drop the bound-RID keys and the stage-owned
    // sampler/fallback so the next acquire re-resolves them on the current device.
    raster_stage.cached_raster_scene_depth = RID();
    raster_stage.cached_raster_compute_scene_depth = RID();
    // An HLOD admission already charged the warmed fallback allocation. A new
    // buffer layout/content invalidates sets, not the same-device fallback.
    if ((p_preserve_scene_depth || hlod_scratch_preparing) &&
            (!raster_stage.scene_depth_fallback_texture.is_valid() ||
                    raster_stage.scene_depth_fallback_device == _get_resource_device()) &&
            (!raster_stage.scene_depth_sampler.is_valid() ||
                    raster_stage.scene_depth_sampler_device == _get_resource_device())) {
        return;
    }
    if (raster_stage.scene_depth_sampler.is_valid() && raster_stage.scene_depth_sampler_device) {
        raster_stage.scene_depth_sampler_device->free(raster_stage.scene_depth_sampler);
    }
    raster_stage.scene_depth_sampler = RID();
    raster_stage.scene_depth_sampler_device = nullptr;
    if (raster_stage.scene_depth_fallback_texture.is_valid() && raster_stage.scene_depth_fallback_device) {
        raster_stage.scene_depth_fallback_device->free(raster_stage.scene_depth_fallback_texture);
    }
    raster_stage.scene_depth_fallback_texture = RID();
    raster_stage.scene_depth_fallback_device = nullptr;
}

bool TileRenderer::_update_instance_pipeline_bindings(const RenderParams &p_params) {
    RenderParams same_content = p_params;
    same_content.hlod_content_generation = instance_pipeline_buffers.hlod_content_generation;
    same_content.hlod_origin_revision = instance_pipeline_buffers.hlod_origin_revision;
    if (!_instance_pipeline_bindings_changed(instance_pipeline_buffers, same_content) &&
            (instance_pipeline_buffers.hlod_content_generation != p_params.hlod_content_generation ||
                    instance_pipeline_buffers.hlod_origin_revision != p_params.hlod_origin_revision)) {
        // Same storage, new draw-list contents. Invalidate descriptor/readiness generation
        // without destroying unrelated fallback textures on every HLOD frame.
#ifdef TESTS_ENABLED
        if (debug_stats.membership_enabled()) {
            // Capture records describe the generation at set creation. Rebuild
            // cached parameter sets as well, retaining same-device depth inputs.
            _invalidate_descriptor_cache(true);
        } else
#endif
        {
            ++descriptor_generation;
        }
        _assign_instance_pipeline_bindings(instance_pipeline_buffers, p_params);
        return true;
    }
    if (instance_pipeline_buffers.hlod_relative != p_params.hlod_relative ||
            instance_pipeline_buffers.presort_omitted != p_params.presort_omitted) {
        _release_compiled_shaders();
    }
	return _apply_instance_pipeline_bindings(instance_pipeline_buffers, p_params, [this, &p_params]() {
		_invalidate_descriptor_cache(p_params.hlod_relative || instance_pipeline_buffers.hlod_relative);
	});
}

bool TileRenderer::_apply_instance_pipeline_bindings(InstancePipelineBindings &r_bindings,
		const RenderParams &p_params, const std::function<void()> &p_invalidate_descriptor_cache) {
	const bool bindings_changed = _instance_pipeline_bindings_changed(r_bindings, p_params);

	if (bindings_changed && p_invalidate_descriptor_cache) {
		p_invalidate_descriptor_cache();
	}

	_assign_instance_pipeline_bindings(r_bindings, p_params);

	return bindings_changed;
}

bool TileRenderer::_instance_pipeline_bindings_changed(const InstancePipelineBindings &p_bindings,
		const RenderParams &p_params) {
	const bool new_quantization_required = p_params.quantization_buffer.is_valid();
    return p_bindings.hlod_relative != p_params.hlod_relative ||
            p_bindings.presort_omitted != p_params.presort_omitted ||
            p_bindings.depth_sort_keys != p_params.depth_sort_keys ||
            p_bindings.hlod_draw_entry_buffer != p_params.hlod_draw_entry_buffer ||
            p_bindings.hlod_page_owner_buffer != p_params.hlod_page_owner_buffer ||
            p_bindings.hlod_draw_list_buffer != p_params.hlod_draw_list_buffer ||
            p_bindings.hlod_source_generation != p_params.hlod_source_generation ||
            p_bindings.hlod_content_generation != p_params.hlod_content_generation ||
            p_bindings.hlod_origin_revision != p_params.hlod_origin_revision ||
            p_bindings.instance_buffer != p_params.instance_buffer ||
			p_bindings.region_override_buffer != p_params.region_override_buffer ||
            p_bindings.instance_grading_buffer != p_params.instance_grading_buffer ||
			p_bindings.splat_ref_buffer != p_params.splat_ref_buffer ||
			p_bindings.chunk_meta_buffer != p_params.chunk_meta_buffer ||
			p_bindings.quantization_buffer != p_params.quantization_buffer ||
			p_bindings.indirect_count_buffer != p_params.instance_indirect_count_buffer ||
			p_bindings.indirect_dispatch_buffer != p_params.instance_indirect_dispatch_buffer ||
			p_bindings.quantization_required != new_quantization_required;
}

void TileRenderer::_assign_instance_pipeline_bindings(InstancePipelineBindings &r_bindings,
		const RenderParams &p_params) {
    r_bindings.hlod_relative = p_params.hlod_relative;
    r_bindings.presort_omitted = p_params.presort_omitted;
    r_bindings.depth_sort_keys = p_params.depth_sort_keys;
    r_bindings.hlod_draw_entry_buffer = p_params.hlod_draw_entry_buffer;
    r_bindings.hlod_page_owner_buffer = p_params.hlod_page_owner_buffer;
    r_bindings.hlod_draw_list_buffer = p_params.hlod_draw_list_buffer;
    r_bindings.hlod_source_generation = p_params.hlod_source_generation;
    r_bindings.hlod_content_generation = p_params.hlod_content_generation;
    r_bindings.hlod_origin_revision = p_params.hlod_origin_revision;
	r_bindings.instance_buffer = p_params.instance_buffer;
	r_bindings.instance_grading_buffer = p_params.instance_grading_buffer;
    r_bindings.region_override_buffer = p_params.region_override_buffer;
	r_bindings.splat_ref_buffer = p_params.splat_ref_buffer;
	r_bindings.chunk_meta_buffer = p_params.chunk_meta_buffer;
	r_bindings.quantization_buffer = p_params.quantization_buffer;
	r_bindings.quantization_required = p_params.quantization_buffer.is_valid();
	r_bindings.indirect_count_buffer = p_params.instance_indirect_count_buffer;
	r_bindings.indirect_dispatch_buffer = p_params.instance_indirect_dispatch_buffer;
}

#ifdef TESTS_ENABLED
Vector<uint64_t> TileRenderer::_test_instance_pipeline_binding_generation_trace(
		const Vector<RenderParams> &p_params_sequence) {
	InstancePipelineBindings bindings;
	uint64_t descriptor_generation = 0u;
	Vector<uint64_t> generation_trace;
	// #794: bounded by p_params_sequence.size(), not generation_trace.size(). This is
	// a TESTS_ENABLED-only helper, so an empty return is the correct failure: the
	// caller's assertions fail loudly on a short trace instead of the whole test
	// binary trapping and taking every later case with it (see tests/AGENTS.md on
	// REQUIRE not aborting in this build).
	if (!gs_resize_or_fail(generation_trace, p_params_sequence.size(),
				"TileRenderer::_test_instance_pipeline_binding_generation_trace")) {
		return Vector<uint64_t>();
	}

	for (int i = 0; i < p_params_sequence.size(); i++) {
		_apply_instance_pipeline_bindings(bindings, p_params_sequence[i], [&descriptor_generation]() {
			descriptor_generation++;
		});
		generation_trace.write[i] = descriptor_generation;
	}

	return generation_trace;
}

// Codex PR #419 round-2 Finding 2: snapshot the live compiled tile pipeline RIDs
// (the device-checkable subset of the #298 leak surface). Compute pipelines:
// binning / binning_count / prefix pass1-3 / raster_compute. Render pipeline:
// raster (lazily created during first render). Only currently-valid RIDs are
// returned so the survivor count after a recompile is a clean leak signal. The
// raster_compute vs raster split mirrors _free_existing_pipelines(): the compute
// variants are validated with compute_pipeline_is_valid, the graphics raster
// pipeline with render_pipeline_is_valid.
Vector<RID> TileRenderer::_test_compiled_pipeline_snapshot() const {
	Vector<RID> out;
	RenderingDevice *device = _get_resource_device();
	if (device == nullptr) {
		return out;
	}
	const RID compute_pipelines[] = {
		shader_resources.tile_binning_pipeline,
		shader_resources.tile_binning_count_pipeline,
		shader_resources.tile_prefix_pipeline_pass1,
		shader_resources.tile_prefix_pipeline_pass2,
		shader_resources.tile_prefix_pipeline_pass3,
		shader_resources.tile_prefix_pipeline_pass4,
		shader_resources.tile_raster_compute_pipeline,
	};
	for (const RID &rid : compute_pipelines) {
		if (rid.is_valid() && device->compute_pipeline_is_valid(rid)) {
			out.push_back(rid);
		}
	}
	if (shader_resources.tile_raster_pipeline.is_valid() &&
			device->render_pipeline_is_valid(shader_resources.tile_raster_pipeline)) {
		out.push_back(shader_resources.tile_raster_pipeline);
	}
	return out;
}

// Count how many of a previously captured pipeline-RID snapshot are STILL valid
// on the device. A pipeline RID may be either a compute or a graphics pipeline;
// check both so a leaked RID of either kind is counted. (Codex PR #419 Finding 2.)
uint32_t TileRenderer::_test_count_valid_pipelines(RenderingDevice *p_device, const Vector<RID> &p_pipelines) {
	if (p_device == nullptr) {
		return 0u;
	}
	uint32_t alive = 0u;
	for (const RID &rid : p_pipelines) {
		if (!rid.is_valid()) {
			continue;
		}
		if (p_device->compute_pipeline_is_valid(rid) || p_device->render_pipeline_is_valid(rid)) {
			alive++;
		}
	}
	return alive;
}
#endif

bool TileRenderer::_ensure_param_uniform_buffer(RenderingDevice *p_device) {
    return uniform_buffers.ensure_param_buffer(p_device);
}

RID TileRenderer::_get_default_state_uniform(RenderingDevice *p_device) {
    return uniform_buffers.get_default_state_uniform(p_device);
}

bool TileRenderer::_ensure_prefix_param_buffer(RenderingDevice *p_device, uint32_t p_size) {
	return uniform_buffers.ensure_prefix_param_buffer(p_device, p_size);
}

uint32_t TileRenderer::_clamp_overlap_record_budget(uint32_t p_requested) const {
	uint32_t capped = MAX<uint32_t>(p_requested, 1u);
	const uint32_t hard_cap = g_gpu_sorting_config.get_overlap_records_hard_cap();
	if (hard_cap != UINT32_MAX) {
		capped = MIN<uint32_t>(capped, hard_cap);
	}
	return capped;
}

uint32_t TileRenderer::_get_effective_overlap_capacity(uint32_t p_capacity_hint) const {
	const uint32_t capacity = p_capacity_hint > 0 ? p_capacity_hint : global_sort_resources.capacity;
	if (capacity == 0) {
		return 0;
	}
	return _clamp_overlap_record_budget(capacity);
}

void TileRenderer::_issue_async_tile_count_readback(RenderingDevice *p_device, uint32_t p_counts_bytes) {
	if (!p_device || async_readback.tile_counts_state.pending_readback) {
		return;
	}

	const uint64_t request_frame_serial = frame_state.current_frame_serial;
	async_readback.tile_counts_state.cached_total_tiles = grid_state.total_tiles;
	async_readback.tile_counts_state.pending_readback = true;
	async_readback.tile_counts_state.requested_frame_serial = request_frame_serial;
	Callable callback = callable_mp(this, &TileRenderer::_on_tile_counts_readback).bind(int64_t(request_frame_serial));
	Error err = p_device->buffer_get_data_async(global_sort_resources.get_tile_counts_buffer(), callback, 0, p_counts_bytes);
	if (err != OK) {
		async_readback.tile_counts_state.pending_readback = false;
		async_readback.tile_counts_state.requested_frame_serial = 0;
	}
}

void TileRenderer::_compute_density_metrics(const uint32_t *p_counts, uint32_t p_process_tiles, uint32_t p_total_tiles,
		uint32_t p_effective_capacity, uint32_t *p_density_write, RenderStats &r_stats, DensityMetrics &r_density_metrics) {
	uint64_t total_splats = 0;
	uint32_t max_splats = 0;
	uint32_t min_non_empty = std::numeric_limits<uint32_t>::max();
	uint32_t non_empty_tiles = 0;
	uint64_t non_empty_splat_sum = 0;

	r_density_metrics.density_histogram.fill(0);
	r_stats.empty_tiles = 0;

	for (uint32_t i = 0; i < p_process_tiles; i++) {
		uint32_t splat_count = p_counts[i];
		if (splat_count == 0) {
			r_stats.empty_tiles++;
			r_density_metrics.density_histogram[0]++;
		} else {
			non_empty_tiles++;
			non_empty_splat_sum += splat_count;
			min_non_empty = MIN(min_non_empty, splat_count);

			const float normalized = float(splat_count) / float(MAX<uint32_t>(1u, p_effective_capacity));
			if (normalized <= 0.25f) {
				r_density_metrics.density_histogram[1]++;
			} else if (normalized <= 0.5f) {
				r_density_metrics.density_histogram[2]++;
			} else if (normalized <= 0.75f) {
				r_density_metrics.density_histogram[3]++;
			} else {
				r_density_metrics.density_histogram[4]++;
			}
		}

		total_splats += splat_count;
		if (p_density_write && i < p_total_tiles) {
			p_density_write[i] = splat_count;
		}
		max_splats = MAX(max_splats, splat_count);
	}

	r_stats.max_splats_in_tile = max_splats;
	r_stats.average_splats_per_tile = p_process_tiles > 0 ? float(total_splats) / float(p_process_tiles) : 0.0f;
	r_stats.overlap_records = (uint32_t)MIN<uint64_t>(total_splats, UINT32_MAX);

	r_density_metrics.occupancy_ratio = r_stats.total_tiles > 0
			? float(r_stats.total_tiles - r_stats.empty_tiles) / float(r_stats.total_tiles)
			: 0.0f;
	r_density_metrics.overflow_ratio = 0.0f;
	uint32_t dense_tile_count = 0;
	if (DENSITY_BUCKET_COUNT >= 4) {
		dense_tile_count = r_density_metrics.density_histogram[3] + r_density_metrics.density_histogram[4];
	}
	r_density_metrics.dense_ratio = r_stats.total_tiles > 0 ? float(dense_tile_count) / float(r_stats.total_tiles) : 0.0f;
	r_density_metrics.average_non_empty_splats = non_empty_tiles > 0 ? float(non_empty_splat_sum) / float(non_empty_tiles) : 0.0f;
	r_density_metrics.min_non_empty_splats = non_empty_tiles > 0 ? min_non_empty : 0;
}

TileRenderer::RenderStats TileRenderer::_build_render_stats_from_cached_counts() {
	const uint32_t cached_tiles = async_readback.tile_counts_state.cached_total_tiles;
	const uint32_t *counts = async_readback.tile_counts_state.cached_counts.ptr();

	RenderStats stats;
	stats.total_tiles = grid_state.total_tiles;
	stats.has_rendering_errors = false;
	const uint32_t configured_overlap_budget = g_gpu_sorting_config.get_overlap_records_hard_cap();
	const uint32_t suggested_overlap_budget = _get_adaptive_overlap_budget_suggestion(this);
	stats.overlap_record_budget = suggested_overlap_budget > 0u ? suggested_overlap_budget : configured_overlap_budget;
	stats.overlap_record_budget_configured = configured_overlap_budget;
	stats.overlap_record_budget_effective = diagnostics.last_overlap_record_budget_effective;
	stats.overlap_thinning_keep_ratio = diagnostics.last_overlap_keep_ratio;
	stats.overlap_sort_capacity = global_sort_resources.capacity;
	stats.overlap_sort_capacity_high_water = global_sort_resources.capacity_high_water;
	stats.overlap_sort_bytes = global_sort_resources.allocated_sort_bytes();
	stats.overlap_sort_resize_peak_bytes = global_sort_resources.resize_peak_bytes;
	stats.overlap_sort_resize_preflight_refusals = global_sort_resources.resize_preflight_refusals;

	uint32_t *density_write = nullptr;
	if (diagnostics.capture_tile_density_snapshot) {
		// #798: the is_empty() check alone is NOT sufficient here. tile_density_snapshot is a
		// PERSISTENT diagnostic buffer, so a failed grow (the tile grid grew on a viewport
		// resize) leaves it non-empty at its old, too-short size with a still-valid ptrw() --
		// is_empty() is false and _compute_density_metrics() writes p_density_write[i] bounded
		// by p_total_tiles (grid_state.total_tiles, the REQUESTED count), silently overflowing
		// a live heap block. Check the resize instead; on failure gs_resize_or_fail() clear()s
		// the vector and density_write stays null, which is exactly the documented
		// "snapshot disabled" state produced by the else branch below.
		if (!gs_resize_or_fail(diagnostics.tile_density_snapshot, (int64_t)grid_state.total_tiles,
					"TileRenderer::_build_render_stats_from_cached_counts tile_density_snapshot")) {
			density_write = nullptr;
		} else if (!diagnostics.tile_density_snapshot.is_empty()) {
			density_write = diagnostics.tile_density_snapshot.ptrw();
		}
	} else {
		diagnostics.tile_density_snapshot.clear();
	}

	DensityMetrics density_metrics;
	const uint32_t process_tiles = MIN(cached_tiles, grid_state.total_tiles);
	_compute_density_metrics(counts, process_tiles, grid_state.total_tiles, uint32_t(config_state.effective_splat_capacity),
			density_write, stats, density_metrics);

	stats.density_metrics = density_metrics;
	return stats;
}

void TileRenderer::_collect_render_statistics() {
	auto apply_raster_usage = [&](RenderStats &r_stats) {
		r_stats.compute_raster_frames = perf_metrics.compute_raster_frames;
		r_stats.fragment_raster_frames = perf_metrics.fragment_raster_frames;
		r_stats.last_raster_used_compute = perf_metrics.last_raster_used_compute;
		r_stats.last_raster_choice_initialized = perf_metrics.last_raster_choice_initialized;
		r_stats.last_raster_choice_reason = perf_metrics.last_raster_choice_reason;
		r_stats.sorted_indices_blend_fallback_active = perf_metrics.sorted_indices_blend_fallback_active;
		r_stats.sorted_indices_blend_fallback_reason = perf_metrics.sorted_indices_blend_fallback_reason;
		r_stats.global_sort_enabled = render_settings.global_sort_enabled;
		r_stats.allow_compute_raster = render_settings.allow_compute_raster;
		r_stats.feature_packed_stage_data = render_settings.enable_packed_stage_data;
		r_stats.feature_tighter_bounds = render_settings.enable_tighter_bounds;
		r_stats.feature_sh_amortization = render_settings.enable_sh_amortization;
		r_stats.sh_amortization_divisor = render_settings.sh_amortization_divisor;
		r_stats.feature_quantized_storage = instance_pipeline_buffers.quantization_required;
		r_stats.feature_debug_counters = diagnostics.debug_binning_counters_enabled;
		r_stats.raster_tile_splat_capacity = uint32_t(MAX_SPLATS_PER_TILE);
		r_stats.max_raster_splats_per_tile = _get_effective_raster_tile_cap();
		r_stats.shader_defines_hash = shader_resources.shader_defines_hash;
	};
	auto reset_stats_and_disable = [&]() {
		diagnostics.last_render_stats = RenderStats();
		apply_raster_usage(diagnostics.last_render_stats);
		adaptive_controller.set_metrics_available(false);
	};
	if (!diagnostics.runtime_statistics_enabled && !adaptive_controller.is_enabled()) {
		reset_stats_and_disable();
		return;
	}

	RenderingDevice *device = _get_resource_device();
	if (!device || grid_state.total_tiles == 0) {
		reset_stats_and_disable();
		return;
	}

	if (render_settings.global_sort_enabled) {
		if (!global_sort_resources.get_tile_counts_buffer().is_valid() ||
				global_sort_resources.tile_buffer_tiles != grid_state.allocated_tiles) {
			diagnostics.last_render_stats = RenderStats();
			diagnostics.last_render_stats.total_tiles = grid_state.total_tiles;
			apply_raster_usage(diagnostics.last_render_stats);
			adaptive_controller.set_metrics_available(false);
			return;
		}

		const uint64_t counts_bytes64 = uint64_t(grid_state.total_tiles) * sizeof(uint32_t);
		if (counts_bytes64 > UINT32_MAX) {
			GS_LOG_ERROR_DEFAULT("[TileRenderer] Tile count statistics readback exceeds RD limits");
			diagnostics.last_render_stats = RenderStats();
			diagnostics.last_render_stats.total_tiles = grid_state.total_tiles;
			diagnostics.last_render_stats.has_rendering_errors = true;
			apply_raster_usage(diagnostics.last_render_stats);
			adaptive_controller.set_metrics_available(false);
			return;
		}
		const uint32_t counts_bytes = uint32_t(counts_bytes64);

		// Issue async readback if not already pending (avoids 40ms GPU sync stall)
		_issue_async_tile_count_readback(device, counts_bytes);

		// Use cached async results from previous frame (1-2 frame latency is acceptable for HUD)
		if (!async_readback.tile_counts_state.first_frame_complete ||
				async_readback.tile_counts_state.cached_counts.is_empty()) {
			// No async data yet - return minimal stats
			diagnostics.last_render_stats = RenderStats();
			diagnostics.last_render_stats.total_tiles = grid_state.total_tiles;
			const uint32_t configured_overlap_budget = g_gpu_sorting_config.get_overlap_records_hard_cap();
			const uint32_t suggested_overlap_budget = _get_adaptive_overlap_budget_suggestion(this);
			diagnostics.last_render_stats.overlap_record_budget =
					suggested_overlap_budget > 0u ? suggested_overlap_budget : configured_overlap_budget;
			diagnostics.last_render_stats.overlap_record_budget_configured = configured_overlap_budget;
			diagnostics.last_render_stats.overlap_record_budget_effective = diagnostics.last_overlap_record_budget_effective;
			diagnostics.last_render_stats.overlap_thinning_keep_ratio = diagnostics.last_overlap_keep_ratio;
			apply_raster_usage(diagnostics.last_render_stats);
			adaptive_controller.set_metrics_available(false);
			return;
		}

		diagnostics.last_render_stats = _build_render_stats_from_cached_counts();
		const OverflowStatsSnapshot overflow_stats = debug_stats.get_overflow_stats(device, frame_state.current_frame_serial);
		diagnostics.last_render_stats.tiles_with_overflow = overflow_stats.overflow_tile_count;
		if (diagnostics.last_render_stats.total_tiles > 0) {
			const uint32_t clamped_tiles = MIN(overflow_stats.overflow_tile_count, diagnostics.last_render_stats.total_tiles);
			diagnostics.last_render_stats.density_metrics.overflow_ratio =
					float(clamped_tiles) / float(diagnostics.last_render_stats.total_tiles);
		} else {
			diagnostics.last_render_stats.density_metrics.overflow_ratio = 0.0f;
		}
		apply_raster_usage(diagnostics.last_render_stats);
		_update_adaptive_state(diagnostics.last_render_stats);
		return;
	}
}

void TileRenderer::_dump_gpu_debug_counters(const RenderParams &p_params) {
	debug_stats.dump_gpu_debug_counters(_get_resource_device(), p_params, frame_state.current_frame_serial);
}

void TileRenderer::_poll_overflow_drop_telemetry() {
	// C4b (G4): unconditional (production) poll of the resident overlap-record drop signal.
	// Unlike _dump_gpu_debug_counters (gated on debug_dump_gpu_counters), this always runs so
	// overlap-record overflow is surfaced (WARN_ONCE + overflow_drop_events) even in a pure
	// production frame. Cheap: a single small async readback, throttled by its own pending flag.
	// #1393: the splats this frame dispatched to tile binning travel with the sample (consumed
	// here, so a frame that skipped binning never pairs an older frame's splats with its records).
	debug_stats.poll_overflow_drop_signal(_get_resource_device(), frame_state.current_frame_serial,
			diagnostics.last_overlap_binning_splats, diagnostics.last_prefix_scan_capacity);
	diagnostics.last_overlap_binning_splats = 0u;
	diagnostics.last_prefix_scan_capacity = 0u; // #1457: consumed like the splats above
	// BV-04b: records per splat per HLOD level, only for frames whose emit pass ran on the HLOD route
	// (the only route that binds and writes the counters).
	if (instance_pipeline_buffers.hlod_relative) {
		debug_stats.poll_hlod_level_stats(_get_resource_device(), frame_state.current_frame_serial);
	}
	// #1544: cumulative total-order pass counters (tile_order_key_overflow warns once).
	debug_stats.poll_tile_order_stats(_get_resource_device(), frame_state.current_frame_serial);
}

float TileRenderer::get_projection_success_rate_pct() const {
    if (debug_stats.cached_debug_counters.total_processed == 0) {
        return 0.0f;
    }
    return 100.0f * float(debug_stats.cached_debug_counters.success_count) /
            float(debug_stats.cached_debug_counters.total_processed);
}

float TileRenderer::get_sh_cache_hit_rate_pct() const {
    const uint32_t hits = debug_stats.cached_debug_counters.sh_cache_hits;
    const uint32_t updates = debug_stats.cached_debug_counters.sh_cache_updates;
    const uint32_t total = hits + updates;
    if (total == 0) {
        return 0.0f;
    }
    return 100.0f * float(hits) / float(total);
}

void TileRenderer::_update_adaptive_state(const RenderStats &p_stats) {
    adaptive_controller.update_state(p_stats);
}

SortingMetrics TileRenderer::get_sorter_metrics() const {
    if (global_sort_resources.sorter.is_valid()) {
        return global_sort_resources.sorter->get_metrics();
    }
    return SortingMetrics();
}

TileRenderer::DebugCounterSnapshot TileRenderer::get_debug_counters() const {
    RenderingDevice *device = _get_resource_device();
    return debug_stats.get_debug_counters(device, frame_state.current_frame_serial);
}

TileRenderer::OverflowStatsSnapshot TileRenderer::get_overflow_stats() const {
    RenderingDevice *device = _get_resource_device();
    return debug_stats.get_overflow_stats(device, frame_state.current_frame_serial);
}

TileRenderer::SplatAuditSnapshot TileRenderer::get_splat_audit_snapshot() const {
    RenderingDevice *device = _get_resource_device();
    return debug_stats.get_splat_audit_snapshot(device, frame_state.current_frame_serial);
}

bool TileRenderer::_resolve_texture_owner(const char *p_label, const RID &p_texture, RenderingDevice *&r_owner,
		RenderingDevice *p_main_device, RenderDeviceManager *p_manager, bool p_log_errors) {
	(void)p_main_device;
	(void)p_manager;
	return resource_controller.resolve_texture_owner(p_label, p_texture, r_owner, p_log_errors);
}

void TileRenderer::set_device_manager(RenderDeviceManager *p_device_manager) {
	resource_controller.set_device_manager(p_device_manager);
}

void TileRenderer::track_output_resources(const RID &p_color_output, RenderingDevice *p_color_device,
		const RID &p_depth_output, RenderingDevice *p_depth_device) {
	resource_controller.track_output_resources(p_color_output, p_color_device, p_depth_output, p_depth_device);
}

void TileRenderer::clear_output_resource_tracking() {
	resource_controller.clear_output_resource_tracking();
}

TileRenderer::RenderResult TileRenderer::render_with_contract(RenderingDevice *p_device, const RenderParams &p_params) {
	RenderResult result;
	result.success = false;

	if (!is_initialized()) {
		return result;
	}

	set_frame_serial(p_params.frame_serial);

	RID output = render(p_device, p_params);

	if (!output.is_valid()) {
		return result;
	}

	result.output_texture = output;
	result.depth_texture = get_depth_texture();
	result.output_owner = get_output_texture_owner();
	result.depth_owner = get_depth_texture_owner();
	RenderingDevice *rd = _get_resource_device();
	if (!result.output_owner) {
		result.output_owner = p_device ? p_device : rd;
	}
	if (!result.depth_owner) {
		result.depth_owner = p_device ? p_device : rd;
	}
	result.has_depth = has_depth_output() && result.depth_texture.is_valid();
	result.depth_copy_compatible = result.has_depth && is_depth_copy_compatible();

	if (!_resolve_texture_owner("tile_color_output", result.output_texture, result.output_owner, nullptr, nullptr, true)) {
		GS_LOG_ERROR_DEFAULT("[TileRenderer] Color output contract failed; output is disabled for this frame");
		clear_output_resource_tracking();
		result = RenderResult();
		return result;
	}

	if (result.has_depth) {
		if (!_resolve_texture_owner("tile_depth_output", result.depth_texture, result.depth_owner, nullptr, nullptr, true)) {
			GS_LOG_WARN_DEFAULT("[TileRenderer] Depth output contract failed; depth output is disabled for this frame");
			result.depth_texture = RID();
			result.depth_owner = nullptr;
			result.has_depth = false;
			result.depth_copy_compatible = false;
		}
	}

	result.success = true;
	track_output_resources(result.output_texture, result.output_owner,
			result.depth_texture, result.has_depth ? result.depth_owner : nullptr);

	return result;
}

void TileRenderer::_record_hlod_texture_allocation(RenderingDevice *p_device, uint64_t p_before, RID p_created) {
    const uint64_t after = p_device->get_memory_usage(RD::MEMORY_TEXTURES);
    const uint64_t device_id = p_device->get_device_instance_id();
    if ((hlod_texture_device != 0 && hlod_texture_device != device_id) || after < p_before ||
            (p_created.is_valid() && after == p_before) || after - p_before > UINT64_MAX - hlod_texture_bytes) {
        hlod_texture_ledger_valid = false;
        return;
    }
    hlod_texture_device = device_id;
    hlod_texture_bytes += after - p_before;
    if (p_created.is_valid() && after > p_before) {
        HlodTextureEntry entry;
        entry.device = p_device;
        entry.device_id = device_id;
        entry.bytes = after - p_before;
        hlod_texture_live.insert(p_created, entry);
    }
}

void TileRenderer::_reconcile_hlod_texture_ledger() const {
    RenderingDevice *active = get_active_device();
    const uint64_t active_id = active ? active->get_device_instance_id() : 0;
    LocalVector<RID> dead;
    for (const KeyValue<RID, HlodTextureEntry> &kv : hlod_texture_live) {
        // An entry on another (or a destroyed) device is gone with that device; never dereference its pointer.
        if (kv.value.device_id != active_id || kv.value.device != active || !active->texture_is_valid(kv.key)) {
            dead.push_back(kv.key);
        }
    }
    for (const RID &rid : dead) {
        const HlodTextureEntry *entry = hlod_texture_live.getptr(rid);
        if (entry) {
            hlod_texture_bytes -= MIN(hlod_texture_bytes, entry->bytes);
            hlod_texture_freed_bytes += entry->bytes; // PR-11a-3c3: retired by the route's own ledger, not dropped.
        }
        hlod_texture_live.erase(rid);
    }
    if (hlod_texture_live.is_empty()) {
        // Nothing live is accounted: re-base (also clears an invalid state left by a device change or inconsistent counters).
        hlod_texture_bytes = 0;
        hlod_texture_ledger_valid = active_id != 0;
        hlod_texture_device = active_id;
    }
}

uint64_t TileRenderer::get_hlod_route_buffer_bytes() const {
    return global_sort_resources.route_live_bytes();
}

uint64_t TileRenderer::get_hlod_route_buffer_retired_bytes() const {
    return global_sort_resources.retired_bytes;
}

bool TileRenderer::get_hlod_texture_byte_upper_bound(uint64_t &r_bytes) const {
    _reconcile_hlod_texture_ledger();
    r_bytes = hlod_texture_bytes;
    return hlod_texture_ledger_valid && get_active_device() &&
            hlod_texture_device == get_active_device()->get_device_instance_id();
}

// Only the five full-size textures that a grid replacement recreates. Do not
// learn from a partial build, shared image, stale generation or another size.
uint64_t TileRenderer::get_hlod_grid_texture_bytes(RenderingDevice *p_device, const Vector2i &p_size) const {
    if (!p_device || p_device != get_active_device() || p_device != RenderingDevice::get_singleton() ||
            config_state.output_format != config_state.desired_output_format || !hlod_texture_ledger_valid ||
            hlod_texture_device != p_device->get_device_instance_id() || grid_state.allocated_size != p_size) { return 0; }
    uint64_t bytes = 0;
    for (RID rid : { render_targets.output_texture, render_targets.depth_texture, render_targets.normal_texture,
                 render_targets.resolved_texture, render_targets.resolved_depth_texture }) {
        const HlodTextureEntry *entry = hlod_texture_live.getptr(rid);
        if (!entry || !entry->bytes || entry->device != p_device || entry->device_id != hlod_texture_device ||
                !p_device->texture_is_valid(rid) || p_device->texture_size(rid) != p_size || entry->bytes > UINT64_MAX - bytes) { return 0; }
        bytes += entry->bytes;
    }
    return bytes;
}

Error TileRenderer::provision_hlod_route(const Vector2i &p_viewport, RD::DataFormat p_format, uint32_t p_overlap_records) {
    if (!_get_resource_device()) { return ERR_UNCONFIGURED; }
    render_settings.global_sort_enabled = true; // Every render() sets this; the HLOD route requires it before its first one.
    const Error resized = resize(p_viewport, p_format);
    if (resized != OK) { return resized; }
    // Always (not only on growth): the tile-count / tile-range buffers are sized by the tile grid, which a resize just
    // changed, and the relative HLOD frames never re-run this themselves (the canonical path does, every frame).
    _ensure_global_sort_resources(MAX(global_sort_resources.capacity, p_overlap_records));
    return get_allocated_overlap_capacity() != 0 && global_sort_resources.sorter.is_valid() ? OK : ERR_CANT_CREATE;
}

uint32_t TileRenderer::clamp_hlod_overlap_records(uint32_t p_records) const {
    const uint32_t hard_cap = g_gpu_sorting_config.get_overlap_records_hard_cap();
    return hard_cap > 0u ? MIN(p_records, hard_cap) : p_records;
}

uint64_t TileRenderer::get_hlod_overlap_bytes_per_record() const {
    // BV-10 E4: the whole sort, radix histograms included, rounded up over a representative capacity.
    constexpr uint64_t SAMPLE_RECORDS = 1u << 20;
    const uint64_t bytes = GPUSortingConstants::overlap_sort_total_bytes(SAMPLE_RECORDS, g_gpu_sorting_config.radix_bits,
            get_hlod_overlap_sort_workgroup_size(), _get_effective_sort_key_config().key_bits);
    return (bytes + SAMPLE_RECORDS - 1u) / SAMPLE_RECORDS;
}

uint64_t TileRenderer::get_hlod_overlap_storage_bytes(uint32_t p_records) const {
    return GPUSortingConstants::overlap_sort_total_bytes(p_records, g_gpu_sorting_config.radix_bits, get_hlod_overlap_sort_workgroup_size(),
            _get_effective_sort_key_config().key_bits);
}

uint32_t TileRenderer::get_hlod_overlap_sort_workgroup_size() const {
    return hlod_overlap_sort_workgroup_size_on(_get_resource_device());
}

uint32_t TileRenderer::hlod_overlap_sort_workgroup_size_on(RenderingDevice *p_rd) {
    const uint32_t selected = RadixSort::device_workgroup_size(p_rd);
    if (selected > 0u) { return selected; }
    // The narrowest size radix_workgroup_size_for_device() tries: the most histogram bytes any device that sorts pays.
    const uint32_t configured = g_gpu_sorting_config.workgroup_size > 0 ? g_gpu_sorting_config.workgroup_size : GPUSortingConstants::DEFAULT_RADIX_WORKGROUP_SIZE;
    return MIN(configured, GPUSortingConstants::DEFAULT_WORKGROUP_SIZE);
}

uint32_t TileRenderer::get_hlod_overlap_sort_key_bits() const {
    return _get_effective_sort_key_config().key_bits;
}

uint64_t TileRenderer::estimate_hlod_texture_bytes_for_viewport(const Vector2i &p_viewport) const {
    uint64_t live = 0;
    get_hlod_texture_byte_upper_bound(live);
    const Vector2i current = grid_state.allocated_size;
    if (current.x <= 0 || current.y <= 0 || p_viewport.x <= 0 || p_viewport.y <= 0) { return live; }
    return ResidentAtlasBudget::hlod_scale_texture_bytes_for_pixels(live, uint64_t(current.x) * uint64_t(current.y),
            uint64_t(p_viewport.x) * uint64_t(p_viewport.y));
}

bool TileRenderer::grow_hlod_overlap_storage(uint64_t p_headroom) {
    auto &overflow = async_readback.overflow_state;
    if (!overflow.first_frame_complete || !overflow.overflow_detected) { return false; }
    const uint64_t wanted = uint64_t(overflow.last_unclamped_total) * 3u / 2u;
    // Clamped like the allocation: a request above the configured cap can never be held, so at the cap it is settled.
    const uint32_t needed = clamp_hlod_overlap_records(uint32_t(MIN<uint64_t>(wanted, UINT32_MAX)));
    if (needed <= global_sort_resources.capacity) {
        overflow.overflow_detected = false;
        return false;
    }
    // Lane G (audit A1-2): charged what the storage allocates (all of its sort), as a full new allocation (the old buffers
    // stay charged until retired). Refused growth keeps the flag set.
    if (get_hlod_overlap_storage_bytes(needed) > p_headroom) { return false; }
    _ensure_global_sort_resources(needed);
    // Codex F3: the allocator can refuse (pre-flight, sorter build, grow backoff) and keep the old storage. Only a
    // storage that now holds the demand settles it; otherwise the overflow stays pending for the next safe point.
    if (!_hlod_overlap_capacity_usable(needed)) { return false; }
    overflow.overflow_detected = false;
    return true;
}

uint32_t TileRenderer::get_hlod_overlap_overflow_request() const {
    const auto &overflow = async_readback.overflow_state;
    if (!overflow.first_frame_complete || !overflow.overflow_detected) { return 0u; }
    // As grow_hlod_overlap_storage(): 3/2 of the measured demand, clamped like the allocation.
    const uint32_t needed = clamp_hlod_overlap_records(uint32_t(MIN<uint64_t>(uint64_t(overflow.last_unclamped_total) * 3u / 2u, UINT32_MAX)));
    return needed > global_sort_resources.capacity ? needed : 0u;
}

uint64_t TileRenderer::get_hlod_overlap_keys_id() const {
    const auto &sort = global_sort_resources;
    const SortKeyConfig desired = _get_effective_sort_key_config();
    if (!_hlod_overlap_capacity_usable(sort.capacity) || desired.key_bits != sort.key_config.key_bits ||
            desired.tile_bits != sort.key_config.tile_bits || desired.depth_bits != sort.key_config.depth_bits ||
            desired.enable_tie_breaker != sort.key_config.enable_tie_breaker) {
        return 0;
    }
    return sort.keys_buffer.get_id();
}

uint64_t TileRenderer::get_hlod_overlap_live_storage_bytes() const {
    const auto &sort = global_sort_resources;
    RenderingDevice *rd = _get_resource_device();
    uint64_t bytes = 0;
    if (!rd || !sort.buffer_owner.matches(rd) || !get_hlod_overlap_keys_id() ||
            !rd->buffer_is_valid(sort.keys_buffer) || !rd->buffer_is_valid(sort.values_buffer) ||
            !sort.sorter->get_allocated_buffer_bytes(bytes)) { return 0; }
    return bytes + sort.keys_bytes_live + sort.values_bytes_live;
}

bool TileRenderer::has_hlod_overlap_measurement(uint64_t p_since_serial) const {
    const auto &overflow = async_readback.overflow_state;
    return overflow.first_frame_complete && overflow.sampled_frame_serial >= p_since_serial;
}

uint32_t TileRenderer::get_hlod_overlap_measured_records(uint64_t p_since_serial) const {
    return has_hlod_overlap_measurement(p_since_serial) ? async_readback.overflow_state.sampled_records : 0u;
}

void TileRenderer::settle_hlod_overlap_overflow() {
    auto &overflow = async_readback.overflow_state;
    if (!overflow.first_frame_complete || !overflow.overflow_detected) { return; }
    const uint32_t needed = clamp_hlod_overlap_records(uint32_t(MIN<uint64_t>(uint64_t(overflow.last_unclamped_total) * 3u / 2u, UINT32_MAX)));
    // Settled only by a storage that holds the demand (Codex F3); a refused growth keeps it pending for the next frame.
    if (needed <= global_sort_resources.capacity && (needed == 0 || _hlod_overlap_capacity_usable(needed))) { overflow.overflow_detected = false; }
}

bool TileRenderer::_hlod_overlap_capacity_usable(uint32_t p_records) const {
    const TileGlobalSortResources &sort = global_sort_resources;
    return sort.sorter_available && sort.sorter.is_valid() && sort.keys_buffer.is_valid() && sort.values_buffer.is_valid() &&
            _get_effective_overlap_capacity() >= p_records;
}

TileRenderer::HlodOverlapGrowth TileRenderer::ensure_hlod_overlap_capacity(uint32_t p_records, uint32_t p_padded_records,
        uint64_t p_headroom) {
    const uint32_t needed = clamp_hlod_overlap_records(p_records);
    if (_hlod_overlap_capacity_usable(needed)) { return HlodOverlapGrowth::HELD; }
    if (get_hlod_overlap_storage_bytes(needed) > p_headroom) { return HlodOverlapGrowth::REFUSED_HEADROOM; }
    // The slack is optional: charged against the same headroom, and dropped (not the growth) when it does not fit.
    uint32_t padded = clamp_hlod_overlap_records(MAX(p_padded_records, needed));
    if (get_hlod_overlap_storage_bytes(padded) > p_headroom) { padded = needed; }
    // One attempt: a refused padded build falls back to the exact size inside it, so the grow backoff a failure arms
    // cannot skip the exact size (Codex F3).
    global_sort_resources.ensure_resources(needed, false, padded);
    return _hlod_overlap_capacity_usable(needed) ? HlodOverlapGrowth::GREW : HlodOverlapGrowth::ALLOCATION_FAILED;
}

#ifdef TESTS_ENABLED
bool TileRenderer::_test_refresh_sh_cache() {
    if (!render_settings.enable_sh_amortization || !sh_cache_buffers.sh_color_cache.is_valid() ||
            !sh_cache_buffers.clear_color_cache(_get_resource_device())) { return false; }
    sh_cache_needs_full_update = true;
    return true;
}
#endif

void TileRenderer::invalidate_sh_color_cache_range(uint32_t p_first_record, uint32_t p_record_count) {
    // The streamer's synchronous content-range hook runs before the upload and
    // metadata publication. Both clears precede the new tenant's first COUNT
    // read and EMIT write in this same RD command graph.
    ERR_FAIL_COND_MSG(!subpixel_history_buffers.clear_history_range(_get_resource_device(), p_first_record, p_record_count),
            "[TileRenderer] Failed to invalidate subpixel history content range");
    ERR_FAIL_COND_MSG(!sh_cache_buffers.clear_color_cache_range(_get_resource_device(), p_first_record, p_record_count),
            "[TileRenderer] Failed to invalidate SH color cache content range");
}

void TileRenderer::get_hlod_scratch_reservation(uint32_t p_visible, uint64_t &r_fixed_bytes, uint64_t &r_bytes_per_record) {
    // Mirrors prepare_hlod_scratch(): projection at the power-of-two capacity of the cut (_compute_projection_buffer_bytes),
    // visibility per cut splat, history max(records, cut) <= records + cut, and the SH cache 4 B per record plus the
    // growth slack of tile_compute_sh_cache_resize_plan (max(25 %, 4096 B)) <= 5 B per record + 4096 B.
    const uint32_t required = MAX<uint32_t>(p_visible, 1u);
    uint64_t projection_capacity = 1u;
    while (projection_capacity < required) { projection_capacity <<= 1u; }
    r_fixed_bytes = projection_capacity * TileProjectionLayout::STRIDE_FULL + 2u * uint64_t(p_visible) * sizeof(uint32_t) +
            GaussianSplatting::TILE_SH_CACHE_MIN_GROWTH_SLACK_BYTES;
    r_bytes_per_record = sizeof(uint32_t) + sizeof(uint32_t) + sizeof(uint32_t) * GaussianSplatting::TILE_SH_CACHE_GROWTH_SLACK_PERCENT / 100u;
}

uint64_t TileRenderer::get_hlod_scratch_fixed_growth_bytes(uint32_t p_visible, bool p_may_pack, bool p_reuse_history) const {
    uint64_t fixed = 0, per_record = 0;
    get_hlod_scratch_reservation(p_visible, fixed, per_record);
    const uint32_t required = MAX<uint32_t>(p_visible, 1u);
    uint64_t projection_capacity = 1u;
    while (projection_capacity < required) { projection_capacity <<= 1u; }
    const uint64_t projection = projection_capacity * TileProjectionLayout::STRIDE_FULL;
    const uint64_t visibility = uint64_t(p_visible) * sizeof(uint32_t);
    uint64_t growth = fixed;
    // prepare_hlod_scratch() reallocates the projection buffer when it is smaller or when the layout changes; held unpacked at
    // the full stride and staying unpacked, it is kept.
    if (!p_may_pack && !render_settings.enable_packed_stage_data && projection_buffers.projection_buffer.is_valid() &&
            uint64_t(projection_buffers.projection_buffer_size) >= projection) {
        growth -= projection;
    }
    if (subpixel_visibility_buffers.subpixel_visibility_buffer.is_valid() &&
            uint64_t(subpixel_visibility_buffers.subpixel_visibility_size) >= visibility) {
        growth -= visibility;
    }
    // History holds max(visible, records). If visible already fits, only a larger
    // records count can grow it. The page price already reserves all those bytes.
    if (p_reuse_history && subpixel_history_buffers.subpixel_history_buffer.is_valid() &&
            uint64_t(subpixel_history_buffers.subpixel_history_size) >= visibility) {
        growth -= visibility;
    }
    return growth;
}

bool TileRenderer::shrink_hlod_projection(uint32_t p_capacity, uint64_t p_headroom) {
    RenderingDevice *rd = _get_resource_device();
    if (!rd || !p_capacity || !projection_buffers.projection_buffer_owner.matches(rd)) { return false; }
    uint32_t capacity = 0;
    const uint64_t bytes = _compute_projection_buffer_bytes(p_capacity, capacity);
    if (bytes >= get_hlod_projection_live_bytes()) { return true; }
    if (bytes > p_headroom) { return false; }
    RouteRetireScope retire_scope(rd, hlod_scratch_retired_bytes, hlod_scratch_retire_depth,
            [this]() { return get_hlod_scratch_live_bytes(); });
    TileProjectionBuffers smaller(*this);
    smaller.ensure_projection_buffer(p_capacity);
    if (!smaller.projection_buffer.is_valid()) { return false; }
    projection_buffers.release(rd);
    projection_buffers.projection_buffer = smaller.projection_buffer;
    projection_buffers.projection_buffer_size = smaller.projection_buffer_size;
    projection_buffers.projection_buffer_owner.set(rd);
    smaller.reset_state();
    return true;
}

bool TileRenderer::_plan_hlod_scratch(const RenderParams &p_params, HlodScratchPlan &r_plan) {
    // Resolve the CURRENT route's layout before admission, not the last pass's
    // settings. A canonical leaf atlas can fit packed indices while the all-node
    // HLOD atlas exceeds UINT16_MAX; toggling SH also changes required storage.
    r_plan = HlodScratchPlan();
    const uint32_t total = p_params.total_gaussians;
    const uint32_t visible = p_params.max_visible_splats;
    if (total == 0 || visible == 0) { return false; }
    r_plan.packed = hlod_scratch_packs(p_params.request_packed_stage_data, total);
    r_plan.sh = p_params.request_sh_amortization && p_params.sh_amortization_divisor > 1u && total > 0;
    r_plan.divisor = r_plan.sh ? p_params.sh_amortization_divisor : 1u;
    r_plan.packed_changed = render_settings.enable_packed_stage_data != r_plan.packed;
    r_plan.sh_changed = render_settings.enable_sh_amortization != r_plan.sh;
    r_plan.tighter_changed = render_settings.enable_tighter_bounds != p_params.request_tighter_bounds;
    // A streamed atlas can hold fewer records than the cut may draw splats (pages < leaves) or more (pages round up
    // per node): the frame sizes the history by the larger of the two (_validate_and_configure_settings), so admit it so.
    r_plan.history_entries = MAX(total, visible);
    uint32_t projection_capacity = 0;
    _compute_projection_buffer_bytes(visible, projection_capacity, p_params.exact_projection_capacity);
    r_plan.projection_bytes = uint64_t(projection_capacity) *
            (r_plan.packed ? TileProjectionLayout::STRIDE_PACKED : TileProjectionLayout::STRIDE_FULL);
    r_plan.history_bytes = uint64_t(r_plan.history_entries) * sizeof(uint32_t);
    r_plan.sh_bytes = uint64_t(total) * sizeof(uint32_t); // the SH colour cache is indexed by atlas record
    r_plan.visibility_bytes = uint64_t(visible) * sizeof(uint32_t);
    if (r_plan.projection_bytes > UINT32_MAX || r_plan.history_bytes > UINT32_MAX || r_plan.visibility_bytes > UINT32_MAX) { return false; }
    const auto sh_plan = GaussianSplatting::tile_compute_sh_cache_resize_plan(
            uint32_t(r_plan.sh_bytes), sh_cache_buffers.sh_color_cache_size, 0);
    // Count full new allocations: old RD buffers remain charged until actually retired.
    if (r_plan.packed_changed || projection_buffers.projection_buffer_size < r_plan.projection_bytes) { r_plan.extra += r_plan.projection_bytes; }
    if (subpixel_history_buffers.subpixel_history_size < r_plan.history_bytes) { r_plan.extra += r_plan.history_bytes; }
    if (subpixel_visibility_buffers.subpixel_visibility_size < r_plan.visibility_bytes) { r_plan.extra += r_plan.visibility_bytes; }
    if (r_plan.sh && sh_cache_buffers.sh_color_cache_size < r_plan.sh_bytes) { r_plan.extra += sh_plan.target_bytes; }
    return true;
}

uint64_t TileRenderer::get_hlod_scratch_outstanding_bytes(const RenderParams &p_params) {
    HlodScratchPlan plan;
    return _plan_hlod_scratch(p_params, plan) ? plan.extra : UINT64_MAX;
}

bool TileRenderer::retire_blocking_hlod_projection(const RenderParams &p_params, uint64_t p_live, uint64_t p_limit) {
    RenderingDevice *rd = _get_resource_device();
    const uint64_t held = get_hlod_projection_live_bytes();
    HlodScratchPlan plan;
    if (!rd || !held || held > p_live || !projection_buffers.projection_buffer_owner.matches(rd) ||
            !_plan_hlod_scratch(p_params, plan)) { return false; }
    // A layout change (e.g. crossing the packed atlas index limit) or
    // growth already charges the whole new projection in plan.extra.
    // Only a reusable, oversized projection needs an explicit rebuild price.
    const uint64_t retained = p_live - held;
    const bool reusable = !plan.packed_changed && held >= plan.projection_bytes;
    const uint64_t rebuild = plan.extra + (reusable ? plan.projection_bytes : 0u);
    if ((p_live <= p_limit && plan.extra <= p_limit - p_live) ||
            retained > p_limit || rebuild > p_limit - retained) { return false; }

    RouteRetireScope retire_scope(rd, hlod_scratch_retired_bytes, hlod_scratch_retire_depth,
            [this]() { return get_hlod_scratch_live_bytes(); });
    projection_buffers.release(rd);
    _invalidate_descriptor_cache();
    return true;
}

bool TileRenderer::prepare_hlod_scratch(const RenderParams &p_params, uint64_t p_headroom, uint64_t *r_denied_bytes) {
    if (r_denied_bytes) { *r_denied_bytes = 0; }
    RouteRetireScope retire_scope(_get_resource_device(), hlod_scratch_retired_bytes, hlod_scratch_retire_depth,
            [this]() { return get_hlod_scratch_live_bytes(); });
    HlodScratchPlan plan;
    const bool planned = _plan_hlod_scratch(p_params, plan);
    const uint32_t total = p_params.total_gaussians;
    const uint32_t visible = p_params.max_visible_splats;
    const bool packed = plan.packed;
    const bool sh = plan.sh;
    const uint32_t divisor = plan.divisor;
    const bool packed_changed = plan.packed_changed;
    const bool sh_changed = plan.sh_changed;
    const bool tighter_changed = plan.tighter_changed;
    const uint32_t history_entries = plan.history_entries;
    // Output targets and overlap storage must already be warm on the canonical
    // path. Resizes return there instead of allocating textures after admission.
    if (!planned ||
            grid_state.allocated_size != p_params.viewport_size || !render_targets.output_texture.is_valid() ||
            !render_targets.resolved_texture.is_valid() || !render_targets.normal_texture.is_valid() ||
            !render_settings.global_sort_enabled || get_allocated_overlap_capacity() == 0 ||
            !global_sort_resources.sorter.is_valid()) { return false; }
    uint64_t sorter_bytes = 0;
    if (!global_sort_resources.sorter->get_allocated_buffer_bytes(sorter_bytes)) { return false; }
    const uint64_t projection_bytes = plan.projection_bytes;
    const uint64_t history_bytes = plan.history_bytes;
    const uint64_t sh_bytes = plan.sh_bytes;
    const uint64_t visibility_bytes = plan.visibility_bytes;
    // The caller rechecks the actual ledger before publishing the cut.
    if (plan.extra > p_headroom) {
        if (r_denied_bytes) { *r_denied_bytes = plan.extra; }
        // #1716: the layout was switched while a pool that left no room for a second projection buffer draws. The buffer of the
        // old layout serves no frame any more: released, its bytes retire and a later frame allocates the new one within the
        // headroom. Kept, the same refusal would repeat for good.
        const uint64_t held = get_hlod_projection_live_bytes();
        if (packed_changed && held > 0 && plan.extra - p_headroom <= held) {
            projection_buffers.release(_get_resource_device());
            _invalidate_descriptor_cache();
        }
        return false;
    }
    struct ScratchPreparationGuard {
        bool &active;
        explicit ScratchPreparationGuard(bool &p_active) : active(p_active) { active = true; }
        ~ScratchPreparationGuard() { active = false; }
    } preparation_guard(hlod_scratch_preparing);
    render_settings.enable_packed_stage_data = packed;
    render_settings.enable_tighter_bounds = p_params.request_tighter_bounds;
    if (sh_changed || render_settings.sh_amortization_divisor != divisor) { sh_cache_needs_full_update = sh; }
    render_settings.enable_sh_amortization = sh;
    render_settings.sh_amortization_divisor = divisor;
    if (packed_changed || tighter_changed || sh_changed) {
        _release_compiled_shaders();
        if (packed_changed) { projection_buffers.release(_get_resource_device()); }
        _invalidate_descriptor_cache();
    }
    if (projection_buffers.projection_buffer_size < projection_bytes) {
        projection_buffers.ensure_projection_buffer(visible, p_params.exact_projection_capacity);
    }
    if (subpixel_history_buffers.subpixel_history_size < history_bytes) { subpixel_history_buffers.ensure_history_buffer(history_entries); }
    if (subpixel_visibility_buffers.subpixel_visibility_size < visibility_bytes) { subpixel_visibility_buffers.ensure_visibility_buffer(visible); }
    if (sh && sh_cache_buffers.sh_color_cache_size < sh_bytes) {
        sh_cache_buffers.ensure_color_cache(total);
        sh_cache_needs_full_update = true;
    }
    return projection_buffers.projection_buffer.is_valid() && projection_buffers.projection_buffer_size >= projection_bytes &&
            subpixel_history_buffers.subpixel_history_buffer.is_valid() && subpixel_history_buffers.subpixel_history_size >= history_bytes &&
            subpixel_visibility_buffers.subpixel_visibility_buffer.is_valid() && subpixel_visibility_buffers.subpixel_visibility_size >= visibility_bytes &&
            (!sh || (sh_cache_buffers.sh_color_cache.is_valid() && sh_cache_buffers.sh_color_cache_size >= sh_bytes));
}
