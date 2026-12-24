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

GaussianSplatRenderer *GaussianSplattingPerformanceMonitors::_get_active_splat_renderer(bool p_require_streaming) const {
    GaussianSplatRenderer *active = view().splat_renderer;
    if (!p_require_streaming || !active) {
        return active;
    }
    const GaussianSplatRenderer::MonitorStreamingSnapshot active_snapshot = _streaming_snapshot_for_monitors(active);
    if (active_snapshot.has_streaming_system && active_snapshot.has_streaming_data) {
        return active;
    }

    GaussianSplatRenderer *fallback = nullptr;
    for (const Ref<GaussianSplatRenderer> &renderer : view().splat_renderers) {
        const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
                _streaming_snapshot_for_monitors(renderer.ptr());
        if (!snapshot.has_streaming_system) {
            continue;
        }
        if (snapshot.has_streaming_data) {
            return renderer.ptr();
        }
        if (!fallback) {
            fallback = renderer.ptr();
        }
    }

    return fallback;
}

GaussianSplattingPerformanceMonitors::MonitorSourceInfo GaussianSplattingPerformanceMonitors::get_monitor_source_info() const {
    const ReadScope scope(this);
    MonitorSourceInfo info;
    const auto id_of = [](const GaussianSplatRenderer *p_renderer) { return p_renderer ? p_renderer->get_instance_id() : ObjectID(); };
    info.splat_renderer = id_of(_get_active_splat_renderer(false));
    info.streaming_splat_renderer = id_of(_get_active_splat_renderer(true));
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

Dictionary GaussianSplattingPerformanceMonitors::_get_streaming_analytics() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) {
        return Dictionary();
    }
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) {
        return Dictionary();
    }
    return snapshot.streaming_analytics;
}

void GaussianSplattingPerformanceMonitors::_register_monitor_definitions(Performance *p_perf) {
    struct MonitorDefinition {
        const char *name;
        Callable callable;
    };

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

        // VRAM Budget Regulation Monitors (Phase 1)
        { "gaussian_splatting/vram_current_usage_mb",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_vram_current_usage_mb) },
        { "gaussian_splatting/vram_budget_mb",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_vram_budget_mb) },
        { "gaussian_splatting/vram_usage_percent",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_vram_usage_percent) },
        { "gaussian_splatting/vram_current_max_chunks",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_vram_current_max_chunks) },
        { "gaussian_splatting/vram_loaded_chunks",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_vram_loaded_chunks) },
        { "gaussian_splatting/vram_evicted_this_frame",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_vram_evicted_this_frame) },
        { "gaussian_splatting/vram_loaded_this_frame",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_vram_loaded_this_frame) },
        { "gaussian_splatting/vram_budget_warning_active",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_vram_budget_warning_active) },
        { "gaussian_splatting/vram_regulation_adjustments",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_vram_regulation_adjustments) },
        { "gaussian_splatting/vram_thrashing_events",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_vram_thrashing_events) },

        // Streaming Core Monitors (Phase 1)
        { "gaussian_splatting/streaming_monitor_ready",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_monitor_ready) },
        { "gaussian_splatting/streaming_runtime_capacity_zero",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_runtime_capacity_zero) },
        { "gaussian_splatting/streaming_runtime_buffer_invalid",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_runtime_buffer_invalid) },
        { "gaussian_splatting/streaming_invalid_camera_inputs",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_invalid_camera_inputs) },
        { "gaussian_splatting/streaming_total_chunks",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_total_chunks) },
        { "gaussian_splatting/streaming_visible_chunks",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_visible_chunks) },
        { "gaussian_splatting/streaming_loaded_chunks",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_loaded_chunks) },
        { "gaussian_splatting/streaming_resident_chunks",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_resident_chunks) },
        { "gaussian_splatting/streaming_atlas_published_chunks",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_atlas_published_chunks) },
        { "gaussian_splatting/streaming_frustum_culled_chunks",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_frustum_culled_chunks) },
        { "gaussian_splatting/streaming_vram_usage_mb",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_vram_usage_mb) },
        { "gaussian_splatting/streaming_chunks_loaded_this_frame",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_chunks_loaded_this_frame) },
        { "gaussian_splatting/streaming_chunks_evicted_this_frame",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_chunks_evicted_this_frame) },
        { "gaussian_splatting/streaming_visible_count",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_visible_count) },
        { "gaussian_splatting/streaming_buffer_capacity_splats",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_buffer_capacity_splats) },
        { "gaussian_splatting/streaming_effective_splat_count",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_effective_splat_count) },
        { "gaussian_splatting/streaming_visible_change_ratio",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_visible_change_ratio) },
        { "gaussian_splatting/streaming_lod_blend_factor",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_lod_blend_factor) },
        { "gaussian_splatting/streaming_sh_band_level",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_sh_band_level) },
        { "gaussian_splatting/streaming_bytes_uploaded_mb",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_bytes_uploaded_mb) },
        { "gaussian_splatting/streaming_buffer_switches",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_buffer_switches) },
        { "gaussian_splatting/streaming_effective_upload_cap_mb_per_frame",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_effective_upload_cap_mb_per_frame) },
        { "gaussian_splatting/streaming_effective_upload_cap_mb_per_slice",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_effective_upload_cap_mb_per_slice) },
        { "gaussian_splatting/streaming_effective_upload_cap_mb_per_second",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_effective_upload_cap_mb_per_second) },
        { "gaussian_splatting/streaming_effective_vram_budget_mb",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_effective_vram_budget_mb) },
        { "gaussian_splatting/streaming_effective_vram_max_chunks",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_effective_vram_max_chunks) },
        { "gaussian_splatting/streaming_upload_frame_cap_hit",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_upload_frame_cap_hit) },
        { "gaussian_splatting/streaming_upload_bandwidth_cap_hit",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_upload_bandwidth_cap_hit) },
        { "gaussian_splatting/streaming_chunk_load_cap_hit",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_chunk_load_cap_hit) },
        { "gaussian_splatting/streaming_vram_chunk_cap_hit",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_vram_chunk_cap_hit) },
        { "gaussian_splatting/streaming_queue_pressure_active",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_streaming_queue_pressure_active) },

        // LOD System Monitors (Phase 2)
        { "gaussian_splatting/lod_current_level",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_lod_current_level) },
        { "gaussian_splatting/lod_distance_multiplier",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_lod_distance_multiplier) },
        { "gaussian_splatting/lod_target_distance",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_lod_target_distance) },
        { "gaussian_splatting/lod_hysteresis_zone",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_lod_hysteresis_zone) },
        { "gaussian_splatting/lod_blend_distance",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_lod_blend_distance) },
        { "gaussian_splatting/lod_transitions_this_frame",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_lod_transitions_this_frame) },
        { "gaussian_splatting/lod_splat_skip_factor",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_lod_splat_skip_factor) },
        { "gaussian_splatting/lod_opacity_multiplier",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_lod_opacity_multiplier) },
        { "gaussian_splatting/lod_effective_count_after_skip",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_lod_effective_count_after_skip) },
        { "gaussian_splatting/lod_chunk_blend_factors_avg",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_lod_chunk_blend_factors_avg) },
        { "gaussian_splatting/lod_chunks_in_transition",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_lod_chunks_in_transition) },
        { "gaussian_splatting/lod_quality_degradation_active",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_lod_quality_degradation_active) },

        // GPU Memory Stream Monitors (Phase 2)
        { "gaussian_splatting/memory_stream_total_bytes_uploaded_mb",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_memory_stream_total_bytes_uploaded_mb) },
        { "gaussian_splatting/memory_stream_total_bytes_downloaded_mb",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_memory_stream_total_bytes_downloaded_mb) },
        { "gaussian_splatting/memory_stream_buffer_switches",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_memory_stream_buffer_switches) },
        { "gaussian_splatting/memory_stream_stalls",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_memory_stream_stalls) },
        { "gaussian_splatting/memory_stream_stall_percent",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_memory_stream_stall_percent) },
        { "gaussian_splatting/memory_stream_pool_hits",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_memory_stream_pool_hits) },
        { "gaussian_splatting/memory_stream_pool_misses",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_memory_stream_pool_misses) },
        { "gaussian_splatting/memory_stream_pool_hit_rate_pct",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_memory_stream_pool_hit_rate_pct) },
        { "gaussian_splatting/memory_stream_peak_memory_mb",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_memory_stream_peak_memory_mb) },

        // Chunk Management Monitors (Phase 3)
        { "gaussian_splatting/chunk_prefetch_hits",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_chunk_prefetch_hits) },
        { "gaussian_splatting/chunk_prefetch_misses",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_chunk_prefetch_misses) },
        { "gaussian_splatting/chunk_prefetch_efficiency_pct",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_chunk_prefetch_efficiency_pct) },
        { "gaussian_splatting/chunk_camera_velocity",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_chunk_camera_velocity) },
        { "gaussian_splatting/chunk_average_load_time_ms",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_chunk_average_load_time_ms) },
        { "gaussian_splatting/chunk_upload_queue_depth",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_chunk_upload_queue_depth) },
        { "gaussian_splatting/chunk_pack_jobs_in_flight",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_chunk_pack_jobs_in_flight) },
        { "gaussian_splatting/chunk_total_capacity_mb",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_chunk_total_capacity_mb) },

        // Pack/Upload Timing Monitors (Phase 4.5)
        { "gaussian_splatting/pack_avg_time_ms",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_pack_avg_time_ms) },
        { "gaussian_splatting/pack_max_time_ms",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_pack_max_time_ms) },
        { "gaussian_splatting/pack_jobs_completed",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_pack_jobs_completed) },
        { "gaussian_splatting/upload_mb_this_frame",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_upload_mb_this_frame) },
        { "gaussian_splatting/upload_chunks_this_frame",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_upload_chunks_this_frame) },

        // Advanced LOD Analytics Monitors (Phase 4)
        { "gaussian_splatting/lod_min_chunk_distance",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_lod_min_chunk_distance) },
        { "gaussian_splatting/lod_max_chunk_distance",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_lod_max_chunk_distance) },
        { "gaussian_splatting/lod_avg_chunk_distance",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_lod_avg_chunk_distance) },
        { "gaussian_splatting/lod_reduction_ratio_pct",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_lod_reduction_ratio_pct) },
        { "gaussian_splatting/lod_level_0_chunk_count",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_lod_level_0_chunk_count) },
        { "gaussian_splatting/lod_sh_band_3_chunk_count",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_lod_sh_band_3_chunk_count) },
        { "gaussian_splatting/lod_sh_band_4_chunk_count",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_lod_sh_band_4_chunk_count) },

        // Compression Analytics Monitors (Phase 5)
        { "gaussian_splatting/sh_compression_raw_mb",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_sh_compression_raw_mb) },
        { "gaussian_splatting/sh_compression_compressed_mb",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_sh_compression_compressed_mb) },
        { "gaussian_splatting/sh_compression_ratio_pct",
                callable_mp(this, &GaussianSplattingPerformanceMonitors::_get_sh_compression_ratio_pct) },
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
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(false);
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    const float fallback = renderer ? snapshot.metrics_gpu_frame_time_ms : 0.0f;
    return _prefer_direct_or_fallback(direct, fallback);
}

float GaussianSplattingPerformanceMonitors::_get_gpu_cull_time_ms() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(false);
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
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(false);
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
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(false);
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    const float fallback = renderer ? snapshot.metrics_gpu_tile_binning_time_ms : 0.0f;
    return _prefer_direct_or_fallback(direct, fallback);
}

float GaussianSplattingPerformanceMonitors::_get_gpu_prefix_time_ms() const {
    const float direct = view().renderer ? view().renderer->get_last_gpu_prefix_time_ms() : 0.0f;
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(false);
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    const float fallback = renderer ? snapshot.metrics_gpu_tile_prefix_time_ms : 0.0f;
    return _prefer_direct_or_fallback(direct, fallback);
}

float GaussianSplattingPerformanceMonitors::_get_gpu_raster_time_ms() const {
    const float direct = view().renderer ? view().renderer->get_last_gpu_raster_time_ms() : 0.0f;
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(false);
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    const float fallback = renderer ? snapshot.metrics_gpu_tile_raster_time_ms : 0.0f;
    return _prefer_direct_or_fallback(direct, fallback);
}

float GaussianSplattingPerformanceMonitors::_get_gpu_resolve_time_ms() const {
    const float direct = view().renderer ? view().renderer->get_last_gpu_resolve_time_ms() : 0.0f;
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(false);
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
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(false);
    if (!renderer) {
        return String();
    }
    return _streaming_snapshot_for_monitors(renderer).route_uid;
}

String GaussianSplattingPerformanceMonitors::_get_sort_route_uid() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(false);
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

// ============================================================================
// VRAM Budget Regulation Monitor Getters (Phase 1)
// ============================================================================

float GaussianSplattingPerformanceMonitors::_get_vram_current_usage_mb() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0.0f;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0.0f;
    const Dictionary &stats = snapshot.vram_debug_stats;
    return stats.has("current_usage_bytes") ? (float)stats["current_usage_bytes"] / (1024.0f * 1024.0f) : 0.0f;
}

float GaussianSplattingPerformanceMonitors::_get_vram_budget_mb() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0.0f;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0.0f;
    const Dictionary &stats = snapshot.vram_debug_stats;
    return stats.has("budget_bytes") ? (float)stats["budget_bytes"] / (1024.0f * 1024.0f) : 0.0f;
}

float GaussianSplattingPerformanceMonitors::_get_vram_usage_percent() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0.0f;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0.0f;
    const Dictionary &stats = snapshot.vram_debug_stats;
    return stats.has("usage_percent") ? (float)stats["usage_percent"] : 0.0f;
}

int GaussianSplattingPerformanceMonitors::_get_vram_current_max_chunks() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0;
    const Dictionary &stats = snapshot.vram_debug_stats;
    return stats.has("current_max_chunks") ? (int)stats["current_max_chunks"] : 0;
}

int GaussianSplattingPerformanceMonitors::_get_vram_loaded_chunks() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0;
    const Dictionary &stats = snapshot.vram_debug_stats;
    return stats.has("loaded_chunks") ? (int)stats["loaded_chunks"] : 0;
}

int GaussianSplattingPerformanceMonitors::_get_vram_evicted_this_frame() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0;
    const Dictionary &stats = snapshot.vram_debug_stats;
    return stats.has("evicted_this_frame") ? (int)stats["evicted_this_frame"] : 0;
}

int GaussianSplattingPerformanceMonitors::_get_vram_loaded_this_frame() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0;
    const Dictionary &stats = snapshot.vram_debug_stats;
    return stats.has("loaded_this_frame") ? (int)stats["loaded_this_frame"] : 0;
}

int GaussianSplattingPerformanceMonitors::_get_vram_budget_warning_active() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0;
    const Dictionary &stats = snapshot.vram_debug_stats;
    return stats.has("budget_warning_active") ? ((bool)stats["budget_warning_active"] ? 1 : 0) : 0;
}

int GaussianSplattingPerformanceMonitors::_get_vram_regulation_adjustments() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0;
    const Dictionary &stats = snapshot.vram_debug_stats;
    return stats.has("regulation_adjustments") ? (int)stats["regulation_adjustments"] : 0;
}

int GaussianSplattingPerformanceMonitors::_get_vram_thrashing_events() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0;
    const Dictionary &stats = snapshot.vram_debug_stats;
    return stats.has("thrashing_events") ? (int)stats["thrashing_events"] : 0;
}

// ============================================================================
// Streaming Core Monitor Getters (Phase 1)
// ============================================================================

int GaussianSplattingPerformanceMonitors::_get_streaming_monitor_ready() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) {
        return 0;
    }
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) {
        return 0;
    }
    return snapshot.runtime_ready ? 1 : 0;
}

int GaussianSplattingPerformanceMonitors::_get_streaming_runtime_capacity_zero() const {
    Dictionary analytics = _get_streaming_analytics();
    if (!analytics.has("runtime_capacity_zero")) {
        return 0;
    }
    return bool(analytics["runtime_capacity_zero"]) ? 1 : 0;
}

int GaussianSplattingPerformanceMonitors::_get_streaming_runtime_buffer_invalid() const {
    Dictionary analytics = _get_streaming_analytics();
    if (!analytics.has("runtime_buffer_invalid")) {
        return 0;
    }
    return bool(analytics["runtime_buffer_invalid"]) ? 1 : 0;
}

int GaussianSplattingPerformanceMonitors::_get_streaming_invalid_camera_inputs() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) {
        return 0;
    }
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) {
        return 0;
    }
    const Dictionary &stats = snapshot.chunk_culling_stats;
    if (!stats.has("invalid_camera_input_events")) {
        return 0;
    }
    return int(stats["invalid_camera_input_events"]);
}

int GaussianSplattingPerformanceMonitors::_get_streaming_total_chunks() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0;
    const Dictionary &stats = snapshot.chunk_culling_stats;
    return stats.has("total_chunks") ? (int)stats["total_chunks"] : 0;
}

int GaussianSplattingPerformanceMonitors::_get_streaming_visible_chunks() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0;
    const Dictionary &stats = snapshot.chunk_culling_stats;
    return stats.has("visible_chunks") ? (int)stats["visible_chunks"] : 0;
}

int GaussianSplattingPerformanceMonitors::_get_streaming_loaded_chunks() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0;
    const Dictionary &stats = snapshot.chunk_culling_stats;
    return stats.has("loaded_chunks") ? (int)stats["loaded_chunks"] : 0;
}

int GaussianSplattingPerformanceMonitors::_get_streaming_resident_chunks() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0;
    const Dictionary &stats = snapshot.chunk_culling_stats;
    return stats.has("resident_chunks") ? (int)stats["resident_chunks"] : 0;
}

int GaussianSplattingPerformanceMonitors::_get_streaming_atlas_published_chunks() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0;
    const Dictionary &stats = snapshot.chunk_culling_stats;
    return stats.has("atlas_published_chunks") ? (int)stats["atlas_published_chunks"] : 0;
}

int GaussianSplattingPerformanceMonitors::_get_streaming_frustum_culled_chunks() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0;
    const Dictionary &stats = snapshot.chunk_culling_stats;
    return stats.has("frustum_culled_chunks") ? (int)stats["frustum_culled_chunks"] : 0;
}

float GaussianSplattingPerformanceMonitors::_get_streaming_vram_usage_mb() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0.0f;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0.0f;
    return (float)snapshot.vram_usage_bytes / (1024.0f * 1024.0f);
}

int GaussianSplattingPerformanceMonitors::_get_streaming_chunks_loaded_this_frame() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0;
    return (int)snapshot.chunks_loaded_this_frame;
}

int GaussianSplattingPerformanceMonitors::_get_streaming_chunks_evicted_this_frame() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0;
    return (int)snapshot.chunks_evicted_this_frame;
}

int GaussianSplattingPerformanceMonitors::_get_streaming_visible_count() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0;
    return (int)snapshot.visible_splat_count;
}

int GaussianSplattingPerformanceMonitors::_get_streaming_buffer_capacity_splats() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0;
    return (int)snapshot.buffer_capacity_splats;
}

int GaussianSplattingPerformanceMonitors::_get_streaming_effective_splat_count() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0;
    return (int)snapshot.effective_splat_count;
}

float GaussianSplattingPerformanceMonitors::_get_streaming_visible_change_ratio() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0.0f;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0.0f;
    return snapshot.visible_chunk_change_ratio;
}

float GaussianSplattingPerformanceMonitors::_get_streaming_lod_blend_factor() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0.0f;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0.0f;
    return snapshot.global_lod_blend_factor;
}

int GaussianSplattingPerformanceMonitors::_get_streaming_sh_band_level() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0;
    return snapshot.global_sh_band_level;
}

float GaussianSplattingPerformanceMonitors::_get_streaming_bytes_uploaded_mb() const {
    const Dictionary analytics = _get_streaming_analytics();
    if (!analytics.has("upload_bytes_total")) return -1.0f;
    return double(analytics["upload_bytes_total"]) / (1024.0 * 1024.0);
}

int GaussianSplattingPerformanceMonitors::_get_streaming_buffer_switches() const {
    // No upload ring on the production route (#1637): not available.
    return -1;
}

float GaussianSplattingPerformanceMonitors::_get_streaming_effective_upload_cap_mb_per_frame() const {
    Dictionary analytics = _get_streaming_analytics();
    return analytics.has("effective_upload_cap_mb_per_frame")
            ? (float)analytics["effective_upload_cap_mb_per_frame"]
            : 0.0f;
}

float GaussianSplattingPerformanceMonitors::_get_streaming_effective_upload_cap_mb_per_slice() const {
    Dictionary analytics = _get_streaming_analytics();
    return analytics.has("effective_upload_cap_mb_per_slice")
            ? (float)analytics["effective_upload_cap_mb_per_slice"]
            : 0.0f;
}

float GaussianSplattingPerformanceMonitors::_get_streaming_effective_upload_cap_mb_per_second() const {
    Dictionary analytics = _get_streaming_analytics();
    return analytics.has("effective_upload_cap_mb_per_second")
            ? (float)analytics["effective_upload_cap_mb_per_second"]
            : 0.0f;
}

float GaussianSplattingPerformanceMonitors::_get_streaming_effective_vram_budget_mb() const {
    Dictionary analytics = _get_streaming_analytics();
    return analytics.has("effective_vram_budget_mb")
            ? (float)analytics["effective_vram_budget_mb"]
            : 0.0f;
}

int GaussianSplattingPerformanceMonitors::_get_streaming_effective_vram_max_chunks() const {
    Dictionary analytics = _get_streaming_analytics();
    return analytics.has("effective_vram_max_chunks")
            ? (int)analytics["effective_vram_max_chunks"]
            : 0;
}

int GaussianSplattingPerformanceMonitors::_get_streaming_upload_frame_cap_hit() const {
    Dictionary analytics = _get_streaming_analytics();
    if (!analytics.has("upload_frame_cap_hit")) {
        return 0;
    }
    return bool(analytics["upload_frame_cap_hit"]) ? 1 : 0;
}

int GaussianSplattingPerformanceMonitors::_get_streaming_upload_bandwidth_cap_hit() const {
    Dictionary analytics = _get_streaming_analytics();
    if (!analytics.has("upload_bandwidth_cap_hit")) {
        return 0;
    }
    return bool(analytics["upload_bandwidth_cap_hit"]) ? 1 : 0;
}

int GaussianSplattingPerformanceMonitors::_get_streaming_chunk_load_cap_hit() const {
    Dictionary analytics = _get_streaming_analytics();
    if (!analytics.has("chunk_load_cap_hit")) {
        return 0;
    }
    return bool(analytics["chunk_load_cap_hit"]) ? 1 : 0;
}

int GaussianSplattingPerformanceMonitors::_get_streaming_vram_chunk_cap_hit() const {
    Dictionary analytics = _get_streaming_analytics();
    if (!analytics.has("vram_chunk_cap_hit")) {
        return 0;
    }
    return bool(analytics["vram_chunk_cap_hit"]) ? 1 : 0;
}

int GaussianSplattingPerformanceMonitors::_get_streaming_queue_pressure_active() const {
    Dictionary analytics = _get_streaming_analytics();
    if (!analytics.has("queue_pressure_active")) {
        return 0;
    }
    return bool(analytics["queue_pressure_active"]) ? 1 : 0;
}

// ============================================================================
// LOD System Monitor Getters (Phase 2)
// ============================================================================

int GaussianSplattingPerformanceMonitors::_get_lod_current_level() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0;
    const Dictionary &stats = snapshot.lod_debug_stats;
    return stats.has("current_lod_level") ? (int)stats["current_lod_level"] : 0;
}

float GaussianSplattingPerformanceMonitors::_get_lod_distance_multiplier() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0.0f;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0.0f;
    return snapshot.lod_distance_multiplier;
}

float GaussianSplattingPerformanceMonitors::_get_lod_target_distance() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0.0f;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0.0f;
    const Dictionary &stats = snapshot.lod_debug_stats;
    return stats.has("lod_target_distance") ? (float)stats["lod_target_distance"] : 0.0f;
}

float GaussianSplattingPerformanceMonitors::_get_lod_hysteresis_zone() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0.0f;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0.0f;
    return snapshot.lod_hysteresis_zone;
}

float GaussianSplattingPerformanceMonitors::_get_lod_blend_distance() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0.0f;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0.0f;
    return snapshot.lod_blend_distance;
}

int GaussianSplattingPerformanceMonitors::_get_lod_transitions_this_frame() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0;
    const Dictionary &stats = snapshot.lod_debug_stats;
    return stats.has("transitions_this_frame") ? (int)stats["transitions_this_frame"] : 0;
}

int GaussianSplattingPerformanceMonitors::_get_lod_splat_skip_factor() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 1;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 1;
    const Dictionary &stats = snapshot.lod_debug_stats;
    return stats.has("max_splat_skip_factor") ? (int)stats["max_splat_skip_factor"] : 1;
}

float GaussianSplattingPerformanceMonitors::_get_lod_opacity_multiplier() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 1.0f;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 1.0f;
    const Dictionary &stats = snapshot.lod_debug_stats;
    return stats.has("min_opacity_multiplier") ? (float)stats["min_opacity_multiplier"] : 1.0f;
}

int GaussianSplattingPerformanceMonitors::_get_lod_effective_count_after_skip() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0;
    return (int)snapshot.effective_splat_count;
}

float GaussianSplattingPerformanceMonitors::_get_lod_chunk_blend_factors_avg() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0.0f;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0.0f;
    return snapshot.global_lod_blend_factor;
}

int GaussianSplattingPerformanceMonitors::_get_lod_chunks_in_transition() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0;
    const Dictionary &stats = snapshot.lod_debug_stats;
    return stats.has("chunks_in_transition") ? (int)stats["chunks_in_transition"] : 0;
}

int GaussianSplattingPerformanceMonitors::_get_lod_quality_degradation_active() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0;
    return (snapshot.lod_distance_multiplier > 1.0f) ? 1 : 0;
}

// ============================================================================
// GPU Memory Stream Monitor Getters (Phase 2)
// ============================================================================
// The standalone memory-stream class these monitors were named after was never created by the renderer (#1637) and
// has been removed (#1763). The monitor names stay registered for the overlay and tools that read them.
// memory_stream_total_bytes_uploaded_mb reports the real persistent-atlas upload figure; the other eight measured
// only that removed ring buffer and are permanently unavailable: they return -1 (not available), never 0.

float GaussianSplattingPerformanceMonitors::_get_memory_stream_total_bytes_uploaded_mb() const {
    // Retained monitor name: production uploads belong to the persistent atlas.
    return _get_streaming_bytes_uploaded_mb();
}

float GaussianSplattingPerformanceMonitors::_get_memory_stream_total_bytes_downloaded_mb() const {
    // Eviction releases residency; it is not a GPU-to-CPU download. There is no
    // download measurement (#1763).
    return -1.0f;
}

int GaussianSplattingPerformanceMonitors::_get_memory_stream_buffer_switches() const {
    return -1;
}

int GaussianSplattingPerformanceMonitors::_get_memory_stream_stalls() const {
    return -1;
}

float GaussianSplattingPerformanceMonitors::_get_memory_stream_stall_percent() const {
    return -1.0f;
}

int GaussianSplattingPerformanceMonitors::_get_memory_stream_pool_hits() const {
    return -1;
}

int GaussianSplattingPerformanceMonitors::_get_memory_stream_pool_misses() const {
    return -1;
}

float GaussianSplattingPerformanceMonitors::_get_memory_stream_pool_hit_rate_pct() const {
    return -1.0f;
}

float GaussianSplattingPerformanceMonitors::_get_memory_stream_peak_memory_mb() const {
    return -1.0f;
}

// ============================================================================
// Chunk Management Monitor Getters (Phase 3)
// ============================================================================

int GaussianSplattingPerformanceMonitors::_get_chunk_prefetch_hits() const {
    Dictionary analytics = _get_streaming_analytics();
    if (analytics.has("prefetch_hits")) {
        return (int)analytics["prefetch_hits"];
    }
    if (analytics.has("scheduler_prefetch_candidates")) {
        return (int)analytics["scheduler_prefetch_candidates"];
    }
    return 0;
}

int GaussianSplattingPerformanceMonitors::_get_chunk_prefetch_misses() const {
    Dictionary analytics = _get_streaming_analytics();
    if (analytics.has("prefetch_misses")) {
        return (int)analytics["prefetch_misses"];
    }
    return 0;
}

float GaussianSplattingPerformanceMonitors::_get_chunk_prefetch_efficiency_pct() const {
    int hits = _get_chunk_prefetch_hits();
    int misses = _get_chunk_prefetch_misses();
    int total = hits + misses;
    if (total == 0) return 0.0f;
    return 100.0f * (float)hits / (float)total;
}

float GaussianSplattingPerformanceMonitors::_get_chunk_camera_velocity() const {
    Dictionary analytics = _get_streaming_analytics();
    return analytics.has("camera_velocity") ? (float)analytics["camera_velocity"] : 0.0f;
}

float GaussianSplattingPerformanceMonitors::_get_chunk_average_load_time_ms() const {
    Dictionary analytics = _get_streaming_analytics();
    if (analytics.has("avg_chunk_load_time_ms")) {
        return (float)analytics["avg_chunk_load_time_ms"];
    }
    if (analytics.has("pack_avg_ms")) {
        return (float)analytics["pack_avg_ms"];
    }
    return 0.0f;
}

int GaussianSplattingPerformanceMonitors::_get_chunk_upload_queue_depth() const {
    Dictionary analytics = _get_streaming_analytics();
    if (analytics.has("pending_uploads")) {
        return (int)analytics["pending_uploads"];
    }
    if (analytics.has("scheduler_upload_queue_depth")) {
        return (int)analytics["scheduler_upload_queue_depth"];
    }
    return 0;
}

int GaussianSplattingPerformanceMonitors::_get_chunk_pack_jobs_in_flight() const {
    Dictionary analytics = _get_streaming_analytics();
    return analytics.has("pack_jobs_in_flight") ? (int)analytics["pack_jobs_in_flight"] : 0;
}

float GaussianSplattingPerformanceMonitors::_get_chunk_total_capacity_mb() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0.0f;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.has_streaming_system) return 0.0f;
    uint32_t capacity = snapshot.buffer_capacity_splats;
    return (float)(capacity * sizeof(PackedGaussian)) / (1024.0f * 1024.0f);
}

// Pack/Upload Timing Monitor Getters (Phase 4.5)
float GaussianSplattingPerformanceMonitors::_get_pack_avg_time_ms() const {
    Dictionary analytics = _get_streaming_analytics();
    return analytics.has("pack_avg_ms") ? (float)analytics["pack_avg_ms"] : 0.0f;
}

float GaussianSplattingPerformanceMonitors::_get_pack_max_time_ms() const {
    Dictionary analytics = _get_streaming_analytics();
    return analytics.has("pack_max_ms") ? (float)analytics["pack_max_ms"] : 0.0f;
}

int GaussianSplattingPerformanceMonitors::_get_pack_jobs_completed() const {
    Dictionary analytics = _get_streaming_analytics();
    return analytics.has("pack_jobs_completed") ? (int)analytics["pack_jobs_completed"] : 0;
}

float GaussianSplattingPerformanceMonitors::_get_upload_mb_this_frame() const {
    Dictionary analytics = _get_streaming_analytics();
    return analytics.has("upload_mb_this_frame") ? (float)analytics["upload_mb_this_frame"] : 0.0f;
}

int GaussianSplattingPerformanceMonitors::_get_upload_chunks_this_frame() const {
    Dictionary analytics = _get_streaming_analytics();
    return analytics.has("upload_chunks_this_frame") ? (int)analytics["upload_chunks_this_frame"] : 0;
}

// Advanced LOD Analytics Monitor Getters (Phase 4)
float GaussianSplattingPerformanceMonitors::_get_lod_min_chunk_distance() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0.0f;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    const Dictionary &stats = snapshot.lod_debug_stats;
    return stats.has("min_distance") ? (float)stats["min_distance"] : 0.0f;
}

float GaussianSplattingPerformanceMonitors::_get_lod_max_chunk_distance() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0.0f;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    const Dictionary &stats = snapshot.lod_debug_stats;
    return stats.has("max_distance") ? (float)stats["max_distance"] : 0.0f;
}

float GaussianSplattingPerformanceMonitors::_get_lod_avg_chunk_distance() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0.0f;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    const Dictionary &stats = snapshot.lod_debug_stats;
    return stats.has("avg_distance") ? (float)stats["avg_distance"] : 0.0f;
}

float GaussianSplattingPerformanceMonitors::_get_lod_reduction_ratio_pct() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0.0f;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    const Dictionary &stats = snapshot.lod_debug_stats;
    if (stats.has("reduction_ratio")) {
        return 100.0f * (float)stats["reduction_ratio"];
    }
    return 0.0f;
}

int GaussianSplattingPerformanceMonitors::_get_lod_level_0_chunk_count() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    const Dictionary &stats = snapshot.lod_debug_stats;
    if (stats.has("lod_distribution")) {
        Array lod_dist = stats["lod_distribution"];
        return lod_dist.size() > 0 ? (int)lod_dist[0] : 0;
    }
    return 0;
}

int GaussianSplattingPerformanceMonitors::_get_lod_sh_band_3_chunk_count() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    const Dictionary &stats = snapshot.lod_debug_stats;
    if (stats.has("sh_band_distribution")) {
        Array sh_dist = stats["sh_band_distribution"];
        return sh_dist.size() > 3 ? (int)sh_dist[3] : 0;
    }
    return 0;
}

int GaussianSplattingPerformanceMonitors::_get_lod_sh_band_4_chunk_count() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    const Dictionary &stats = snapshot.lod_debug_stats;
    if (stats.has("sh_band_distribution")) {
        Array sh_dist = stats["sh_band_distribution"];
        return sh_dist.size() > 4 ? (int)sh_dist[4] : 0;
    }
    return 0;
}

// Compression Analytics Monitor Getters (Phase 5)
float GaussianSplattingPerformanceMonitors::_get_sh_compression_raw_mb() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0.0f;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.sh_compression_metrics_valid) return 0.0f;
    const SHCompressionMetrics &metrics = snapshot.sh_compression_metrics;
    return (float)metrics.raw_bytes / (1024.0f * 1024.0f);
}

float GaussianSplattingPerformanceMonitors::_get_sh_compression_compressed_mb() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0.0f;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.sh_compression_metrics_valid) return 0.0f;
    const SHCompressionMetrics &metrics = snapshot.sh_compression_metrics;
    return (float)metrics.compressed_bytes / (1024.0f * 1024.0f);
}

float GaussianSplattingPerformanceMonitors::_get_sh_compression_ratio_pct() const {
    GaussianSplatRenderer *renderer = _get_active_splat_renderer(true);
    if (!renderer) return 0.0f;
    const GaussianSplatRenderer::MonitorStreamingSnapshot snapshot =
            _streaming_snapshot_for_monitors(renderer);
    if (!snapshot.sh_compression_metrics_valid) return 0.0f;
    const SHCompressionMetrics &metrics = snapshot.sh_compression_metrics;
    if (metrics.raw_bytes > 0) {
        return 100.0f * (float)metrics.compressed_bytes / (float)metrics.raw_bytes;
    }
    return 0.0f;
}
