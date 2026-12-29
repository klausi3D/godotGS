#[compute]

#version 450

#include "includes/platform_compat.glsl"

#ifndef TILE_SIZE
#define TILE_SIZE GS_TILE_SIZE
#endif
#ifndef SPLATS_PER_TILE
#define SPLATS_PER_TILE GS_TILE_SPLAT_CAPACITY
#endif
#include "includes/tile_projection_common.glsl"

#include "includes/gs_instance_layout.glsl"

// ============================================================================
// Shared memory requirement
// ============================================================================
// This shader allocates shared memory for tile-local splat caching:
//   gs_shared_sorted_values:         SPLATS_PER_TILE * 4 bytes  (uint array)
//   gs_shared_projected_gaussians:   SPLATS_PER_TILE * sizeof(ProjectedGaussian) bytes
//     ProjectedGaussian = 10 uints = 40 bytes (or 9 uints = 36 bytes with GS_PACKED_STAGE_DATA;
//     both grew by one word when the screen centre became raw fp32, #1153)
//   + 4 scalar shared uints = 16 bytes
//
// Total shared memory (default, unpacked): SPLATS_PER_TILE * 44 + 16 bytes
//   e.g. 1024 * 44 + 16 = 45,072 bytes
// Vulkan minimum guaranteed: 16,384 bytes (most desktop GPUs: 32,768-65,536).
// The C++ code that compiles this shader should query maxComputeSharedMemorySize
// at compile time and warn if the requirement exceeds the device limit.
// ============================================================================

#define GS_TILE_RASTER_USE_SHARED 1
#define GS_TILE_RASTER_SHARED_PAYLOAD 1

layout(local_size_x = GS_TILE_LOCAL_SIZE_X, local_size_y = GS_TILE_LOCAL_SIZE_Y, local_size_z = 1) in;

struct Gaussian {
    vec3 position;
    float opacity;

    vec3 scale;
    // Explicit padding, NOT a data lane. std430 aligns vec3 to 16 bytes, so
    // `rotation` sits at offset 32 either way; this holds the host struct to
    // the same offset. Previously `area`, which no shader ever read.
    uint semantic;  // std430 keeps rotation at offset 32; was `area` (never read)

    vec4 rotation;

    vec4 sh_dc;
    uint sh_encoded[24];  // #1054: raw SNORM10 SH words; uint (not float) so no driver can flush them as denormals

    vec3 normal;

    uint sh_metadata;
};

layout(set = 0, binding = 0, std430) readonly buffer GaussianBuffer {
    Gaussian gaussians[];
} gaussian_buffer;

layout(set = 0, binding = 1, std430) readonly buffer SortedIndices {
    uint indices[];
} sorted_indices;

layout(set = 0, binding = 12, std430) readonly buffer SplatRefBuffer {
    SplatRefGPU splat_refs[];
} splat_ref_buffer;

layout(set = 0, binding = 2, std430) readonly buffer TileRanges {
    uvec2 ranges[];
} tile_ranges;

layout(set = 0, binding = 3, std430) buffer OverflowStatisticsBuffer {
    uint overflow_tile_count;
    uint overflow_splats_clamped;
    uint overflow_splats_aggregated;
    uint raster_sample_count;
    uint raster_splats_iterated;
    uint raster_splats_contributed;
    uint raster_reject_sorted_idx_oob;
    uint raster_reject_gaussian_idx_oob;
    uint raster_reject_base_opacity;
    uint raster_reject_nan_inf;
    uint raster_reject_weight;
    uint raster_reject_alpha;
    uint raster_break_remaining_alpha;
    uint raster_break_final_alpha;
    uint raster_has_depth;
    uint raster_alpha_sum_q10;
    uint raster_reject_index_mismatch;
    uint raster_break_subgroup_early_exit;  // Tiles where all pixels were alpha-saturated
    uint raster_reject_quadratic;     // quadratic > GS_RASTER_ALPHA_REJECT_Q (spatial extent)
    uint raster_reject_lod_opacity;   // base_opacity * lod_blend <= GS_RASTER_ALPHA_THRESHOLD
    uint raster_reject_blend_alpha;   // blend_alpha <= 0 after remaining-alpha multiply
    uint overflow_drop_signal;        // C4b (G4): sticky drop flag; layout-parity with the
                                      // host mirror + tile_binning.glsl. Written here
                                      // only by the per-tile raster cap (#1137).
    // #1457/#1461: per-frame words after the signal (no earlier offset moves).
    uint raster_cap_dropped_records;  // records past GS_MAX_RASTER_SPLATS_PER_TILE (subset of overflow_splats_clamped)
    uint max_tile_records;            // atomicMax: most records COUNT reserved for any tile
    uint max_tile_key;                // atomicMax: gs_pack_max_tile_key(records, tile index)
    uint distance_cull_dropped_splats; // written by tile binning only (layout parity)
} overflow_stats;

layout(set = 0, binding = 4, std430) readonly buffer ProjectionBuffer {
    ProjectedGaussian projected_gaussians[];
} projection_buffer;

layout(set = 0, binding = 5, std430) readonly buffer SortedValues {
    uint values[];
} sorted_values;

// GPU indirect dispatch buffer - provides current-frame element_count
// This avoids using the stale CPU uniform params.overlap_record_count
layout(set = 0, binding = 6, std430) readonly buffer IndirectDispatch {
    uint dispatch_x;
    uint dispatch_y;
    uint dispatch_z;
    uint element_count;  // Current-frame overlap record count from GPU
    uint overflow_flag;
    uint unclamped_total;
} indirect_dispatch;

#include "includes/gs_render_params.glsl"

layout(set = 1, binding = 1, std140) uniform InteractiveState {
    vec4 state_params;
    vec4 highlight_color;
    vec4 outline_color;
} interactive_state;

layout(set = 2, binding = 0, rgba8) writeonly uniform image2D out_color_image;
layout(set = 2, binding = 1, r32f) writeonly uniform image2D out_depth_image;
layout(set = 2, binding = 2, rgba16f) writeonly uniform image2D out_normal_image;

shared uint gs_shared_sorted_values[SPLATS_PER_TILE];
shared uint gs_shared_range_start;
shared uint gs_shared_splat_count;
shared uint gs_shared_total_splat_count;
shared uint gs_shared_original_splat_count;
#ifdef GS_TEST_RASTER_CONTINUATION_LIMIT
shared uint gs_shared_active_pixels;
#else
shared uint gs_shared_all_saturated;
#endif
#ifdef GS_TILE_RASTER_SHARED_PAYLOAD
shared ProjectedGaussian gs_shared_projected_gaussians[SPLATS_PER_TILE];
#endif

#include "includes/tile_raster_common.glsl"

// Compute entry point for tile-local batched rasterization.
void main() {
    ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
    // ALL threads must participate in barrier() and cooperative shared memory loads.
    // Early return before barrier is undefined behavior in GLSL compute shaders.
    bool in_viewport = pixel.x < int(params.viewport_size.x) && pixel.y < int(params.viewport_size.y);

    if (gl_LocalInvocationIndex == 0) {
        ivec2 tile_coord = ivec2(gl_WorkGroupID.xy);
        ivec2 tile_count = ivec2(max(params.tile_count, vec2(1.0)));
        tile_coord = clamp(tile_coord, ivec2(0), tile_count - ivec2(1));

        uint tiles_x = uint(tile_count.x);
        uint tile_idx = uint(tile_coord.y) * tiles_x + uint(tile_coord.x);

        uvec2 range = tile_ranges.ranges[tile_idx];
        uint range_start = range.x;
        uint total_splat_count = range.y;
        uint original_splat_count = total_splat_count;
        // Use GPU's current-frame element_count, capped to the actual sorted_values buffer capacity.
        uint record_count = gs_get_clamped_overlap_record_count();
        // #1461: the tile's record demand (COUNT's reservation), before any clamp.
        if (total_splat_count > 0u) {
            atomicMax(overflow_stats.max_tile_records, total_splat_count);
            atomicMax(overflow_stats.max_tile_key, gs_pack_max_tile_key(total_splat_count, tile_idx));
        }
        // #1457: records this clamp loses, by the shared accounting (the host tests run the same text).
        uint unreadable_records = gs_raster_unreadable_written_records(range_start, total_splat_count,
                indirect_dispatch.element_count, record_count);
        if (unreadable_records > 0u) {
            atomicAdd(overflow_stats.overflow_splats_clamped, unreadable_records);
        }
        if (range_start >= record_count) {
            if (total_splat_count > 0u) {
                atomicAdd(overflow_stats.overflow_tile_count, 1u);
            }
            total_splat_count = 0u;
        } else {
            uint available_records = record_count - range_start;
            if (total_splat_count > available_records) {
                total_splat_count = available_records;
            }
        }
        gs_shared_range_start = range_start;
        gs_shared_total_splat_count = total_splat_count;
        gs_shared_original_splat_count = original_splat_count;
    }
    barrier();

    uint range_start = gs_shared_range_start;
    uint splat_count = gs_shared_total_splat_count;
    uint original_splat_count = gs_shared_original_splat_count;
#ifdef GS_MAX_RASTER_SPLATS_PER_TILE
#ifndef GS_TEST_RASTER_CONTINUATION_LIMIT
    if (gl_LocalInvocationIndex == 0 && splat_count > uint(GS_MAX_RASTER_SPLATS_PER_TILE)) {
        atomicAdd(overflow_stats.overflow_tile_count, 1u);
        atomicAdd(overflow_stats.overflow_splats_clamped, splat_count - uint(GS_MAX_RASTER_SPLATS_PER_TILE));
        atomicAdd(overflow_stats.raster_cap_dropped_records, splat_count - uint(GS_MAX_RASTER_SPLATS_PER_TILE));
        // #1137: the records past the cap are the farthest of the tile and are not drawn.
        // Raise the resident C4b drop signal so production warns instead of dropping silently.
        atomicOr(overflow_stats.overflow_drop_signal, GS_OVERFLOW_DROP_RASTER_TILE_CAP);
    }
#endif
    splat_count = min(splat_count, uint(GS_MAX_RASTER_SPLATS_PER_TILE));
#ifdef GS_TEST_RASTER_CONTINUATION_LIMIT
    // #1541: charge each sorted load once and every pixel that can inspect
    // it once. Even a pixel finishing mid-batch pays for that entire batch.
    // Edge tiles receive no credit for out-of-viewport invocations.
    ivec2 extent = clamp(ivec2(params.viewport_size) - ivec2(gl_WorkGroupID.xy * gl_WorkGroupSize.xy),
            ivec2(0), ivec2(gl_WorkGroupSize.xy));
    uint active_pixels = uint(extent.x * extent.y);
    uint budget = splat_count * (active_pixels + 1u);
#endif
#endif
    uint local_invocations = gl_WorkGroupSize.x * gl_WorkGroupSize.y;
    uint local_index = gl_LocalInvocationIndex;
    vec2 frag_coord = vec2(pixel) + vec2(0.5);

    // ========================================================================
    // Multi-pass batched rasterization
    // ========================================================================
    // Process splats in batches of SPLATS_PER_TILE.  Each batch is cooperatively
    // loaded into shared memory so that ALL reads hit the fast shared path.
    // Per-pixel blending state is carried across batches.  The workgroup exits
    // early once all pixels in the tile are alpha-saturated.

    // Per-pixel state carried across batches
    vec4 final_color = vec4(0.0);
    float final_depth = 1.0;
    float weighted_depth = 0.0;
    float half_depth = -1.0; // Below zero until the coverage reaches one half.
    vec3 final_normal = vec3(0.0);
    bool has_depth = false;
    bool pixel_saturated = false;

    // Pre-compute per-pixel invariants
    vec2 pixel_center = frag_coord - vec2(0.5) + vec2(0.5); // == frag_coord
    float lod_blend = gs_get_lod_blend_factor();
    vec3 pixel_dither = gs_dither_noise_rgb(pixel_center) * GS_DITHER_AMPLITUDE;
    float highlight_strength = interactive_state.state_params.x;
    float outline_width = interactive_state.state_params.y;
    uint render_state = uint(interactive_state.state_params.z + 0.5);
    // Scene-depth clip limit (slice D): one fetch + conversion per pixel. The helper
    // has no barriers, so gating on in_viewport is safe for workgroup uniformity.
    float scene_clip_limit = in_viewport ? gs_scene_clip_limit(pixel_center) : GS_SCENE_CLIP_DISABLED;

#ifdef GS_COLLECT_RASTER_STATS
    bool sample_raster_stats = in_viewport && gs_should_sample_raster_stats(pixel_center);
    GSRasterStatsCounters raster_stats;
    gs_reset_raster_stats(raster_stats);
#endif

    for (uint batch_start = 0u; batch_start < splat_count;) {
        uint batch_end = min(batch_start + uint(SPLATS_PER_TILE), splat_count);
        uint batch_size = batch_end - batch_start;

        // Cooperative shared memory load for this batch
        if (gl_LocalInvocationIndex == 0) {
            gs_shared_splat_count = batch_size;
        }
        barrier();

        // #1050: reset the early-exit flag only AFTER the barrier above. Every
        // invocation reads the previous batch's flag at the bottom of the loop, and
        // this barrier is the first point at which all of them are known to have
        // done so. Resetting it before the barrier let invocation 0 overwrite the
        // flag while a lagging invocation had not read it yet; that invocation then
        // left the loop alone and the rest of the workgroup reached barrier() in
        // non-uniform control flow (undefined behaviour). The reset still precedes
        // the next barrier, which orders it before this batch's atomic writes.
        if (gl_LocalInvocationIndex == 0) {
#ifdef GS_TEST_RASTER_CONTINUATION_LIMIT
            gs_shared_active_pixels = 0u;
#else
            gs_shared_all_saturated = 1u;
#endif
        }

        for (uint i = local_index; i < batch_size; i += local_invocations) {
            uint sorted_idx = sorted_values.values[range_start + batch_start + i];
            gs_shared_sorted_values[i] = sorted_idx;
#ifdef GS_TILE_RASTER_SHARED_PAYLOAD
            if (sorted_idx < gs_get_visible_gaussian_count()) {
                gs_shared_projected_gaussians[i] = projection_buffer.projected_gaussians[sorted_idx];
            }
#endif
        }
        barrier();

        // Per-pixel: rasterize this batch from shared memory
        if (in_viewport && !pixel_saturated) {
            pixel_saturated = gs_rasterize_splat_batch(
                    pixel_center, batch_size, scene_clip_limit, lod_blend, pixel_dither,
                    highlight_strength, outline_width, render_state,
                    final_color, final_depth, weighted_depth, half_depth, final_normal, has_depth
#ifdef GS_COLLECT_RASTER_STATS
                    ,
                    sample_raster_stats, raster_stats
#endif
                    );
            if (!pixel_saturated) {
#ifdef GS_TEST_RASTER_CONTINUATION_LIMIT
                atomicAdd(gs_shared_active_pixels, 1u);
#else
                atomicAnd(gs_shared_all_saturated, 0u);
#endif
            }
        }
        barrier();

        // The active count is workgroup-uniform after the barrier. Its next
        // reset, like the default flag's, follows the next iteration's barrier.
#ifdef GS_TEST_RASTER_CONTINUATION_LIMIT
        if (gs_shared_active_pixels == 0u) {
            // No new credit for an early exit. Keep reporting the original
            // cap tail unless we actually loaded further sorted records.
            splat_count = min(splat_count, max(batch_end, uint(GS_MAX_RASTER_SPLATS_PER_TILE)));
            break;
        }
        if (gs_shared_total_splat_count > uint(GS_MAX_RASTER_SPLATS_PER_TILE) &&
                batch_start < uint(GS_MAX_RASTER_SPLATS_PER_TILE)) {
            budget -= batch_size * (active_pixels + 1u);
            active_pixels = gs_shared_active_pixels;
            if (batch_end == uint(GS_MAX_RASTER_SPLATS_PER_TILE)) {
                // Extend once. The active set can only shrink. Charging the
                // entire continuation at its current size bounds all visits.
                uint paid_end = batch_end + budget / (active_pixels + 1u);
                splat_count = min(gs_shared_total_splat_count, min(paid_end, uint(GS_TEST_RASTER_CONTINUATION_LIMIT)));
            }
        }
        // An explicit cap may end partway through the shared cache window.
        batch_start = batch_end;
#else
        if (gs_shared_all_saturated != 0u) {
            break;
        }
        batch_start += uint(SPLATS_PER_TILE);
#endif
    }
#ifdef GS_TEST_RASTER_CONTINUATION_LIMIT
    // Only the readable suffix is a raster loss. Availability was charged above.
    if (gl_LocalInvocationIndex == 0 && gs_shared_total_splat_count > splat_count) {
        atomicAdd(overflow_stats.overflow_tile_count, 1u);
        atomicAdd(overflow_stats.overflow_splats_clamped, gs_shared_total_splat_count - splat_count);
        atomicAdd(overflow_stats.raster_cap_dropped_records, gs_shared_total_splat_count - splat_count);
        atomicOr(overflow_stats.overflow_drop_signal, GS_OVERFLOW_DROP_RASTER_TILE_CAP);
    }
#endif

    // Out-of-viewport threads participated in barriers above; now exit.
    if (!in_viewport) {
        return;
    }

#ifdef GS_COLLECT_RASTER_STATS
    gs_flush_raster_stats(sample_raster_stats, raster_stats, has_depth, final_color.a);
#endif

    // ========================================================================
    // Output
    // ========================================================================
    float depth_out = has_depth ? final_depth : 1.0;

    // Debug overlay paths (same as gs_rasterize_pixel finalization)
    bool debug_tile_grid = params.debug_flags.x > 0.5;
    bool debug_tiles = params.debug_flags.z > 0.5;
    bool debug_projection = params.debug_flags.w > 0.5;
    bool debug_density_heatmap = params.debug_overlay_flags.x > 0.5;
    bool debug_depth_visualization = params.debug_overlay_flags.y > 0.5;

    // #832: debug_flags.w (show_projection_issues) was never read here even
    // though compute raster is the default path, so the flag reached the UBO
    // and produced nothing. Same precedence as gs_rasterize_pixel: the tile
    // debug overlay wins when both are enabled.
    if (!debug_tiles && debug_projection) {
        imageStore(out_color_image, pixel,
                vec4(gs_projection_debug_color(frag_coord, max(params.viewport_size, vec2(1.0))), 1.0));
        imageStore(out_depth_image, pixel, vec4(0.0, 0.0, 0.0, 0.0));
        imageStore(out_normal_image, pixel, vec4(0.0));
        return;
    }

    if (debug_tiles) {
        vec3 debug_color = vec3(0.0, 0.0, 0.3);
        float avg_records = max(1.0, float(gs_get_clamped_overlap_record_count()) / max(1.0, params.tile_count.x * params.tile_count.y));
        float occupancy = clamp(float(splat_count) / avg_records, 0.0, 4.0) * 0.25;
        bool tile_clamped = original_splat_count > splat_count;
        if (original_splat_count == 0u) {
            debug_color = vec3(0.0, 0.0, 0.3);
        } else if (tile_clamped) {
            debug_color = vec3(0.85, 0.1, 0.1);
        } else if (!has_depth) {
            debug_color = vec3(0.7, 0.0, 0.7);
        } else {
            debug_color = vec3(0.05, 0.2 + 0.8 * occupancy, 0.05);
        }
        vec2 tile_uv = fract(frag_coord / float(TILE_SIZE));
        float edge = 1.0 / float(TILE_SIZE);
        bool on_edge = (tile_uv.x < edge) || (tile_uv.x > (1.0 - edge)) || (tile_uv.y < edge) || (tile_uv.y > (1.0 - edge));
        if (on_edge) { debug_color *= 0.35; }
        if (debug_tile_grid) { debug_color = gs_apply_tile_grid(frag_coord, debug_color, params.debug_overlay_opacity); }
        imageStore(out_color_image, pixel, vec4(debug_color, 1.0));
        imageStore(out_depth_image, pixel, vec4(1.0, 0.0, 0.0, 0.0));
        imageStore(out_normal_image, pixel, vec4(0.0));
        return;
    }

    if (debug_density_heatmap) {
        float avg_records = max(1.0, float(gs_get_clamped_overlap_record_count()) / max(1.0, params.tile_count.x * params.tile_count.y));
        float density = clamp(float(splat_count) / avg_records, 0.0, 4.0) * 0.25;
        vec3 heat_color = gs_spectral_heatmap(density);
        if (debug_tile_grid) { heat_color = gs_apply_tile_grid(frag_coord, heat_color, params.debug_overlay_opacity); }
        imageStore(out_color_image, pixel, vec4(heat_color, 1.0));
        imageStore(out_depth_image, pixel, vec4(depth_out, 0.0, 0.0, 0.0));
        imageStore(out_normal_image, pixel, vec4(0.0));
        return;
    }

    if (debug_depth_visualization) {
        float depth_range = max(params.far_plane - params.near_plane, 0.001);
        float depth_norm = clamp((depth_out - params.near_plane) / depth_range, 0.0, 1.0);
        vec3 depth_color = gs_spectral_heatmap(1.0 - depth_norm);
        if (debug_tile_grid) { depth_color = gs_apply_tile_grid(frag_coord, depth_color, params.debug_overlay_opacity); }
        imageStore(out_color_image, pixel, vec4(depth_color, 1.0));
        imageStore(out_depth_image, pixel, vec4(depth_out, 0.0, 0.0, 0.0));
        imageStore(out_normal_image, pixel, vec4(0.0));
        return;
    }

    // Production path
    if (splat_count == 0u || !has_depth) {
        imageStore(out_color_image, pixel, vec4(0.0));
        imageStore(out_depth_image, pixel, vec4(1.0, 0.0, 0.0, 0.0));
        imageStore(out_normal_image, pixel, vec4(0.0));
        return;
    }

    float coverage_alpha = final_color.a;
    float dithered_alpha = clamp(final_color.a + pixel_dither.r, 0.0, 1.0);
    if (final_color.a > 0.0) {
        final_color.rgb *= dithered_alpha / final_color.a;
    }
    final_color.a = dithered_alpha;
    if (params.force_solid_coverage != 0u) {
        final_color.a = max(final_color.a, params.alpha_floor);
    }
    if (debug_tile_grid) {
        final_color.rgb = gs_apply_tile_grid(frag_coord, final_color.rgb, params.debug_overlay_opacity);
    }
    vec3 output_normal = vec3(0.0);
    float lighting_depth = depth_out;
    if (coverage_alpha > 1e-6) {
        vec3 normal_candidate = final_normal / coverage_alpha;
        if (dot(normal_candidate, normal_candidate) > 1e-6) {
            output_normal = normalize(normal_candidate);
        }
        // The depth where the front-to-back coverage reaches one half (the mean if it never does). A few percent of far splats
        // behind a nearly solid surface must not pull this depth away from the surface: Godot's transparent objects are
        // sorted against it (#1859).
        lighting_depth = clamp(half_depth >= 0.0 ? half_depth : weighted_depth / coverage_alpha, 0.0, 1.0);
    }
    imageStore(out_color_image, pixel, clamp(final_color, vec4(0.0), vec4(1.0)));
    imageStore(out_depth_image, pixel, vec4(depth_out, 0.0, 0.0, 0.0));
    imageStore(out_normal_image, pixel, vec4(output_normal, lighting_depth));
}
