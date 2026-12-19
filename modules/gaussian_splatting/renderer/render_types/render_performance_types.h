/**
 * @file render_performance_types.h
 * @brief Performance metrics and settings type definitions.
 *
 * Standalone types for performance monitoring and quality configuration.
 * Extracted from GaussianSplatRenderer so orchestrators and diagnostic
 * systems can depend on narrow contracts.
 */

#ifndef GAUSSIAN_RENDER_PERFORMANCE_TYPES_H
#define GAUSSIAN_RENDER_PERFORMANCE_TYPES_H

#include "core/string/string_name.h"
#include "core/string/ustring.h"
#include "core/templates/local_vector.h"
#include "core/variant/dictionary.h"
#include "render_pipeline_io_types.h"
#include "../gpu_pass_timing.h"
#include "../../core/streaming_analytics_frame.h"
#include <cstdint>
#include <memory>

namespace GaussianRenderPerformance {

struct PerformanceSettings {
	int max_splats = 5000000;
};

/**
 * @struct SortFrameMetrics
 * @brief Per-frame sorting performance metrics.
 *
 * Captures timing and algorithm selection data for a single frame's
 * depth sorting pass. Used for performance monitoring and debugging.
 */
struct SortFrameMetrics {
	uint32_t frame_index = 0;       ///< Frame number for correlation.
	uint32_t element_count = 0;     ///< Number of splats sorted.
	float total_ms = 0.0f;          ///< Total sorting time in milliseconds.
	float gpu_ms = 0.0f;            ///< GPU-side sorting time.
	float cpu_ms = 0.0f;            ///< CPU-side sorting time (if fallback).
	float cpu_selection_ms = 0.0f;  ///< Time spent preparing sort input buffers (ms).
	StringName algorithm;           ///< Name of the sorting algorithm used.
	bool used_gpu = false;          ///< True if GPU sorting was used.
	bool presort_omitted = false;   ///< #1180: only the overlap sort ordered the frame; total_ms/gpu_ms are no measurement.
	bool used_cpu_fallback = false; ///< True if CPU fallback was triggered.
	bool used_hybrid = false;       ///< Reserved for future hybrid GPU/CPU sorting.
};

struct PerformanceMetrics {
	float buffer_upload_time_ms = 0.0f;
	float culling_time_ms = 0.0f;
	float gpu_memory_usage_mb = 0.0f;
	uint32_t uploaded_splat_count = 0;
	uint32_t rendered_splat_count = 0;
	int64_t rendered_splat_count_source_frame = -1;
	bool using_real_data = false;
	String data_source = GaussianRenderPipeline::SplatDataSource::kSourceNone;
	String data_source_error;
	String raster_path = "unknown";
	String raster_path_reason;
	bool raster_compute_allowed = false;
	// Per-splat scene-depth clip REQUESTED for this frame's raster (compositing slice D):
	// the CPU pre-check passed (settings on, single-view scene depth present). Downstream
	// this can still be disabled by build_params on near/far-fallback frames or degraded
	// to the fallback texture at the binding site — those decisions are not reflected
	// here. Distinguishes "clip requested" from "whole-pixel composite only".
	bool raster_scene_clip_active = false;
	uint32_t raster_total_tiles = 0;
	uint32_t raster_empty_tiles = 0;
	uint32_t raster_overflow_tiles = 0;
	uint32_t raster_max_splats_per_tile = 0;
	float raster_avg_splats_per_tile = 0.0f;
	float raster_occupancy_ratio = 0.0f;
	float raster_dense_ratio = 0.0f;
	float raster_overflow_ratio = 0.0f;
	uint32_t raster_overlap_records = 0;
	uint32_t raster_overlap_record_budget = 0;
	uint32_t raster_overlap_record_budget_effective = 0;
	uint32_t raster_overlap_record_budget_configured = 0;
	uint32_t raster_overlap_sort_capacity = 0;
	uint32_t raster_overlap_sort_capacity_high_water = 0;
	uint64_t raster_overlap_sort_bytes = 0;
	uint64_t raster_overlap_sort_resize_peak_bytes = 0;
	uint64_t raster_overlap_sort_resize_preflight_refusals = 0;
	float raster_overlap_thinning_keep_ratio = 1.0f;
	bool raster_feature_global_sort = false;
	bool raster_feature_packed_stage_data = false;
	bool raster_feature_tighter_bounds = false;
	bool raster_feature_sh_amortization = false;
	uint32_t raster_sh_amortization_divisor = 1;
	bool raster_feature_quantized_storage = false;
	bool raster_feature_debug_counters = false;
	uint32_t raster_tile_splat_capacity = 0;
	uint32_t raster_max_raster_splats_per_tile = 0;
	uint64_t raster_shader_defines_hash = 0;
	uint64_t total_frames_rendered = 0;
	float avg_frame_time_ms = 0.0f;
	float peak_frame_time_ms = 0.0f;
	float sort_submission_time_ms = 0.0f;
	float sort_wait_time_ms = 0.0f;
	float sort_input_build_time_ms = 0.0f;
	uint64_t instance_sort_sync_fallback_count = 0;
	uint64_t tile_sort_sync_fallback_count = 0;
	uint64_t sort_cached_fallback_count = 0;
	uint64_t sort_identity_fallback_count = 0;
	uint64_t sort_cull_order_fallback_count = 0;
	bool async_sort_used = false;
	bool async_sort_waited = false;
	float async_overlap_efficiency = 0.0f;
	uint32_t culled_frustum_count = 0;
	uint32_t culled_distance_count = 0;
	uint32_t culled_screen_count = 0;
	uint32_t culled_importance_count = 0;
	uint32_t culling_candidate_count = 0;
	uint32_t visible_after_culling = 0;
	String cull_route_uid;
	String cull_route_reason;
	bool used_hierarchical_culling = false;
	// Read through PerformanceState::resolve_streaming_state(): the render path leaves it to the frame.
	Dictionary streaming_state;
	uint64_t sort_cache_hits = 0;
	uint64_t sort_cache_misses = 0;
	float gpu_utilization = 0.0f;
	float gpu_frame_time_ms = 0.0f;
	bool gpu_frame_time_valid = false;
	float gpu_tile_overlap_count_time_ms = 0.0f;
	bool gpu_tile_overlap_count_time_valid = false;
	float gpu_tile_binning_time_ms = 0.0f;
	bool gpu_tile_binning_time_valid = false; // BV-04b: binning is the emit pass; valid exactly when it is
	float gpu_tile_overlap_emit_time_ms = 0.0f;
	bool gpu_tile_overlap_emit_time_valid = false;
	float gpu_tile_overlap_sort_time_ms = 0.0f;
	bool gpu_tile_overlap_sort_time_valid = false;
	float tile_overlap_sort_cpu_dispatch_ms = 0.0f;
	bool tile_overlap_sort_cpu_dispatch_valid = false;
	float gpu_tile_raster_time_ms = 0.0f;
	bool gpu_tile_raster_time_valid = false;
	float gpu_tile_prefix_time_ms = 0.0f;
	bool gpu_tile_prefix_time_valid = false;
	float tile_prefix_cpu_sync_fallback_ms = 0.0f;
	bool tile_prefix_cpu_sync_fallback_valid = false;
	float gpu_tile_resolve_time_ms = 0.0f;
	bool gpu_tile_resolve_time_valid = false;
	uint64_t gpu_timing_frame_serial = 0;
	uint64_t gpu_timing_frames_behind = 0;
	// BV-04b: GPU timing completeness (cull, projection, pre-sort and composite next to the tile
	// passes; per-pass measurement frame serials; newest same-frame breakdown).
	GaussianSplatting::GpuPassTiming::PassTimingSnapshot gpu_pass_timing;
	// BV-04b: records per splat per HLOD level (GPU, last sampled HLOD-route frame).
	GaussianSplatting::HlodLevelRecordSample gpu_hlod_level_records;
	uint32_t gpu_timeline_inflight_frames = 0;
	uint32_t gpu_timeline_completed_frames = 0;
	uint32_t gpu_timeline_stall_count = 0;
	float gpu_timeline_stall_ms = 0.0f;
	uint64_t gpu_timeline_last_value = 0;
	uint64_t last_frame_start_usec = 0;
	float frame_to_frame_time_ms = 0.0f;
	float avg_frame_to_frame_ms = 0.0f;
	uint64_t cull_projection_contract_mismatch_count = 0;
	uint32_t raster_pipeline_reformats = 0;

	// --- Single-source per-frame reset helpers (#528) --------------------------
	// The renderer clears stale telemetry field-by-field at several render-path
	// sites. Those hand-lists used to be duplicated inline (drift risk: a new
	// metric added to the struct but missed at a site silently reports the
	// previous route's value). Each helper below owns exactly one logical group of
	// fields; every reset site composes the groups it needs, so a group's field
	// membership is defined once. `tests/ci/check_metric_reset_parity.py` fails
	// closed if any struct field is neither covered by a helper nor listed in the
	// guard's explicit not-per-frame-reset allow-list, so a newly added metric can
	// never silently escape a reset decision. Every value assigned here is the
	// field's struct default, so the helpers preserve the byte-identical behavior
	// of the inline lists they replace.
	//
	// These are deliberately *partial* resets, not a blanket `*this = {}`: the
	// sites intentionally leave cumulative/lifetime counters (e.g.
	// total_frames_rendered, raster_pipeline_reformats) and per-stage outputs
	// untouched. A single whole-struct reset would corrupt those.

	// Per-frame raster tile occupancy + feature-flag snapshot.
	void reset_raster_frame_stats();
	// "Core" GPU tile pass timings (frame + overlap-count..raster).
	void reset_gpu_core_pass_timings();
	// Extended GPU tile pass timings (prefix, prefix CPU-sync fallback, resolve).
	void reset_gpu_extended_pass_timings();
	// GPU timeline / frame-pacing counters.
	void reset_gpu_timeline_metrics();
	// GPU readback-derived state cleared when no rasterizer is present:
	// utilization, timing serial/behind, and the tile-sort sync fallback counter.
	void reset_gpu_readback_state();
};

inline void PerformanceMetrics::reset_raster_frame_stats() {
	// A reset invalidates the measurement until finalization republishes count + source.
	rendered_splat_count_source_frame = -1;
	raster_path_reason = String();
	raster_compute_allowed = false;
	raster_total_tiles = 0;
	raster_empty_tiles = 0;
	raster_overflow_tiles = 0;
	raster_max_splats_per_tile = 0;
	raster_avg_splats_per_tile = 0.0f;
	raster_occupancy_ratio = 0.0f;
	raster_dense_ratio = 0.0f;
	raster_overflow_ratio = 0.0f;
	raster_overlap_records = 0;
	raster_overlap_record_budget = 0;
	raster_overlap_record_budget_effective = 0;
	raster_overlap_record_budget_configured = 0;
	raster_overlap_sort_capacity = 0;
	raster_overlap_sort_capacity_high_water = 0;
	raster_overlap_sort_bytes = 0;
	raster_overlap_sort_resize_peak_bytes = 0;
	raster_overlap_sort_resize_preflight_refusals = 0;
	raster_overlap_thinning_keep_ratio = 1.0f;
	raster_feature_global_sort = false;
	raster_feature_packed_stage_data = false;
	raster_feature_tighter_bounds = false;
	raster_feature_sh_amortization = false;
	raster_sh_amortization_divisor = 1;
	raster_feature_quantized_storage = false;
	raster_feature_debug_counters = false;
	raster_tile_splat_capacity = 0;
	raster_max_raster_splats_per_tile = 0;
	raster_shader_defines_hash = 0;
}

inline void PerformanceMetrics::reset_gpu_core_pass_timings() {
	gpu_frame_time_ms = 0.0f;
	gpu_frame_time_valid = false;
	gpu_tile_overlap_count_time_ms = 0.0f;
	gpu_tile_overlap_count_time_valid = false;
	gpu_tile_binning_time_ms = 0.0f;
	gpu_tile_binning_time_valid = false;
	gpu_tile_overlap_emit_time_ms = 0.0f;
	gpu_tile_overlap_emit_time_valid = false;
	gpu_tile_overlap_sort_time_ms = 0.0f;
	gpu_tile_overlap_sort_time_valid = false;
	tile_overlap_sort_cpu_dispatch_ms = 0.0f;
	tile_overlap_sort_cpu_dispatch_valid = false;
	gpu_tile_raster_time_ms = 0.0f;
	gpu_tile_raster_time_valid = false;
}

inline void PerformanceMetrics::reset_gpu_extended_pass_timings() {
	gpu_tile_prefix_time_ms = 0.0f;
	gpu_tile_prefix_time_valid = false;
	tile_prefix_cpu_sync_fallback_ms = 0.0f;
	tile_prefix_cpu_sync_fallback_valid = false;
	gpu_tile_resolve_time_ms = 0.0f;
	gpu_tile_resolve_time_valid = false;
	gpu_pass_timing = GaussianSplatting::GpuPassTiming::PassTimingSnapshot();
	gpu_hlod_level_records = GaussianSplatting::HlodLevelRecordSample();
}

inline void PerformanceMetrics::reset_gpu_timeline_metrics() {
	gpu_timeline_inflight_frames = 0;
	gpu_timeline_completed_frames = 0;
	gpu_timeline_stall_count = 0;
	gpu_timeline_stall_ms = 0.0f;
	gpu_timeline_last_value = 0;
}

inline void PerformanceMetrics::reset_gpu_readback_state() {
	gpu_utilization = 0.0f;
	gpu_timing_frame_serial = 0;
	gpu_timing_frames_behind = 0;
	tile_sort_sync_fallback_count = 0;
}

struct PerformanceState {
	PerformanceMetrics metrics;
	LocalVector<SortFrameMetrics> sort_metrics_history;
	// The streaming stage's per-frame state. While this is set it wins over metrics.streaming_state, and its
	// Dictionary is only built when something reads it.
	std::shared_ptr<StreamingAnalyticsFrame> streaming_state_frame;

	Dictionary resolve_streaming_state() const {
		return streaming_state_frame ? streaming_state_frame->resolve() : metrics.streaming_state;
	}
	void set_streaming_state(const Dictionary &p_state) {
		metrics.streaming_state = p_state;
		streaming_state_frame.reset();
	}
};

} // namespace GaussianRenderPerformance

#endif // GAUSSIAN_RENDER_PERFORMANCE_TYPES_H
