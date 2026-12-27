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
 * - GPU Timings: Frame, overlap count, binning, prefix, sort, raster, resolve times
 * - CPU Timings: Cull and TileRenderer setup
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
     * Register a GaussianSplatRenderer to be monitored.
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
        ObjectID splat_renderer; // _get_active_splat_renderer()
        int splat_renderer_count = 0;
        int tile_renderer_count = 0;
    };
    MonitorSourceInfo get_monitor_source_info() const;

#ifdef TESTS_ENABLED
    int test_read_renderers() const; // Reads a member of every registered renderer; how many there are. Any thread.
    String test_read_route_uid() const; // What the monitor of that name returns.
    void test_hold_renderers(LocalVector<Ref<GaussianSplatRenderer>> &r_held) const;
#endif

    // Destructor must be public for memdelete() to access it
    ~GaussianSplattingPerformanceMonitors();

private:
#ifdef TESTS_ENABLED
    friend struct GaussianSplattingPerformanceMonitorsTestAccess;
#endif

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

    GaussianSplatRenderer *_get_active_splat_renderer() const;
    bool _is_telemetry_active() const;
    void _register_monitor_definitions(Performance *p_perf);
    void _add_monitor(Performance *p_perf, const StringName &p_id, const Callable &p_getter);
    Variant _read(int p_getter) const; // Every monitor's callback: its getter, inside a ReadScope.

    // Monitor getter callbacks (these are called by the Performance singleton)
    Variant _get_gpu_frame_time_ms() const;
    Variant _get_gpu_sort_time_ms() const;
    Variant _get_gpu_overlap_count_time_ms() const; // real, pre-flush COUNT pass (de-aliased from binning/emit)
    Variant _get_gpu_binning_time_ms() const;
    Variant _get_gpu_prefix_time_ms() const;
    Variant _get_gpu_raster_time_ms() const;
    Variant _get_gpu_resolve_time_ms() const;
    int _get_telemetry_active() const;
    float _get_cpu_setup_time_ms() const;
    float _get_cpu_cull_time_ms() const;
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

    // Device-level VRAM (RenderingDevice::get_memory_usage): the full GPU allocation.
    float _get_vram_device_total_mb() const;
    float _get_vram_device_buffers_mb() const;
    float _get_vram_device_textures_mb() const;
};

#endif // GAUSSIAN_SPLATTING_PERFORMANCE_MONITORS_H
