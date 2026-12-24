#ifndef GAUSSIAN_SPLATTING_PERFORMANCE_MONITORS_H
#define GAUSSIAN_SPLATTING_PERFORMANCE_MONITORS_H

#include "core/object/object.h"
#include "main/performance.h"
#include "core/templates/local_vector.h"
#include "core/string/string_name.h"
#include "core/variant/dictionary.h"
#include "renderer_registry.h"

class TileRenderer;
class GaussianSplatRenderer;

/**
 * @class GaussianSplattingPerformanceMonitors
 * @brief Manages Custom Performance Monitors for the Gaussian Splatting module
 *
 * This class registers custom performance monitors with Godot's Performance singleton,
 * exposing GPU timings and rendering statistics to the editor debugger with zero overhead
 * when the debugger is closed.
 *
 * Monitors are organized into categories:
 * - GPU Timings: Frame, cull, binning, prefix, sort, raster, resolve times
 * - Statistics: Visible splats, projection success rates, rejection counts
 * - Quality: Extreme aspect ratios, SH cache hit rates
 * - Overflow: Tile overflow statistics
 *
 * @note Thread Safety: with a separate render thread, renderers can unregister on that thread, and monitors are read on
 * the main thread (the debugger, scripts) and on the render thread (GaussianSplatPerformanceOverlay). Every read holds
 * references to the registered renderers (ReadScope, renderer_registry.h), so none is freed during it. The values
 * themselves are the renderer's live state, which this does not protect (#1030).
 *
 * @note Inherits from Object to enable callable_mp() for performance monitor callbacks.
 * This is required by Godot's Performance singleton which expects Object-based Callables.
 */
class GaussianSplattingPerformanceMonitors : public Object {
    GDCLASS(GaussianSplattingPerformanceMonitors, Object);

public:
    static GaussianSplattingPerformanceMonitors *get_singleton();
    static void create_singleton();
    static void destroy_singleton();

    /**
     * Register a TileRenderer to be monitored.
     * The renderer must remain valid for the lifetime of monitoring.
     */
    void register_renderer(TileRenderer *p_renderer);

    /**
     * Unregister a TileRenderer when it's destroyed.
     */
    void unregister_renderer(TileRenderer *p_renderer);

    /**
     * Register a GaussianSplatRenderer to be monitored for streaming/LOD metrics.
     * The renderer must remain valid for the lifetime of monitoring.
     */
    void register_splat_renderer(GaussianSplatRenderer *p_renderer);

    /**
     * Unregister a GaussianSplatRenderer when it's destroyed.
     */
    void unregister_splat_renderer(GaussianSplatRenderer *p_renderer);

    /**
     * Initialize all custom performance monitors.
     * Called once during module initialization.
     */
    void initialize_monitors();

    /**
     * Cleanup all custom performance monitors.
     * Called during module shutdown.
     */
    void cleanup_monitors();

    /**
     * Which renderers the process-global custom monitors are currently reporting.
     *
     * GaussianSplatPerformanceOverlay (#1084) reads per-renderer rows from the
     * custom monitors, which follow the most recently registered renderer
     * (register_splat_renderer()), while its GPU-pass rows come from its own
     * target renderer. It shows a monitor row only when this says the monitors
     * unambiguously describe that same target.
     */
    struct MonitorSourceInfo {
        // Ids, not pointers: nothing holds the renderers once this has returned.
        ObjectID splat_renderer; // _get_active_splat_renderer(false)
        ObjectID streaming_splat_renderer; // _get_active_splat_renderer(true)
        int splat_renderer_count = 0;
        int tile_renderer_count = 0;
    };
    MonitorSourceInfo get_monitor_source_info() const;

#ifdef TESTS_ENABLED
    int test_read_renderers() const; // Reads a member of every registered renderer; how many there are. Any thread.
    void test_hold_renderers(LocalVector<Ref<GaussianSplatRenderer>> &r_held) const;
#endif

    // Destructor must be public for memdelete() to access it
    ~GaussianSplattingPerformanceMonitors();

private:
    GaussianSplattingPerformanceMonitors();

    static GaussianSplattingPerformanceMonitors *singleton;

    // All registered renderers (multi-viewport scenarios). The one registered last is the active one; when it is destroyed,
    // another takes over.
    GaussianRendererRegistry<TileRenderer> tile_renderers;
    GaussianRendererRegistry<GaussianSplatRenderer> splat_renderers;

    // What one read sees of them, for as long as it lasts. The getters use view() and nothing else.
    struct View {
        LocalVector<Ref<TileRenderer>> tile_renderers;
        LocalVector<Ref<GaussianSplatRenderer>> splat_renderers;
        TileRenderer *renderer = nullptr; // The active ones.
        GaussianSplatRenderer *splat_renderer = nullptr;
    };
    // Holds the view of the calling thread. A nested scope keeps the outer view.
    class ReadScope {
        View held;
        const View *outer = nullptr;

    public:
        explicit ReadScope(const GaussianSplattingPerformanceMonitors *p_monitors);
        ~ReadScope();
        ReadScope(const ReadScope &) = delete;
        ReadScope &operator=(const ReadScope &) = delete;
    };
    static const View &view(); // Empty outside a scope.

    LocalVector<Callable> getters; // Indexed by _read()'s argument.
    LocalVector<StringName> registered_monitor_ids;

    bool monitors_registered = false;

    GaussianSplatRenderer *_get_active_splat_renderer(bool p_require_streaming) const;
    bool _is_telemetry_active() const;
    void _register_monitor_definitions(Performance *p_perf);
    void _add_monitor(Performance *p_perf, const StringName &p_id, const Callable &p_getter);
    Variant _read(int p_getter) const; // Every monitor's callback: its getter, inside a ReadScope.
    Dictionary _get_streaming_analytics() const;

    // Monitor getter callbacks (these are called by the Performance singleton)
    float _get_gpu_frame_time_ms() const;
    float _get_gpu_cull_time_ms() const;
    float _get_gpu_sort_time_ms() const;
    float _get_gpu_overlap_count_time_ms() const; // real, pre-flush COUNT pass (de-aliased from binning/emit)
    float _get_gpu_binning_time_ms() const;
    float _get_gpu_prefix_time_ms() const;
    float _get_gpu_raster_time_ms() const;
    float _get_gpu_resolve_time_ms() const;
    int _get_telemetry_active() const;
    float _get_cpu_setup_time_ms() const;
    String _get_route_uid() const;
    String _get_sort_route_uid() const;

    int _get_visible_splat_count() const;
    int _get_total_processed() const;
    int _get_projection_success_count() const;
    float _get_projection_success_rate_pct() const;
    int _get_clip_reject_count() const;
    int _get_radius_reject_count() const;
    int _get_viewport_reject_count() const;
    int _get_extreme_aspect_count() const;
    int _get_index_mismatch_count() const;

    int _get_sh_cache_hits() const;
    int _get_sh_cache_updates() const;
    float _get_sh_cache_hit_rate_pct() const;

    int _get_overflow_tile_count() const;
    int _get_clamped_records() const;
    int _get_aggregated_count() const;

    int _get_tile_count() const;

    // Honest device-level VRAM (RenderingDevice::get_memory_usage) — full GPU allocation, not just
    // the streaming atlas estimate that vram_current_usage_mb reports.
    float _get_vram_device_total_mb() const;
    float _get_vram_device_buffers_mb() const;
    float _get_vram_device_textures_mb() const;

    // VRAM Budget Regulation Monitors (Phase 1)
    float _get_vram_current_usage_mb() const;
    float _get_vram_budget_mb() const;
    float _get_vram_usage_percent() const;
    int _get_vram_current_max_chunks() const;
    int _get_vram_loaded_chunks() const;
    int _get_vram_evicted_this_frame() const;
    int _get_vram_loaded_this_frame() const;
    int _get_vram_budget_warning_active() const;
    int _get_vram_regulation_adjustments() const;
    int _get_vram_thrashing_events() const;

    // Streaming Core Monitors (Phase 1)
    int _get_streaming_monitor_ready() const;
    int _get_streaming_runtime_capacity_zero() const;
    int _get_streaming_runtime_buffer_invalid() const;
    int _get_streaming_invalid_camera_inputs() const;
    int _get_streaming_total_chunks() const;
    int _get_streaming_visible_chunks() const;
    int _get_streaming_loaded_chunks() const;
    int _get_streaming_resident_chunks() const;
    int _get_streaming_atlas_published_chunks() const;
    int _get_streaming_frustum_culled_chunks() const;
    float _get_streaming_vram_usage_mb() const;
    int _get_streaming_chunks_loaded_this_frame() const;
    int _get_streaming_chunks_evicted_this_frame() const;
    int _get_streaming_visible_count() const;
    int _get_streaming_buffer_capacity_splats() const;
    int _get_streaming_effective_splat_count() const;
    float _get_streaming_visible_change_ratio() const;
    float _get_streaming_lod_blend_factor() const;
    int _get_streaming_sh_band_level() const;
    float _get_streaming_bytes_uploaded_mb() const;
    int _get_streaming_buffer_switches() const;
    float _get_streaming_effective_upload_cap_mb_per_frame() const;
    float _get_streaming_effective_upload_cap_mb_per_slice() const;
    float _get_streaming_effective_upload_cap_mb_per_second() const;
    float _get_streaming_effective_vram_budget_mb() const;
    int _get_streaming_effective_vram_max_chunks() const;
    int _get_streaming_upload_frame_cap_hit() const;
    int _get_streaming_upload_bandwidth_cap_hit() const;
    int _get_streaming_chunk_load_cap_hit() const;
    int _get_streaming_vram_chunk_cap_hit() const;
    int _get_streaming_queue_pressure_active() const;

    // LOD System Monitors (Phase 2)
    int _get_lod_current_level() const;
    float _get_lod_distance_multiplier() const;
    float _get_lod_target_distance() const;
    float _get_lod_hysteresis_zone() const;
    float _get_lod_blend_distance() const;
    int _get_lod_transitions_this_frame() const;
    int _get_lod_splat_skip_factor() const;
    float _get_lod_opacity_multiplier() const;
    int _get_lod_effective_count_after_skip() const;
    float _get_lod_chunk_blend_factors_avg() const;
    int _get_lod_chunks_in_transition() const;
    int _get_lod_quality_degradation_active() const;

    // GPU Memory Stream Monitors (Phase 2)
    float _get_memory_stream_total_bytes_uploaded_mb() const;
    float _get_memory_stream_total_bytes_downloaded_mb() const;
    int _get_memory_stream_buffer_switches() const;
    int _get_memory_stream_stalls() const;
    float _get_memory_stream_stall_percent() const;
    int _get_memory_stream_pool_hits() const;
    int _get_memory_stream_pool_misses() const;
    float _get_memory_stream_pool_hit_rate_pct() const;
    float _get_memory_stream_peak_memory_mb() const;

    // Chunk Management Monitors (Phase 3)
    int _get_chunk_prefetch_hits() const;
    int _get_chunk_prefetch_misses() const;
    float _get_chunk_prefetch_efficiency_pct() const;
    float _get_chunk_camera_velocity() const;
    float _get_chunk_average_load_time_ms() const;
    int _get_chunk_upload_queue_depth() const;
    int _get_chunk_pack_jobs_in_flight() const;
    float _get_chunk_total_capacity_mb() const;

    // Pack/Upload Timing Monitors (Phase 4.5)
    float _get_pack_avg_time_ms() const;
    float _get_pack_max_time_ms() const;
    int _get_pack_jobs_completed() const;
    float _get_upload_mb_this_frame() const;
    int _get_upload_chunks_this_frame() const;

    // Advanced LOD Analytics Monitors (Phase 4)
    float _get_lod_min_chunk_distance() const;
    float _get_lod_max_chunk_distance() const;
    float _get_lod_avg_chunk_distance() const;
    float _get_lod_reduction_ratio_pct() const;
    int _get_lod_level_0_chunk_count() const;
    int _get_lod_sh_band_3_chunk_count() const;
    int _get_lod_sh_band_4_chunk_count() const;

    // Compression Analytics Monitors (Phase 5)
    float _get_sh_compression_raw_mb() const;
    float _get_sh_compression_compressed_mb() const;
    float _get_sh_compression_ratio_pct() const;
};

#endif // GAUSSIAN_SPLATTING_PERFORMANCE_MONITORS_H
