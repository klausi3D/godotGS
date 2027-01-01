#ifndef TILE_RENDER_TYPES_H
#define TILE_RENDER_TYPES_H

#include "core/math/projection.h"
#include "core/math/transform_3d.h"
#include "core/math/vector3.h"
#include "core/math/vector2i.h"
#include "core/string/ustring.h"
#include "core/templates/vector.h"
#include "core/variant/dictionary.h"
#include "core/variant/variant.h"
#include "gaussian_gpu_layout.h"
#include "gpu_pass_timing.h"
#include "overlap_drop_accounting.h"
#include "servers/rendering/rendering_device.h"

#include "../core/gs_project_settings.h"
#include "../interfaces/gs_raster_thresholds.h"
#include "../resources/color_grading_resource.h"

#include <array>
#include <cstdint>
#include <limits>

// ProjectedGaussian payload layout (must match tile_projection_common.glsl).
// Full layout (40 bytes):
//   data[0]: screen X as raw float32 (pixels). The centre used to be packHalf2x16, whose
//            1 px spacing above x = 1024 snapped centres off the pixel grid (#1153).
//   data[1]: depth as raw float32 (was float16 -- f16 far-field quantization exceeded the
//            composite depth_epsilon and caused silhouette shimmer against mesh depth)
//   data[2]: color as R11G11B10F packed format
//   data[3]: conic.x as float32
//   data[4]: conic.z as float32
//   data[5]: conic.y as float32
//   data[6]: global_idx as uint32
//   data[7]: normal, octahedral 2 x 12 bits (low 24) + depth slope, bits 0-7 (high 8)
//   data[8]: depth slope, bits 8-23 (low 16) + opacity (unorm8) + shadow grid flag (bit 24) + depth slope, bits 24-30 (high 7)
//   data[9]: screen Y as raw float32 (pixels)
//
// Packed layout (36 bytes, optional): conic.y packed as float16 + 16-bit global_idx;
// the words of the normal, slope and opacity are data[6] and data[7]; screen Y in data[8]. Lower precision and limited
// to 16-bit indices, so it is gated at runtime.
struct TileProjectionLayout {
	struct alignas(4) Payload {
		uint32_t data[10];
	};

	struct alignas(4) PackedPayload {
		uint32_t data[9];
	};

	static constexpr uint32_t STRIDE_FULL = sizeof(Payload);
	static constexpr uint32_t STRIDE_PACKED = sizeof(PackedPayload);
	static constexpr uint32_t STRIDE = STRIDE_FULL;
	static_assert(sizeof(Payload) == 40, "TileProjectionLayout::Payload must be 40 bytes");
	static_assert(sizeof(PackedPayload) == 36, "TileProjectionLayout::PackedPayload must be 36 bytes");
};

namespace GaussianSplatting {

struct SphereEffectorRenderData {
	bool enabled = false;
	Vector3 center = Vector3();
	float radius = 0.0f;
	float strength = 0.0f;
	float falloff = 2.0f;
	float frequency = 2.0f;
	bool affect_position = true;
	bool affect_opacity = false;
	float opacity_strength = 1.0f;
	float target_opacity = 0.0f;
	bool steady_push = false;
};

struct TileAdaptiveSettings {
	bool enable_adaptive_tile_size = false;
	bool clamp_to_power_of_two = false;
	int min_tile_size = 8;
	int max_tile_size = 64;
	int tile_size_step = 4;
	float target_occupancy_ratio = 0.55f;
	float occupancy_hysteresis = 0.15f;
	float dense_ratio_threshold = 0.35f;
	float overflow_ratio_threshold = 0.02f;
	float max_average_splat_ratio = 0.65f;
	float smoothing_factor = 0.2f;
	uint32_t frames_before_adjustment = 3;
};

struct TileDebugCounterSnapshot {
	uint32_t total_processed = 0;
	uint32_t near_far_reject = 0;
	uint32_t view_distance_reject = 0;
	uint32_t quaternion_reject = 0;
	uint32_t scale_reject = 0;
	uint32_t clip_w_reject = 0;
	uint32_t clip_bounds_reject = 0;
	uint32_t screen_nan_reject = 0;
	uint32_t focal_length_reject = 0;
	uint32_t z_inverse_reject = 0;
	uint32_t covariance_nan_reject = 0;
	uint32_t determinant_reject = 0;
	uint32_t radius_reject = 0;
	uint32_t distance_cull_reject = 0;
	uint32_t viewport_bounds_reject = 0;
	uint32_t bbox_integrity_reject = 0;
	uint32_t tile_extent_reject = 0;
	uint32_t success_count = 0;
	uint32_t extreme_conic_count = 0;
	uint32_t index_mismatch_count = 0;
	uint32_t depth_discrepancy_count = 0;
	uint32_t depth_discrepancy_sum_q8 = 0;
	uint32_t high_aspect_ratio_count = 0;
	uint32_t max_aspect_q8 = 0;
	uint32_t max_aspect_preclamp_q8 = 0;
	uint32_t j_col2_clamp_count = 0;
	uint32_t sh_cache_hits = 0;
	uint32_t sh_cache_updates = 0;
	uint32_t sh_cache_forced_updates = 0;
	// Subpixel culling diagnostics (Q8.8 fixed-point, 256 = 1.0 px)
	uint32_t tiny_splat_param_q8 = 0;
	uint32_t min_allowed_radius_q8 = 0;
	uint32_t min_radius_min_q8_inv = 0;
	// #1054: splats whose SH encoding id the binning decoder does not support (rendered
	// DC-only).
	uint32_t sh_unknown_encoding_count = 0;
	// #1168: splats whose final colour was NaN/Inf and was zeroed before the payload pack.
	// Must stay the last field, mirroring DebugCounters in shaders/tile_binning.glsl.
	uint32_t color_nonfinite_count = 0;
};
// Anchors the host/shader mirror check in tests/ci/check_gaussian_layout_sync.py
// (DebugCounters in shaders/tile_binning.glsl, binding 6).
static_assert(sizeof(TileDebugCounterSnapshot) == 136, "TileDebugCounterSnapshot must match the DebugCounters SSBO");

struct TileOverflowStatsSnapshot {
	uint32_t overflow_tile_count = 0;
	uint32_t overflow_splats_clamped = 0;
	uint32_t overflow_splats_aggregated = 0;
	uint32_t raster_sample_count = 0;
	uint32_t raster_splats_iterated = 0;
	uint32_t raster_splats_contributed = 0;
	uint32_t raster_reject_sorted_idx_oob = 0;
	uint32_t raster_reject_gaussian_idx_oob = 0;
	uint32_t raster_reject_base_opacity = 0;
	uint32_t raster_reject_nan_inf = 0;
	uint32_t raster_reject_weight = 0;
	uint32_t raster_reject_alpha = 0;
	uint32_t raster_break_remaining_alpha = 0;
	uint32_t raster_break_final_alpha = 0;
	uint32_t raster_has_depth = 0;
	uint32_t raster_alpha_sum_q10 = 0;
	uint32_t raster_reject_index_mismatch = 0;
	uint32_t raster_break_subgroup_early_exit = 0;
	// Previously-uninstrumented continue paths: spatial extent (quadratic),
	// LOD-modulated opacity, and zero blend-alpha. See OverflowStats SSBO
	// in tile_binning.glsl / tile_rasterizer*.glsl for the matching layout.
	uint32_t raster_reject_quadratic = 0;
	uint32_t raster_reject_lod_opacity = 0;
	uint32_t raster_reject_blend_alpha = 0;
	// C4b (G4, "no silent degradation"): resident overlap-record drop flag. Trailing
	// field, so no existing offset shifts. Mirrors the trailing `uint overflow_drop_signal`
	// of the OverflowStats SSBO in tile_binning.glsl (binding 3) byte-for-byte. A bitmask of
	// OVERFLOW_DROP_SIGNAL_* channels (binning EMIT drop, raster per-tile cap); read back every
	// production frame to raise a one-shot WARN + bump TileDiagnosticsState::overflow_drop_events.
	uint32_t overflow_drop_signal = 0;
	// #1457/#1461: per-frame words written by the rasterizers, placed after the sticky signal so
	// no earlier offset moves (clear_counters clears them with the counters above; the signal
	// word between them stays sticky).
	//  - raster_cap_dropped_records: records past the per-tile raster cap, a subset of
	//    overflow_splats_clamped.
	//  - max_tile_records: the most overlap records COUNT reserved for any tile (atomicMax).
	//  - max_tile_key: gs_pack_max_tile_key(records, tile index), see
	//    shaders/includes/gs_overlap_drop_accounting.glsl.
	uint32_t raster_cap_dropped_records = 0;
	uint32_t max_tile_records = 0;
	uint32_t max_tile_key = 0;
	// D1: splats the stochastic distance cull removed this frame (tile binning, canonical route
	// only; the HLOD route never applies it). Per-frame, cleared with the words above.
	uint32_t distance_cull_dropped_splats = 0;
};

// C4b: anchor the host mirror size so tests/ci/check_gaussian_layout_sync.py can validate
// this struct against the OverflowStats / OverflowStatisticsBuffer SSBO (binding 3) declared
// in tile_binning.glsl + the two tile_rasterizer shaders. 26 uint32_t fields, std430-tight.
static_assert(sizeof(TileOverflowStatsSnapshot) == 104,
		"TileOverflowStatsSnapshot must match the 104-byte binding-3 OverflowStats SSBO layout");
static_assert(offsetof(TileOverflowStatsSnapshot, distance_cull_dropped_splats) == 100,
		"distance_cull_dropped_splats must stay the 26th word of the OverflowStats SSBO");
// The record-loss membership capture reserves fixed slots for the leading 88 bytes (through the
// signal word); the words after it are not part of that capture.
static constexpr uint32_t TILE_OVERFLOW_STATS_SIGNAL_END_BYTES = 88u;
static_assert(offsetof(TileOverflowStatsSnapshot, overflow_drop_signal) + sizeof(uint32_t) == TILE_OVERFLOW_STATS_SIGNAL_END_BYTES,
		"overflow_drop_signal must stay the 22nd word of the OverflowStats SSBO");

// #1457/#1461: host context of one drop-signal sample, captured when its readback is issued.
struct TileOverflowSampleContext {
	uint64_t frame_serial = 0;
	uint32_t binning_splats = 0; // Last CPU sample, possibly zero even when indirect binning ran.
	bool indirect_binning = false; // Current HLOD scan and GPU count buffers at the time of the poll.
	// Record capacity the sampled frame's prefix scan clamped to (0: no scan was built).
	uint32_t overlap_allocation_records = 0;
	uint32_t tiles_x = 0;
	uint32_t total_tiles = 0;
	uint32_t raster_tile_cap = 0;
};

// #1457/#1461: one SAMPLED frame that lost overlap records (overflow_splats_clamped != 0).
struct TileDropFrameSample {
	uint64_t frame_serial = 0;
	uint32_t dropped_records = 0; // every channel, each lost record once
	uint32_t raster_cap_dropped_records = 0; // the part lost at the per-tile raster cap
	uint32_t raster_truncated_tiles = 0;
	uint32_t overlap_records_attempted = 0; // EMIT's demand, dropped records included
	uint32_t max_tile_records = 0; // 0: not measured (the rasterizer wrote no maximum)
	bool max_tile_identified = false;
	uint32_t max_tile_x = 0;
	uint32_t max_tile_y = 0;
	bool allocation_measured = false;
	uint32_t overlap_allocation_records = 0;
	uint32_t raster_tile_cap = 0;
};

#ifdef TESTS_ENABLED
// Default-off record-loss diagnostic; no production ABI change. GLSL mirrors these offsets.
namespace TileMembershipCapture {
static constexpr uint32_t MAGIC = 0x47534c31u;
static constexpr uint32_t MAX_TILES = 65536u;
static constexpr uint32_t HEADER_WORDS = 160u;
static constexpr uint32_t PARAM_WORDS = sizeof(TileRenderParamsGPU) / sizeof(uint32_t);
static constexpr uint32_t COUNT_PARAMS = HEADER_WORDS;
static constexpr uint32_t EMIT_PARAMS = COUNT_PARAMS + PARAM_WORDS;
static constexpr uint32_t COUNTS = EMIT_PARAMS + PARAM_WORDS;
static constexpr uint32_t ALL_RANGES = COUNTS + MAX_TILES;
static constexpr uint32_t ALL_PRE_CURSOR = ALL_RANGES + MAX_TILES * 2u;
static constexpr uint32_t ALL_POST_CURSOR = ALL_PRE_CURSOR + MAX_TILES;
static constexpr uint32_t ALL_ATTEMPTS = ALL_POST_CURSOR + MAX_TILES;
static constexpr uint32_t ALL_LOCAL = ALL_ATTEMPTS + MAX_TILES;
static constexpr uint32_t ALL_GLOBAL = ALL_LOCAL + MAX_TILES;
static constexpr uint32_t ALL_WORDS = ALL_GLOBAL + MAX_TILES;
static constexpr uint32_t ALL_BYTES = ALL_WORDS * sizeof(uint32_t);
static constexpr uint64_t ALL_HOST_BUDGET = 64u * 1024u * 1024u;
static constexpr uint64_t ALL_METADATA_LIMIT = 64u * 1024u;
static constexpr uint64_t ALL_RESERVATION = ALL_BYTES + HEADER_WORDS * 4u + ALL_METADATA_LIMIT * 4u;
static constexpr uint64_t REQUIRED_COPIES = (1u << 15u) - 1u;
static_assert(PARAM_WORDS == 236u, "Update diagnostic GLSL packet offsets with params ABI");
static_assert(ALL_BYTES + 32u < 4u * 1024u * 1024u, "Record-loss GPU allocation bound");
struct alignas(16) Control {
	uint32_t mode = 0; // 0 inactive, 3 all-tile observation
	uint32_t tile = UINT32_MAX;
	uint32_t frame_lo = 0;
	uint32_t frame_hi = 0;
	uint32_t capacity = MAX_TILES;
	uint32_t total_tiles = 0;
	uint32_t nonce_lo = 0;
	uint32_t nonce_hi = 0;
};
static_assert(sizeof(Control) == 32, "Record-loss control std140 ABI");
} // namespace TileMembershipCapture
#endif

// Channel bits of TileOverflowStatsSnapshot::overflow_drop_signal. Host mirror of
// GS_OVERFLOW_DROP_* in shaders/includes/tile_projection_common.glsl; keep the values equal.
static constexpr uint32_t OVERFLOW_DROP_SIGNAL_BINNING = 1u; // tile-binning EMIT dropped a record
static constexpr uint32_t OVERFLOW_DROP_SIGNAL_RASTER_TILE_CAP = 2u; // raster truncated a tile at the cap (#1137)
// #1393: the binning drop site, always set together with OVERFLOW_DROP_SIGNAL_BINNING.
static constexpr uint32_t OVERFLOW_DROP_SIGNAL_BINNING_TILE_RANGE = 4u; // EMIT exceeded the tile's COUNT reservation
static constexpr uint32_t OVERFLOW_DROP_SIGNAL_BINNING_BUDGET = 8u; // record index past the global overlap budget

struct TileSplatAuditSnapshot {
	bool valid = false;
	uint64_t frame_serial = 0;
	uint32_t sample_count = 0;
	uint32_t projected_count = 0;
	uint32_t in_viewport_count = 0;
	uint32_t iterated_count = 0;
	uint32_t contributed_count = 0;
	uint32_t alpha_skipped_count = 0;
	uint32_t missing_iterated_count = 0;
	uint32_t missing_contrib_count = 0;
	uint32_t first_mismatch_global_idx = 0;
	uint32_t first_mismatch_expected_x = 0;
	uint32_t first_mismatch_expected_y = 0;
	uint32_t first_mismatch_flags = 0;
};

struct TileDensityMetrics {
	std::array<uint32_t, 5> density_histogram{};
	float occupancy_ratio = 0.0f;
	float dense_ratio = 0.0f;
	float overflow_ratio = 0.0f;
	float average_non_empty_splats = 0.0f;
	uint32_t min_non_empty_splats = 0;
};

struct TileRenderStats {
	uint32_t total_tiles = 0;
	uint32_t tiles_with_overflow = 0;
	uint32_t empty_tiles = 0;
	uint32_t max_splats_in_tile = 0;
	float average_splats_per_tile = 0.0f;
	bool has_rendering_errors = false;
	TileDensityMetrics density_metrics;
	uint32_t overlap_records = 0;
	uint32_t overlap_record_budget = 0;
	uint32_t overlap_record_budget_effective = 0;
	uint32_t overlap_record_budget_configured = 0;
	uint32_t overlap_sort_capacity = 0;
	uint32_t overlap_sort_capacity_high_water = 0;
	uint64_t overlap_sort_bytes = 0;
	uint64_t overlap_sort_resize_peak_bytes = 0;
	uint64_t overlap_sort_resize_preflight_refusals = 0;
	float overlap_thinning_keep_ratio = 1.0f;
	uint64_t compute_raster_frames = 0;
	uint64_t fragment_raster_frames = 0;
	bool last_raster_used_compute = false;
	bool last_raster_choice_initialized = false;
	String last_raster_choice_reason;
	bool sorted_indices_blend_fallback_active = false;
	String sorted_indices_blend_fallback_reason;
	bool global_sort_enabled = false;
	bool allow_compute_raster = false;
	bool feature_packed_stage_data = false;
	bool feature_tighter_bounds = false;
	bool feature_sh_amortization = false;
	uint32_t sh_amortization_divisor = 1;
	bool feature_quantized_storage = false;
	bool feature_debug_counters = false;
	uint32_t raster_tile_splat_capacity = 0;
	uint32_t max_raster_splats_per_tile = 0;
	uint64_t shader_defines_hash = 0;
};

enum TileResolveDebugMode {
	RESOLVE_DEBUG_NONE = 0,
	RESOLVE_DEBUG_INPUT,
	RESOLVE_DEBUG_OUTPUT,
};

enum class ComputeRasterPolicy {
	Default = 0, // Honor global config.
	ForceOn,
	ForceOff,
};

struct TileRenderSettings {
	bool global_sort_enabled = false;
	bool allow_compute_raster = false;
	bool enable_packed_stage_data = false;
	bool enable_tighter_bounds = false;
	bool enable_sh_amortization = false;
	uint32_t sh_amortization_divisor = 1;
	TileResolveDebugMode resolve_debug_mode = RESOLVE_DEBUG_NONE;
	float resolve_feather_pixels = 0.0f;
};

struct TileTimestampRange {
	RenderingDevice *device = nullptr;
	uint32_t start_index = std::numeric_limits<uint32_t>::max();
	uint32_t end_index = std::numeric_limits<uint32_t>::max();
	String label;
	void reset() {
		device = nullptr;
		start_index = std::numeric_limits<uint32_t>::max();
		end_index = std::numeric_limits<uint32_t>::max();
		label = String();
	}
	bool is_valid() const {
		return device != nullptr && start_index != std::numeric_limits<uint32_t>::max() &&
				end_index != std::numeric_limits<uint32_t>::max() && end_index >= start_index;
	}
};

struct TileTimingState {
	TileTimestampRange overlap_count_timestamp;
	TileTimestampRange binning_timestamp;
	TileTimestampRange overlap_emit_timestamp;
	TileTimestampRange overlap_sort_timestamp;
	TileTimestampRange raster_timestamp;
	TileTimestampRange prefix_timestamp;
	TileTimestampRange resolve_timestamp;
	float last_setup_cpu_ms = 0.0f;  // CPU time for buffer setup, allocation, uniform updates
	float last_overlap_count_gpu_ms = 0.0f;
	float last_binning_gpu_ms = 0.0f;
	float last_overlap_emit_gpu_ms = 0.0f;
	float last_overlap_sort_gpu_ms = 0.0f;
	float last_overlap_sort_cpu_dispatch_ms = 0.0f;
	float last_raster_gpu_ms = 0.0f;
	float last_prefix_gpu_ms = 0.0f;
	float last_prefix_cpu_sync_fallback_ms = 0.0f;
	float last_resolve_gpu_ms = 0.0f;
	float last_frame_gpu_ms = 0.0f;
	bool overlap_count_gpu_timing_valid = false;
	bool overlap_emit_gpu_timing_valid = false;
	bool overlap_sort_gpu_timing_valid = false;
	bool overlap_sort_cpu_dispatch_valid = false;
	bool raster_gpu_timing_valid = false;
	bool prefix_gpu_timing_valid = false;
	bool prefix_cpu_sync_fallback_valid = false;
	bool resolve_gpu_timing_valid = false;
	bool frame_gpu_timing_valid = false;
	uint64_t gpu_timing_frame_serial = 0;
	uint64_t gpu_timing_frames_behind = 0;
	// #530: a measured frame's total is reported valid in one engine frame only, in every refresh of that frame.
	GaussianSplatting::GpuPassTiming::FrameTotalGate frame_total_gate;
	// Monotonic counter advanced on EVERY _update_timing_metrics call (work AND no-work frames).
	// The sticky-timing staleness ages against this, NOT the rasterizer's current_frame_serial:
	// that serial freezes on the empty/no-dispatch path (which returns before rasterization) while
	// resolve_gpu_timestamps_async() still runs, so aging against it would never expire on an empty view.
	uint64_t gpu_timing_age_serial = 0;
	// Frame serial at which each per-pass GPU time was last successfully resolved. Used to bound the
	// staleness of the "sticky last-known" per-pass timings (see _update_timing_metrics): a pass that
	// legitimately stops dispatching (e.g. raster compute/fragment switch, skipped resolve, empty
	// view) must not keep reporting a frozen value forever — its valid flag is cleared after it has
	// not resolved for GPU_PASS_STALE_FRAMES.
	uint64_t last_overlap_count_resolved_serial = 0;
	uint64_t last_overlap_emit_resolved_serial = 0;
	uint64_t last_overlap_sort_resolved_serial = 0;
	uint64_t last_raster_resolved_serial = 0;
	uint64_t last_prefix_resolved_serial = 0;
	uint64_t last_resolve_resolved_serial = 0;
	// BV-04b: every pass of the frame (cull, projection, pre-sort, the tile passes, composite) with
	// its measurement frame serial and the newest same-frame (coherent) breakdown. Fed by
	// resolve_gpu_timestamps_async() alongside the legacy tile-pass fields above.
	GaussianSplatting::GpuPassTiming::PassTimingAccumulator pass_timing;
};

struct TilePerformanceMetrics {
	float tile_assignment_ms = 0.0f;
	float rasterization_ms = 0.0f;
	uint32_t profiling_cached_overlap_total = 0;
	uint64_t sort_sync_fallback_count = 0;
	// Persistent count of frames the global-composite path rasterized UNSORTED — i.e.
	// presented mathematically INCORRECT alpha compositing. Counts ALL causes (sorter
	// unavailable, sync sort dispatch failed, async sort not submitted) and both the
	// CPU-counted and GPU-driven/indirect work paths, because it is bumped at the one
	// choke point that classifies the frame (see classify_unsorted_composite in
	// sort_fallback_policy.h). Distinct from sort_sync_fallback_count (sorter EXISTS and
	// the async→sync fallback SUCCEEDS, so output is still correctly sorted — issue #9).
	// Surfaced via TileRenderer::get_unsorted_composite_frames() and
	// get_binning_debug_counters(). Since the #586 reject only the TRANSIENT reasons
	// (sync sort dispatch failed, async sort not submitted) can raise it; the
	// "no sorter exists" class is rejected instead and counted below.
	// Reset with the whole struct in TileRenderer::release() (perf_metrics = TilePerformanceMetrics()).
	uint64_t unsorted_composite_frames = 0;
	// Most recent GaussianSplatting::UnsortedCompositeReason (0 == NONE) so telemetry can
	// tell a capability-gated absence from a sort-dispatch failure without log scraping.
	uint8_t unsorted_composite_last_reason = 0;
	// #586 FIX: persistent count of frames the global-composite path REFUSED to publish
	// (render() returned an invalid RID, nothing presented) rather than rasterize
	// translucent splats unsorted: the sorter did not exist at the choke point, or the
	// sort resources were unavailable at the pre-binning check. Partition with
	// unsorted_composite_frames — a degraded frame lands in exactly one of them.
	// Surfaced via TileRenderer::get_global_composite_rejected_frames() and
	// get_binning_debug_counters().
	uint64_t global_composite_rejected_frames = 0;
	// GaussianSplatting::UnsortedCompositeReason of the most recent rejected frame (0 == NONE).
	uint8_t global_composite_last_reject_reason = 0;
	// Counts how many times the cached graphics raster pipeline was rebuilt due to a
	// framebuffer-format mismatch (e.g. when the eager pre-create at init used a
	// "probable" color format that differed from the live framebuffer).
	uint32_t raster_pipeline_reformats = 0;
	uint64_t compute_raster_frames = 0;
	uint64_t fragment_raster_frames = 0;
	bool last_raster_used_compute = false;
	bool last_raster_choice_initialized = false;
	bool last_raster_choice_compute = false;
	String last_raster_choice_reason;
	bool sorted_indices_blend_fallback_active = false;
	String sorted_indices_blend_fallback_reason;
};

struct TileDiagnosticsState {
	mutable TileRenderStats last_render_stats;
	mutable HlodLevelRecordSample hlod_level_records; // BV-04b
	void record_hlod_level_stats_sample(const HlodLevelRecordStatsGPU &p_sample, uint64_t p_frame_serial) const {
		hlod_level_records.frame_serial = p_frame_serial;
		hlod_level_records.sample_count++;
		for (uint32_t i = 0; i < GS_HLOD_LEVEL_STAT_SLOTS; i++) {
			hlod_level_records.records[i] = p_sample.records[i];
			hlod_level_records.splats[i] = p_sample.splats[i];
		}
	}
	// Set true when the opt-in 32-bit sort-key path survives config resolution and
	// actually engages (see TileRenderer::_get_effective_sort_key_config). mutable
	// because that config getter is const, mirroring last_render_stats above.
	mutable bool sort_key_32bit_engaged = false;
	// C4b (G4, "no silent degradation"): count of CPU read-INTERVALS in which at least one
	// overlap record was dropped: by the tile-binning EMIT pass (per-tile capacity or global
	// overlap budget exhausted) or, since #1137, by a rasterizer's per-tile raster cap. Fed by
	// the always-on STICKY overflow_drop_signal readback
	// (TileRendererDebugStats::on_overflow_signal_readback); surfaced in the binning debug dict.
	// Because the signal is sticky (persists until read), this is reliably non-zero whenever any
	// drop happens -- it is NOT a per-frame count (a read-interval may span several frames); the
	// WARN_ONCE is the primary signal. mutable because the readback callback fires from a
	// const-context frame path.
	mutable uint32_t overflow_drop_events = 0;
	// #1137: the subset of those read-intervals in which a rasterizer truncated at least one
	// tile at the per-tile raster cap (OVERFLOW_DROP_SIGNAL_RASTER_TILE_CAP), dropping its
	// farthest records. overflow_drop_events counts every channel, this one only the cap.
	mutable uint32_t raster_tile_cap_drop_events = 0;
	// #1137: production per-frame drop counters of the most recently SAMPLED frame, read by
	// the same always-on readback, and that frame's serial (0 = nothing sampled yet). The
	// readback skips frames while one is in flight, so not every frame is sampled.
	//  - sampled_dropped_records = overflow_splats_clamped: overlap records not drawn, from EVERY
	//    channel (binning per-tile capacity / global budget, raster availability clamp, raster cap).
	//  - sampled_raster_truncated_tiles = overflow_tile_count: tiles the RASTERIZER truncated,
	//    counted once per tile: tiles past the per-tile raster cap, and tiles whose whole record
	//    range lies beyond the overlap budget. Tiles that only lost records in tile binning are
	//    NOT counted (binning drops are per record, and no per-tile once-flag exists there), so
	//    this can be 0 while sampled_dropped_records is not.
	mutable uint32_t sampled_dropped_records = 0;
	mutable uint32_t sampled_raster_truncated_tiles = 0;
	mutable uint64_t sampled_drop_frame_serial = 0;
	// #1393: cumulative production drop telemetry, fed by the same always-on readback.
	//  - drop_signal_samples: completed readbacks. A window with no new sample proves nothing,
	//    so consumers read a zero drop count as evidence only when this advanced.
	//  - binning_drop_events: read-intervals with a tile-binning drop (or an unknown bit), split by
	//    site into binning_tile_range_drop_events (EMIT wrote past the tile's COUNT reservation) and
	//    binning_budget_drop_events (the record index lay past the global overlap budget).
	//  - sampled_*_total: sums over the SAMPLED frames only (frames between two samples are not
	//    counted, so the dropped-record total is a lower bound). sampled_overlap_records_total is the
	//    records the EMIT pass attempted (overflow_splats_aggregated: the frame's overlap demand,
	//    dropped records included); sampled_overlap_splats_total is the frame's splat count for tile
	//    binning (RenderParams::splat_count; on the GPU-indirect instance route that is the last
	//    read-back visible count, a frame or more old) in the same sampled frames, so their ratio is
	//    records per splat on the flat route.
	mutable uint64_t drop_signal_samples = 0;
	mutable uint32_t binning_drop_events = 0;
	mutable uint32_t binning_tile_range_drop_events = 0;
	mutable uint32_t binning_budget_drop_events = 0;
	mutable uint64_t sampled_dropped_records_total = 0;
	mutable uint64_t sampled_overlap_records_total = 0;
	mutable uint64_t sampled_overlap_splats_total = 0;
	// GPU records without a positive CPU splat sample. Excluded from the records-per-splat pair.
	mutable uint64_t sampled_unpaired_overlap_records_total = 0;
	// #1457/#1461: what the same readback says about the frames that lost records.
	//  - sampled_max_tile_records: the most recently sampled frame's largest per-tile record
	//    reservation (drop or no drop).
	//  - sampled_raster_cap_dropped_records_total: the raster-cap part of
	//    sampled_dropped_records_total.
	//  - drop_frame_samples: sampled frames whose own counters show lost records. A drop event
	//    whose dropping frame was not the sampled one adds nothing here (not measured, not 0).
	//  - last_drop_frame / drop_frame_max_tile_records_peak: the latest such frame, and the
	//    largest per-tile reservation over all of them.
	mutable uint32_t sampled_max_tile_records = 0;
	mutable uint64_t sampled_raster_cap_dropped_records_total = 0;
	mutable uint64_t drop_frame_samples = 0;
	mutable TileDropFrameSample last_drop_frame;
	mutable uint32_t drop_frame_max_tile_records_peak = 0;
	// D1: distance-cull drops in the sampled frames (canonical route; the HLOD route never culls
	// by distance). Same sampling as above: the total is a lower bound over all frames.
	mutable uint32_t sampled_distance_cull_dropped_splats = 0;
	mutable uint64_t sampled_distance_cull_dropped_splats_total = 0;
	// The pure counter update of one drop-signal sample (the readback callback adds the warnings).
	// drop_events semantics are unchanged: one per read-interval with a set signal bit.
	void record_overflow_sample(const TileOverflowStatsSnapshot &p_sample, const TileOverflowSampleContext &p_context) const {
		const uint32_t drop_signal = p_sample.overflow_drop_signal;
		sampled_dropped_records = p_sample.overflow_splats_clamped;
		sampled_raster_truncated_tiles = p_sample.overflow_tile_count;
		sampled_drop_frame_serial = p_context.frame_serial;
		// #1393: the paired totals require a positive splat sample captured at the poll.
		// An indirect pass can emit records while the delayed CPU count is still zero.
		drop_signal_samples++;
		sampled_dropped_records_total += p_sample.overflow_splats_clamped;
		sampled_raster_cap_dropped_records_total += p_sample.raster_cap_dropped_records;
		sampled_max_tile_records = p_sample.max_tile_records;
		sampled_distance_cull_dropped_splats = p_sample.distance_cull_dropped_splats;
		sampled_distance_cull_dropped_splats_total += p_sample.distance_cull_dropped_splats;
		if (p_context.binning_splats > 0u) {
			sampled_overlap_records_total += p_sample.overflow_splats_aggregated;
			sampled_overlap_splats_total += p_context.binning_splats;
		} else if (p_context.indirect_binning && p_context.overlap_allocation_records > 0u) {
			sampled_unpaired_overlap_records_total += p_sample.overflow_splats_aggregated;
		}
		if ((drop_signal & ~OVERFLOW_DROP_SIGNAL_RASTER_TILE_CAP) != 0u) {
			binning_drop_events++;
		}
		if ((drop_signal & OVERFLOW_DROP_SIGNAL_BINNING_TILE_RANGE) != 0u) {
			binning_tile_range_drop_events++;
		}
		if ((drop_signal & OVERFLOW_DROP_SIGNAL_BINNING_BUDGET) != 0u) {
			binning_budget_drop_events++;
		}
		if ((drop_signal & OVERFLOW_DROP_SIGNAL_RASTER_TILE_CAP) != 0u) {
			raster_tile_cap_drop_events++;
		}
		if (drop_signal != 0u) {
			// Read-intervals with at least one drop on any channel; each interval once, because the
			// poll reset the sticky word right after its copy.
			overflow_drop_events++;
		}
		if (p_sample.overflow_splats_clamped == 0u) {
			return;
		}
		TileDropFrameSample frame;
		frame.frame_serial = p_context.frame_serial;
		frame.dropped_records = p_sample.overflow_splats_clamped;
		frame.raster_cap_dropped_records = p_sample.raster_cap_dropped_records;
		frame.raster_truncated_tiles = p_sample.overflow_tile_count;
		frame.overlap_records_attempted = p_sample.overflow_splats_aggregated;
		frame.max_tile_records = p_sample.max_tile_records;
		const uint32_t tile_index = gs_overlap_drop::gs_max_tile_key_tile(p_sample.max_tile_key);
		if (gs_overlap_drop::gs_max_tile_key_identifies(p_sample.max_tile_key, p_sample.max_tile_records) &&
				p_context.tiles_x > 0u && tile_index < p_context.total_tiles) {
			frame.max_tile_identified = true;
			frame.max_tile_x = tile_index % p_context.tiles_x;
			frame.max_tile_y = tile_index / p_context.tiles_x;
		}
		frame.allocation_measured = (p_context.binning_splats > 0u || p_context.indirect_binning) && p_context.overlap_allocation_records > 0u;
		frame.overlap_allocation_records = frame.allocation_measured ? p_context.overlap_allocation_records : 0u;
		frame.raster_tile_cap = p_context.raster_tile_cap;
		last_drop_frame = frame;
		drop_frame_samples++;
		drop_frame_max_tile_records_peak = MAX(drop_frame_max_tile_records_peak, frame.max_tile_records);
	}
	// Render-stats export of the fields above. A value that was not measured is the string
	// "not_measured", never 0.
	void append_drop_frame_telemetry(Dictionary &r_stats) const {
		const String not_measured = "not_measured";
		r_stats["sampled_unpaired_overlap_records_total"] = static_cast<int64_t>(sampled_unpaired_overlap_records_total);
		r_stats["sampled_raster_cap_dropped_records_total"] = static_cast<int64_t>(sampled_raster_cap_dropped_records_total);
		if (drop_signal_samples > 0u) {
			r_stats["sampled_max_tile_records"] = static_cast<int64_t>(sampled_max_tile_records);
			r_stats["sampled_distance_cull_dropped_splats"] = static_cast<int64_t>(sampled_distance_cull_dropped_splats);
		} else {
			r_stats["sampled_max_tile_records"] = not_measured;
			r_stats["sampled_distance_cull_dropped_splats"] = not_measured;
		}
		r_stats["sampled_distance_cull_dropped_splats_total"] = static_cast<int64_t>(sampled_distance_cull_dropped_splats_total);
		r_stats["drop_frame_samples"] = static_cast<int64_t>(drop_frame_samples);
		if (drop_frame_samples == 0u) {
			r_stats["drop_frame"] = not_measured;
			r_stats["drop_frame_max_tile_records_peak"] = not_measured;
			return;
		}
		const TileDropFrameSample &frame = last_drop_frame;
		Dictionary out;
		out["frame_serial"] = static_cast<int64_t>(frame.frame_serial);
		out["dropped_records"] = static_cast<int64_t>(frame.dropped_records);
		out["raster_cap_dropped_records"] = static_cast<int64_t>(frame.raster_cap_dropped_records);
		out["raster_truncated_tiles"] = static_cast<int64_t>(frame.raster_truncated_tiles);
		out["overlap_records_attempted"] = static_cast<int64_t>(frame.overlap_records_attempted);
		out["raster_tile_cap"] = static_cast<int64_t>(frame.raster_tile_cap);
		if (frame.max_tile_records > 0u) {
			out["max_tile_records"] = static_cast<int64_t>(frame.max_tile_records);
		} else {
			out["max_tile_records"] = not_measured;
		}
		if (frame.max_tile_identified) {
			out["max_tile_x"] = static_cast<int64_t>(frame.max_tile_x);
			out["max_tile_y"] = static_cast<int64_t>(frame.max_tile_y);
		} else {
			out["max_tile_x"] = not_measured;
			out["max_tile_y"] = not_measured;
		}
		if (frame.allocation_measured) {
			out["overlap_allocation_records"] = static_cast<int64_t>(frame.overlap_allocation_records);
		} else {
			out["overlap_allocation_records"] = not_measured;
		}
		r_stats["drop_frame"] = out;
		if (drop_frame_max_tile_records_peak > 0u) {
			r_stats["drop_frame_max_tile_records_peak"] = static_cast<int64_t>(drop_frame_max_tile_records_peak);
		} else {
			r_stats["drop_frame_max_tile_records_peak"] = not_measured;
		}
	}
	// Record capacity the current frame's prefix scan was built with (0 = none this frame);
	// consumed by the frame's drop-signal poll like last_overlap_binning_splats.
	mutable uint32_t last_prefix_scan_capacity = 0;
	// CPU splat count submitted to tile binning (may lag the GPU); consumed by
	// the frame's drop-signal poll so a sample pairs its records with its own frame's splats.
	uint32_t last_overlap_binning_splats = 0;
	bool runtime_statistics_enabled = false;
	Vector<uint32_t> tile_density_snapshot;
	bool capture_tile_density_snapshot = false;
	bool debug_log_resolve = false;
	int debug_log_resolve_interval_frames = 60;
	bool debug_binning_counters_enabled = false;
	// Perf-capture-only path that forces GS_COLLECT_RASTER_STATS into the
	// raster shader without going through debug_binning_counters_enabled
	// (which is also used by other debug-overlay machinery). Toggling this
	// flag triggers a shader recompile via TileRenderer::set_perf_capture_raster_shader_counters_enabled.
	bool perf_capture_raster_shader_counters_enabled = false;
	bool debug_dump_gpu_counters = false;
	bool debug_gpu_counter_logs_enabled = false;
	bool debug_tile_logs_enabled = false;
	bool debug_tile_pipeline_logs_enabled = false;
	bool debug_tile_dispatch_logs_enabled = false;
	int debug_frame_log_frequency = 0;
	bool resolve_debug_visualize_tiles = false;
	bool resolve_use_texel_fetch_sampling = true; // Use texelFetch for accurate depth - required for correct lighting
	uint32_t last_overlap_record_count = 0;
	uint32_t last_overlap_record_budget_effective = 0;
	float last_overlap_keep_ratio = 1.0f;
};

struct TileConfigState {
	int tile_size = 16;
	RD::DataFormat desired_output_format = RD::DATA_FORMAT_R8G8B8A8_UNORM;
	RD::DataFormat output_format = RD::DATA_FORMAT_MAX;
	int effective_splat_capacity = 1024;
	RD::DataFormat resolve_target_format = RD::DATA_FORMAT_R8G8B8A8_UNORM;
};

// The tiles of the frame that is drawn. Its textures and tile buffers may belong to a larger view (`allocated_*`, in neither direction
// smaller): the drawn tiles are then numbered from their start, in rows as long as the drawn view.
struct TileGridState {
	Vector2i allocated_size;
	uint32_t allocated_tiles = 0;
	Vector2i viewport_size;
	uint32_t tiles_x = 0;
	uint32_t tiles_y = 0;
	uint32_t total_tiles = 0;
	uint64_t total_tiles_wide = 0;
	bool tile_grid_overflow = false;
};

struct TileFrameState {
	uint64_t current_frame_serial = 0;
};

struct TileRenderParams {
	RID gaussian_buffer;
	RID sorted_indices;
	RID instance_buffer;
	// Per-instance color grading SSBO (parallel rows to instance_buffer, indexed by
	// SplatRefGPU.instance_id). Bound at set=0, binding=20 in tile_binning.glsl.
	RID instance_grading_buffer;
        RID region_override_buffer;
	RID splat_ref_buffer;
	RID depth_sort_keys;
	bool presort_omitted = false;
        RID hlod_draw_entry_buffer;
        RID hlod_page_owner_buffer;
        RID hlod_draw_list_buffer;
        bool hlod_relative = false;
        uint64_t hlod_source_generation = 0;
        uint64_t hlod_content_generation = 0;
        uint64_t hlod_origin_revision = 0;
	RID chunk_meta_buffer;
	RID quantization_buffer;
	RID instance_indirect_count_buffer;
	RID instance_indirect_dispatch_buffer;
	RID interactive_state_uniform;
	RID scene_uniform_buffer;
	RID directional_light_buffer;
	RID cluster_buffer;
	RID shadow_atlas;
	uint32_t total_gaussians = 0;
	uint32_t splat_count = 0;
	// Resident/admitted CPU instance domain for this frame; 0 when unavailable or on HLOD.
	uint32_t current_cpu_draw_domain_count = 0;
	// Maximum visible splats the GPU instance pipeline can produce.
	// Used to size projection_buffer for GPU-indirect dispatch paths where
	// splat_count (CPU readback) may lag behind the actual GPU-side count.
	uint32_t max_visible_splats = 0;
	uint32_t overlap_record_count = 0;
	uint32_t omni_light_count = 0;
	uint32_t spot_light_count = 0;
	uint32_t cluster_size = 0;
	uint32_t cluster_max_elements = 0;
	uint32_t light_mask = 0xFFFFFFFFu;
	// Pixel size the engine built `cluster_buffer` for (RenderSceneBuffersRD
	// internal size). Zero = same as viewport_size. Painterly rasterizes at its
	// own internal_scale, so its pixels must be mapped into this grid (#1078).
	Vector2i cluster_viewport_size;
	Vector2i viewport_size;
	Vector2i grid_size; // The size the tile grid is allocated for. Zero = same as viewport_size.
	Transform3D world_to_camera_transform;
	bool track_camera_cuts = true;
	uint64_t camera_cut_hint_generation = 0;
	Projection projection;
	Projection render_projection;
	// Per-splat scene-depth clip (mesh<->splat interleave, compositing slice D).
	// Defaults keep every caller that doesn't opt in (shadow pass with null
	// render_data, painterly, direct tests) bit-identical: disabled, no texture.
	RID scene_depth_texture;
	float scene_depth_linearize_mul = 0.0f;
	float scene_depth_linearize_add = 1.0f;
	float scene_depth_z_near = 0.0f;
	float scene_depth_z_far = 1.0f;
	bool scene_depth_is_ortho = false;
	bool scene_depth_clip_enabled = false;
	int tile_size = 16;
	uint64_t frame_serial = 0;
	bool debug_show_tile_bounds = false;
	bool debug_show_splat_coverage = false;
	bool debug_show_overflow_tiles = false;
	bool debug_show_projection_issues = false;
	bool debug_show_white_albedo = false;
	bool debug_show_hlod_level_tint = false; // HLOD route only: tint splats by draw-record level.
	bool debug_dump_gpu_counters = false;
	bool debug_enable_tile_logs = false;
	bool debug_enable_tile_pipeline_logs = false;
	bool debug_enable_tile_dispatch_logs = false;
	bool debug_enable_gpu_counter_logs = false;
	int debug_frame_log_frequency = 0;
	ComputeRasterPolicy compute_raster_policy = ComputeRasterPolicy::Default;
	bool request_packed_stage_data = false;
	bool request_tighter_bounds = false;
	bool request_sh_amortization = false;
	uint32_t sh_amortization_divisor = 1;
	bool debug_enable_splat_audit = false;
	bool debug_show_tile_grid = false;
	bool debug_show_density_heatmap = false;
	bool debug_show_depth_visualization = false;
	bool debug_show_shadow_opacity = false;
	bool debug_show_performance_hud = false;
	// Force runtime stats readback on without enabling visual HUD overlays.
	// Used by the perf-capture harness so raster_total_tiles / overlap_records
	// / max_splats_per_tile / occupancy / dense+overflow ratios populate.
	bool perf_capture_force_runtime_statistics = false;
	// Force GS_COLLECT_RASTER_STATS define + sample_raster_stats runtime flag
	// without enabling visual HUD or splat-coverage overlays. Pays per-pixel
	// atomic-counter cost only while on, but populates the shader-internal
	// counters (raster_splats_iterated, alpha-break breakdowns, subgroup
	// early-exit count) that explain the per-pixel raster loop's cost.
	bool perf_capture_raster_shader_counters = false;
	float debug_overlay_opacity = 0.3f;
	uint32_t debug_splat_audit_sample_count = 64;
	bool output_is_premultiplied = false;
	float opacity_multiplier = 1.0f;
	float direct_light_scale = 1.0f;
	float indirect_sh_scale = 1.0f;
	float shadow_strength = 1.0f;
	float shadow_receiver_bias_scale = 0.2f;
	float shadow_receiver_bias_min = 0.0f;
	float shadow_receiver_bias_max = 0.0f;
	bool enable_direct_lighting = true;
	int normal_mode = 0;
	// Direct-lighting ownership: 0=resolve adds direct (binning bakes nothing),
	// 1=per-splat binning bakes direct (resolve adds nothing). These are the only
	// valid values; the two passes own DISJOINT modes and must never both apply
	// direct lighting (it would double-count). There is intentionally no "both" mode.
	int direct_lighting_mode = 0;
	float alpha_floor = 0.0f;
	bool force_solid_coverage = false;
	float cull_far_tolerance = 0.05f;
	float tiny_splat_screen_radius = 0.3f;  // Drop subpixel splats to prevent tile overflow (#797)
	float max_conic_aspect = 10.0f;
	float low_pass_filter = gs::RASTER_LOW_PASS_FILTER_DEFAULT; // Screen-space low-pass added to cov2d in projection (px^2)
	bool jacobian_bypass_radius_depth_floor = false;
	bool jacobian_bypass_j_col2_clamp = false;
	bool jacobian_invert_j_col2_sign = false;
	bool opacity_aware_culling = true;
	float visibility_threshold = gs::RASTER_ALPHA_THRESHOLD;
		// Optional per-splat hard cull at projection. Disabled by default; projects
		// can opt into aggressive low-opacity splat removal.
		float alpha_clip = 0.0f;
	bool distance_cull_enabled = true;
	float distance_cull_start = 30.0f;
	float distance_cull_max_rate = 0.5f;
	bool lod_blend_enabled = true;
	float lod_blend_factor = 1.0f;
	float lod_blend_distance = 5.0f;
	// Hotspot-aware pre-raster cull (shared by COUNT and EMIT). Disabled by
	// default — see rasterizer_interfaces.h for the closed-loop oscillator
	// rationale. Set both to non-zero to opt in.
	uint32_t hotspot_pressure_threshold = 0;
	float hotspot_min_radius_px = 0.0f;
	bool wind_enabled = false;
	Vector3 wind_direction = Vector3(1.0f, 0.0f, 0.0f);
	float wind_strength = 0.0f;
	float wind_frequency = 1.0f;
	float wind_spatial_frequency = 0.1f;
	float wind_time_seconds = 0.0f;
	// Hard runtime cap for the explicit effector array. Higher-level systems should
	// clamp before submission, but the renderer also enforces this bound.
	uint32_t sphere_effector_max_active = GS_MAX_SPHERE_EFFECTORS;
	uint32_t sphere_effector_count = 0;
	std::array<SphereEffectorRenderData, GS_MAX_SPHERE_EFFECTORS> sphere_effectors{};
	// Legacy single-effector fallback. Used when sphere_effector_count == 0 so older
	// scenes and ProjectSettings-only workflows continue to behave as before.
	bool sphere_effector_enabled = false;
	Vector3 sphere_effector_center = Vector3();
	float sphere_effector_radius = 0.0f;
	float sphere_effector_strength = 0.0f;
	float sphere_effector_falloff = 2.0f;
	float sphere_effector_frequency = 2.0f;
	bool sphere_effector_affect_position = true;
	bool sphere_effector_affect_opacity = false;
	float sphere_effector_opacity_strength = 1.0f;
	float sphere_effector_target_opacity = 0.0f;
	Ref<class ColorGradingResource> color_grading;
	// Instance rotation inverse for SH view direction correction.
	// When a GaussianSplatNode3D has a rotation transform, SH coefficients (stored in
	// original capture coordinates) expect view directions in the same frame.
	// This matrix transforms view directions from the transformed local space back to
	// the original coordinate frame for correct SH evaluation.
	Basis instance_rotation_inverse = Basis();
	bool instance_rotation_valid = false;

	TileRenderParams();
};

/**
 * @brief Write the whole wind field family into TileRenderParams. #1018.
 *
 * THE ONLY supported way to populate these six TileRenderParams fields. (The
 * depth/sort pass fills a different struct, InstanceDepthParamsGPU, so it does
 * not call this -- but it does share the READER,
 * gs::settings::get_wind_settings, which is what keeps the two passes at the
 * same phase.) They were previously
 * assigned member-by-member by the baseline producer and by NOTHING on the
 * painterly path, so painterly shipped `wind_time_seconds = 0.0f` — a frozen
 * clock. A node with `rendering/wind_override_enabled` then rendered a static
 * displacement instead of animated wind, because gs_deformation.glsl
 * substitutes `strength = 1.0` when the pass-global strength is zero and the
 * phase never advanced.
 *
 * Writing the group through one function is what makes that class of gap
 * mechanical rather than a matter of remembering: a producer either calls this
 * and gets all six, or does not call it and is caught by
 * tests/ci/check_render_param_family_producers.py.
 *
 * @param p_animation_time_seconds FrameState::animation_time_seconds — the
 *        ONE per-frame clock sample. Do not pass a freshly-read clock: the
 *        binning/raster pass and the depth/sort pass must deform a splat to the
 *        same place in the same frame.
 */
// Shared with the shadow caster: slot order, validation and masks must match colour.
void pack_deformation_effectors(const TileRenderParams &p_params, float (&r_meta)[4],
		float (&r_spheres)[GS_MAX_SPHERE_EFFECTORS][4], float (&r_configs)[GS_MAX_SPHERE_EFFECTORS][4],
		float (&r_opacity_configs)[GS_MAX_SPHERE_EFFECTORS][4]);

inline void apply_wind_to_render_params(TileRenderParams &r_params,
		const gs::settings::GSWindSettings &p_settings, double p_animation_time_seconds) {
	r_params.wind_enabled = p_settings.enabled;
	r_params.wind_direction = p_settings.direction;
	r_params.wind_strength = MAX(0.0f, p_settings.strength);
	r_params.wind_frequency = MAX(0.0f, p_settings.frequency);
	r_params.wind_spatial_frequency = p_settings.spatial_frequency;
	r_params.wind_time_seconds = gs::settings::compute_wind_time_seconds(p_settings, p_animation_time_seconds);
}

/**
 * @brief The engine-side scene lighting a raster pass consumes. #851.
 *
 * Gathered once per frame from RenderDataRD + LightStorage by the raster stage
 * (renderer/render_pipeline_stages.cpp) and handed to every TileRenderParams
 * producer, so the baseline and painterly producers light a frame from the same
 * inputs. The defaults are the "no scene" answer (shadow pass with null
 * render_data): no lights, clustering off, permissive mask.
 */
struct TileSceneLightingInputs {
	RID scene_uniform_buffer;
	RID directional_light_buffer;
	RID cluster_buffer;
	RID shadow_atlas;
	uint32_t omni_light_count = 0;
	uint32_t spot_light_count = 0;
	// #1313 (L3): omni and spot lights the scene had that the counts above do not bind (the unclustered caps).
	uint32_t lights_dropped = 0;
	// lights_dropped was measured (the light storage was read); otherwise it is unknown, never 0.
	bool lights_counted = false;
	uint32_t cluster_size = 0;
	uint32_t cluster_max_elements = 0;
	uint32_t light_mask = 0xFFFFFFFFu;
	Vector2i cluster_viewport_size;
};

/**
 * @brief Write the whole lighting/shadow/cluster field family into TileRenderParams. #851.
 *
 * THE ONLY supported way to populate these nineteen fields. The baseline
 * producer assigned them member-by-member; the painterly producer assigned
 * none, so every painterly frame shipped `direct_lighting_mode = 0` (the struct
 * default) with zero light counts and an invalid scene UBO. Mode 0 is the
 * resolve-time lighting path, which lights a pixel at the alpha-weighted mean
 * depth of every splat under it (black contours) with a zero receiver bias
 * (inert shadows) -- and with no lights bound it contributed nothing at all.
 *
 * Mode 1 is the per-splat path the baseline has always shipped: binning lights
 * each splat at its own position with a radius-scaled receiver bias. Writing
 * the mode here, rather than in each producer, means no producer can reach
 * mode 0 by forgetting to set it.
 */
inline void apply_lighting_to_render_params(TileRenderParams &r_params,
		const gs::settings::GSLightingSettings &p_settings, const TileSceneLightingInputs &p_scene) {
	r_params.scene_uniform_buffer = p_scene.scene_uniform_buffer;
	r_params.directional_light_buffer = p_scene.directional_light_buffer;
	r_params.cluster_buffer = p_scene.cluster_buffer;
	r_params.shadow_atlas = p_scene.shadow_atlas;
	r_params.omni_light_count = p_scene.omni_light_count;
	r_params.spot_light_count = p_scene.spot_light_count;
	r_params.cluster_size = p_scene.cluster_size;
	r_params.cluster_max_elements = p_scene.cluster_max_elements;
	r_params.light_mask = p_scene.light_mask;
	r_params.cluster_viewport_size = p_scene.cluster_viewport_size;
	r_params.direct_light_scale = CLAMP(p_settings.direct_light_scale, 0.0f, 4.0f);
	r_params.indirect_sh_scale = CLAMP(p_settings.indirect_sh_scale, 0.0f, 4.0f);
	r_params.shadow_strength = CLAMP(p_settings.shadow_strength, 0.0f, 1.0f);
	r_params.shadow_receiver_bias_scale = MAX(0.0f, p_settings.shadow_receiver_bias_scale);
	r_params.shadow_receiver_bias_min = MAX(0.0f, p_settings.shadow_receiver_bias_min);
	r_params.shadow_receiver_bias_max = MAX(0.0f, p_settings.shadow_receiver_bias_max);
	r_params.enable_direct_lighting = true;
	r_params.normal_mode = 0;
	// Mode 0 (resolve-time, per-pixel "deferred" direct lighting in
	// tile_resolve.glsl) is unused by every route after #1078. It has known
	// defects (black silhouette contours from lighting at the blended depth and
	// normal; no shadow input -- receiver bias hard-wired to 0) and is KEPT for
	// evaluation against this per-splat mode 1: #1083.
	r_params.direct_lighting_mode = 1;
}

/**
 * @brief The pixel grid the engine's light-cluster buffer is laid out in. #1078.
 *
 * The cluster buffer is built for the scene's render size. A producer that
 * rasterizes at another size (painterly at internal_scale < 1 or low_end_mode)
 * must compute the cluster layout -- row stride and omni/spot section offset --
 * from THIS size and map its own pixels into it; the shader does the mapping
 * with the scale written to TileRenderParamsGPU::lighting_mode.yz.
 */
inline Vector2i tile_cluster_grid_viewport(const TileRenderParams &p_params) {
	if (p_params.cluster_viewport_size.x > 0 && p_params.cluster_viewport_size.y > 0) {
		return p_params.cluster_viewport_size;
	}
	return p_params.viewport_size;
}

// #2011: the list of splats over many tiles that COUNT hands to the block pass (LargeSplatList in shaders/tile_binning.glsl,
// binding 29): this header and TileRenderer::large_splat_entries() entries.
struct TileLargeSplatHeaderGPU {
	uint32_t groups[3];
	uint32_t used; // listed entries << TILE_LARGE_SPLAT_BLOCK_BITS | their blocks
	uint32_t entry_count;
	uint32_t block_count;
	uint32_t entry_capacity;
	uint32_t block_capacity;
};
static_assert(sizeof(TileLargeSplatHeaderGPU) == 32, "TileLargeSplatHeaderGPU must match LargeSplatList");
static constexpr uint32_t TILE_LARGE_SPLAT_ENTRY_BYTES = 64; // LargeSplat: 16 words
static constexpr uint32_t TILE_LARGE_SPLAT_BLOCK_BITS = 19; // GS_LARGE_SPLAT_BLOCK_BITS

struct BufferOwnership {
	RenderingDevice *device = nullptr;
	uint64_t device_id = 0;

	void set(RenderingDevice *p_device) {
		device = p_device;
		device_id = p_device ? p_device->get_device_instance_id() : 0;
	}

	void clear() {
		device = nullptr;
		device_id = 0;
	}

	bool matches(RenderingDevice *p_device) const {
		if (device == nullptr || p_device == nullptr) {
			return device == p_device;
		}
		return device == p_device && device_id == p_device->get_device_instance_id();
	}
};

} // namespace GaussianSplatting

#endif // TILE_RENDER_TYPES_H
