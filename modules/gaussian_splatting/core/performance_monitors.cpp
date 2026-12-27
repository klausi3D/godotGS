#include "performance_monitors.h"
#include "../renderer/tile_renderer.h"
#include "../renderer/gaussian_splat_renderer.h"
#include "../renderer/gaussian_gpu_layout.h"
#include "core/math/math_funcs.h"
#include "main/performance.h"

GaussianSplattingPerformanceMonitors *GaussianSplattingPerformanceMonitors::singleton = nullptr;

static float _sanitize_ms(float p_value) {
    if (p_value < 0.0f) {
        return 0.0f;
    }
    if (Math::is_nan(p_value) || Math::is_inf(p_value)) {
        return 0.0f;
    }
    return p_value;
}

static float _prefer_direct_or_fallback(float p_direct_ms, float p_fallback_ms) {
    const float direct = _sanitize_ms(p_direct_ms);
    if (direct > 0.0f) {
        return direct;
    }
    return _sanitize_ms(p_fallback_ms);
}

static uint64_t _combine_monitor_cache_key(uint64_t p_seed, uint64_t p_value) {
    return p_seed ^ (p_value + 0x9e3779b97f4a7c15ULL + (p_seed << 6) + (p_seed >> 2));
}

static uint64_t _monitor_snapshot_cache_key(const GaussianSplatRenderer *p_renderer) {
    const GaussianSplatRenderer::FrameState &frame_state = p_renderer->get_frame_state();
    const GaussianSplatRenderer::DebugState &debug_state = p_renderer->get_debug_state();
    const GaussianSplatRenderer::PerformanceMetrics &metrics = p_renderer->get_performance_state().metrics;

    uint64_t key = frame_state.frame_counter;
    key = _combine_monitor_cache_key(key, static_cast<uint64_t>(debug_state.route_uid.hash()));
    key = _combine_monitor_cache_key(key, static_cast<uint64_t>(debug_state.sort_route_uid.hash()));
    key = _combine_monitor_cache_key(key, debug_state.last_stage_metrics_valid ? 1ULL : 0ULL);
    if (debug_state.last_stage_metrics_valid) {
        const float stage_cull_ms = _sanitize_ms(debug_state.last_stage_metrics.cull.cull_time_ms);
        const float stage_sort_ms = _sanitize_ms(debug_state.last_stage_metrics.sort.sort_time_ms);
        key = _combine_monitor_cache_key(key,
                static_cast<uint64_t>(Math::round(stage_cull_ms * 1000.0f)));
        key = _combine_monitor_cache_key(key,
                static_cast<uint64_t>(Math::round(stage_sort_ms * 1000.0f)));
    }
    key = _combine_monitor_cache_key(key, metrics.gpu_timing_frame_serial);
    key = _combine_monitor_cache_key(key, metrics.visible_after_culling);
    key = _combine_monitor_cache_key(key, metrics.rendered_splat_count);
    key = _combine_monitor_cache_key(key,
            static_cast<uint64_t>(frame_state.visible_splat_count.load(std::memory_order_acquire)));
    return key;
}

static GaussianSplatRenderer::MonitorStreamingSnapshot _streaming_snapshot_for_monitors(const GaussianSplatRenderer *p_renderer) {
    // Monitor callbacks are expected on the main thread, but keep cache state
    // thread-local to avoid cross-thread mutation if callback threading changes.
    thread_local const GaussianSplatRenderer *cached_renderer = nullptr;
    thread_local uint64_t cached_key = uint64_t(-1);
    thread_local GaussianSplatRenderer::MonitorStreamingSnapshot cached_snapshot;

    if (!p_renderer) {
        return GaussianSplatRenderer::MonitorStreamingSnapshot();
    }

    const uint64_t cache_key = _monitor_snapshot_cache_key(p_renderer);
    if (cached_renderer == p_renderer && cached_key == cache_key) {
        return cached_snapshot;
    }

    cached_snapshot = p_renderer->get_monitor_streaming_snapshot();
    cached_renderer = p_renderer;
    cached_key = cache_key;
    return cached_snapshot;
}

static thread_local const void *current_view = nullptr; // A View; the type is private.

GaussianSplattingPerformanceMonitors::ReadScope::ReadScope(const GaussianSplattingPerformanceMonitors *p_monitors) {
    outer = static_cast<const View *>(current_view);
    if (outer) {
        return;
    }
    const int tile = p_monitors->tile_renderers.hold(held.tile_renderers);
    const int splat = p_monitors->splat_renderers.hold(held.splat_renderers);
    held.renderer = tile >= 0 ? held.tile_renderers[tile].ptr() : nullptr;
    held.splat_renderer = splat >= 0 ? held.splat_renderers[splat].ptr() : nullptr;
    current_view = &held;
}

GaussianSplattingPerformanceMonitors::ReadScope::~ReadScope() {
    current_view = outer;
}

const GaussianSplattingPerformanceMonitors::View &GaussianSplattingPerformanceMonitors::view() {
    static const View empty;
    return current_view ? *static_cast<const View *>(current_view) : empty;
}

GaussianSplattingPerformanceMonitors::GaussianSplattingPerformanceMonitors() {
}

GaussianSplattingPerformanceMonitors::~GaussianSplattingPerformanceMonitors() {
    cleanup_monitors();
}

GaussianSplattingPerformanceMonitors *GaussianSplattingPerformanceMonitors::get_singleton() {
    return singleton;
}

void GaussianSplattingPerformanceMonitors::create_singleton() {
    if (!singleton) {
        singleton = memnew(GaussianSplattingPerformanceMonitors);
        singleton->initialize_monitors();
    }
}

void GaussianSplattingPerformanceMonitors::destroy_singleton() {
    if (singleton) {
        memdelete(singleton);
        singleton = nullptr;
    }
}

void GaussianSplattingPerformanceMonitors::register_renderer(TileRenderer *p_renderer) {
    ERR_FAIL_NULL(p_renderer);
    if (!monitors_registered) {
        initialize_monitors();
    }
    tile_renderers.add(p_renderer);
}

void GaussianSplattingPerformanceMonitors::unregister_renderer(TileRenderer *p_renderer) {
    tile_renderers.remove(p_renderer);
}

void GaussianSplattingPerformanceMonitors::register_splat_renderer(GaussianSplatRenderer *p_renderer) {
    ERR_FAIL_NULL(p_renderer);
    if (!monitors_registered) {
        initialize_monitors();
    }
    splat_renderers.add(p_renderer);
}

void GaussianSplattingPerformanceMonitors::unregister_splat_renderer(GaussianSplatRenderer *p_renderer) {
    splat_renderers.remove(p_renderer);
}

GaussianSplatRenderer *GaussianSplattingPerformanceMonitors::_get_active_splat_renderer() const {
    return view().splat_renderer;
}

GaussianSplattingPerformanceMonitors::MonitorSourceInfo GaussianSplattingPerformanceMonitors::get_monitor_source_info() const {
    const ReadScope scope(this);
    MonitorSourceInfo info;
    const auto id_of = [](const GaussianSplatRenderer *p_renderer) { return p_renderer ? p_renderer->get_instance_id() : ObjectID(); };
    info.splat_renderer = id_of(_get_active_splat_renderer());
    info.splat_renderer_count = static_cast<int>(view().splat_renderers.size());
    info.tile_renderer_count = static_cast<int>(view().tile_renderers.size());
    return info;
}

#ifdef TESTS_ENABLED
void GaussianSplattingPerformanceMonitors::test_hold_renderers(LocalVector<Ref<GaussianSplatRenderer>> &r_held) const {
    splat_renderers.hold(r_held);
}

int GaussianSplattingPerformanceMonitors::test_read_renderers() const {
    const ReadScope scope(this);
    int live = 0;
    for (const Ref<TileRenderer> &renderer : view().tile_renderers) {
        live += renderer->get_instance_id().is_valid() ? 1 : 0;
    }
    for (const Ref<GaussianSplatRenderer> &renderer : view().splat_renderers) {
        live += renderer->get_instance_id().is_valid() ? 1 : 0;
    }
    return live;
}
#endif

bool GaussianSplattingPerformanceMonitors::_is_telemetry_active() const {
    return view().renderer != nullptr || view().splat_renderer != nullptr;
}

void GaussianSplattingPerformanceMonitors::_register_monitor_definitions(Performance *p_perf) {
    struct MonitorDefinition {
        const char *name;
        Callable callable;
    };

    const Callable unfilled = callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_unfilled);
    const MonitorDefinition monitor_definitions[] = {
        // GPU Timing Monitors
        { "gaussian_splatting/gpu_time_frame_ms",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_gpu_frame_time_ms) },
        { "gaussian_splatting/gpu_time_cull_ms",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_gpu_cull_time_ms) },
        { "gaussian_splatting/gpu_time_sort_ms",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_gpu_sort_time_ms) },
        { "gaussian_splatting/gpu_time_overlap_count_ms",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_gpu_overlap_count_time_ms) },
        { "gaussian_splatting/gpu_time_binning_ms",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_gpu_binning_time_ms) },
        { "gaussian_splatting/gpu_time_prefix_ms",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_gpu_prefix_time_ms) },
        { "gaussian_splatting/gpu_time_raster_ms",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_gpu_raster_time_ms) },
        { "gaussian_splatting/gpu_time_resolve_ms",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_gpu_resolve_time_ms) },

        // CPU Timing Monitors
        { "gaussian_splatting/telemetry_active",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_telemetry_active) },
        { "gaussian_splatting/cpu_setup_time_ms",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_cpu_setup_time_ms) },

        // Projection Statistics Monitors
        { "gaussian_splatting/visible_splats",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_visible_splat_count) },
        { "gaussian_splatting/total_processed",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_total_processed) },
        { "gaussian_splatting/projection_success_count",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_projection_success_count) },
        { "gaussian_splatting/projection_success_rate_pct",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_projection_success_rate_pct) },

        // Rejection Statistics Monitors
        { "gaussian_splatting/clip_reject_count",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_clip_reject_count) },
        { "gaussian_splatting/radius_reject_count",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_radius_reject_count) },
        { "gaussian_splatting/viewport_reject_count",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_viewport_reject_count) },

        // Quality Monitors
        { "gaussian_splatting/extreme_aspect_count",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_extreme_aspect_count) },
        { "gaussian_splatting/index_mismatch_count",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_index_mismatch_count) },

        // SH Cache Monitors
        { "gaussian_splatting/sh_cache_hits",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_sh_cache_hits) },
        { "gaussian_splatting/sh_cache_updates",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_sh_cache_updates) },
        { "gaussian_splatting/sh_cache_hit_rate_pct",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_sh_cache_hit_rate_pct) },

        // Overflow Statistics Monitors
        { "gaussian_splatting/overflow_tile_count",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_overflow_tile_count) },
        { "gaussian_splatting/clamped_records",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_clamped_records) },
        { "gaussian_splatting/aggregated_count",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_aggregated_count) },

        // Rendering Configuration Monitors
        { "gaussian_splatting/tile_count",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_tile_count) },

        // Honest device-level VRAM (real RenderingDevice allocation, includes sort/projection/atlas/textures)
        { "gaussian_splatting/vram_device_total_mb",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_vram_device_total_mb) },
        { "gaussian_splatting/vram_device_buffers_mb",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_vram_device_buffers_mb) },
        { "gaussian_splatting/vram_device_textures_mb",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_vram_device_textures_mb) },

        // Nothing fills these since the chunk-streaming route is gone: they always read 0. They stay registered only because
        // the open-world proof and the qa_stream_* scenes still read them by name.
        { "gaussian_splatting/streaming_monitor_ready", unfilled },
        { "gaussian_splatting/streaming_runtime_capacity_zero", unfilled },
        { "gaussian_splatting/streaming_runtime_buffer_invalid", unfilled },
        { "gaussian_splatting/streaming_total_chunks", unfilled },
        { "gaussian_splatting/streaming_visible_chunks", unfilled },
        { "gaussian_splatting/streaming_loaded_chunks", unfilled },
        { "gaussian_splatting/streaming_atlas_published_chunks", unfilled },
        { "gaussian_splatting/streaming_chunks_loaded_this_frame", unfilled },
        { "gaussian_splatting/streaming_chunks_evicted_this_frame", unfilled },
        { "gaussian_splatting/streaming_visible_count", unfilled },
        { "gaussian_splatting/streaming_upload_frame_cap_hit", unfilled },
        { "gaussian_splatting/streaming_upload_bandwidth_cap_hit", unfilled },
        { "gaussian_splatting/streaming_chunk_load_cap_hit", unfilled },
        { "gaussian_splatting/streaming_vram_chunk_cap_hit", unfilled },
        { "gaussian_splatting/streaming_queue_pressure_active", unfilled },
        { "gaussian_splatting/vram_evicted_this_frame", unfilled },
    };

    registered_monitor_ids.clear();
    getters.clear();
    for (const MonitorDefinition &def : monitor_definitions) {
        _add_monitor(p_perf, StringName(def.name), def.callable);
    }
}

void GaussianSplattingPerformanceMonitors::_add_monitor(Performance *p_perf, const StringName &p_id, const Callable &p_getter) {
    if (p_perf->has_custom_monitor(p_id)) {
        p_perf->remove_custom_monitor(p_id);
    }
    Vector<Variant> args;
    args.push_back(int(getters.size()));
    getters.push_back(p_getter);
    p_perf->add_custom_monitor(p_id, callable_mp(this, &GaussianSplattingPerformanceMonitors::_read), args);
    registered_monitor_ids.push_back(p_id);
}

Variant GaussianSplattingPerformanceMonitors::_read(int p_getter) const {
    ERR_FAIL_INDEX_V(p_getter, int(getters.size()), Variant());
    const ReadScope scope(this);
    return getters[p_getter].call();
}

void GaussianSplattingPerformanceMonitors::initialize_monitors() {
    if (monitors_registered) {
        return;
    }

    Performance *perf = Performance::get_singleton();
    if (!perf) {
        return;
    }
    _register_monitor_definitions(perf);

    monitors_registered = true;
}

void GaussianSplattingPerformanceMonitors::cleanup_monitors() {
    Performance *perf = Performance::get_singleton();
    if (perf) {
        for (const StringName &monitor_id : registered_monitor_ids) {
            if (perf->has_custom_monitor(monitor_id)) {
                perf->remove_custom_monitor(monitor_id);
            }
        }
    }

    registered_monitor_ids.clear();
    getters.clear();
    monitors_registered = false;
    tile_renderers.clear();
    splat_renderers.clear();
}

// ============================================================================
// GPU Timing Monitor Getters
// ============================================================================

float GaussianSplattingPerformanceMonitors::_get_gpu_frame_time_ms() const {
    const float direct = view().renderer ? view().renderer->get_last_gpu_frame_time_ms() : 0.0f;
    GaussianSplatRenderer *renderer = _get_active_splat_renderer();
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    const float fallback = renderer ? snapshot.metrics_gpu_frame_time_ms : 0.0f;
    return _prefer_direct_or_fallback(direct, fallback);
}

float GaussianSplattingPerformanceMonitors::_get_gpu_cull_time_ms() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer();
    if (!renderer) {
        return 0.0f;
    }

    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (snapshot.stage_metrics_valid) {
        return _sanitize_ms(snapshot.stage_cull_time_ms);
    }

    return _sanitize_ms(snapshot.metrics_culling_time_ms);
}

float GaussianSplattingPerformanceMonitors::_get_gpu_sort_time_ms() const {
    // Prefer the REAL GPU overlap-sort timestamp (timing_state.last_overlap_sort_gpu_ms, resolved
    // from the dedicated sort timestamp via resolve_gpu_timestamps_async). The streaming snapshot's
    // stage/frame_sort_time_ms is the CPU command-SUBMIT time (sub-0.1ms), which massively
    // under-reports: the overlap sort is the dominant GPU pass (measured ~7.8ms at 1.7M splats),
    // and surfacing the submit time here was the metric-aliasing bug.
    // Gate the direct GPU value on its validity flag (per codex review): on a frame with no sort
    // dispatch (empty view, early-exit), last_overlap_sort_gpu_ms keeps its previous value, so an
    // un-gated read could let a stale ~7.8ms win over the current fallback. When invalid, fall back.
    const float direct = (view().renderer && view().renderer->is_last_gpu_overlap_sort_time_valid())
            ? view().renderer->get_last_gpu_overlap_sort_time_ms()
            : 0.0f;
    GaussianSplatRenderer *renderer = _get_active_splat_renderer();
    if (!renderer) {
        return _sanitize_ms(direct);
    }
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    const float fallback = snapshot.stage_metrics_valid ? snapshot.stage_sort_time_ms : snapshot.frame_sort_time_ms;
    return _prefer_direct_or_fallback(direct, fallback);
}

float GaussianSplattingPerformanceMonitors::_get_gpu_overlap_count_time_ms() const {
    // Real GPU time of the overlap-COUNT pass. Captured before the mid-frame buffer_get_data flush,
    // so (unlike the post-flush passes) it resolves reliably in steady state. Surfacing it de-aliases
    // the dashboard: binning/emit and count are distinct passes, not the same number.
    return view().renderer ? _sanitize_ms(view().renderer->get_last_gpu_overlap_count_time_ms()) : 0.0f;
}

float GaussianSplattingPerformanceMonitors::_get_gpu_binning_time_ms() const {
    const float direct = view().renderer ? view().renderer->get_last_gpu_binning_time_ms() : 0.0f;
    GaussianSplatRenderer *renderer = _get_active_splat_renderer();
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    const float fallback = renderer ? snapshot.metrics_gpu_tile_binning_time_ms : 0.0f;
    return _prefer_direct_or_fallback(direct, fallback);
}

float GaussianSplattingPerformanceMonitors::_get_gpu_prefix_time_ms() const {
    const float direct = view().renderer ? view().renderer->get_last_gpu_prefix_time_ms() : 0.0f;
    GaussianSplatRenderer *renderer = _get_active_splat_renderer();
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    const float fallback = renderer ? snapshot.metrics_gpu_tile_prefix_time_ms : 0.0f;
    return _prefer_direct_or_fallback(direct, fallback);
}

float GaussianSplattingPerformanceMonitors::_get_gpu_raster_time_ms() const {
    const float direct = view().renderer ? view().renderer->get_last_gpu_raster_time_ms() : 0.0f;
    GaussianSplatRenderer *renderer = _get_active_splat_renderer();
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    const float fallback = renderer ? snapshot.metrics_gpu_tile_raster_time_ms : 0.0f;
    return _prefer_direct_or_fallback(direct, fallback);
}

float GaussianSplattingPerformanceMonitors::_get_gpu_resolve_time_ms() const {
    const float direct = view().renderer ? view().renderer->get_last_gpu_resolve_time_ms() : 0.0f;
    GaussianSplatRenderer *renderer = _get_active_splat_renderer();
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    const float fallback = renderer ? snapshot.metrics_gpu_tile_resolve_time_ms : 0.0f;
    return _prefer_direct_or_fallback(direct, fallback);
}

// ============================================================================
// CPU Timing Monitor Getters
// ============================================================================

float GaussianSplattingPerformanceMonitors::_get_cpu_setup_time_ms() const {
    return view().renderer ? view().renderer->get_last_setup_cpu_ms() : 0.0f;
}

int GaussianSplattingPerformanceMonitors::_get_telemetry_active() const {
    return _is_telemetry_active() ? 1 : 0;
}

String GaussianSplattingPerformanceMonitors::_get_route_uid() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer();
    if (!renderer) {
        return String();
    }
    return _streaming_snapshot_for_monitors(renderer).route_uid;
}

String GaussianSplattingPerformanceMonitors::_get_sort_route_uid() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer();
    if (!renderer) {
        return String();
    }
    return _streaming_snapshot_for_monitors(renderer).sort_route_uid;
}

// ============================================================================
// Projection Statistics Monitor Getters
// ============================================================================

int GaussianSplattingPerformanceMonitors::_get_visible_splat_count() const {
    // Try TileRenderer first (GPU counter readback from binning pass)
    if (view().renderer) {
        int count = view().renderer->get_visible_splat_count();
        if (count > 0) {
            return count;
        }
    }
    // Fall back to GaussianSplatRenderer (streaming/sorting pipeline count)
    // This is essential for streaming mode where TileRenderer counters may not update
    if (view().splat_renderer) {
        const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
                _streaming_snapshot_for_monitors(view().splat_renderer);
        return static_cast<int>(snapshot.frame_visible_splat_count);
    }
    return 0;
}

int GaussianSplattingPerformanceMonitors::_get_total_processed() const {
    // Try TileRenderer first (GPU counter readback from binning pass)
    if (view().renderer) {
        int count = view().renderer->get_total_processed();
        if (count > 0) {
            return count;
        }
    }
    // Fall back to GaussianSplatRenderer frame-scoped metrics.
    // Do not use asset cardinality here because it is not a per-frame processed workload.
    if (view().splat_renderer) {
        const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
                _streaming_snapshot_for_monitors(view().splat_renderer);
        uint32_t total_processed = snapshot.metrics_visible_after_culling;
        if (snapshot.metrics_rendered_splat_count > total_processed) {
            total_processed = snapshot.metrics_rendered_splat_count;
        }
        if (total_processed > 0u) {
            return static_cast<int>(total_processed);
        }
        const uint32_t visible_count = snapshot.frame_visible_splat_count;
        if (visible_count > 0u) {
            return static_cast<int>(visible_count);
        }
    }
    return 0;
}

int GaussianSplattingPerformanceMonitors::_get_projection_success_count() const {
    // Try TileRenderer first (GPU counter readback from binning pass)
    if (view().renderer) {
        int count = view().renderer->get_projection_success_count();
        if (count > 0) {
            return count;
        }
    }
    // Fall back to GaussianSplatRenderer visible count (projection success = visible after projection)
    if (view().splat_renderer) {
        const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
                _streaming_snapshot_for_monitors(view().splat_renderer);
        if (snapshot.metrics_rendered_splat_count > 0u) {
            return static_cast<int>(snapshot.metrics_rendered_splat_count);
        }
        return static_cast<int>(snapshot.frame_visible_splat_count);
    }
    return 0;
}

float GaussianSplattingPerformanceMonitors::_get_projection_success_rate_pct() const {
    if (view().renderer) {
        const int total_processed = view().renderer->get_total_processed();
        if (total_processed > 0) {
            const int success_count = view().renderer->get_projection_success_count();
            const float ratio = float(success_count) / float(total_processed);
            return CLAMP(ratio * 100.0f, 0.0f, 100.0f);
        }

        const float direct_rate = view().renderer->get_projection_success_rate_pct();
        if (direct_rate > 0.0f) {
            return direct_rate;
        }
    }

    if (view().splat_renderer) {
        const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
                _streaming_snapshot_for_monitors(view().splat_renderer);
        uint32_t success_count = snapshot.metrics_rendered_splat_count;
        if (success_count == 0u) {
            success_count = snapshot.frame_visible_splat_count;
        }

        uint32_t total_processed = snapshot.metrics_visible_after_culling;
        if (snapshot.metrics_rendered_splat_count > total_processed) {
            total_processed = snapshot.metrics_rendered_splat_count;
        }

        if (total_processed > 0u) {
            const float ratio = float(success_count) / float(total_processed);
            return CLAMP(ratio * 100.0f, 0.0f, 100.0f);
        }
    }

    return 0.0f;
}

int GaussianSplattingPerformanceMonitors::_get_clip_reject_count() const {
    return view().renderer ? view().renderer->get_clip_bounds_reject_count() : 0;
}

int GaussianSplattingPerformanceMonitors::_get_radius_reject_count() const {
    return view().renderer ? view().renderer->get_radius_reject_count() : 0;
}

int GaussianSplattingPerformanceMonitors::_get_viewport_reject_count() const {
    return view().renderer ? view().renderer->get_viewport_bounds_reject_count() : 0;
}

// ============================================================================
// Quality Monitor Getters
// ============================================================================

int GaussianSplattingPerformanceMonitors::_get_extreme_aspect_count() const {
    return view().renderer ? view().renderer->get_extreme_aspect_count() : 0;
}

int GaussianSplattingPerformanceMonitors::_get_index_mismatch_count() const {
    return view().renderer ? view().renderer->get_index_mismatch_count() : 0;
}

// ============================================================================
// SH Cache Monitor Getters
// ============================================================================

int GaussianSplattingPerformanceMonitors::_get_sh_cache_hits() const {
    return view().renderer ? view().renderer->get_sh_cache_hits() : 0;
}

int GaussianSplattingPerformanceMonitors::_get_sh_cache_updates() const {
    return view().renderer ? view().renderer->get_sh_cache_updates() : 0;
}

float GaussianSplattingPerformanceMonitors::_get_sh_cache_hit_rate_pct() const {
    return view().renderer ? view().renderer->get_sh_cache_hit_rate_pct() : 0.0f;
}

// ============================================================================
// Overflow Monitor Getters
// ============================================================================

int GaussianSplattingPerformanceMonitors::_get_overflow_tile_count() const {
    return view().renderer ? view().renderer->get_overflow_tile_count() : 0;
}

int GaussianSplattingPerformanceMonitors::_get_clamped_records() const {
    return view().renderer ? view().renderer->get_clamped_records() : 0;
}

int GaussianSplattingPerformanceMonitors::_get_aggregated_count() const {
    return view().renderer ? view().renderer->get_aggregated_count() : 0;
}

// ============================================================================
// Configuration Monitor Getters
// ============================================================================

int GaussianSplattingPerformanceMonitors::_get_tile_count() const {
    return view().renderer ? (int)view().renderer->get_tile_count() : 0;
}

// ============================================================================
// Honest Device-Level VRAM Monitor Getters
// Real RenderingDevice::get_memory_usage — the FULL GPU allocation on the device
// (sort buffers + projection + resident atlas + textures), not just the streaming
// regulator's atlas estimate exposed by vram_current_usage_mb.
// ============================================================================

float GaussianSplattingPerformanceMonitors::_get_vram_device_total_mb() const {
    if (!view().renderer) return 0.0f;
    RenderingDevice *rd = view().renderer->get_active_device();
    if (!rd) return 0.0f;
    return (float)((double)rd->get_memory_usage(RenderingDevice::MEMORY_TOTAL) / (1024.0 * 1024.0));
}

float GaussianSplattingPerformanceMonitors::_get_vram_device_buffers_mb() const {
    if (!view().renderer) return 0.0f;
    RenderingDevice *rd = view().renderer->get_active_device();
    if (!rd) return 0.0f;
    return (float)((double)rd->get_memory_usage(RenderingDevice::MEMORY_BUFFERS) / (1024.0 * 1024.0));
}

float GaussianSplattingPerformanceMonitors::_get_vram_device_textures_mb() const {
    if (!view().renderer) return 0.0f;
    RenderingDevice *rd = view().renderer->get_active_device();
    if (!rd) return 0.0f;
    return (float)((double)rd->get_memory_usage(RenderingDevice::MEMORY_TEXTURES) / (1024.0 * 1024.0));
}
