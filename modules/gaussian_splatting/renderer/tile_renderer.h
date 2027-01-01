#ifndef TILE_RENDERER_H
#define TILE_RENDERER_H

#include "gs_region_override_buffer.h"
#include "core/math/projection.h"
#include "core/math/transform_3d.h"
#include "core/math/vector2i.h"
#include "core/object/ref_counted.h"
#include "core/string/ustring.h"
#include "core/templates/hash_map.h"
#include "core/templates/local_vector.h"
#include "core/templates/vector.h"
#include "servers/rendering/rendering_device.h"

#include "shader_compilation_types.h"

#include <cstdint>
#include <functional>
#include <memory>

#include "../core/gaussian_data.h"
#include "gpu_sorter.h"
#include "tile_render_types.h"
#include "tile_render_resources.h"
#include "tile_prefix_scan_utils.h"
#include "tile_order_contract.h"
#include "sort_order_contract.h"
#include "camera_cut_policy.h"

class GPUPerformanceMonitor;
class IGPUSorter;
struct TileRenderParamsGPU;
class ShaderCompilationManager;
class RenderDeviceManager;

class TileRenderer : public RefCounted {
    GDCLASS(TileRenderer, RefCounted);

public:
    static constexpr int DEFAULT_TILE_SIZE = 16;  // Default tile size for performance; reduce if overflow artifacts appear
    static constexpr int MAX_SPLATS_PER_TILE = 1024;  // Shared cache window; tiles can rasterize beyond this via global-buffer fallback
    static constexpr uint32_t BINNING_GROUP_SIZE = 256;
    // #2011: a splat whose tile box has more tiles than this goes to the block pass, in blocks of this many tiles squared.
    // The entries are reserved with the tile buffers (large_splat_entries), the blocks take no memory; a splat that finds no room
    // is walked by COUNT and EMIT.
    // At 64 or 128 tiles the splats just above the limit cost an ordinary scene more than the block pass saves there.
    static constexpr uint32_t LARGE_SPLAT_TILES = 256;
    static constexpr uint32_t LARGE_SPLAT_BLOCK_TILES = 8;
    static constexpr uint32_t LARGE_SPLAT_ENTRIES = 4096;
    static constexpr uint32_t LARGE_SPLAT_BLOCKS = 262144;
    static_assert(LARGE_SPLAT_BLOCKS < (1u << GaussianSplatting::TILE_LARGE_SPLAT_BLOCK_BITS) &&
            LARGE_SPLAT_ENTRIES < (1u << (32u - GaussianSplatting::TILE_LARGE_SPLAT_BLOCK_BITS)), "TileLargeSplatHeaderGPU::used would run over");
    static constexpr uint32_t LARGE_SPLAT_INDIRECT_BYTES = 3u * uint32_t(sizeof(uint32_t));
    // The list of a grid of this many tiles. No tile box is larger than its grid, so a grid within the limit never lists a splat
    // and holds the header alone. Creation, COUNT's reset, the live bytes and the price of a view in advance all ask here.
    static constexpr uint32_t large_splat_entries(uint64_t p_tiles) { return p_tiles > LARGE_SPLAT_TILES ? LARGE_SPLAT_ENTRIES : 0u; }
    static constexpr uint32_t large_splat_list_bytes(uint64_t p_tiles) {
        return uint32_t(sizeof(GaussianSplatting::TileLargeSplatHeaderGPU)) + large_splat_entries(p_tiles) * GaussianSplatting::TILE_LARGE_SPLAT_ENTRY_BYTES;
    }
    static constexpr uint32_t large_splat_bytes(uint64_t p_tiles) { return large_splat_list_bytes(p_tiles) + LARGE_SPLAT_INDIRECT_BYTES; }
    static constexpr int DENSITY_BUCKET_COUNT = 5;
    static constexpr uint32_t DEBUG_SPLAT_AUDIT_MAX_SAMPLES = 64;
    static constexpr uint32_t MAX_OMNI_LIGHTS = 8;
    static constexpr uint32_t MAX_SPOT_LIGHTS = 8;

    using AdaptiveSettings = GaussianSplatting::TileAdaptiveSettings;
    using DebugCounterSnapshot = GaussianSplatting::TileDebugCounterSnapshot;
    using OverflowStatsSnapshot = GaussianSplatting::TileOverflowStatsSnapshot;
    using SplatAuditSnapshot = GaussianSplatting::TileSplatAuditSnapshot;
    using DensityMetrics = GaussianSplatting::TileDensityMetrics;
    using RenderStats = GaussianSplatting::TileRenderStats;
    using RenderParams = GaussianSplatting::TileRenderParams;
    using TimestampRange = GaussianSplatting::TileTimestampRange;
    using ResolveDebugMode = GaussianSplatting::TileResolveDebugMode;
    using TileTimingState = GaussianSplatting::TileTimingState;
    using TilePerformanceMetrics = GaussianSplatting::TilePerformanceMetrics;
    using TileDiagnosticsState = GaussianSplatting::TileDiagnosticsState;
    using TileConfigState = GaussianSplatting::TileConfigState;
    using TileGridState = GaussianSplatting::TileGridState;
    using TileRenderSettings = GaussianSplatting::TileRenderSettings;
    using TileFrameState = GaussianSplatting::TileFrameState;
    using BufferOwnership = GaussianSplatting::BufferOwnership;
    using TileRenderTargets = GaussianSplatting::TileRenderTargets;
    using TileDeviceContext = GaussianSplatting::TileDeviceContext;
    using TileShaderResources = GaussianSplatting::TileShaderResources;
    using TileGlobalSortResources = GaussianSplatting::TileGlobalSortResources;
    using TileUniformBuffers = GaussianSplatting::TileUniformBuffers;
    using TileProjectionBuffers = GaussianSplatting::TileProjectionBuffers;
    using TileSHCacheBuffers = GaussianSplatting::TileSHCacheBuffers;
    using TileSubpixelHistoryBuffers = GaussianSplatting::TileSubpixelHistoryBuffers;
    using TileSubpixelVisibilityBuffers = GaussianSplatting::TileSubpixelVisibilityBuffers;
    using TileResourceController = GaussianSplatting::TileResourceController;
    using ShaderVariant = TileShaderCompilation::ShaderVariant;

    struct AdaptiveOverlapBudgetRuntimeState {
        uint32_t suggested_budget_records = 0u;
        uint32_t low_utilization_frames = 0u;
        uint32_t recent_raw_usage_records[16] = {};
        uint32_t recent_raw_usage_count = 0u;
        uint32_t recent_raw_usage_write_index = 0u;
        uint32_t recent_raw_usage_peak = 0u;
    };

    static constexpr ResolveDebugMode RESOLVE_DEBUG_NONE = GaussianSplatting::RESOLVE_DEBUG_NONE;
    static constexpr ResolveDebugMode RESOLVE_DEBUG_INPUT = GaussianSplatting::RESOLVE_DEBUG_INPUT;
    static constexpr ResolveDebugMode RESOLVE_DEBUG_OUTPUT = GaussianSplatting::RESOLVE_DEBUG_OUTPUT;

    TileRenderer();
    ~TileRenderer();

    Error initialize(RenderingDevice *p_rendering_device, const Vector2i &p_initial_viewport = Vector2i(), int p_tile_size = -1,
            RD::DataFormat p_format = RD::DATA_FORMAT_MAX, RenderingDevice *p_submission_device = nullptr,
            const Size2i &p_init_target_size = Size2i(), RD::DataFormat p_init_color_format = RD::DATA_FORMAT_MAX);
    void cleanup();

    RID render(RenderingDevice *p_rendering_device, const RenderParams &p_params);
    Error resize(const Vector2i &p_size, RD::DataFormat p_format = RD::DATA_FORMAT_MAX);
    Error resize(uint32_t width, uint32_t height, RD::DataFormat p_format = RD::DATA_FORMAT_MAX) {
        return resize(Vector2i(width, height), p_format);
    }

    void set_output_format(RD::DataFormat p_format);
    RD::DataFormat get_output_format() const { return config_state.output_format; }
    // #643: whether a requested output color format can back a compute STORAGE image.
    // sRGB / BGRA color formats cannot; those render via the fragment raster path, so
    // their output texture must be created WITHOUT TEXTURE_USAGE_STORAGE_BIT.
    static bool output_format_supports_storage(RD::DataFormat p_format);
    void set_output_invalidation_callback(std::function<void()> p_callback);
    void clear_output_invalidation_callback();

    RID get_output_texture() const;
    RID get_depth_texture() const;
    RID get_normal_depth_texture() const { return render_targets.normal_texture; }
    RenderingDevice *get_output_texture_owner() const;
    RenderingDevice *get_depth_texture_owner() const;
    bool has_depth_output() const { return render_targets.depth_texture.is_valid(); }
    bool is_depth_copy_compatible() const { return render_targets.depth_texture_copy_compatible; }
    RID get_debug_counter_buffer() const { return debug_stats.debug_counter_buffer; }
    DebugCounterSnapshot get_debug_counters() const;
    OverflowStatsSnapshot get_overflow_stats() const;
    uint64_t get_overflow_stats_frame_serial() const { return debug_stats.cached_overflow_frame_serial; }
    uint64_t get_overlap_sync_cut_count() const { return overlap_sync_cut_count; }
    uint64_t get_overlap_sync_cut_last_frame() const { return overlap_sync_cut_last_frame; }
    double get_overlap_sync_cut_readback_cpu_wall_ms() const { return overlap_sync_cut_readback_cpu_wall_ms; }
    Transform3D get_overlap_sync_cut_transform() const { return overlap_sync_cut_transform; }
    SplatAuditSnapshot get_splat_audit_snapshot() const;

    // Note: tile_raster_pipeline is created lazily during first render (needs framebuffer format)
    // So we only check compute pipelines here. The raster shader must be valid though.
    bool is_initialized() const { return device_context.resource_rd != nullptr; }
    // Honest device-level VRAM accounting: the RenderingDevice this renderer allocates against.
    // Used by performance monitors to report real get_memory_usage() totals (the streaming
    // regulator's vram_current_usage_mb only accounts for the streaming atlas, not sort/projection buffers).
    RenderingDevice *get_active_device() const { return device_context.resource_rd; }
    // Render-thread content rewrite hook for SH colour AND subpixel history; before binning, outside lists.
    void invalidate_sh_color_cache_range(uint32_t p_first_record, uint32_t p_record_count);
    RID get_tile_binning_pipeline() const { return shader_resources.tile_binning_pipeline; }
    RID get_tile_raster_pipeline() const { return shader_resources.tile_raster_pipeline; }
    uint64_t get_shader_defines_hash() const { return shader_resources.shader_defines_hash; }

    // Physical texture-allocation deltas, retained conservatively through deferred release.
    bool get_hlod_texture_byte_upper_bound(uint64_t &r_bytes) const;
    RD::DataFormat get_hlod_grid_format() const { return config_state.desired_output_format; }
    uint64_t get_hlod_grid_texture_bytes(RenderingDevice *p_device, const Vector2i &p_size) const;
    // PR-11a-3c3 (plan section 4): what the HLOD route's own ledger (RouteOwnedLedger) reads from the tile renderer. The
    // grid and overlap buffers live now and freed so far; the texture ledger's bytes of textures found freed; the frame
    // scratch freed so far by prepare_hlod_scratch() (cumulative counters, RouteRetireScope).
    uint64_t get_hlod_route_buffer_bytes() const;
    uint64_t get_hlod_route_buffer_retired_bytes() const;
    uint64_t get_hlod_texture_freed_bytes() const { return hlod_texture_freed_bytes; }
    // Live bytes as of the last reconcile (get_hlod_texture_byte_upper_bound), without reconciling again (review P-m2).
    uint64_t get_hlod_texture_live_bytes_unreconciled() const { return hlod_texture_ledger_valid ? hlod_texture_bytes : 0u; }
    uint64_t get_hlod_scratch_retired_bytes() const { return hlod_scratch_retired_bytes; }
    // The frame scratch held now (device ledger attribution, BV-11).
    uint64_t get_hlod_scratch_live_bytes() const {
        return uint64_t(projection_buffers.projection_buffer_size) + subpixel_history_buffers.subpixel_history_size +
                subpixel_visibility_buffers.subpixel_visibility_size + sh_cache_buffers.sh_color_cache_size;
    }
    // A previous world's larger projection may prevent a lower G. Allocate the
    // replacement beside it and retain the old RID on any failure.
    bool shrink_hlod_projection(uint32_t p_capacity, uint64_t p_headroom);
    // Only after a refused standalone replacement. No allocation or credit
    // until the normal admission observes the old buffer actually retired.
    bool retire_blocking_hlod_projection(const RenderParams &p_params, uint64_t p_live, uint64_t p_limit);
    // The projection buffer's part of it. A grid resize keeps it (_ensure_resources).
    uint64_t get_hlod_projection_live_bytes() const {
        return projection_buffers.projection_buffer.is_valid() ? uint64_t(projection_buffers.projection_buffer_size) : 0u;
    }
    uint64_t get_region_override_neutral_bytes() const { return neutral_region_overrides.bytes(); }
    uint32_t get_allocated_overlap_capacity() const { return _get_effective_overlap_capacity(); }
    // Reports only refusal of a valid scratch plan specifically for insufficient headroom.
    bool prepare_hlod_scratch(const RenderParams &p_params, uint64_t p_headroom, uint64_t *r_denied_bytes = nullptr);
    // What prepare_hlod_scratch(p_params, ..) would charge against its headroom right now (0 when the scratch is already
    // allocated for these params; UINT64_MAX when the params can never be admitted). Same plan as the admission itself,
    // so the HLOD route can reserve the outstanding scratch before any optional growth spends the headroom.
    uint64_t get_hlod_scratch_outstanding_bytes(const RenderParams &p_params);
    // Upper bound of what prepare_hlod_scratch() can charge against its headroom for a cut capacity of `p_visible`
    // splats and an atlas of R records: r_fixed_bytes + R * r_bytes_per_record (every buffer a full new allocation,
    // unpacked projection, SH colour cache with its growth slack). A streamed page budget reserves it.
    static void get_hlod_scratch_reservation(uint32_t p_visible, uint64_t &r_fixed_bytes, uint64_t &r_bytes_per_record);
    // Review P-H1 (PR #1677 round 1): the part of get_hlod_scratch_reservation()'s r_fixed_bytes this renderer would newly
    // allocate. A fixed buffer already held live at the size it needs is in the route's measurement (HLOD_SCRATCH) and is not
    // allocated again, so a page budget that also reserved it counted it twice. A buffer that grows is a full new allocation
    // next to the old one (which retires and stays measured): it keeps its full size here. `p_may_pack` says the next frame may
    // ask for the packed projection layout (hlod_scratch_packs at the smallest pool); that change reallocates the buffer (#1716).
    // A refinement hands the existing history on to its successor, reserving any further growth per record.
    uint64_t get_hlod_scratch_fixed_growth_bytes(uint32_t p_visible, bool p_may_pack, bool p_reuse_history = false) const;
    // Whether a frame of `p_records` atlas records draws with the packed projection layout (16-bit indices). The one rule: the
    // frame's scratch is planned with it (_plan_hlod_scratch) and a page budget reserves for it.
    static bool hlod_scratch_packs(bool p_requested, uint64_t p_records) { return p_requested && p_records <= UINT16_MAX; }
    // Why the last render() refused an HLOD-relative frame (empty when it did not refuse one).
    const String &get_last_hlod_refusal() const { return last_hlod_refusal; }
    // Streamed and V4 paged HLOD worlds never run a canonical frame after startup, so nothing else resizes the tile grid for them.
    // Creates the output targets for `p_viewport` and the global overlap storage for `p_overlap_records` without
    // drawing, so prepare_hlod_scratch()'s "warm on the canonical path" preconditions (and the texture ledger) hold
    // for the view about to be drawn. Idempotent; a resize reallocates exactly as a render would.
    Error provision_hlod_route(const Vector2i &p_viewport, RD::DataFormat p_format, uint32_t p_overlap_records);
    // Puts the renderer in the route's sort mode (global sort), as every render() and provision_hlod_route() do. The HLOD
    // route calls it at the start of every view's safe point, before it prices or allocates anything: since PR-11a-3b-1
    // no canonical frame precedes the route, and a tile grid from initialize() plus an overlap storage the route grew
    // itself made the grid provisioner KEEP them without ever calling provision_hlod_route(), so prepare_hlod_scratch()
    // refused every frame on the mode flag alone (GS-COMBINED-1 variant A).
    void enter_hlod_route_sort_mode() { render_settings.global_sort_enabled = true; }
    // Size of the tile grid's viewport (what the last resize/render provisioned); (0,0) before the first one, and (0,0)
    // while the grid's required targets and buffers are not all allocated (#1619): a refused _ensure_resources() keeps the
    // new size but releases the resources, so reporting that size let the HLOD route keep a grid it could not draw with
    // and refuse every later frame without allocating again. Not provisioned, the route resizes, so it retries each frame.
    Vector2i get_provisioned_viewport() const { return _has_required_grid_resources() ? grid_state.allocated_size : Vector2i(); }
    // PR-11a-3c4 (C-B3): releases the grid's targets and buffers as a refused allocation does (#1619), so the provisioner
    // sees (0,0) and the next view resizes the grid to its own size. The HLOD route calls it when a re-pricing of its own
    // bytes over G fails: a grid a refused larger view left standing must not keep every later view over G.
    void release_hlod_route_grid(bool p_keep_projection);
    // What provision_hlod_route(.., p_overlap_records) really allocates for the overlap storage: the records are capped at
    // the configured max_overlap_records (ensure_resources does the same), and each costs the sort keys (1 or 2 words,
    // 2 with 64-bit keys) plus the values word, twice (the sorter's alternate buffers): 24 B with 64-bit keys.
    uint32_t clamp_hlod_overlap_records(uint32_t p_records) const;
    uint64_t get_hlod_overlap_bytes_per_record() const;
    // Lane G (audit A1-2): what an overlap storage of p_records allocates, all of its sort (keys, values, radix temporaries,
    // histograms, bins) at the configuration that sorts it. Both growths charge it against their headroom as a full new
    // allocation (the old buffers stay charged until retired); the route's class F prices R_F with it.
    uint64_t get_hlod_overlap_storage_bytes(uint32_t p_records) const;
    // The key width the overlap sort uses (32 or 64), for pricing the storage before it exists.
    uint32_t get_hlod_overlap_sort_key_bits() const;
    // The workgroup size the overlap sort runs at on this renderer's device (RadixSort::device_workgroup_size; a device
    // that fits none of them, or no device yet, prices at the narrowest size the selection falls back to). Lane G (Codex
    // review of #1686): the histograms grow as the size shrinks, so the configured preference under-prices a reduced size.
    uint32_t get_hlod_overlap_sort_workgroup_size() const;
    static uint32_t hlod_overlap_sort_workgroup_size_on(RenderingDevice *p_rd);
    // Upper bound of the texture bytes a resize to `p_viewport` leaves charged to the ledger: the live bytes scaled by
    // the pixel ratio (never below the live bytes), so a refusal can be decided before anything is reallocated.
    uint64_t estimate_hlod_texture_bytes_for_viewport(const Vector2i &p_viewport) const;
    // Safe point (before the frame's passes, after the previous frame's readback): grows the overlap storage when the
    // previous frames measured more overlap records than it holds, if the growth fits `p_headroom` bytes. The relative
    // HLOD frames never grow it themselves. Returns true only when the storage now holds the demand; a refused or failed
    // growth keeps the overflow pending (Codex F3).
    bool grow_hlod_overlap_storage(uint64_t p_headroom);
    // #1709: the same measured-overflow request without growing (0: none pending, or the storage already holds it), and its
    // settlement once the route's single growth of the frame ran. The route grows the storage once per frame, to the largest
    // of this request and its own demands.
    uint32_t get_hlod_overlap_overflow_request() const;
    void settle_hlod_overlap_overflow();
    // #1727: the records the last counted frame wanted, 0 unless it was drawn at `p_since_serial` or later.
    uint32_t get_hlod_overlap_measured_records(uint64_t p_since_serial) const;
    bool has_hlod_overlap_measurement(uint64_t p_since_serial) const; // Such a frame was counted, be it with 0 records. A view with nothing to draw is not counted.
    uint64_t get_frame_serial() const { return frame_state.current_frame_serial; }
    // A generation token only. The RID and its lifetime stay with the tile sorter.
    uint64_t get_hlod_overlap_keys_id() const;
    uint64_t get_hlod_overlap_live_storage_bytes() const;
    void expire_overlap_readback(uint64_t p_serial);
    uint64_t get_hlod_pending_overlap_serial() const { return async_readback.overflow_state.requested_frame_serial; }
    uint64_t get_hlod_async_overlap_serial() const { return async_readback.overflow_state.async_frame_serial; }
    uint32_t get_hlod_async_overlap_records() const { return async_readback.overflow_state.async_records; }
    uint32_t get_hlod_overlap_shrink_failures() const { return global_sort_resources.shrink_failure_count; } // Since the last success.
    // Exchanges the record storage for a smaller one, new before old (TileGlobalSortResources::shrink_records).
    bool shrink_hlod_overlap_storage(uint32_t p_records) { return global_sort_resources.shrink_records(p_records); }
    // What ensure_hlod_overlap_capacity did. Only GREW changed the storage to hold the request.
    enum class HlodOverlapGrowth : uint8_t {
        HELD, // A usable storage already holds the request: nothing was allocated.
        GREW, // The storage now holds at least the exact request (with the slack when that was built too).
        REFUSED_HEADROOM, // The exact request does not fit the headroom: nothing was attempted.
        ALLOCATION_FAILED, // Attempted and refused (pre-flight, sorter build, buffers or grow backoff): the old storage stays.
    };
    // Same safe point (PR1b): grows the overlap storage to `p_records` (clamped like the seed) when it holds fewer, if the
    // full new allocation fits `p_headroom` (get_hlod_overlap_storage_bytes, as grow_hlod_overlap_storage charges). `p_padded_records` is
    // the optional slack: built when it fits the headroom and the device, else the same attempt builds the exact size. The
    // HLOD route uses it so the node instances' record reserve is held next to the world's, instead of being taken out of a
    // storage that only grows on a measured overflow (a world cut pinned coarse by the reserve never overflows).
    HlodOverlapGrowth ensure_hlod_overlap_capacity(uint32_t p_records, uint32_t p_padded_records, uint64_t p_headroom);
    int get_tile_size() const { return config_state.tile_size; }
    Vector2i get_tile_grid_size() const { return Vector2i(grid_state.tiles_x, grid_state.tiles_y); }
    int get_tile_splat_capacity() const { return config_state.effective_splat_capacity; }

    void set_performance_monitor(GPUPerformanceMonitor *p_monitor) { device_context.performance_monitor = p_monitor; }
    void set_contract_main_device(RenderingDevice *p_main_device) { resource_controller.set_contract_main_device(p_main_device); }
    void set_device_manager(RenderDeviceManager *p_device_manager);
    void track_output_resources(const RID &p_color_output, RenderingDevice *p_color_device,
            const RID &p_depth_output, RenderingDevice *p_depth_device);
    void clear_output_resource_tracking();
    struct RenderResult {
        RID output_texture;
        RID depth_texture;
        RenderingDevice *output_owner = nullptr;
        RenderingDevice *depth_owner = nullptr;
        bool success = false;
        bool has_depth = false;
        bool depth_copy_compatible = false;
    };

    RenderResult render_with_contract(RenderingDevice *p_device, const RenderParams &p_params);
    void set_gpu_timestamp_capture_enabled(bool p_enabled) { gpu_timestamp_capture_enabled = p_enabled; }
    bool is_gpu_timestamp_capture_enabled() const { return gpu_timestamp_capture_enabled; }
    void set_frame_serial(uint64_t p_frame_serial) { frame_state.current_frame_serial = p_frame_serial; }
    void set_resolve_debug_mode(ResolveDebugMode p_mode) { render_settings.resolve_debug_mode = p_mode; }
    ResolveDebugMode get_resolve_debug_mode() const { return render_settings.resolve_debug_mode; }
    void set_resolve_debug_visualize_tiles(bool p_enabled);
    bool is_resolve_debug_visualize_tiles_enabled() const { return diagnostics.resolve_debug_visualize_tiles; }
    void set_resolve_use_texel_fetch(bool p_enabled);
    bool is_resolve_use_texel_fetch_enabled() const { return diagnostics.resolve_use_texel_fetch_sampling; }
    void set_debug_binning_counters_enabled(bool p_enabled);
    bool is_debug_binning_counters_enabled() const { return diagnostics.debug_binning_counters_enabled; }
    void set_perf_capture_raster_shader_counters_enabled(bool p_enabled);
    bool is_perf_capture_raster_shader_counters_enabled() const { return diagnostics.perf_capture_raster_shader_counters_enabled; }

    void set_adaptive_settings(const AdaptiveSettings &p_settings);
    AdaptiveSettings get_adaptive_settings() const { return adaptive_controller.get_settings(); }
    AdaptiveOverlapBudgetRuntimeState &access_adaptive_overlap_budget_runtime_state();
    const AdaptiveOverlapBudgetRuntimeState *get_adaptive_overlap_budget_runtime_state_ptr() const;
    void clear_adaptive_overlap_budget_runtime_state();

    float get_tile_assignment_time() const { return perf_metrics.tile_assignment_ms; }
    float get_rasterization_time() const { return perf_metrics.rasterization_ms; }
	uint64_t get_sort_sync_fallback_count() const { return perf_metrics.sort_sync_fallback_count; }
	// Persistent count of frames the global-composite path rasterized UNSORTED, i.e.
	// presented INCORRECT alpha compositing. Since the #586 reject only the transient
	// reasons can raise it (see TilePerformanceMetrics::unsorted_composite_frames).
	uint64_t get_unsorted_composite_frames() const { return perf_metrics.unsorted_composite_frames; }
	// Last GaussianSplatting::UnsortedCompositeReason observed (0 == NONE).
	uint8_t get_unsorted_composite_last_reason() const { return perf_metrics.unsorted_composite_last_reason; }
	// #586 FIX: persistent count of frames the global-composite path REFUSED to publish
	// (render() returned an invalid RID) rather than composite translucent splats unsorted.
	uint64_t get_global_composite_rejected_frames() const { return perf_metrics.global_composite_rejected_frames; }
	// GaussianSplatting::UnsortedCompositeReason of the most recent rejected frame (0 == NONE).
	uint8_t get_global_composite_last_reject_reason() const { return perf_metrics.global_composite_last_reject_reason; }
	// #586 PR 2: consecutive tile-sorter creation failures in the current episode (0 == a
	// sorter exists or none was ever attempted), and how many episodes ended with a
	// sorted frame actually PUBLISHED by the renderer's own retry. Together with
	// global_composite_rejected_frames these say whether the renderer is rejecting,
	// retrying, or recovered.
	uint32_t get_global_sort_sorter_init_failure_count() const { return global_sort_resources.sorter_init_failure_count; }
	uint64_t get_global_sort_sorter_recoveries() const { return global_sort_resources.sorter_recoveries; }
	// #586 PR 3: consecutive failed attempts of a pending GROW (the working sorter keeps
	// rendering at its capacity meanwhile), and how many grow episodes ended with the grow
	// succeeding.
	uint32_t get_global_sort_sorter_grow_failure_count() const { return global_sort_resources.sorter_grow_failure_count; }
	uint64_t get_global_sort_sorter_grow_recoveries() const { return global_sort_resources.sorter_grow_recoveries; }
	uint32_t get_raster_pipeline_reformat_count() const { return perf_metrics.raster_pipeline_reformats; }
	float get_last_gpu_frame_time_ms() const { return timing_state.last_frame_gpu_ms; }
	bool is_last_gpu_frame_time_valid() const { return timing_state.frame_gpu_timing_valid; }
	float get_last_gpu_overlap_count_time_ms() const { return timing_state.last_overlap_count_gpu_ms; }
	bool is_last_gpu_overlap_count_time_valid() const { return timing_state.overlap_count_gpu_timing_valid; }
	float get_last_gpu_binning_time_ms() const { return timing_state.last_binning_gpu_ms; }
	// BV-04b binning validity: "binning" is the tile_binning EMIT pass, the same timestamp range as
	// overlap emit, so it is valid exactly when the emit time is.
	bool is_last_gpu_binning_time_valid() const { return timing_state.overlap_emit_gpu_timing_valid; }
	// BV-04b: records per splat per HLOD level of the last sampled HLOD-route frame.
	const GaussianSplatting::HlodLevelRecordSample &get_hlod_level_record_sample() const { return diagnostics.hlod_level_records; }
	// BV-04b: per-pass GPU times for every pass of the frame, with measurement frame serials and the
	// newest same-frame breakdown (see GpuPassTiming::PassTimingSnapshot).
	const GaussianSplatting::GpuPassTiming::PassTimingSnapshot &get_gpu_pass_timing_snapshot() const { return timing_state.pass_timing.get_snapshot(); }
	float get_last_gpu_overlap_emit_time_ms() const { return timing_state.last_overlap_emit_gpu_ms; }
	bool is_last_gpu_overlap_emit_time_valid() const { return timing_state.overlap_emit_gpu_timing_valid; }
	float get_last_gpu_overlap_sort_time_ms() const { return timing_state.last_overlap_sort_gpu_ms; }
	bool is_last_gpu_overlap_sort_time_valid() const { return timing_state.overlap_sort_gpu_timing_valid; }
	float get_last_overlap_sort_cpu_dispatch_time_ms() const { return timing_state.last_overlap_sort_cpu_dispatch_ms; }
	bool is_last_overlap_sort_cpu_dispatch_time_valid() const { return timing_state.overlap_sort_cpu_dispatch_valid; }
	float get_last_gpu_raster_time_ms() const { return timing_state.last_raster_gpu_ms; }
	bool is_last_gpu_raster_time_valid() const { return timing_state.raster_gpu_timing_valid; }
	float get_last_gpu_prefix_time_ms() const { return timing_state.last_prefix_gpu_ms; }
	bool is_last_gpu_prefix_time_valid() const { return timing_state.prefix_gpu_timing_valid; }
	float get_last_prefix_cpu_sync_fallback_time_ms() const { return timing_state.last_prefix_cpu_sync_fallback_ms; }
	bool is_last_prefix_cpu_sync_fallback_time_valid() const { return timing_state.prefix_cpu_sync_fallback_valid; }
	float get_last_gpu_resolve_time_ms() const { return timing_state.last_resolve_gpu_ms; }
	bool is_last_gpu_resolve_time_valid() const { return timing_state.resolve_gpu_timing_valid; }
	float get_last_setup_cpu_ms() const { return timing_state.last_setup_cpu_ms; }
    uint64_t get_gpu_timing_frame_serial() const { return timing_state.gpu_timing_frame_serial; }
    uint64_t get_gpu_timing_frames_behind() const { return timing_state.gpu_timing_frames_behind; }
    void resolve_gpu_timestamps_async();
    uint32_t get_tile_count() const { return grid_state.total_tiles; }

    RenderStats get_last_render_stats() const { return diagnostics.last_render_stats; }
    const Vector<uint32_t> &get_tile_density_snapshot() const { return diagnostics.tile_density_snapshot; }
    SortingMetrics get_sorter_metrics() const;
    // True once the opt-in 32-bit sort-key path survived config resolution and engaged.
    bool is_sort_key_32bit_engaged() const { return diagnostics.sort_key_32bit_engaged; }
    // C4b (G4): count of CPU read-intervals in which the tile-binning EMIT pass dropped at least
    // one overlap record. Fed by the always-on STICKY overflow_drop_signal readback; reliably
    // non-zero whenever drops happen (not a per-frame count).
    uint32_t get_overflow_drop_events() const { return diagnostics.overflow_drop_events; }
    // #1137: read-intervals in which the per-tile raster cap truncated at least one tile, and
    // the production per-frame drop counters of the most recently sampled frame (all channels).
    uint32_t get_raster_tile_cap_drop_events() const { return diagnostics.raster_tile_cap_drop_events; }
    uint32_t get_sampled_dropped_records() const { return diagnostics.sampled_dropped_records; }
    uint32_t get_sampled_raster_truncated_tiles() const { return diagnostics.sampled_raster_truncated_tiles; }
    uint64_t get_sampled_drop_frame_serial() const { return diagnostics.sampled_drop_frame_serial; }
    uint32_t get_raster_tile_cap() const { return _get_effective_raster_tile_cap(); }
    // #1393: cumulative production drop telemetry (TileDiagnosticsState documents each field).
    uint64_t get_drop_signal_samples() const { return diagnostics.drop_signal_samples; }
    uint32_t get_binning_drop_events() const { return diagnostics.binning_drop_events; }
    uint32_t get_binning_tile_range_drop_events() const { return diagnostics.binning_tile_range_drop_events; }
    uint32_t get_binning_budget_drop_events() const { return diagnostics.binning_budget_drop_events; }
    uint64_t get_sampled_dropped_records_total() const { return diagnostics.sampled_dropped_records_total; }
    uint64_t get_sampled_overlap_records_total() const { return diagnostics.sampled_overlap_records_total; }
    uint64_t get_sampled_overlap_splats_total() const { return diagnostics.sampled_overlap_splats_total; }
    // #1457/#1461: sampled frames that lost records, the latest of them, and the render-stats
    // export of both (TileDiagnosticsState documents each field).
    uint64_t get_drop_frame_samples() const { return diagnostics.drop_frame_samples; }
    const GaussianSplatting::TileDropFrameSample &get_last_drop_frame() const { return diagnostics.last_drop_frame; }
    void append_drop_frame_telemetry(Dictionary &r_stats) const { diagnostics.append_drop_frame_telemetry(r_stats); }

    void set_debug_log_resolve(bool p_enabled);
    bool get_debug_log_resolve() const { return diagnostics.debug_log_resolve; }

    // Performance monitor getters for statistics
    int get_visible_splat_count() const { return debug_stats.cached_debug_counters.success_count; }
    int get_total_processed() const { return debug_stats.cached_debug_counters.total_processed; }
    int get_projection_success_count() const { return debug_stats.cached_debug_counters.success_count; }
    float get_projection_success_rate_pct() const;
    int get_clip_bounds_reject_count() const { return debug_stats.cached_debug_counters.clip_bounds_reject; }
    int get_radius_reject_count() const { return debug_stats.cached_debug_counters.radius_reject; }
    int get_viewport_bounds_reject_count() const { return debug_stats.cached_debug_counters.viewport_bounds_reject; }
    int get_extreme_aspect_count() const { return debug_stats.cached_debug_counters.extreme_conic_count; }
    int get_index_mismatch_count() const { return debug_stats.cached_debug_counters.index_mismatch_count; }
    int get_sh_cache_hits() const { return debug_stats.cached_debug_counters.sh_cache_hits; }
    int get_sh_cache_updates() const { return debug_stats.cached_debug_counters.sh_cache_updates; }
    float get_sh_cache_hit_rate_pct() const;
    int get_overflow_tile_count() const { return debug_stats.cached_overflow_stats.overflow_tile_count; }
    int get_clamped_records() const { return debug_stats.cached_overflow_stats.overflow_splats_clamped; }
    int get_aggregated_count() const { return debug_stats.cached_overflow_stats.overflow_splats_aggregated; }
    // #1544: last sampled cumulative counters of the total-order pass (frame serial 0 = never sampled),
    // and the sorted frames whose sorter never ran that pass.
    GaussianSplatting::TileOrderStatsGPU get_tile_order_stats_sample(uint64_t *r_frame_serial = nullptr) const {
        if (r_frame_serial) {
            *r_frame_serial = debug_stats.cached_tile_order_frame_serial;
        }
        return debug_stats.cached_tile_order_stats;
    }
    uint64_t get_tile_order_pass_missing_frames() const { return debug_stats.tile_order_pass_missing_frames; }
    // #1544 (A2b-1): stability report of the overlap sorts that ran (sort order contract).
    const GaussianSplatting::SortStageReport &get_overlap_sort_report() const { return debug_stats.overlap_sort_report; }

#ifdef TESTS_ENABLED
    // Exercise the real cache range hook and the next same-frame GPU consumer.
    RID _test_subpixel_history(uint32_t p_records) {
        subpixel_history_buffers.ensure_history_buffer(p_records);
        return subpixel_history_buffers.subpixel_history_buffer;
    }
    // The production RenderParams -> UBO packing, without dispatching a frame.
    TileRenderParamsGPU _test_build_params(const RenderParams &p_params, RenderingDevice *p_device) {
        return params_builder.build_params(p_params, 0u, 1u, p_device);
    }
    // GS-GAME-1 C1 (ADR §7 C1): the amortized SH colour cache the EMIT pass reads and writes, one R11G11B10 word
    // per atlas record, and what the last uploaded binning parameters told that pass (sh_config).
    RID _test_sh_color_cache() const { return sh_cache_buffers.sh_color_cache; }
    RID _test_projection_buffer() const { return projection_buffers.projection_buffer; }
    uint32_t _test_sh_color_cache_size() const { return sh_cache_buffers.sh_color_cache_size; }
    struct TestSHFrame {
        bool valid = false;
        uint64_t serial = 0;
        uint32_t bands = 0;
        uint32_t divisor = 0;
        uint32_t phase = 0;
        bool force = false;
    };
    TestSHFrame test_sh_frame;
    // The band-change refresh of build_params, on request: every entry back to the "not cached" sentinel and the
    // next EMIT pass evaluates SH for every Gaussian it reaches. False when amortization is off or the clear fails.
    bool _test_refresh_sh_cache();
    bool test_address_identity_enabled = false;
    uint32_t test_game_shader_variant = 0;
    uint32_t test_tile_order_shader_variant = 0; // #1544 GSTileOrderTestControl::shader_variant()
    // #1544: synchronous read of the cumulative total-order counters (tests only).
    bool test_read_tile_order_stats(GaussianSplatting::TileOrderStatsGPU &r_stats) const;
    bool test_tile_order_stats_buffer_valid() const { return debug_stats.tile_order_stats_buffer.is_valid(); }
    bool _test_uses_address_identity() const { return shader_resources.tile_binning_pipeline.is_valid() && test_address_identity_enabled; }
    // Test-only accessors. Replaced the `#define private public` macro that
    // test_tile_async_readback_freshness.cpp and
    // test_tile_prefix_scan_renderer_limit.cpp used to reach this state
    // directly — the macro leaks into transitively-included core templates and
    // triggers GCC ODR errors on Linux CI. The returned type
    // names are private nested types of TileRenderer; callers use `auto &` to
    // bind without naming the inaccessible identifier.
    auto &_test_async_readback() { return async_readback; }
    static auto _test_overflow_state() { return TileAsyncReadback::AsyncOverflowState(); }
    RID _test_projection_buffer(uint32_t &r_stride) const {
        r_stride = _get_projection_stride();
        return projection_buffers.projection_buffer;
    }
    // C4b (G4), Channel A (PR #508 review): reach the always-on overflow_drop_signal state
    // machine (poll_overflow_drop_signal / on_overflow_signal_readback / clear_counters and the
    // overflow_signal_readback.pending flag) so the read-and-reset
    // de-dup can be driven deterministically. Returns the private nested TileRendererDebugStats.
    auto &_test_debug_stats() { return debug_stats; }
    auto &_test_global_sort_resources() { return global_sort_resources; }
    auto &_test_grid_state() { return grid_state; }
    auto &_test_timing_state() { return timing_state; }
    // #1393: called on the render thread after COUNT and the prefix scan and before the EMIT
    // dispatch is recorded, so a GPU test can change the binning inputs between the two passes.
    // Unset outside tests.
    std::function<void(RenderingDevice *)> test_before_emit_hook;
    // #2011: smaller capacities of the large-splat list, for the tests of a full and of a switched-off list.
    uint32_t test_large_splat_entries = LARGE_SPLAT_ENTRIES;
    uint32_t test_large_splat_blocks = LARGE_SPLAT_BLOCKS;
    uint32_t test_count_passes = 0; // A frame that grows the record storage runs COUNT twice.
    auto &_test_prefix_scan_stage() { return prefix_scan_stage; }
    void _test_ensure_global_sort_resources(uint32_t p_visible_count) {
        _ensure_global_sort_resources(p_visible_count);
    }
    uint32_t _test_get_effective_overlap_capacity(uint32_t p_capacity_hint = 0) const {
        return _get_effective_overlap_capacity(p_capacity_hint);
    }
    void _test_on_overflow_flag_readback(const Vector<uint8_t> &p_data, int64_t p_request_frame_serial) {
        _on_overflow_flag_readback(p_data, p_request_frame_serial);
    }
    void _test_on_tile_counts_readback(const Vector<uint8_t> &p_data, int64_t p_request_frame_serial) {
        _on_tile_counts_readback(p_data, p_request_frame_serial);
    }
    void _test_fail_next_raster_dispatch(int p_mode = 1) { test_fail_next_raster_dispatch = p_mode; }
    bool _test_raster_failure_pending() const { return test_fail_next_raster_dispatch; }
    const TilePerformanceMetrics &_test_raster_metrics() const { return perf_metrics; }
    static Vector<uint64_t> _test_instance_pipeline_binding_generation_trace(
            const Vector<RenderParams> &p_params_sequence);
    struct TestDescriptorCacheSnapshot {
        uint64_t generation;
        RID binning_params;
        RID fragment_params;
        RID compute_params;
        RID depth_fallback;
        RID depth_sampler;
    };
    TestDescriptorCacheSnapshot _test_descriptor_cache_snapshot() const {
        return { descriptor_generation, binning_stage.cached_binning_param_uniform_set,
            raster_stage.cached_raster_param_uniform_set, raster_stage.cached_raster_compute_param_uniform_set,
            raster_stage.scene_depth_fallback_texture, raster_stage.scene_depth_sampler };
    }

    // Codex PR #419 round-2 Finding 2: aggregate non-byte RID-leak coverage for
    // the tile_shader_recompile lifetime scenario (#298 regression). The forced
    // recompile must FREE the previously compiled tile shaders/pipelines, which
    // are owned RIDs that carry NO buffer/texture bytes — so the byte-leak metric
    // reads 0 and (because tile shaders/pipelines are freed via RenderingDevice
    // directly, never tracked in the RenderDeviceManager) the per-instance RDM
    // shutdown-count mechanism the other renderer scenarios use cannot observe
    // them either. _test_compiled_pipeline_snapshot() captures the live compiled
    // compute+render pipeline RIDs (the device-checkable subset of the #298 leak),
    // and _test_count_valid_pipelines() counts how many of a captured snapshot are
    // STILL valid on the device. The lifetime fixture snapshots before the
    // recompile and counts survivors after: a healthy recompile frees them all
    // (survivors == 0); a leaked/orphaned pipeline survives (survivors > 0),
    // failing the gate via the measured RDM-count clause.
    Vector<RID> _test_compiled_pipeline_snapshot() const;
    static uint32_t _test_count_valid_pipelines(RenderingDevice *p_device, const Vector<RID> &p_pipelines);
#endif

protected:
    static void _bind_methods();

private:
    GSRegionOverrideBuffer neutral_region_overrides;
    // Recorded means command recording succeeded, not GPU completion. Empty
    // denotes the explicit clear-only frame; failed work must not be published.
    enum class RasterDispatchResult { FAILED, RECORDED, EMPTY };
#ifdef TESTS_ENABLED
    int test_fail_next_raster_dispatch = 0;
#endif
    class RenderFrameExecutor;

    // These struct friends are internal data types whose cleanup methods need private
    // TileRenderer helpers (e.g., device access, resource freeing). They are tightly
    // coupled by design as part of TileRenderer's decomposed state.
    friend struct GaussianSplatting::TileRenderTargets;
    friend struct GaussianSplatting::TileShaderResources;
    friend struct GaussianSplatting::TileGlobalSortResources;
    friend struct GaussianSplatting::TileUniformBuffers;
    friend struct GaussianSplatting::TileProjectionBuffers;
    friend struct GaussianSplatting::TileSHCacheBuffers;
    friend struct GaussianSplatting::TileSubpixelHistoryBuffers;
    friend struct GaussianSplatting::TileSubpixelVisibilityBuffers;
    // ShaderCompilationManager is the compilation subsystem for TileRenderer's shader
    // pipelines. It accesses numerous private shader sources, compilation helpers, and
    // device management methods that are specific to shader setup and not appropriate
    // for general public API exposure.
    friend class ShaderCompilationManager;

    Error _ensure_resources(const Vector2i &p_size, int p_tile_size, RD::DataFormat p_format, const Vector2i &p_allocated = Vector2i());
    int _compute_adaptive_tile_size(int p_requested_tile_size, const Vector2i &p_size);
    void _update_tile_dimensions(const Vector2i &p_size, const Vector2i &p_allocated);
    void _create_aux_buffers();
    void _create_output_texture(const Vector2i &p_size, RD::DataFormat p_format);
    Error _compile_tile_shaders();
    void _detect_subgroup_support(RenderingDevice *p_device);
    bool _check_pipeline_validity(RenderingDevice *p_device, bool p_want_compute_raster) const;
    void _initialize_shader_sources();
    void _free_existing_pipelines(RenderingDevice *p_shader_owner);
    Error _compile_binning_shaders(RenderingDevice *p_device);
    Error _compile_prefix_shaders(RenderingDevice *p_device);
    Error _compile_raster_shaders(RenderingDevice *p_device, bool p_want_compute_raster);
    void _clear_debug_counters();
    void _update_splat_audit_buffer(const RenderParams &p_params);
    uint32_t _get_projection_stride() const;
    uint64_t _compute_projection_buffer_bytes(uint32_t p_visible_count, uint32_t &r_capacity);
    // The HLOD scratch admission plan shared by prepare_hlod_scratch() and get_hlod_scratch_outstanding_bytes().
    struct HlodScratchPlan {
        bool packed = false, sh = false, packed_changed = false, sh_changed = false, tighter_changed = false;
        uint32_t divisor = 1u, history_entries = 0u;
        uint64_t projection_bytes = 0, history_bytes = 0, sh_bytes = 0, visibility_bytes = 0;
        uint64_t extra = 0; // Full new allocations the admission charges against its headroom.
    };
    bool _plan_hlod_scratch(const RenderParams &p_params, HlodScratchPlan &r_plan);
    void _destroy_output_textures();
	    uint64_t _dispatch_tile_binning(uint32_t gaussian_count, RID p_buffer_uniform_set, RID p_param_uniform_set,
	            RID p_lighting_uniform_set, RenderingDevice *p_submission_device, bool p_requires_sync);
	    uint64_t _dispatch_tile_binning_count(uint32_t gaussian_count, RID p_buffer_uniform_set, RID p_param_uniform_set,
	            RID p_lighting_uniform_set, RenderingDevice *p_submission_device, bool p_requires_sync);
	    RasterDispatchResult _dispatch_tile_rasterizer(uint32_t gaussian_count, RID p_buffer_uniform_set, RID p_param_uniform_set,
	            RenderingDevice *p_submission_device);
	    RasterDispatchResult _dispatch_tile_rasterizer_compute(uint32_t gaussian_count, RID p_buffer_uniform_set, RID p_param_uniform_set,
	            RID p_image_uniform_set, RenderingDevice *p_submission_device);
    void _dispatch_tile_resolve(const Vector2i &p_viewport, int p_tile_size, bool p_output_is_premultiplied,
            const RenderParams &p_params);
    void _queue_submission(RenderingDevice *p_device, bool p_requires_sync = false);
    void _flush_pending_submission(bool p_block);
    void _dump_gpu_debug_counters(const RenderParams &p_params);
    // C4b (G4): always-on production poll of the resident overlap-record drop signal.
    void _poll_overflow_drop_telemetry();
    bool _resolve_texture_owner(const char *p_label, const RID &p_texture, RenderingDevice *&r_owner,
            RenderingDevice *p_main_device, RenderDeviceManager *p_manager, bool p_log_errors);
    void _collect_render_statistics();
    void _reset_timestamp_tracking();
	bool _resolve_timestamp_range(TimestampRange &p_range, float &r_duration_ms);
    uint64_t _compute_shader_defines_hash() const;

    // GPU timestamp parsing (BV-04b): the pure parse/reduce lives in gpu_pass_timing.h.
    void _parse_timestamps_into_frame_map(RenderingDevice *p_device, uint32_t p_available,
            HashMap<uint64_t, GaussianSplatting::GpuPassTiming::FrameStages> &r_frames) const;
    void _update_timing_metrics(const GaussianSplatting::GpuPassTiming::FrameDurations &p_tile_frame,
            const GaussianSplatting::GpuPassTiming::FrameDurations &p_pipeline_frame);
    void _issue_async_tile_count_readback(RenderingDevice *p_device, uint32_t p_counts_bytes);
    void _compute_density_metrics(const uint32_t *p_counts, uint32_t p_process_tiles, uint32_t p_total_tiles,
            uint32_t p_effective_capacity, uint32_t *p_density_write,
            RenderStats &r_stats, DensityMetrics &r_density_metrics);
    RenderStats _build_render_stats_from_cached_counts();
    void _update_adaptive_state(const RenderStats &p_stats);
    static bool _is_main_rendering_device(RenderingDevice *p_device);
    RenderingDevice *_get_contract_main_device() const {
        return resource_controller.get_contract_main_device();
    }
	RenderingDevice *_get_resource_device() const;
	RenderingDevice *_get_submission_device();
	RenderingDevice *_acquire_submission_device();
	void _invalidate_descriptor_cache(bool p_preserve_scene_depth = false);
	// Free the compiled tile shaders/pipelines before clearing their RIDs. Forced
	// recompiles (config/debug toggles) must not abandon the previous GPU objects;
	// a bare shader_resources.reset_state() would null the RIDs and leak them.
	void _release_compiled_shaders();
	uint64_t descriptor_generation = 0; // Monotonic counter; incremented by _invalidate_descriptor_cache().
	bool _update_instance_pipeline_bindings(const RenderParams &p_params);
	bool _ensure_param_uniform_buffer(RenderingDevice *p_device);
	RID _get_default_state_uniform(RenderingDevice *p_device);
	std::function<void()> output_invalidation_callback;
	bool _ensure_prefix_param_buffer(RenderingDevice *p_device, uint32_t p_size);
	uint32_t _clamp_overlap_record_budget(uint32_t p_requested) const;
	uint32_t _get_effective_overlap_capacity(uint32_t p_capacity_hint = 0) const;
	// A live sorter with its key/value buffers and an effective capacity of at least `p_records` (Codex F3).
	bool _hlod_overlap_capacity_usable(uint32_t p_records) const;
    SortKeyConfig _get_effective_sort_key_config() const;
    Vector<String> _build_common_shader_defines(bool p_include_dispatch_group) const;
    Vector<String> _build_binning_shader_defines() const;
    static String _large_splat_defines(); // #2011
    // #1544: low overlap-key bits holding the tie (GS_SORT_TIE_BITS), shared with the total-order pass.
    uint32_t _get_sort_tie_bits() const;
    // #1544: records the total-order pass into the overlap sort's compute list (IGPUSorter post-sort recorder).
    bool _record_tile_order_pass(RenderingDevice *p_device, RD::ComputeListID p_compute_list);
    Vector<String> _build_raster_shader_defines() const;
    // The per-tile raster cap compiled into the raster shaders as GS_MAX_RASTER_SPLATS_PER_TILE
    // (single source for the define, the render stats and the #1137 cap warning).
    static uint32_t _get_effective_raster_tile_cap();
    void _ensure_global_projection_buffer(uint32_t p_visible_count);
    void _ensure_global_sort_resources(uint32_t p_visible_count, bool p_growth_headroom = false);
	bool _update_global_tile_ranges(const RID &p_gaussian_buffer, const RID &p_sorted_indices, RenderingDevice *p_device,
			uint32_t &r_record_count, uint32_t &r_raw_record_count, bool p_allow_sync_readback, double *r_readback_cpu_wall_ms = nullptr);
    bool _validate_tile_grid(const char *p_context) const;
    // The set _ensure_resources() requires (#643): the colour output, the local depth and normal targets, the tile
    // framebuffer and the per-frame diagnostic buffers, the total-order counters included (#1544).
    bool _has_required_grid_resources() const;
    bool _validate_resource_owner(const RID &p_resource, const BufferOwnership &p_owner, RenderingDevice *p_device,
            const char *p_label) const;
    bool _validate_local_owner(const RID &p_resource, RenderingDevice *p_owner_device, RenderingDevice *p_expected_device,
            const char *p_label) const;
    // Cross-device ownership guard (ISSUE-002): verifies ALL resources in a
    // uniform set belong to p_rd before binding. Returns false if any resource
    // is owned by a different device (prevents GPU hang from cross-device binding).
    static bool _verify_texture_device_ownership(RenderingDevice *p_rd, RID p_resource, const char *p_label);
    static bool _verify_buffer_device_ownership(RenderingDevice *p_rd, RID p_resource, const char *p_label);
    struct RasterDecision {
        bool use_compute = false;
        String reason;
    };

    RasterDecision _evaluate_raster_path(RenderingDevice *p_device) const;
    void _log_raster_path_decision(const RasterDecision &p_decision);

private:
    #include "tile_render_stages.h"
    #include "tile_render_async_readback.h"
    #include "tile_render_adaptive_controller.h"

    // Buffers
    TileRendererDebugStats debug_stats;
    TileRenderParamsBuilder params_builder;
    TilePrefixScanStage prefix_scan_stage;
    TileBinningStage binning_stage;
    TileRasterizerStage raster_stage;
    TileResolveStage resolve_stage;
    TileAdaptiveController adaptive_controller;
    TileAsyncReadback async_readback;
    TileGlobalSortResources global_sort_resources;
    TileUniformBuffers uniform_buffers;
    RID last_param_uniform_buffer;
    uint32_t last_param_hash = 0;
    bool last_param_hash_valid = false;
    TileProjectionBuffers projection_buffers;
    TileSHCacheBuffers sh_cache_buffers;
    TileSubpixelHistoryBuffers subpixel_history_buffers;
    TileSubpixelVisibilityBuffers subpixel_visibility_buffers;
    std::unique_ptr<ShaderCompilationManager> shader_compilation_manager;
    TileShaderResources shader_resources;
    HashMap<uint64_t, bool> subgroup_support_cache;
    TileTimingState timing_state;
    TilePerformanceMetrics perf_metrics;
    TileDiagnosticsState diagnostics;
    TileConfigState config_state;
    TileGridState grid_state;
    TileRenderSettings render_settings;
    // Per-splat scene-depth clip (slice D): the last VALID scene depth latched from
    // RenderParams. Depth-less passes (shadow: null render_data) intentionally do not
    // clear it, so the raster set-0 binding stays stable across passes within a frame
    // (their UBO enable flag is 0, so it is never sampled); validity is re-checked at
    // uniform-set acquire time and degrades to the stage fallback texture.
    RID scene_depth_clip_texture;
    AdaptiveOverlapBudgetRuntimeState adaptive_overlap_budget_runtime_state;
    bool adaptive_overlap_budget_runtime_state_initialized = false;
    TileResourceController resource_controller;
    struct InstancePipelineBindings {
        RID instance_buffer;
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
        RID indirect_count_buffer;
        RID indirect_dispatch_buffer;
        bool quantization_required = false;
    };
    InstancePipelineBindings instance_pipeline_buffers;
    bool sh_cache_needs_full_update = false;
    // SH degree the amortized colour cache was last filled at (sh_config_note_band_level).
    uint32_t sh_cache_band_level = UINT32_MAX;
    TileFrameState frame_state;
    // Render-thread only; reset together with frame_state on cleanup.
    GaussianSplatting::CameraCutDetector camera_cut_detector;
    uint64_t overlap_sync_cut_count = 0;
    uint64_t overlap_sync_cut_last_frame = 0;
    double overlap_sync_cut_readback_cpu_wall_ms = 0.0;
    Transform3D overlap_sync_cut_transform;
    TileDeviceContext device_context;
    bool gpu_timestamp_capture_enabled = true;
    TileRenderTargets render_targets;
    // HLOD texture ledger: the bytes of the textures this renderer created and still owns. Each creation records its
    // measured delta under its RID; a texture that is no longer valid on the device is subtracted when the ledger is next
    // read (so many viewport resizes do not accumulate). Memory the device retires lazily after a free is not counted
    // again, which can undercount for the frame or two RD keeps it. Mutable: reading reconciles.
    struct HlodTextureEntry {
        RenderingDevice *device = nullptr;
        uint64_t device_id = 0;
        uint64_t bytes = 0;
    };
    mutable HashMap<RID, HlodTextureEntry> hlod_texture_live;
    mutable uint64_t hlod_texture_bytes = 0;
    mutable uint64_t hlod_texture_device = 0;
    mutable bool hlod_texture_ledger_valid = true;
    mutable uint64_t hlod_texture_freed_bytes = 0;
    uint64_t hlod_scratch_retired_bytes = 0;
    uint32_t hlod_scratch_retire_depth = 0;
    bool hlod_scratch_preparing = false;
    String last_hlod_refusal;
    void _record_hlod_texture_allocation(RenderingDevice *p_device, uint64_t p_before, RID p_created);
    void _reconcile_hlod_texture_ledger() const;

    // Cache keys for binning/raster uniform sets live in stage structs.
    // Depth buffer for post-processing compatibility (Issue #128) lives in TileRenderTargets.
    // projection buffer state lives in TileProjectionBuffers.

    // Descriptor caching

    // Performance metrics

    void _on_overflow_flag_readback(const Vector<uint8_t> &p_data, int64_t p_request_frame_serial);
    void _on_debug_counters_readback(const Vector<uint8_t> &p_data);
    void _on_overflow_stats_readback(const Vector<uint8_t> &p_data);
    void _on_overflow_signal_readback(const Vector<uint8_t> &p_data);
    void _on_hlod_level_stats_readback(const Vector<uint8_t> &p_data); // BV-04b
    void _on_tile_order_stats_readback(const Vector<uint8_t> &p_data); // #1544
#ifdef TESTS_ENABLED
	void _on_membership_readback(const Vector<uint8_t> &p_data, int64_t p_nonce);
#endif
	void _on_splat_audit_readback(const Vector<uint8_t> &p_data);
    void _on_tile_counts_readback(const Vector<uint8_t> &p_data, int64_t p_request_frame_serial);
    static bool _instance_pipeline_bindings_changed(const InstancePipelineBindings &p_bindings,
            const RenderParams &p_params);
    static void _assign_instance_pipeline_bindings(InstancePipelineBindings &r_bindings,
            const RenderParams &p_params);
    static bool _apply_instance_pipeline_bindings(InstancePipelineBindings &r_bindings,
            const RenderParams &p_params, const std::function<void()> &p_invalidate_descriptor_cache);
};

#endif // TILE_RENDERER_H
