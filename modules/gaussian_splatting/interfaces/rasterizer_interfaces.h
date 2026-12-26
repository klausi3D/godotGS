#ifndef GS_RASTERIZER_INTERFACES_H
#define GS_RASTERIZER_INTERFACES_H

#include "core/math/projection.h"
#include "core/math/transform_3d.h"
#include "core/math/vector2i.h"
#include "core/object/ref_counted.h"
#include "core/string/ustring.h"
#include "servers/rendering/rendering_device.h"

#include "gs_raster_thresholds.h"
#include "../renderer/tile_render_types.h"

// Rasterization parameters
struct RasterParams {
    // Rendering device (can override the one from initialization)
    RenderingDevice *device = nullptr;

    // Input buffers
    RID gaussian_buffer;
    RID sorted_indices;
    // Post-cull/visible splat count (must match the size of sorted_indices).
    uint32_t splat_count = 0;
    // Required when sorted_indices stores global Gaussian indices (global composite sort).
    // Only safe to fall back to splat_count when indices are known to be local.
    uint32_t total_gaussians = 0;
    // Required in global sort mode: set from the prefix scan IndirectDispatch.element_count.
    uint32_t overlap_record_count = 0;

    // Transform data
    Transform3D world_to_camera_transform;
    Transform3D camera_to_world_transform; // PERF (#659): Pre-computed inverse to avoid affine_inverse() in render()
    Projection projection;
    // flip_y + the engine's taa_jitter, and deliberately NOT the engine depth
    // correction: GaussianSplatRenderer::build_render_projection(). Before #929
    // this comment claimed a jitter correction that was never applied.
    Projection render_projection;
    Vector2i viewport_size;

    // Optional interactive state
    RID interactive_state_uniform;

    // Rendering options
    int tile_size = 8;
    bool output_is_premultiplied = false;
    float opacity_multiplier = 1.0f;
    float alpha_floor = 0.0f;
    bool force_solid_coverage = false;
    float cull_far_tolerance = 0.05f;
    float tiny_splat_screen_radius = 0.3f;  // Drop subpixel splats to prevent tile overflow (#797)
    float max_conic_aspect = 10.0f;
    float low_pass_filter = gs::RASTER_LOW_PASS_FILTER_DEFAULT; // Screen-space low-pass added to cov2d in projection (px^2)

    // Opacity-aware bounding (FlashGS optimization)
    // When enabled, reduces tile-Gaussian pairs by ~94% using opacity-based radius calculation
    bool opacity_aware_culling = true;
    float visibility_threshold = gs::RASTER_ALPHA_THRESHOLD;
    // Optional per-splat hard cull at projection. Disabled by default; projects
    // can opt into aggressive low-opacity splat removal.
    float alpha_clip = 0.0f;
    bool distance_cull_enabled = true;
    float distance_cull_start = 30.0f;
    float distance_cull_max_rate = 0.5f;

    // LOD blending (LODGE technique) - eliminates popping during LOD transitions
    bool lod_blend_enabled = true;
    float lod_blend_factor = 1.0f;
    float lod_blend_distance = 5.0f;
    // Hotspot-aware pre-raster cull (shared by COUNT and EMIT via tile_counts ping-pong).
    // Disabled by default (threshold == 0) because reading prev_tile_counts from a
    // ping-pong buffer creates a closed-loop oscillator: dense tile receives 5000
    // splats -> EMIT writes 5000 -> next frame prev=5000 > threshold -> pruning fires
    // -> 500 written -> next frame prev=500 < threshold -> pruning skipped -> 5000
    // again. Steady-state oscillation produces dense-tile flicker where the dropped
    // frames look 90% darker. Set both to non-zero (e.g. 4096 and 0.7) to opt in if
    // a future revision adds hysteresis to break the loop.
    uint32_t hotspot_pressure_threshold = 0;
    float hotspot_min_radius_px = 0.0f;

    // Compute raster selection (defaults to global config).
    GaussianSplatting::ComputeRasterPolicy compute_raster_policy = GaussianSplatting::ComputeRasterPolicy::Default;

    // Frame tracking
    uint64_t frame_serial = 0;

    // Instance rotation inverse for SH view direction correction.
    // When a GaussianSplatNode3D has a rotation transform, SH coefficients (stored in
    // original capture coordinates) expect view directions in the same frame.
    Basis instance_rotation_inverse = Basis();
    bool instance_rotation_valid = false;
};

// Debug overlay options
struct RasterDebugOptions {
    bool show_tile_bounds = false;
    bool show_splat_coverage = false;
    bool show_overflow_tiles = false;
    bool show_projection_issues = false;
    bool show_white_albedo = false;
    bool dump_gpu_counters = false;
    bool show_tile_grid = false;
    bool show_density_heatmap = false;
    bool show_performance_hud = false;
    float overlay_opacity = 0.3f;
};

// Debug counter statistics
struct RasterDebugCounters {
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
    uint32_t viewport_bounds_reject = 0;
    uint32_t bbox_integrity_reject = 0;
    uint32_t tile_extent_reject = 0;
    uint32_t success_count = 0;
    uint32_t extreme_conic_count = 0;
    uint32_t index_mismatch_count = 0;
};

// Overflow/rasterization statistics
struct RasterOverflowStats {
    uint32_t overflow_tile_count = 0;
    uint32_t overflow_splats_clamped = 0;
    uint32_t overflow_splats_aggregated = 0;
    uint32_t raster_sample_count = 0;
    uint32_t raster_splats_iterated = 0;
    uint32_t raster_splats_contributed = 0;
    // Per-pixel rejection / break counters from gs_rasterize_pixel(). Populated
    // when GS_COLLECT_RASTER_STATS is compiled into the shader and the
    // sample_raster_stats runtime flag is on (HUD, splat-coverage overlay, or
    // the perf_capture_raster_shader_counters flag).
    uint32_t raster_reject_sorted_idx_oob = 0;
    uint32_t raster_reject_gaussian_idx_oob = 0;
    uint32_t raster_reject_base_opacity = 0;
    uint32_t raster_reject_nan_inf = 0;
    uint32_t raster_reject_weight = 0;
    uint32_t raster_reject_alpha = 0;
    uint32_t raster_reject_index_mismatch = 0;
    uint32_t raster_break_remaining_alpha = 0;
    uint32_t raster_break_final_alpha = 0;
    uint32_t raster_break_subgroup_early_exit = 0;
    uint32_t raster_has_depth = 0;
    uint32_t raster_alpha_sum_q10 = 0;
    // Previously-uninstrumented continue paths that used to lump together as
    // "iterated but not contributed/rejected". Splitting them is what makes
    // the inner-loop cost story actionable.
    uint32_t raster_reject_quadratic = 0;
    uint32_t raster_reject_lod_opacity = 0;
    uint32_t raster_reject_blend_alpha = 0;
    // Frame number when these stats were captured. Used by the auto-tuner to detect
    // stale stats from async GPU readback. 0 means the frame number is unknown.
    uint64_t frame_number = 0;
};

// Render statistics
struct RasterStats {
    uint32_t total_tiles = 0;
    uint32_t tiles_with_overflow = 0;
    uint32_t empty_tiles = 0;
    uint32_t max_splats_in_tile = 0;
    float average_splats_per_tile = 0.0f;
    bool has_rendering_errors = false;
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
    float occupancy_ratio = 0.0f;
    float dense_ratio = 0.0f;
    float overflow_ratio = 0.0f;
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

// Performance timing
struct RasterPerformance {
    float tile_assignment_ms = 0.0f;
    float rasterization_ms = 0.0f;
    float submission_cpu_ms = 0.0f;
    float overlap_count_gpu_ms = 0.0f;
    bool overlap_count_gpu_valid = false;
    float binning_gpu_ms = 0.0f;
    bool binning_gpu_valid = false; // BV-04b: binning (= the emit pass) validity
    float overlap_emit_gpu_ms = 0.0f;
    bool overlap_emit_gpu_valid = false;
    float overlap_sort_gpu_ms = 0.0f;
    bool overlap_sort_gpu_valid = false;
    float overlap_sort_cpu_dispatch_ms = 0.0f;
    bool overlap_sort_cpu_dispatch_valid = false;
    float raster_gpu_ms = 0.0f;
    bool raster_gpu_valid = false;
    float prefix_gpu_ms = 0.0f;
    bool prefix_gpu_valid = false;
    float prefix_cpu_sync_fallback_ms = 0.0f;
    bool prefix_cpu_sync_fallback_valid = false;
    float resolve_gpu_ms = 0.0f;
    bool resolve_gpu_valid = false;
    float frame_gpu_ms = 0.0f;
    bool frame_gpu_valid = false;
    uint64_t sort_sync_fallback_count = 0;
    uint64_t timing_frame_serial = 0;
    uint32_t timing_frames_behind = 0;
    uint32_t raster_pipeline_reformats = 0;
    // BV-04b: every pass of the frame (cull .. composite) with measurement frame serials and the
    // newest same-frame breakdown.
    GaussianSplatting::GpuPassTiming::PassTimingSnapshot pass_timing;
    // BV-04b: records per splat per HLOD level (last sampled HLOD-route frame).
    GaussianSplatting::HlodLevelRecordSample hlod_level_records;
};

// Rasterization result
struct RasterResult {
    RID output_texture;
    RID depth_texture;
    RenderingDevice *output_owner = nullptr;
    RenderingDevice *depth_owner = nullptr;
    bool success = false;
    bool has_depth = false;
    bool depth_copy_compatible = false;
};

// Pure abstract interface for rasterization implementations
class IRasterizer {
public:
    virtual ~IRasterizer() = default;

    // Lifecycle
    virtual Error initialize(RenderingDevice *p_device, const Vector2i &p_initial_viewport = Vector2i(),
            int p_tile_size = -1, RD::DataFormat p_format = RD::DATA_FORMAT_MAX) = 0;
    virtual void shutdown() = 0;
    virtual bool is_ready() const = 0;

    // Rendering
    virtual RasterResult render(const RasterParams &p_params) = 0;
    virtual Error resize(const Vector2i &p_size, RD::DataFormat p_format = RD::DATA_FORMAT_MAX) = 0;

    // Output configuration
    virtual void set_output_format(RD::DataFormat p_format) = 0;
    virtual RD::DataFormat get_output_format() const = 0;

    // Output access
    virtual RID get_output_texture() const = 0;
    virtual RID get_depth_texture() const = 0;
    // Same size as the output. Its alpha is the normalized linear depth at which the front-to-back coverage of the pixel
    // reaches one half (the mean depth where it never does); get_depth_texture() has the depth of the nearest splat.
    virtual RID get_normal_depth_texture() const = 0;
    virtual RenderingDevice *get_output_texture_owner() const = 0;
    virtual RenderingDevice *get_depth_texture_owner() const = 0;
    virtual bool has_depth_output() const = 0;

    // Debug options
    virtual void set_debug_options(const RasterDebugOptions &p_options) = 0;
    virtual RasterDebugOptions get_debug_options() const = 0;

    // Statistics
    virtual RasterDebugCounters get_debug_counters() const = 0;
    virtual RasterOverflowStats get_overflow_stats() const = 0;
    virtual RasterStats get_render_stats() const = 0;
    virtual RasterPerformance get_performance() const = 0;

    // Configuration
    virtual int get_tile_size() const = 0;
    virtual Vector2i get_tile_grid_size() const = 0;
    virtual int get_tile_splat_capacity() const = 0;
    virtual int get_tile_count() const = 0;
    virtual bool is_depth_copy_compatible() const = 0;

    // Frame management
    virtual void set_frame_serial(uint64_t p_serial) = 0;

    // GPU timing
    virtual void resolve_gpu_timestamps_async() = 0;

    // Debug mode
    virtual void set_resolve_debug_mode(int p_mode) = 0;

    // Advanced debug access (for diagnostic tools)
    virtual RID get_debug_counter_buffer() const = 0;
    virtual Vector<uint32_t> get_tile_density_snapshot() const = 0;

    // Implementation info
    virtual String get_name() const = 0;
};

#endif // GS_RASTERIZER_INTERFACES_H
