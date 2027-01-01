#ifndef TILE_RENDER_RESOURCES_H
#define TILE_RENDER_RESOURCES_H

#include "tile_render_types.h"
#include "gpu_sorter.h"

#include <memory>

class TileBinningShaderRD;
class TilePrefixScanShaderRD;
class TileRasterizerShaderRD;
class TileRasterizerComputeShaderRD;
class TileResolveShaderRD;

class GPUPerformanceMonitor;
class TileRenderer;
class RenderDeviceManager;

namespace GaussianSplatting {

// Growth/shrink policy for an only-grow GPU scratch buffer. The buffer grows
// immediately to demand (plus optional slack); it shrinks back only after demand
// stays at or below `shrink_trigger_percent` of the current capacity for
// `shrink_hysteresis_frames` consecutive frames. The wide hysteresis is what
// prevents a single demand spike from causing grow/shrink cycling (which stalls
// the driver and transiently double-allocates). See tile_compute_buffer_resize_plan.
struct TileBufferShrinkPolicy {
	uint32_t growth_slack_percent = 0u; // extra headroom added on growth, as a % of demand
	uint32_t min_growth_slack_bytes = 0u; // absolute floor for the growth headroom
	uint32_t shrink_trigger_percent = 50u; // shrink only if required <= capacity * pct/100
	uint32_t shrink_hysteresis_frames = 120u; // frames demand must stay low before shrinking
};

struct TileBufferResizePlan {
	bool should_resize = false;
	uint32_t target_bytes = 0;
	uint32_t next_shrink_candidate_frames = 0;
};

// Pure, deterministic resize-policy decision shared by every only-grow GPU scratch
// buffer (SH color cache, global projection buffer, ...). Keeping the policy in one
// unit-tested function lets the buffer-management call sites stay thin and identical.
TileBufferResizePlan tile_compute_buffer_resize_plan(uint32_t p_required_bytes, uint32_t p_current_bytes,
		uint32_t p_shrink_candidate_frames, const TileBufferShrinkPolicy &p_policy);

// SH color-cache policy (shrink always on; small buffer, proven stable in production).
constexpr uint32_t TILE_SH_CACHE_GROWTH_SLACK_PERCENT = 25u;
constexpr uint32_t TILE_SH_CACHE_MIN_GROWTH_SLACK_BYTES = 4096u;
constexpr uint32_t TILE_SH_CACHE_SHRINK_TRIGGER_PERCENT = 50u;
constexpr uint32_t TILE_SH_CACHE_SHRINK_HYSTERESIS_FRAMES = 120u;

// Shared opt-in policy for the large demand-driven scratch buffers (the global
// projection buffer + the global sort key/value buffers; the separate instance/
// depth sort buffers are a future extension). Both grow with per-frame demand and
// oscillate by ~15x across a single camera sweep, so the
// hysteresis is wide (4s at 60 fps) and resets on any demand recovery — a shrink is
// bounded to views that hold low demand for the full window (a slow sweep staying below
// the trigger for >240 frames can still shrink then re-grow — bounded, not impossible). A 50%
// trigger means "demand dropped at least one power-of-two octave" (the projection
// byte size is power-of-two rounded). Growth slack is 0 for both: the projection
// rounding already provides headroom, and the sorter picks its own capacity.
constexpr uint32_t TILE_SCRATCH_SHRINK_TRIGGER_PERCENT = 50u;
constexpr uint32_t TILE_SCRATCH_SHRINK_HYSTERESIS_FRAMES = 240u;

// Backwards-compatible alias + thin wrapper used by the SH cache call site and tests.
typedef TileBufferResizePlan TileSHCacheResizePlan;
TileSHCacheResizePlan tile_compute_sh_cache_resize_plan(uint32_t p_required_bytes, uint32_t p_current_bytes,
		uint32_t p_shrink_candidate_frames);

struct TileSHCacheClearRange {
	uint32_t offset = 0;
	uint32_t bytes = 0;
	bool ok = true;
};

// Pure byte range for complete uint32_t entries; clamps to capacity and ignores trailing slack bytes.
TileSHCacheClearRange tile_compute_sh_cache_clear_range(uint32_t p_first_record, uint32_t p_record_count,
		uint32_t p_cache_bytes);

struct TileRenderTargets {
	explicit TileRenderTargets(TileRenderer &p_owner) : owner(p_owner) {}

	void destroy_output_textures();
	void destroy_resolve_textures();
	void create_output_textures(const Vector2i &p_size, RD::DataFormat p_format);
	void ensure_resolve_resources(const Vector2i &p_size, RD::DataFormat p_format);

	RID get_output_texture(bool p_prefer_raw, bool p_force_resolved) const;
	RID get_depth_texture(bool p_prefer_raw, bool p_force_resolved) const;
	RenderingDevice *get_output_texture_owner(bool p_prefer_raw, bool p_force_resolved) const;
	RenderingDevice *get_depth_texture_owner(bool p_prefer_raw, bool p_force_resolved) const;

	TileRenderer &owner;
	RID output_texture;
	RID depth_texture;
	RID normal_texture;
	RID output_texture_external;
	RID depth_texture_external;
	RID resolved_texture;
	RID resolved_depth_texture;
	RID resolved_texture_external;
	RID resolved_depth_texture_external;
	RID tile_framebuffer;
	RD::FramebufferFormatID tile_framebuffer_format = RD::INVALID_ID;
	RenderingDevice *tile_framebuffer_owner = nullptr;
	BufferOwnership output_texture_owner;
	RenderingDevice *output_texture_local_owner = nullptr;
	bool output_texture_external_owned = false;
	BufferOwnership depth_texture_owner;
	RenderingDevice *depth_texture_local_owner = nullptr;
	bool depth_texture_external_owned = false;
	BufferOwnership normal_texture_owner;
	RenderingDevice *normal_texture_local_owner = nullptr;
	BufferOwnership resolved_texture_owner;
	RenderingDevice *resolved_texture_local_owner = nullptr;
	BufferOwnership resolved_depth_texture_owner;
	RenderingDevice *resolved_depth_texture_local_owner = nullptr;
	bool depth_texture_copy_compatible = false;
};

struct TileResourceController {
	explicit TileResourceController(TileRenderer &p_owner) : owner(p_owner) {}

	void set_contract_main_device(RenderingDevice *p_main_device);
	RenderingDevice *get_contract_main_device() const;

	void set_device_manager(RenderDeviceManager *p_device_manager);
	RenderDeviceManager *get_device_manager() const { return tracked_device_manager; }

	bool resolve_texture_owner(const char *p_label, const RID &p_texture, RenderingDevice *&r_owner, bool p_log_errors) const;
	RenderingDevice *get_output_texture_owner(const TileRenderTargets &p_targets, bool p_prefer_raw, bool p_force_resolved) const;
	RenderingDevice *get_depth_texture_owner(const TileRenderTargets &p_targets, bool p_prefer_raw, bool p_force_resolved) const;

	void track_output_resources(const RID &p_color_output, RenderingDevice *p_color_device,
			const RID &p_depth_output, RenderingDevice *p_depth_device);
	void clear_output_resource_tracking();

	TileRenderer &owner;
	RenderingDevice *contract_main_device = nullptr;
	RenderDeviceManager *tracked_device_manager = nullptr;
	RID tracked_color_output;
	RID tracked_depth_output;
};

struct TileDeviceContext {
	RenderingDevice *resource_rd = nullptr;
	RenderingDevice *submission_rd = nullptr;
	bool warned_missing_submission_device = false;
	GPUPerformanceMonitor *performance_monitor = nullptr;
};

struct TileShaderResources {
	explicit TileShaderResources(TileRenderer &p_owner);
	~TileShaderResources();

	void release(RenderingDevice *p_device, RenderingDevice *p_pipeline_owner);
	void reset_state();

	TileRenderer &owner;
	RID tile_binning_shader;
	RID tile_binning_pipeline;
	RID tile_binning_walk_pipeline; // #2011: the same shader's block pass over large splats
	RID tile_binning_count_shader;
	RID tile_binning_count_pipeline;
	RID tile_binning_count_walk_pipeline; // #2011
	RID tile_prefix_shader;
	RID tile_prefix_shader_pass2;
	RID tile_prefix_shader_pass3;
	RID tile_prefix_shader_pass4; // #1544: total order of the sorted overlap records
	RID tile_prefix_pipeline_pass1;
	RID tile_prefix_pipeline_pass2;
	RID tile_prefix_pipeline_pass3;
	RID tile_prefix_pipeline_pass4; // #1544
	RID tile_raster_shader;
	RID tile_raster_pipeline;
	// Framebuffer format the cached tile_raster_pipeline was created against. The pipeline
	// must be recreated if the live framebuffer's format ID differs (e.g. attachment
	// reformat). Initialized to INVALID_ID when no pipeline exists.
	RD::FramebufferFormatID cached_raster_framebuffer_format = RD::INVALID_ID;
	RID tile_raster_compute_shader;
	RID tile_raster_compute_pipeline;
	RID tile_resolve_shader;
	RID tile_resolve_pipeline;
	RenderingDevice *shader_device = nullptr;
	uint64_t shader_device_instance = 0;
	std::unique_ptr<TileBinningShaderRD> tile_binning_shader_source;
	std::unique_ptr<TilePrefixScanShaderRD> tile_prefix_shader_source;
	std::unique_ptr<TileRasterizerShaderRD> tile_raster_shader_source;
	std::unique_ptr<TileRasterizerComputeShaderRD> tile_raster_compute_shader_source;
	std::unique_ptr<TileResolveShaderRD> tile_resolve_shader_source;
	bool tile_binning_shader_initialized = false;
	bool tile_prefix_shader_initialized = false;
	bool tile_raster_shader_initialized = false;
	bool tile_raster_compute_shader_initialized = false;
	bool tile_resolve_shader_initialized = false;
	bool subgroups_available = false;
	bool resolve_pipeline_initialized = false;
	bool quantized_storage_enabled = false;
	uint64_t shader_defines_hash = 0;
	RD::DataFormat resolve_pipeline_format = RD::DATA_FORMAT_MAX;
};

struct TileGlobalSortResources {
	explicit TileGlobalSortResources(TileRenderer &p_owner) : owner(p_owner) {}

	void release(RenderingDevice *p_default_device);
	void reset_state(bool p_clear_sorter);
	// p_growth_headroom lets a capacity grow pad past the request when the padded size fits (BV-10).
	// Callers that charged an exact size against a budget leave it off. `p_padded_elements` above the request is an
	// explicit optional padded size for the same grow (the caller charged it); refused, the grow builds the request.
	// Neither reports success: callers check the realized capacity (TileRenderer::ensure_hlod_overlap_capacity).
	void ensure_resources(uint32_t p_visible_count, bool p_growth_headroom = false, uint32_t p_padded_elements = 0);
	// #586 PR 2: called by the frame executor once a frame whose translucent content was
	// SORTED by this sorter has been PUBLISHED (valid output RID). Closes an open failure
	// episode: failure count -> 0, sorter_recoveries + 1, one WARN. This is the only place
	// the episode closes -- not sorter creation, not buffer allocation -- because every
	// later stage of the frame (uniform sets, tile ranges, raster) can still fail after
	// ensure_resources() returns, and a "recovered" that precedes presentation is a claim
	// the telemetry cannot back (#977 review rounds 1-3).
	void note_sorted_frame_published();

	TileRenderer &owner;
	Ref<IGPUSorter> sorter;
	// false while no sorter exists. #586 PR 2: this is a RETRY state, not a latch --
	// ensure_resources() re-attempts creation on the shared GPU-003 backoff
	// (sort_fallback_policy.h) and flips it back on success.
	bool sorter_available = true;
	bool sorter_missing_logged = false;
	// GPU-003 policy state for the tile sorter (mirrors SortingState's fields for the
	// instance sorter). Consecutive creation failures; reset to 0 by a successful
	// (re)creation and by reset_state().
	uint32_t sorter_init_failure_count = 0;
	// TileRenderer::frame_state.current_frame_serial at the last failure. The backoff
	// delta is computed in uint32 modular arithmetic so a counter wrap cannot bypass
	// the window (GPU-003, Codex R1 P3).
	uint64_t last_sorter_init_failure_frame = 0;
	// Persistent count of successful recreations that followed at least one failure --
	// "the retry worked", surfaced via get_binning_debug_counters().
	uint64_t sorter_recoveries = 0;
	// #586 PR 3: a capacity GROW that cannot build its replacement keeps the WORKING
	// sorter, its capacity and its buffers, and renders sorted at the old budget
	// (records above it are clamped by the prefix pass and counted by the overflow-drop
	// telemetry). The pending grow is re-attempted on the same GPU-003 backoff, tracked
	// separately from the no-sorter episode above because frames keep publishing
	// throughout: consecutive failed grow attempts, the frame of the last one, and the
	// number of grow episodes that ended with the grow succeeding. A KEY-LAYOUT change
	// is not a grow: the shaders already follow the new layout, so a failed one retires
	// the sorter (no-sorter episode, #982 review) and abandons any pending grow episode.
	uint32_t sorter_grow_failure_count = 0;
	uint64_t last_sorter_grow_failure_frame = 0;
	uint64_t sorter_grow_recoveries = 0;
	// One-shot guard for the failed-grow root-cause line, per grow episode.
	bool sorter_grow_failure_logged = false;
	// Set when a grow's replacement sorter is built while a grow episode is open. The
	// episode closes (a recovery) only in note_sorted_frame_published(), once a sorted
	// frame has gone through the replacement AND its enlarged buffers -- the buffers are
	// allocated after the build and can still fail (#982 review round 2; same rule as
	// the no-sorter episode). Cleared by a later grow failure or an abandoned episode.
	bool sorter_grow_awaiting_publish = false;
	uint64_t sorter_device_id = 0;
	uint32_t capacity = 0;
	uint32_t shrink_candidate_frames = 0; // consecutive low-demand frames, for bounded shrink hysteresis
	uint32_t last_observed_demand = 0; // last frame's MEASURED overlap demand (post-count), drives shrink hysteresis
	// BV-10 E3: the latest real measurement (8.8 fixed point, 0 = none yet), and whether a
	// synchronous overlap sample of this resource generation has run.
	uint32_t measured_records_per_splat_q8 = 0;
	bool overlap_bootstrap_sampled = false;
	// BV-10 E4 telemetry. The peak of one resize is old + new (I-6); refusals count pre-flights that
	// kept the live sorter because the replacement would not have fit next to it.
	uint32_t capacity_high_water = 0;
	uint64_t resize_peak_bytes = 0;
	uint64_t resize_preflight_refusals = 0;
	bool resize_preflight_unverified_logged = false;
#ifdef TESTS_ENABLED
	// Test seam: a sorter build above this many elements fails as if create_sorter() could not allocate it (0 = off).
	uint32_t test_refuse_sorter_above_elements = 0;
	// Test seam: which new buffer of shrink_records() cannot be allocated (1: keys, 2: values; 0 = off).
	uint32_t test_refuse_shrink_buffer = 0;
	// How often a seam, and nothing else, made shrink_records() fail: at the sorter, the keys, the values.
	uint32_t test_shrink_refusals[3] = {};
#endif
	uint64_t allocated_sort_bytes() const;
	// #1727: smaller storage for the records at the same layout and tiles. The new sorter, keys and values are all there before the old
	// ones go; a failure keeps the old set whole and backs the next attempt off like a failed growth. The caller checks the room for both.
	bool shrink_records(uint32_t p_elements);
	uint32_t shrink_failure_count = 0;
	// The wait after a failure counts the frames that ask for an exchange, not the drawn ones: an empty view draws none.
	uint32_t shrink_requests = 0;
	uint32_t last_shrink_failure_request = 0;
	SortKeyConfig key_config;
	RID keys_buffer;
	RID values_buffer;
	RID tile_counts_buffers[2];
	uint32_t tile_counts_index = 0;
	bool tile_counts_ready[2] = { false, false };
	uint32_t tile_counts_bytes = 0;
	RID tile_ranges_buffer;
	RID prefix_total_buffer;
	RID indirect_dispatch_buffer;
	RID wg_sums_buffer;
	RID wg_offsets_buffer;
	RID large_splat_list_buffer; // #2011: TileRenderer::large_splat_list_bytes(tile_buffer_tiles)
	RID large_splat_indirect_buffer; // the block pass's workgroups
	BufferOwnership buffer_owner;
	uint32_t tile_buffer_tiles = 0;
	// PR-11a-3c3 (plan section 4): the bytes of the overlap keys/values as created, the bytes these buffers and the sorter
	// freed so far (RouteRetireScope around ensure_resources and release), and what is live now (keys, values, the grid's
	// count/range/prefix/indirect/workgroup buffers and the sorter's internals). The HLOD route's own ledger reads both.
	uint64_t keys_bytes_live = 0;
	uint64_t values_bytes_live = 0;
	uint64_t retired_bytes = 0;
	uint32_t retire_scope_depth = 0;
	uint64_t route_live_bytes() const;

	RID get_tile_counts_buffer() const {
		return tile_counts_buffers[tile_counts_index];
	}

	// Returns the OTHER slot of the ping-pong pair, which holds the previous
	// frame's per-tile count (post-EMIT cursor == per-tile overlap count).
	// Readers must tolerate an invalid/zeroed buffer on the very first frame
	// and when the array has been reallocated this frame.
	RID get_previous_tile_counts_buffer() const {
		return tile_counts_buffers[tile_counts_index ^ 1u];
	}

	void advance_tile_counts_buffer();
	void mark_tile_counts_dirty();
	bool ensure_tile_counts_ready(RenderingDevice *p_device);
	void prepare_next_tile_counts_buffer(RenderingDevice *p_device);
	void forget_tile_counts(RenderingDevice *p_device); // Both buffers read zero, as after an allocation.
};

struct TileUniformBuffers {
	explicit TileUniformBuffers(TileRenderer &p_owner) : owner(p_owner) {}

	void release(RenderingDevice *p_default_device);
	void reset_state();
	bool ensure_param_buffer(RenderingDevice *p_device);
	bool ensure_prefix_param_buffer(RenderingDevice *p_device, uint32_t p_size);
	RID get_default_state_uniform(RenderingDevice *p_device);

	TileRenderer &owner;
	RID param_uniform_buffer;
	BufferOwnership param_uniform_buffer_owner;
	RID prefix_param_uniform_buffer;
	BufferOwnership prefix_param_owner;
	RID default_state_uniform_buffer;
	RenderingDevice *default_state_uniform_owner = nullptr;
};

struct TileProjectionBuffers {
	explicit TileProjectionBuffers(TileRenderer &p_owner) : owner(p_owner) {}

	void release(RenderingDevice *p_default_device);
	void reset_state();
	void ensure_projection_buffer(uint32_t p_visible_count);

	TileRenderer &owner;
	RID projection_buffer;
	BufferOwnership projection_buffer_owner;
	uint32_t projection_buffer_size = 0;
	uint32_t shrink_candidate_frames = 0; // consecutive low-demand frames, for bounded shrink hysteresis
	uint64_t sorter_device_id = 0;
	bool sorter_available = true;
	bool sorter_missing_logged = false;
};

struct TileSHCacheBuffers {
	explicit TileSHCacheBuffers(TileRenderer &p_owner) : owner(p_owner) {}

	void release(RenderingDevice *p_default_device);
	void reset_state();
	bool ensure_color_cache(uint32_t p_total_gaussians);
	// Resets every entry to 0, the shader's "not cached" sentinel (tile_binning.glsl).
	bool clear_color_cache(RenderingDevice *p_default_device);
	// Clears only complete records in the intersection with the allocated cache. Call outside compute/draw lists.
	bool clear_color_cache_range(RenderingDevice *p_default_device, uint32_t p_first_record, uint32_t p_record_count);

	TileRenderer &owner;
	RID sh_color_cache;
	BufferOwnership sh_color_cache_owner;
	uint32_t sh_color_cache_size = 0;
	uint32_t shrink_candidate_frames = 0;
};

struct TileSubpixelHistoryBuffers {
	explicit TileSubpixelHistoryBuffers(TileRenderer &p_owner) : owner(p_owner) {}

	void release(RenderingDevice *p_default_device);
	void reset_state();
	bool ensure_history_buffer(uint32_t p_total_gaussians);
    // Content-following cache: call outside lists, before publishing the new atlas tenant.
    bool clear_history_range(RenderingDevice *p_default_device, uint32_t p_first_record, uint32_t p_record_count);

	TileRenderer &owner;
	RID subpixel_history_buffer;
	BufferOwnership subpixel_history_owner;
	uint32_t subpixel_history_size = 0;
};

struct TileSubpixelVisibilityBuffers {
	explicit TileSubpixelVisibilityBuffers(TileRenderer &p_owner) : owner(p_owner) {}

	void release(RenderingDevice *p_default_device);
	void reset_state();
	bool ensure_visibility_buffer(uint32_t p_visible_count);

	TileRenderer &owner;
	RID subpixel_visibility_buffer;
	BufferOwnership subpixel_visibility_owner;
	uint32_t subpixel_visibility_size = 0;
};

} // namespace GaussianSplatting

#endif // TILE_RENDER_RESOURCES_H
