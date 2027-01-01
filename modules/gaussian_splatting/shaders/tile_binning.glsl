// tile_binning.glsl — Tile-based Gaussian binning compute shader.
//
// Core projection, tile overlap counting (COUNT pass), and sort-key emission
// (EMIT pass) for the tile-based Gaussian Splatting renderer.
//
// Extracted helper includes (ISSUE-030):
//   includes/gs_sh_binning.glsl       — SH metadata, basis, evaluation
//   includes/gs_eigen_binning.glsl    — EigenInfo, compute_eigen, opacity-aware sigma
//   includes/gs_quat_utils.glsl       — quaternion_to_matrix (no-normalize), rotate, mul
//   includes/gs_culling_utils.glsl    — distance culling, hashing, overlap filter

#[compute]

#version 450
#define GS_GAME_1_CAPTURE_BINDING 27
#include "includes/gs_game_1_capture.glsl"

#include "includes/platform_compat.glsl"

#ifndef TILE_SIZE
#define TILE_SIZE GS_TILE_SIZE
#endif

#ifndef SPLATS_PER_TILE
#define SPLATS_PER_TILE GS_TILE_SPLAT_CAPACITY
#endif

#include "includes/tile_projection_common.glsl"

#include "includes/gs_instance_layout.glsl"
#define GS_REGION_BINDING 26
#include "includes/gs_region_override.glsl"
#include "includes/gs_splat_identity.glsl"
#include "includes/gs_camera_relative.glsl"
#include "includes/gs_alpha_threshold.glsl"
#include "includes/quantization_dequant.glsl"

#include "includes/gs_render_params.glsl"
#include "includes/gs_deformation.glsl"

// Define GS_COMPUTE_SHADER to enable compute shader compatibility shim
// for gl_FragCoord (used in Godot's scene_forward_lights_inc.glsl)
#define GS_COMPUTE_SHADER
#include "includes/gs_lighting_bridge.glsl"
#include "includes/gs_directional_shadow.glsl"
#include "includes/gs_lighting_common.glsl"
#include "includes/gs_srgb.glsl"

#ifndef GS_SORT_KEY_BITS
#define GS_SORT_KEY_BITS 64
#define GS_SORT_TILE_BITS 32
#define GS_SORT_DEPTH_BITS 32
#endif

#ifndef GS_SORT_TIE_BITS
#define GS_SORT_TIE_BITS 0
#endif

layout(local_size_x = GS_DISPATCH_LOCAL_SIZE_X, local_size_y = 1, local_size_z = 1) in;

struct Gaussian {
    vec3 position;
    float opacity;

    vec3 scale;
    // Per-splat semantic word (ADR dynamics 6.2.1; bits in includes/gs_semantic.glsl).
    // std430 aligns vec3 to 16 bytes, so `rotation` sits at offset 32 either way;
    // the word fills the slot that was padding (and before that `area`).
    uint semantic;  // std430 keeps rotation at offset 32; was `area` (never read)

    vec4 rotation; // Quaternion

    vec4 sh_dc;
    uint sh_encoded[24];  // #1054: raw SNORM10 SH words; uint (not float) so no driver can flush them as denormals

    vec3 normal;

    uint sh_metadata;     // packed SH layout metadata
};


const float GAUSSIAN_EPSILON = 1e-6;
// MIN_VARIANCE must ensure: sqrt(MIN_VARIANCE) * MAX_SIGMA >= MIN_SPLAT_RADIUS
// With MIN_SPLAT_RADIUS=0.1 and MAX_SIGMA=3.33: need sqrt(MIN_VARIANCE) >= 0.0301.
// Using 0.002 gives sqrt(0.002)=0.0447, yielding min_radius = 0.149 pixels at MAX_SIGMA=3.33.
const float MIN_VARIANCE = 0.002;
// Derived from GS_RASTER_ALPHA_THRESHOLD so binning includes the same support
// the rasterizer will accept. Letting these constants drift creates moving
// tile-boundary bands; making raster looser than binning drops visible tails,
// while making raster wider than the reference threshold blurs fine detail.
const float MAX_SIGMA = GS_RASTER_MAX_SIGMA;

#include "includes/gs_sh_binning.glsl"
#include "includes/gs_eigen_binning.glsl"

#if defined(USE_QUANTIZED_GAUSSIANS)
layout(set = 0, binding = 0, std430) readonly buffer AtlasGaussianBuffer {
    GaussianQuantized gaussians[];
} atlas_gaussian_buffer;
#else
layout(set = 0, binding = 0, std430) readonly buffer AtlasGaussianBuffer {
    Gaussian gaussians[];
} atlas_gaussian_buffer;
#endif

layout(set = 0, binding = 1, std430) readonly buffer SortedIndices {
    uint indices[];
} sorted_indices;

#if defined(GS_TILE_IDENTITY_ORDER) && !defined(GS_TILE_GLOBAL_SORT_COUNT_PASS)
// Unsorted depth keys: low word is the logical identity written with each compacted splat.
layout(set = 0, binding = 28, std430) readonly buffer DepthIdentityKeys {
    uvec2 keys[];
} depth_identity;
#endif

layout(set = 0, binding = 12, std430) readonly buffer SplatRefBuffer {
    SplatRefGPU splat_refs[];
} splat_ref_buffer;

layout(set = 0, binding = 13, std430) readonly buffer InstanceBuffer {
    InstanceDataGPU instances[];
} instance_buffer;

// Per-instance color grading sibling SSBO. Parallel rows to instance_buffer, indexed
// by splat_ref.instance_id. Populated by GaussianSplatSceneDirector::
// build_instance_grading_buffer_for_renderer.
layout(set = 0, binding = 20, std430) readonly buffer InstanceGradingBuffer {
    InstanceGradingGPU gradings[];
} instance_grading_buffer;

#if defined(USE_QUANTIZED_GAUSSIANS)
layout(set = 0, binding = 14, std430) readonly buffer QuantizationChunkBuffer {
    ChunkQuantization chunks[];
} quantization_buffer;
#endif

#if defined(USE_QUANTIZED_GAUSSIANS) || defined(GS_HLOD_RELATIVE_PAYLOAD)
layout(set = 0, binding = 18, std430) readonly buffer ChunkMetaBuffer {
    ChunkMetaGPU chunk_meta[];
} chunk_meta_buffer;
#endif

#if defined(GS_HLOD_RELATIVE_PAYLOAD)
layout(set = 0, binding = 25, std430) readonly buffer HlodPageOwnerBuffer {
    uint owners[];
} hlod_page_owner;
layout(set = 0, binding = 23, std430) readonly buffer HlodDrawEntryBuffer {
    uint draw_entries[];
} hlod_draw_entry_buffer;
layout(set = 0, binding = 22, std430) readonly buffer HlodDrawListBuffer {
    DrawnNodeGPU entries[];
} hlod_draw_list_buffer;
#if defined(GS_TILE_GLOBAL_SORT_EMIT_PASS)
// BV-04b: records per splat per HLOD level. Per splat that reaches the emit loop, the overlap
// records it emitted and 1 are added to the slot of its draw record's level
// (gs_hlod_level_stat_slot). Host mirror: HlodLevelRecordStatsGPU (renderer/gaussian_gpu_layout.h);
// cleared with the per-frame debug counters and read back by an always-on async poll.
layout(set = 0, binding = 24, std430) buffer HlodLevelRecordStats {
    uint records[GS_HLOD_LEVEL_STAT_SLOTS];
    uint splats[GS_HLOD_LEVEL_STAT_SLOTS];
} hlod_level_stats;
#endif
#endif

layout(set = 0, binding = 15, std430) readonly buffer InstanceIndirectDispatch {
    uint dispatch_xyz[3];
    uint element_count;
    uint overflow_flag;
    uint unclamped_total;
} instance_indirect;

// Former sub-pixel hysteresis history: no longer read or written since the sub-pixel cull became thinning (#1851). The
// host still binds it; the buffer goes in a follow-up.
layout(set = 0, binding = 16, std430) buffer SubpixelHistory {
    uint entries[];
} subpixel_history;

// Per-frame subpixel visibility (COUNT computes, EMIT consumes).
layout(set = 0, binding = 17, std430) buffer SubpixelVisibility {
    uint visible[];
} subpixel_visibility;

#ifdef GS_RECORD_LOSS_CAPTURE
layout(set = 0, binding = 21, std430) buffer RecordLossCapture { uint words[]; } membership_capture;
layout(set = 1, binding = 1, std140) uniform RecordLossControl { uvec4 selection; uvec4 bounds; } membership_control;
// Host TileMembershipCapture:160 header + 2*236 params + eight uint words/tile.
const uint GS_LOSS_COUNTS = 632u;
const uint GS_LOSS_ATTEMPTS = GS_LOSS_COUNTS + 5u * 65536u;
const uint GS_LOSS_LOCAL = GS_LOSS_COUNTS + 6u * 65536u;
const uint GS_LOSS_GLOBAL = GS_LOSS_COUNTS + 7u * 65536u;
void gs_loss_increment(uint word, uint overflow_bit) {
    if (atomicAdd(membership_capture.words[word], 1u) == 0xffffffffu) {
        atomicOr(membership_capture.words[10], overflow_bit);
    }
}
void gs_membership_append(uint tile, uint global_id, uint ref_id, uint atlas_id, uint instance_id, uint packed_atlas) {
#ifdef GS_TILE_GLOBAL_SORT_EMIT_PASS
    if (membership_control.selection.x != 3u) { return; }
    if (tile >= min(membership_control.bounds.y, 65536u)) {
        atomicOr(membership_capture.words[10], 128u); return;
    }
    gs_loss_increment(GS_LOSS_ATTEMPTS + tile, 4u);
#endif
}
void gs_membership_drop(uint tile, uint global_id, uint ref_id, uint atlas_id, uint instance_id,
        uint packed_atlas, uint local_offset, uvec2 range, bool local_drop) {
    if (membership_control.selection.x != 3u) { return; }
    if (tile >= min(membership_control.bounds.y, 65536u)) {
        atomicOr(membership_capture.words[10], 128u); return;
    }
    gs_loss_increment((local_drop ? GS_LOSS_LOCAL : GS_LOSS_GLOBAL) + tile, local_drop ? 8u : 16u);
    gs_loss_increment(local_drop ? 11u : 12u, local_drop ? 32u : 64u);
    if (!local_drop || atomicCompSwap(membership_capture.words[13], 0u, 1u) != 0u) { return; }
    membership_capture.words[14] = tile;
    membership_capture.words[15] = global_id;
    membership_capture.words[16] = ref_id;
    membership_capture.words[17] = atlas_id;
    membership_capture.words[18] = instance_id;
    membership_capture.words[19] = local_offset;
    membership_capture.words[20] = range.x;
    membership_capture.words[21] = range.y;
    membership_capture.words[22] = membership_control.selection.z;
    membership_capture.words[23] = membership_control.selection.w;
    membership_capture.words[24] = packed_atlas;
    memoryBarrierBuffer();
    atomicExchange(membership_capture.words[13], 2u);
}
#endif

// Return the number of visible Gaussians scheduled for this dispatch.
uint gs_get_visible_gaussian_count() {
    return instance_indirect.element_count;
}

// Overflow statistics tracking
layout(set = 0, binding = 3, std430) buffer OverflowStats {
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
    // Previously-uninstrumented continue paths in gs_rasterize_*. Without these,
    // the "iterated but neither contributed nor rejected" bucket lumped together
    // (a) conic spatial-extent rejects (b) LOD-modulated opacity rejects and
    // (c) zero blend-alpha rejects. Splitting them lets perf-capture separate
    // "math wasted on low-contribution splats" from "spatial coverage too wide".
    uint raster_reject_quadratic;     // quadratic > GS_RASTER_ALPHA_REJECT_Q (spatial extent)
    uint raster_reject_lod_opacity;   // base_opacity * lod_blend <= GS_RASTER_ALPHA_THRESHOLD
    uint raster_reject_blend_alpha;   // blend_alpha <= 0 after remaining-alpha multiply
    // C4b (exit criterion G4, "no silent degradation"): always-resident drop signal.
    // ORs in GS_OVERFLOW_DROP_BINNING (a channel bit, NOT a second count; the rasterizers OR
    // in GS_OVERFLOW_DROP_RASTER_TILE_CAP, #1137) whenever an overlap record is dropped below,
    // co-located with the existing overflow_splats_clamped atomicAdd. The host reads back
    // this buffer every production frame (a small always-on async readback) to raise a
    // WARN_PRINT_ONCE + bump the persistent overflow_drop_events counter, so overlap-record
    // overflow is loud + counted in production instead of silently dropped. The drop COUNT
    // stays in overflow_splats_clamped (reused, no redundant GPU counter). Sticky: only the
    // host poll resets this word, right after the copy that reads it (read-and-reset, #1137).
    uint overflow_drop_signal;
    // #1457/#1461: per-frame words written only by the rasterizers (declared here for layout
    // parity). They follow the sticky signal so no earlier offset moves; the host clears them
    // every frame with the counters above.
    uint raster_cap_dropped_records;  // records past GS_MAX_RASTER_SPLATS_PER_TILE (subset of overflow_splats_clamped)
    uint max_tile_records;            // atomicMax: most records COUNT reserved for any tile
    uint max_tile_key;                // atomicMax: gs_pack_max_tile_key(records, tile index)
    uint distance_cull_dropped_splats; // splats the stochastic distance cull removed (EMIT; canonical route only)
} overflow_stats;

layout(set = 0, binding = 5, std430) buffer TileCounts {
    uint counts[];
} tile_counts;

// Previous-frame tile counts (ping-pong pair slot). Populated by last frame's
// EMIT cursor == this tile's overlap record count. Read-only for this frame.
layout(set = 0, binding = 19, std430) readonly buffer PrevTileCounts {
    uint counts[];
} prev_tile_counts;

#ifdef GS_TILE_GLOBAL_SORT_EMIT_PASS
layout(set = 0, binding = 2, std430) buffer GlobalSortKeys {
#if GS_SORT_KEY_BITS == 32
    uint keys[];
#else
    uvec2 keys[];
#endif
} global_sort_keys;

layout(set = 0, binding = 4, std430) buffer GlobalSortValues {
    uint values[];
} global_sort_values;
#endif

// Sub-pixel splats (#1851): the ramp, thinning and rim in main(), derived there; main() uses them in every binning variant.
// The 1/4 floor was chosen in the variant rounds of #1851 (a diagnostic build, so the numbers of those rounds do not carry
// over): a lower floor thinned the holes visibly coarser. The ramp width puts the full rescale at the edge and none at 1 px
// for the default edge 0.3 px.
const float GS_SUBPIXEL_RAMP_WIDTH_PX = 0.7;
const float GS_SUBPIXEL_MIN_KEEP = 0.25;
const float GS_SUBPIXEL_MAX_THINNED_OPACITY = 0.5;
const uint GS_SUBPIXEL_THINNING_SALT = 0x5bd1e995u; // decorrelates the keep test from other hashes of the same identity

#if defined(GS_TILE_GLOBAL_SORT_COUNT_PASS) || defined(GS_TILE_GLOBAL_SORT_EMIT_PASS)
// EMIT writes the raster payload here. COUNT parks the splat's binning footprint in the same slot
// first (#1393, gs_store_binning_footprint below), so the binding is in both passes.
layout(set = 0, binding = 7, std430) buffer ProjectionBuffer {
    ProjectedGaussian projected_gaussians[];
} projection_buffer;

// #1393: COUNT/EMIT handshake. EMIT used to recompute each splat's tile footprint (centre, conic,
// iso level, tile bbox) from the atlas on its own, and wrote into the per-tile range COUNT had
// reserved from ITS computation. On the beyond-VRAM lanes that recomputation did not always match:
// a few (splat, tile) pairs per moving frame landed in a tile whose range was already full and were
// dropped (GS_OVERFLOW_DROP_BINNING_TILE_RANGE: 14265 of 24817 readbacks of world A in lane run
// 42856296220, and all of G10's 53 checkpoint intervals). COUNT now stores the exact footprint it counted with, and
// EMIT bins from those bits, so EMIT can only emit into tiles COUNT reserved, by construction.
// subpixel_visibility.visible[] values (the buffer is cleared to 0 before COUNT):
const uint GS_BINNING_FOOTPRINT_STORED = 2u; // visible AND counted: the footprint below is this frame's
// #2011: this value + n: counted as well, but its tiles are walked by the block pass, from entry n of LargeSplatList.
const uint GS_BINNING_LARGE_SPLAT = 3u;
bool gs_is_counted(uint decision) {
    return decision >= GS_BINNING_FOOTPRINT_STORED;
}

// Footprint words reuse the first nine words of the splat's ProjectedGaussian slot (9 or 10 words),
// so the handshake costs no VRAM. EMIT reads them before it overwrites the slot with the payload,
// in the same invocation. raw_min_radius feeds the hotspot prune, which also decides membership.
// Not carried: gs_keep_overlap_record's (gaussian, instance) seed. It only matters below a keep
// ratio of 1, a diagnostics-only setting; at the default every record is kept.
void gs_store_binning_footprint(uint idx, vec2 center, vec3 conic, float sigma2, float raw_min_radius,
        ivec2 tile_min, ivec2 tile_max) {
    projection_buffer.projected_gaussians[idx].data[0] = floatBitsToUint(center.x);
    projection_buffer.projected_gaussians[idx].data[1] = floatBitsToUint(center.y);
    projection_buffer.projected_gaussians[idx].data[2] = floatBitsToUint(conic.x);
    projection_buffer.projected_gaussians[idx].data[3] = floatBitsToUint(conic.y);
    projection_buffer.projected_gaussians[idx].data[4] = floatBitsToUint(conic.z);
    projection_buffer.projected_gaussians[idx].data[5] = floatBitsToUint(sigma2);
    // Tile coordinates are clamped to the grid (< tile_count), far below 2^16.
    projection_buffer.projected_gaussians[idx].data[6] = (uint(tile_min.x) & 0xFFFFu) | (uint(tile_min.y) << 16u);
    projection_buffer.projected_gaussians[idx].data[7] = (uint(tile_max.x) & 0xFFFFu) | (uint(tile_max.y) << 16u);
    projection_buffer.projected_gaussians[idx].data[8] = floatBitsToUint(raw_min_radius);
}

void gs_unpack_binning_footprint(uint w[9], out vec2 center, out vec3 conic, out float sigma2,
        out float raw_min_radius, out ivec2 tile_min, out ivec2 tile_max) {
    center = vec2(uintBitsToFloat(w[0]), uintBitsToFloat(w[1]));
    conic = vec3(uintBitsToFloat(w[2]), uintBitsToFloat(w[3]), uintBitsToFloat(w[4]));
    sigma2 = uintBitsToFloat(w[5]);
    raw_min_radius = uintBitsToFloat(w[8]);
    tile_min = ivec2(int(w[6] & 0xFFFFu), int(w[6] >> 16u));
    tile_max = ivec2(int(w[7] & 0xFFFFu), int(w[7] >> 16u));
}

void gs_load_binning_footprint(uint idx, out vec2 center, out vec3 conic, out float sigma2,
        out float raw_min_radius, out ivec2 tile_min, out ivec2 tile_max) {
    uint w[9];
    for (int i = 0; i < 9; ++i) {
        w[i] = projection_buffer.projected_gaussians[idx].data[i];
    }
    gs_unpack_binning_footprint(w, center, conic, sigma2, raw_min_radius, tile_min, tile_max);
}

// #2011: splats over many tiles. One invocation used to walk all tiles of its splat, so a few splats across the screen kept
// their whole workgroup, and with it the pass, waiting: a wall at 12 cm took 8 ms at 1080p and 27 ms at 4K. COUNT now lists a
// splat whose tile box has more than GS_LARGE_SPLAT_TILES tiles and cuts the box into square blocks; a second, indirect
// dispatch of the same shader (GS_LARGE_SPLAT_WALK, a second pipeline) then gives every block its own invocation, in COUNT
// and again in EMIT. The list keeps no blocks: the entries stand in the order of their first block, so an invocation finds the
// entry of its block by bisection and the tiles from the entry's box. Nothing is lost when the list is full: COUNT walks such a
// splat itself, as before. COUNT alone decides, and EMIT reads the decision from subpixel_visibility.visible[], so both passes
// take the same way for every splat.
// Host: TileRenderer::LARGE_SPLAT_*, TileLargeSplatHeaderGPU, TILE_LARGE_SPLAT_* (renderer/tile_render_types.h).
#ifndef GS_LARGE_SPLAT_TILES
#define GS_LARGE_SPLAT_TILES 256
#define GS_LARGE_SPLAT_BLOCK_TILES 8
#define GS_LARGE_SPLAT_ENTRIES 4096
#endif
#define GS_LARGE_SPLAT_BLOCK_BITS 19 // of LargeSplatList.used; the entries have the 13 bits above
#define GS_LARGE_SPLAT_BLOCK_MASK ((1u << GS_LARGE_SPLAT_BLOCK_BITS) - 1u)
#define GS_LARGE_SPLAT_EMITTED 0x80000000u
layout(constant_id = 0) const bool GS_LARGE_SPLAT_WALK = false;

struct LargeSplat {
    uint global_idx;
    uint gaussian_idx;
    uint instance_id;
    uint block_start; // its first block; EMIT adds GS_LARGE_SPLAT_EMITTED with the three words at the end, once the payload is written
    uint footprint[9]; // as gs_store_binning_footprint packs it; EMIT overwrites the projection slot before the block pass
    uint linear_depth;
    uint sort_tie;
    uint level_slot;
};

layout(set = 0, binding = 29, std430) coherent buffer LargeSplatList {
    uint groups[3]; // the block pass's workgroups; the host copies them into its indirect buffer after COUNT
    uint used; // entries << GS_LARGE_SPLAT_BLOCK_BITS | blocks, of the listed splats only
    uint entry_count; // entries and blocks asked for; both can pass the capacity
    uint block_count;
    uint entry_capacity;
    uint block_capacity;
    LargeSplat entries[]; // entry_capacity of them: none in a grid of GS_LARGE_SPLAT_TILES tiles or fewer, which cannot list a splat
} large_splats;

uvec2 gs_large_splat_grid(ivec2 tile_min, ivec2 tile_max) {
    return uvec2(tile_max - tile_min + ivec2(GS_LARGE_SPLAT_BLOCK_TILES)) / uint(GS_LARGE_SPLAT_BLOCK_TILES);
}

// The last entry that starts at or before the block: entry 0 starts at 0 and every entry has at least one block.
uint gs_find_large_splat(uint block, uint entry_count) {
    uint low = 0u;
    uint high = min(entry_count, uint(GS_LARGE_SPLAT_ENTRIES));
    for (uint i = 0u; i < 13u && high - low > 1u; ++i) {
        uint middle = (low + high) / 2u;
        if ((large_splats.entries[middle].block_start & GS_LARGE_SPLAT_BLOCK_MASK) <= block) {
            low = middle;
        } else {
            high = middle;
        }
    }
    return low;
}

#ifdef GS_TILE_GLOBAL_SORT_COUNT_PASS
// Hands the splat to the block pass. False: few tiles, or no room left; the caller walks the tiles itself.
bool gs_list_large_splat(uint global_idx, uint gaussian_idx, uint instance_id, ivec2 tile_min, ivec2 tile_max, out uint entry) {
    entry = 0u;
    ivec2 size = tile_max - tile_min + ivec2(1);
    if (size.x <= 0 || size.y <= 0 || size.x * size.y <= GS_LARGE_SPLAT_TILES) {
        return false;
    }
    uint entry_capacity = min(large_splats.entry_capacity, uint(GS_LARGE_SPLAT_ENTRIES));
    uint block_capacity = min(large_splats.block_capacity, GS_LARGE_SPLAT_BLOCK_MASK);
    // A full list is not asked again, so the counters cannot wrap.
    if (large_splats.entry_count >= entry_capacity || large_splats.block_count >= block_capacity) {
        return false;
    }
    if (atomicAdd(large_splats.entry_count, 1u) >= entry_capacity) {
        return false;
    }
    uvec2 grid = gs_large_splat_grid(tile_min, tile_max);
    uint needed = grid.x * grid.y;
    uint asked = atomicAdd(large_splats.block_count, needed);
    if (asked >= block_capacity || needed > block_capacity - asked) {
        return false;
    }
    // Only splats that fit get here, so neither half of `used` can run over, and one addition gives out the entry and its first
    // block together: the entries have no gaps and start at rising blocks, which the bisection needs.
    uint slot = atomicAdd(large_splats.used, (1u << GS_LARGE_SPLAT_BLOCK_BITS) + needed);
    entry = slot >> GS_LARGE_SPLAT_BLOCK_BITS;
    uint first = slot & GS_LARGE_SPLAT_BLOCK_MASK;
    large_splats.entries[entry].global_idx = global_idx;
    large_splats.entries[entry].gaussian_idx = gaussian_idx;
    large_splats.entries[entry].instance_id = instance_id;
    large_splats.entries[entry].block_start = first;
    for (int i = 0; i < 9; ++i) {
        large_splats.entries[entry].footprint[i] = projection_buffer.projected_gaussians[global_idx].data[i];
    }
    atomicMax(large_splats.groups[0], (first + needed + gl_WorkGroupSize.x - 1u) / gl_WorkGroupSize.x);
    return true;
}
#endif
#endif

#ifdef GS_TILE_GLOBAL_SORT_EMIT_PASS
layout(set = 0, binding = 8, std430) readonly buffer TileRanges {
    uvec2 ranges[];
} tile_ranges;

layout(set = 0, binding = 9, std430) readonly buffer IndirectDispatch {
    uint dispatch_xyz[3];
    uint element_count;
    uint overflow_flag;
    uint unclamped_total;
} indirect_dispatch;
#endif

// Debug counters for tracking rejection reasons
// Note: Binding 6 chosen to avoid conflict with tile_rasterizer which uses bindings 3-5
layout(set = 0, binding = 6, std430) buffer DebugCounters {
    uint total_processed;
    uint near_far_reject;
    uint view_distance_reject;
    uint quaternion_reject;
    uint scale_reject;
    uint clip_w_reject;
    uint clip_bounds_reject;
    uint screen_nan_reject;
    uint focal_length_reject;
    uint z_inverse_reject;
    uint covariance_nan_reject;
    uint determinant_reject;
    uint radius_reject;
    uint distance_cull_reject;
    uint viewport_bounds_reject;
    uint bbox_integrity_reject;
    uint tile_extent_reject;
    uint success_count;
    uint extreme_conic_count;
    uint index_mismatch_count; // reserved for raster index validation (shared layout)
    // Diagnostic counters for radial stretching investigation
    uint depth_discrepancy_count;      // splats where safe_depth > positive_depth
    uint depth_discrepancy_sum_q8;     // sum of (safe_depth - positive_depth) in Q8.8 fixed-point
    uint high_aspect_ratio_count;      // splats with aspect > 5 before clamping
    uint max_aspect_q8;                // max aspect ratio seen (Q8.8 fixed-point, post-clamp)
    uint max_aspect_preclamp_q8;       // max aspect ratio BEFORE any clamping (Q8.8)
    uint j_col2_clamp_count;           // splats where J_col2 hit the ±1e4 clamp
    uint sh_cache_hits;                // SH amortization cache hits
    uint sh_cache_updates;             // SH amortization cache updates
    uint sh_cache_forced_updates;      // SH amortization forced refreshes
    // Subpixel culling diagnostics (Q8.8 fixed-point, 256 = 1.0 px)
    uint tiny_splat_param_q8;          // params.tiny_splat_screen_radius (max across threads)
    uint min_allowed_radius_q8;        // max(MIN_SPLAT_RADIUS, tiny_splat) (max across threads)
    uint min_radius_min_q8_inv;        // inverted min(min_radius) across threads: 0xFFFFFFFF - q8
    uint sh_unknown_encoding_count;    // #1054: splats whose SH encoding id is unsupported (rendered DC-only)
    uint color_nonfinite_count;        // #1168: splats whose final colour was NaN/Inf (zeroed before packing)
} debug_counters;

const uint GS_DEBUG_SPLAT_AUDIT_MAX_SAMPLES = 64u;
const uint GS_AUDIT_FLAG_PROJECTED = 1u << 0u;
const uint GS_AUDIT_FLAG_IN_VIEWPORT = 1u << 1u;
const uint GS_AUDIT_FLAG_ITERATED = 1u << 2u;
const uint GS_AUDIT_FLAG_CONTRIBUTED = 1u << 3u;
const uint GS_AUDIT_FLAG_ALPHA_SKIPPED = 1u << 4u;

struct DebugSplatAuditEntry {
    uint global_idx;
    uint expected_x;
    uint expected_y;
    uint flags;
};

layout(set = 0, binding = 10, std430) buffer DebugSplatAudit {
    uint enabled;
    uint sample_count;
    uint frame_id;
    uint reserved;
    DebugSplatAuditEntry entries[];
} debug_audit;

#if defined(GS_SH_AMORTIZATION) && defined(GS_TILE_GLOBAL_SORT_EMIT_PASS)
layout(set = 0, binding = 11, std430) buffer SHColorCache {
    uint colors[];
} sh_color_cache;
#endif

#ifdef GS_TILE_GLOBAL_SORT_EMIT_PASS
// When spare key bits are available, append a small per-splat suffix after the
// depth key so bit-equal depths resolve deterministically without replacing
// any depth bits.
#if GS_SORT_KEY_BITS == 32
uint gs_pack_sort_key(uint tile_idx, float linear_depth, uint global_idx) {
    float clamped_depth = clamp(linear_depth, 0.0, 0.999999);
#if GS_SORT_DEPTH_BITS >= 32
    return floatBitsToUint(clamped_depth);
#else
    // Quantized-depth path with deterministic tie-break (mirrors the 64-bit
    // path's split between depth and global_idx). Without the tie bits,
    // splats in the same depth bucket sort by GPU atomic-emit completion
    // order, which is non-deterministic across frames and produces dense-tile
    // flicker on camera movement.
    //
    // Layout inside the depth half: [depth_quant (high) | tie (low 8)].
    // Sacrificing 8 of the 16 depth bits for tie matches the 64-bit path's
    // 16-of-32 split. CAVEAT: at >5000 splats per active tile and 256 tie
    // values per depth bucket, birthday-collision math gives ~56% chance of
    // at least one within-bucket tie collision per (tile, bucket) pair, so
    // some residual flicker remains. The proper fix is rebalancing the bit
    // budget — reducing GS_SORT_TILE_BITS (16) to 13 frees 3 bits for tie,
    // raising tie precision to 2048 distinct values (~10% collision). That's
    // a project setting change; the 8/8 split here is the minimum-risk
    // shader-only fix.
    //
    // Guard for low GS_SORT_DEPTH_BITS configs: the 8-bit tie-break only
    // makes sense when there are bits left for depth quantization. With
    // GS_SORT_DEPTH_BITS == 8 the tie-break swallows the entire depth half
    // (depth_quant always 0, no per-tile depth ordering); with < 8 the
    // shift underflows in unsigned arithmetic. Below 9 bits, fall back to
    // full-precision depth without tie-break — these configs are tile-budget
    // constrained and trade off determinism for bit count by definition.
#if GS_SORT_TIE_BITS > 0 && GS_SORT_DEPTH_BITS > 8
    uint depth_quant = uint(clamped_depth * float((1u << (GS_SORT_DEPTH_BITS - 8u)) - 1u));
    uint depth_key = (depth_quant << 8u) | (global_idx & 0xFFu);
#else
    uint depth_quant = uint(clamped_depth * float((1u << GS_SORT_DEPTH_BITS) - 1u));
    uint depth_key = depth_quant;
#endif
#if GS_SORT_TILE_BITS >= 32
    uint tile_mask = 0xFFFFFFFFu;
#else
    uint tile_mask = (1u << GS_SORT_TILE_BITS) - 1u;
#endif
    uint tile_key = tile_idx & tile_mask;
    return (tile_key << GS_SORT_DEPTH_BITS) | depth_key;
#endif
}
#else
uvec2 gs_pack_sort_key(uint tile_idx, float linear_depth, uint global_idx) {
    uint depth_bits = floatBitsToUint(linear_depth);
#if GS_SORT_TIE_BITS > 0
    uint tie_mask = (1u << GS_SORT_TIE_BITS) - 1u;
    uint tie_bits = global_idx & tie_mask;
    uint key_lo = (depth_bits << GS_SORT_TIE_BITS) | tie_bits;
    uint key_hi = (tile_idx << GS_SORT_TIE_BITS) | (depth_bits >> (32u - GS_SORT_TIE_BITS));
    return uvec2(key_lo, key_hi);
#else
    return uvec2(depth_bits, tile_idx);
#endif
}
#endif
#endif

// #1393: `precise` forbids FMA contraction here. COUNT and EMIT are separately compiled pipelines
// that run this test on the same footprint bits; without it a driver may fuse differently in each
// and a tile-boundary pair could be counted in one pass and not the other.
float gs_conic_quadratic(vec2 d, vec3 conic) {
    precise float q = conic.x * d.x * d.x + 2.0 * conic.y * d.x * d.y + conic.z * d.y * d.y;
    return q;
}

// Exact convex-quadratic minimum test against a tile rectangle.
// Returns true if the projected ellipse intersects the tile.
bool gs_tile_intersects_projected_ellipse(vec2 center, vec3 conic, float sigma2, int tx, int ty) {
    float a = conic.x;
    float b = conic.y;
    float c = conic.z;
    precise float det = a * c - b * b;
    if (a <= 0.0 || c <= 0.0 || det <= 0.0) {
        // Keep conservative behavior for numerically unstable conics.
        return true;
    }

    vec2 tile_min = vec2(float(tx * TILE_SIZE), float(ty * TILE_SIZE));
    vec2 tile_max = tile_min + vec2(float(TILE_SIZE));

    float x0 = tile_min.x - center.x;
    float x1 = tile_max.x - center.x;
    float y0 = tile_min.y - center.y;
    float y1 = tile_max.y - center.y;

    // If center is inside the tile, the minimum is zero.
    if (x0 <= 0.0 && x1 >= 0.0 && y0 <= 0.0 && y1 >= 0.0) {
        return true;
    }

    float min_q = 3.402823e38;

    // Corners.
    min_q = min(min_q, gs_conic_quadratic(vec2(x0, y0), conic));
    min_q = min(min_q, gs_conic_quadratic(vec2(x0, y1), conic));
    min_q = min(min_q, gs_conic_quadratic(vec2(x1, y0), conic));
    min_q = min(min_q, gs_conic_quadratic(vec2(x1, y1), conic));

    // Vertical edges x = x0/x1.
    float inv_c = 1.0 / max(c, 1e-8);
    float dy_x0 = clamp((-b * x0) * inv_c, y0, y1);
    float dy_x1 = clamp((-b * x1) * inv_c, y0, y1);
    min_q = min(min_q, gs_conic_quadratic(vec2(x0, dy_x0), conic));
    min_q = min(min_q, gs_conic_quadratic(vec2(x1, dy_x1), conic));

    // Horizontal edges y = y0/y1.
    float inv_a = 1.0 / max(a, 1e-8);
    float dx_y0 = clamp((-b * y0) * inv_a, x0, x1);
    float dx_y1 = clamp((-b * y1) * inv_a, x0, x1);
    min_q = min(min_q, gs_conic_quadratic(vec2(dx_y0, y0), conic));
    min_q = min(min_q, gs_conic_quadratic(vec2(dx_y1, y1), conic));

    return min_q <= sigma2;
}

// ============================================================================
// Debug counter macros - can be disabled for production builds
// ============================================================================
// In production, define GS_DEBUG_COUNTERS_DISABLED to eliminate atomic storms.
// Each debug atomicAdd costs ~10-20 cycles and causes L2 cache thrashing.
// With 84K splats, this can waste millions of GPU cycles per frame.
//
// NOTE: We use simple per-thread atomics even when subgroups are available
// because many counters are in early-return paths where subgroup ballot
// operations would be undefined behavior (not all threads participate).
#ifdef GS_DEBUG_COUNTERS_DISABLED
    #define GS_DEBUG_INCREMENT(counter)
    #define GS_DEBUG_INCREMENT_BY(counter, value)
    #define GS_DEBUG_MAX(counter, value)
#else
    #define GS_DEBUG_INCREMENT(counter) atomicAdd(debug_counters.counter, 1u)
    #define GS_DEBUG_INCREMENT_BY(counter, value) atomicAdd(debug_counters.counter, (value))
    #define GS_DEBUG_MAX(counter, value) atomicMax(debug_counters.counter, (value))
#endif

#include "includes/color_grading_binning.glsl"
#include "includes/gs_quat_utils.glsl"
#include "includes/gs_culling_utils.glsl"

// Pack quantized spherical-harmonic metadata for the renderer.
uint gs_build_quantized_sh_metadata(uint encoded_total, bool dc_linear_rgb) {
    uint first_count = min(encoded_total, 3u);
    uint high_count = encoded_total > first_count ? (encoded_total - first_count) : 0u;
    uint metadata = first_count | (high_count << 8u) | (encoded_total << 16u) | (SH_ENCODING_SNORM10_SPLAT_SCALE << 24u);
    if (dc_linear_rgb) {
        metadata |= SH_METADATA_DC_ENCODING_MASK;
    }
    return metadata;
}

// Smallest orthographic focal scale (pixels per world unit) project_gaussian_2d
// accepts (#1156). Below it a 100-unit splat (the scale_reject ceiling) covers
// less than 1e-4 px, so nothing renderable is lost; it only screens out a
// degenerate projection matrix.
const float GS_ORTHO_MIN_FOCAL_PX_PER_UNIT = 1e-6;

// #1554: when only the off-screen tail of a thin sheet crosses the near
// floor, linearise the visible part. Never translate a centre toward the eye.
// The ellipse, depth slope and coverage tests all use the same local support.
float gs_visible_sheet(vec3 scale, mat3 basis, vec3 point, vec2 focal, float gap, float trace_px,
        float old_weight, float raw_sigma, float raw_minor, float low_pass, inout mat3 covariance,
        inout mat3 jacobian, inout vec2 screen,
        inout float linear_depth, inout float anchor_opacity, inout vec3 anchor_shift) {
    float depth = -point.z;
    int thin = scale.x < scale.y ? 0 : 1;
    if (scale.z < scale[thin]) {
        thin = 2;
    }
    int u = (thin + 1) % 3;
    int v = (thin + 2) % 3;
    vec3 n = normalize(cross(basis[u], basis[v]));
    float sigma_n = abs(dot(n, basis[thin])) * scale[thin];
    vec2 half_view = 0.5 * params.viewport_size;
    vec2 ray = point.xy / depth;
    vec2 principal = ray + (half_view - screen) / focal;
    float max_dot = abs(dot(n, vec3(principal, -1.0))) + dot(abs(n.xy), half_view / abs(focal));
    float plane = dot(n, point);
    float depth_floor = depth - gap;
    float incidence = gs_sheet_incidence_weight(n, point);
    if (!(incidence > 0.0 && sigma_n > 0.0 && max_dot > 0.0)) {
        return old_weight;
    }

    // On the side approaching the eye, the visible part can already be
    // asymmetric while the centre is still inside the viewport. Express
    // the two side planes in tangent sigma units. Blend by the squared
    // components of the tilt, avoiding a dominant-axis switch at corners.
    vec3 tu = basis[u] * scale[u];
    vec3 tv = basis[v] * scale[v];
    vec2 side = sign(n.xy * plane);
    vec2 z = side * principal + half_view / abs(focal);
    vec3 side_x = vec3(side.x, 0.0, z.x);
    vec3 side_y = vec3(0.0, side.y, z.y);
    vec2 tilt = n.xy * n.xy / max(dot(n.xy, n.xy), GAUSSIAN_EPSILON);
    vec2 move = tilt.x * gs_sheet_side_shift(dot(side_x, point), vec2(dot(side_x, tu), dot(side_x, tv))) +
            tilt.y * gs_sheet_side_shift(dot(side_y, point), vec2(dot(side_y, tu), dot(side_y, tv)));
    vec3 tangent = tu * move.x + tv * move.y;
    float width = max(sigma_n, depth / min(abs(focal.x), abs(focal.y)));
    float edge_weight = gs_sheet_edge_weight(depth, depth - tangent.z, params.far_plane, width, plane / depth);

    // Every partial move on a receding tangent projects onto the same
    // segment. Constrain its endpoint before awarding any shift credit.
    if (edge_weight > 0.0) {
        // The primary edge follows the tilt. Include clipping by the other
        // pair of sides along the tangent of constant depth. In tangent
        // sigma coordinates this is perpendicular to (tu.z, tv.z), which
        // is nonzero for a receding move. Preserve the tested Z exactly.
        vec2 lateral = normalize(vec2(tv.z, -tu.z));
        vec2 span = tu.xy * lateral.x + tv.xy * lateral.y;
        float cross_move = gs_sheet_cross_residual(point, tangent, principal, half_view / abs(focal), span, tilt);
        move += lateral * cross_move;
        tangent.xy += span * cross_move;
        vec2 delta_px = (tangent.xy + ray * tangent.z) * focal / (depth - tangent.z);
        edge_weight *= gs_sheet_view_weight(screen, params.viewport_size, delta_px, low_pass);
    }

    // Check clearance against the original slab throughout. Only the
    // portion actually moving away may use its candidate centre depth,
    // and the accepted anchor must independently pass the same check.
    float visible = gs_sheet_visible_weight(scale, trace_px, gap, depth_floor, abs(plane), sigma_n, max_dot);
    float target = gs_sheet_visible_weight(scale, trace_px, gap - tangent.z, depth_floor, abs(plane), sigma_n, max_dot);
    // A shifted centre can have a larger near-gap weight even after the
    // old support is clear. Fade that extra contribution to zero before
    // the caller skips this path at MAX_SIGMA + 1.
    float sigma_z = sqrt(covariance[2][2]);
    float offset = length(move);
    float transfer = gs_sheet_anchor(offset, edge_weight).x *
            (1.0 - smoothstep(MAX_SIGMA * sigma_z, (MAX_SIGMA + 1.0) * sigma_z, gap));
    float correction = max(visible * incidence - old_weight, transfer * (target * incidence - old_weight));
    correction *= smoothstep(0.0, MAX_SIGMA * sigma_n, gap);
    correction *= gs_sheet_entry_weight(trace_px, raw_minor, params.tiny_splat_screen_radius, low_pass);
    if (!(correction > 0.0)) {
        return old_weight;
    }
    vec3 proposal = point + gs_sheet_anchor(offset, correction * edge_weight).x * tangent;
    float shift_px = length((proposal.xy / -proposal.z - ray) * focal);
    correction *= gs_sheet_local_weight(raw_sigma, min(params.viewport_size.x, params.viewport_size.y), shift_px, low_pass);
    if (!(correction > 0.0)) {
        return old_weight;
    }
    if (edge_weight > 0.0) {
        vec3 anchor = gs_sheet_anchor(offset, correction * edge_weight);
        anchor_shift = anchor.x * tangent;
        point += anchor_shift;
        depth = -point.z;
        screen += (point.xy / depth - ray) * focal;
        linear_depth = clamp((depth - params.near_plane) / max(params.far_plane - params.near_plane, 1e-4), 0.0, 1.0);
        anchor_opacity = anchor.z;
        covariance *= anchor.y * anchor.y;
        float actual = gs_sheet_visible_weight(scale, trace_px, depth - depth_floor, depth_floor, abs(plane), sigma_n, max_dot);
        correction = clamp(actual * gs_sheet_incidence_weight(n, point) - old_weight, 0.0, correction);
        jacobian[0][0] = -focal.x / depth;
        jacobian[1][1] = -focal.y / depth;
        jacobian[2].xy = clamp(-focal * point.xy / (depth * depth), vec2(-1e4), vec2(1e4));
    }
    vec3 column = covariance[2];
    float contraction = gs_sheet_secant(depth, sqrt(column.z), correction, abs(plane) / max_dot);
    covariance -= outerProduct(column, column) * (contraction / column.z);
    return old_weight + correction;
}

// Project a Gaussian into screen space and derive its 2D covariance.
//
// `alpha_rescale` is the Mip-Splatting α-rescale companion (Yu et al. 2024 §3.3),
// sqrt(det(Σ_raw) / det(Σ_filtered)). The host decides per instance row
// (`compensate` = GS_INSTANCE_FLAG_ANTIALIASED, core/gs_low_pass_compensation.h):
// assets trained with antialiasing (#1173; gsplat `rasterize_mode="antialiased"`)
// and classic scans without merged HLOD levels (#1737). Classic training expects
// the uncompensated dilation at its own resolution, where the two differ little;
// seen from farther away the fixed 0.3 px² covers too much of the scene.
// Defaults to 1.0 on early-return paths so non-rendering splats are unaffected.
// depth_slope (#1922): change of the view depth across the screen, in world units per pixel. The mean depth of a Gaussian at the
// screen offset d from its centre is centre depth + dot(depth_slope, d), the conditional mean of its projected covariance before the
// low-pass dilation (gs_depth_slope), held at a grazing limit.
vec3 project_gaussian_2d(Gaussian g, bool compensate, out vec2 screen_pos, out mat2 cov2d, out float linear_depth,
        out float raw_min_radius, out float alpha_rescale, out vec3 anchor_shift, out float anchor_opacity,
        out vec2 depth_slope, out float sheet_depth) {
    anchor_shift = vec3(0.0);
    anchor_opacity = 1.0;
    sheet_depth = 0.0;
    depth_slope = vec2(0.0);
    raw_min_radius = 0.0;  // Default: will be set after valid cov2d computation
    alpha_rescale = 1.0;   // Default: passes through unchanged on rejection paths
    linear_depth = 1.0;
    // WARNING: Do NOT negate view_pos.x here - it causes "splats rotate with camera" bug.
    // The X-axis offset issue must be fixed elsewhere (likely in PLY loader or data transform).
    vec4 view_pos = params.view_matrix * vec4(g.position, GS_POSITION_FRAME_W);

    float positive_depth = -view_pos.z;
    // Apply a tolerance band on near/far to reduce popping at clip planes.
    float clip_tolerance = max(params.cull_far_tolerance, 0.0);
    float near_margin = params.near_plane * (1.0 - clip_tolerance);
    float far_margin = params.far_plane * (1.0 + clip_tolerance);

    if (positive_depth > far_margin) {
        GS_DEBUG_INCREMENT(near_far_reject);
        return vec3(0.0);
    }
    if (positive_depth < near_margin) {
        // Reject near-plane/behind-camera splats.
        // Clamping these to near caused large translucent overlays at close range.
        GS_DEBUG_INCREMENT(near_far_reject);
        return vec3(0.0);
    }

    // Validate quaternion normalization (should be close to unit length)
    // Optimization: Use squared length to avoid sqrt() - check if |q|² is in [0.81, 1.21]
    // Original: abs(length(q) - 1.0) > 0.1, i.e., length in [0.9, 1.1]
    // Squared: length² in [0.81, 1.21]
    float quat_length_sq = dot(g.rotation, g.rotation);
    if (!(quat_length_sq >= 0.81 && quat_length_sq <= 1.21)) {
        GS_DEBUG_INCREMENT(quaternion_reject);
        return vec3(0.0); // Invalid quaternion
    }

    if (!gs_valid_drawn_scale(g.scale)) {
        GS_DEBUG_INCREMENT(scale_reject);
        return vec3(0.0); // Invalid scale
    }

    // PERF-5 (#676): Fast quaternion correction instead of full normalize()
    // Since we validated quat_length_sq is in [0.81, 1.21], we can use a single Newton-Raphson
    // iteration of inverse sqrt for fast correction: inv_sqrt(x) ≈ 0.5 * (3 - x)
    // For x in [0.81, 1.21], this gives error < 1%, acceptable for rotation matrices
    float inv_len = 0.5 * (3.0 - quat_length_sq);  // Fast approx of 1/sqrt(quat_length_sq)
    vec4 q_corrected = g.rotation * inv_len;
    mat3 rotation = quaternion_to_matrix(q_corrected);

    // PERF-4 (#675): Optimized 3D covariance computation
    // Instead of building scale2 matrix and doing R * S² * R^T (27 mul + 18 add),
    // we compute only the 6 unique elements of the symmetric cov3d directly.
    // For R = [r0, r1, r2] (columns) and s² = scale², the covariance is:
    // cov3d[i][j] = sum_k(R[i][k] * s²[k] * R[j][k])
    // This reduces to ~30 ops (vs ~45 ops for mat3 multiply)
    vec3 s2 = g.scale * g.scale;

    // Scale each column of rotation matrix by corresponding squared scale
    vec3 rs0 = rotation[0] * s2.x;  // First column scaled
    vec3 rs1 = rotation[1] * s2.y;  // Second column scaled
    vec3 rs2 = rotation[2] * s2.z;  // Third column scaled

    // Compute symmetric 3x3 covariance: cov3d = R * diag(s²) * R^T
    // Only compute 6 unique elements (upper triangle)
    float c00 = rs0.x * rotation[0].x + rs1.x * rotation[1].x + rs2.x * rotation[2].x;
    float c01 = rs0.x * rotation[0].y + rs1.x * rotation[1].y + rs2.x * rotation[2].y;
    float c02 = rs0.x * rotation[0].z + rs1.x * rotation[1].z + rs2.x * rotation[2].z;
    float c11 = rs0.y * rotation[0].y + rs1.y * rotation[1].y + rs2.y * rotation[2].y;
    float c12 = rs0.y * rotation[0].z + rs1.y * rotation[1].z + rs2.y * rotation[2].z;
    float c22 = rs0.z * rotation[0].z + rs1.z * rotation[1].z + rs2.z * rotation[2].z;

    mat3 cov3d = mat3(
        c00, c01, c02,
        c01, c11, c12,
        c02, c12, c22
    );

    // Bring covariance into view space before projection (W term from 3DGS Eq. 5)
    mat3 view_rot = mat3(params.view_matrix);
    cov3d = view_rot * cov3d * transpose(view_rot);

    // One-route PR-9: on the HLOD route's camera-relative frame (gs_camera_relative.glsl) view_pos.w is
    // GS_POSITION_FRAME_W = 0, so the view translation drops out. A perspective projection never reads w (its clip.w
    // is -z), but an orthographic one does (clip.w = w, plus its translation column), so an orthographic view
    // projects the view-space point with w = 1. Every other path already has w = 1 here; perspective is unchanged.
    vec4 clip_pos = params.projection_matrix *
            (abs(params.projection_matrix[2][3]) < 0.5 ? vec4(view_pos.xyz, 1.0) : view_pos);

    // Validate clip space coordinates before perspective divide
    if (abs(clip_pos.w) < 1e-6) {
        GS_DEBUG_INCREMENT(clip_w_reject);
        return vec3(0.0); // Avoid division by near-zero
    }

    // Check for extreme clip coordinates that could cause precision issues
    // Use very relaxed threshold (1000x) - viewport clamping handles off-screen cases safely
    // Overly aggressive checks here cause view-dependent holes
    if (any(greaterThan(abs(clip_pos.xyz), vec3(abs(clip_pos.w) * 1000.0)))) {
        GS_DEBUG_INCREMENT(clip_bounds_reject);
        return vec3(0.0); // Outside reasonable clip bounds
    }

    screen_pos = (clip_pos.xy / clip_pos.w) * 0.5 + 0.5;
    screen_pos *= params.viewport_size;

    // Validate final screen coordinates
    if (any(isnan(screen_pos)) || any(isinf(screen_pos))) {
        GS_DEBUG_INCREMENT(screen_nan_reject);
        return vec3(0.0); // Invalid screen position
    }

    // Signed focal lengths - preserve flip_y sign for correct Jacobian orientation
    float focal_x = params.projection_matrix[0][0] * params.viewport_size.x * 0.5;
    float focal_y = params.projection_matrix[1][1] * params.viewport_size.y * 0.5;
    // Absolute values for validation only
    float focal_x_abs = abs(focal_x);
    float focal_y_abs = abs(focal_y);

    // Projection model (#1156). Same test as tile_resolve.glsl's gs_is_ortho:
    // a perspective matrix carries -1 in [2][3] (w = -z), an orthographic one 0.
    // Derived from the uploaded matrix rather than the scene camera flag, so the
    // shadow pass (whose directional-light projection is orthographic) is
    // classified by the projection it actually rasterizes with.
    bool gs_is_ortho = abs(params.projection_matrix[2][3]) < 0.5;

    if (gs_is_ortho) {
        // Orthographic: focal_x/focal_y are pixels per world unit
        // (viewport / ortho extent), independent of depth, and legitimately far
        // outside the perspective band below -- KEEP_HEIGHT at ortho size 2000
        // on a 1080-row viewport is 0.54 px/unit. Reject only a degenerate or
        // non-finite scale; an overflowing covariance is caught by
        // covariance_nan_reject further down.
        if (!(focal_x_abs >= GS_ORTHO_MIN_FOCAL_PX_PER_UNIT) || !(focal_y_abs >= GS_ORTHO_MIN_FOCAL_PX_PER_UNIT) ||
                isinf(focal_x_abs) || isinf(focal_y_abs)) {
            GS_DEBUG_INCREMENT(focal_length_reject);
            return vec3(0.0); // Invalid focal length
        }
    } else if (focal_x_abs < 1.0 || focal_y_abs < 1.0 || isnan(focal_x_abs) || isnan(focal_y_abs) || isinf(focal_x_abs) || isinf(focal_y_abs)) {
        // Perspective focal = viewport / (2*tan(fov/2)): no upper ratio (#1745).
        // Covariance finiteness, radius and tile-range checks below bound the work.
        GS_DEBUG_INCREMENT(focal_length_reject);
        return vec3(0.0); // Invalid focal length
    }

    float near_far_range = max(params.far_plane - params.near_plane, 1e-4);
    linear_depth = clamp((positive_depth - params.near_plane) / near_far_range, 0.0, 1.0);

    mat3 J;
    float projection_gap = 0.0;
    if (gs_is_ortho) {
        // Orthographic EWA Jacobian (#1156): screen = focal * view.xy + const, so
        // d(screen)/d(view) = diag(focal_x, focal_y) with no depth column and no
        // 1/z terms. The radius-aware depth floor and the z_inverse reject exist
        // only to keep 1/z finite and do not apply. The perspective J below is
        // the negated true Jacobian (z_inv < 0); the overall sign cancels in
        // J * cov3d * J^T, so the two branches agree on orientation.
        J = mat3(vec3(focal_x, 0.0, 0.0), vec3(0.0, focal_y, 0.0), vec3(0.0));
    } else {
        float depth = positive_depth;
        float clamped_depth = clamp(depth, params.near_plane, params.far_plane);

        // Radius-aware minimum depth: when camera is inside/near a large splat, use the splat's
        // radius to set a floor on the Jacobian depth. This prevents covariance explosion that
        // causes blocky artifacts instead of proper ellipses.
        float splat_radius = max(g.scale.x, max(g.scale.y, g.scale.z));

        // Diagnostic toggle: bypass_radius_depth_floor (jacobian_diag_flags.x > 0.5)
        float min_safe_depth;
        if (params.jacobian_diag_flags.x > 0.5) {
            // Bypass: use only near_plane, ignore radius-based floor
            min_safe_depth = params.near_plane;
        } else {
            // Normal: radius-aware depth floor
            min_safe_depth = max(params.near_plane, max(0.02, splat_radius * 0.5));
        }

        if (clamped_depth < 1e-6) {
            GS_DEBUG_INCREMENT(z_inverse_reject);
            return vec3(0.0);
        }

        float safe_depth = max(clamped_depth, min_safe_depth);
        projection_gap = positive_depth - min_safe_depth;

        // Diagnostic: track when safe_depth differs significantly from actual depth
        float depth_diff = safe_depth - positive_depth;
        if (depth_diff > 0.01) {  // More than 1cm discrepancy
            GS_DEBUG_INCREMENT(depth_discrepancy_count);
            // Store sum as Q8.8 fixed-point (max ~16 million before overflow)
            uint diff_q8 = uint(clamp(depth_diff * 256.0, 0.0, 65535.0));
            GS_DEBUG_INCREMENT_BY(depth_discrepancy_sum_q8, diff_q8);
        }

        // Use NEGATIVE z_inv to match the view-space depth convention (negative for visible)
        // Legacy: z_inv = 1.0 / view_pos.z where view_pos.z < 0
        // Tile: safe_depth = -view_pos.z > 0, so we negate to get same z_inv sign
        float z_inv = -1.0 / safe_depth;
        float z_inv_sq = z_inv * z_inv;

        // Columns of the Jacobian (column-major layout)
        // With negative z_inv, J[0][0] = focal_x * z_inv (negative if focal_x > 0)
        vec3 J_col0 = vec3(focal_x * z_inv, 0.0, 0.0);
        vec3 J_col1 = vec3(0.0, focal_y * z_inv, 0.0);
        // J_col2: Legacy uses -focal_x * view_pos.x * z_inv_sq
        // With z_inv_sq always positive, we need explicit negative sign
        //
        // Diagnostic toggle: invert_j_col2_sign (jacobian_diag_flags.z > 0.5) flips sign
        float j2_sign = (params.jacobian_diag_flags.z > 0.5) ? 1.0 : -1.0;
        float j2_x_raw = j2_sign * focal_x * view_pos.x * z_inv_sq;
        float j2_y_raw = j2_sign * focal_y * view_pos.y * z_inv_sq;

        // Diagnostic toggle: bypass_j_col2_clamp (jacobian_diag_flags.y > 0.5)
        float j2_x, j2_y;
        if (params.jacobian_diag_flags.y > 0.5) {
            // Bypass: no clamping
            j2_x = j2_x_raw;
            j2_y = j2_y_raw;
        } else {
            // Normal: clamp to ±1e4
            j2_x = clamp(j2_x_raw, -1e4, 1e4);
            j2_y = clamp(j2_y_raw, -1e4, 1e4);
            // Track when clamp is hit
            if (abs(j2_x_raw) > 1e4 || abs(j2_y_raw) > 1e4) {
                GS_DEBUG_INCREMENT(j_col2_clamp_count);
            }
        }
        vec3 J_col2 = vec3(j2_x, j2_y, 0.0);
        J = mat3(J_col0, J_col1, J_col2);
    }

    mat3 cov_proj = J * cov3d * transpose(J);
    cov2d = mat2(cov_proj[0][0], cov_proj[0][1], cov_proj[1][0], cov_proj[1][1]);

    // Validate projected covariance for numerical stability
    if (any(isnan(cov2d[0])) || any(isnan(cov2d[1])) ||
        any(isinf(cov2d[0])) || any(isinf(cov2d[1]))) {
        GS_DEBUG_INCREMENT(covariance_nan_reject);
        return vec3(0.0); // Invalid covariance projection
    }

    // Capture pre-low-pass det once for both the subpixel-culling minor radius (#797)
    // and the Mip-Splatting α-rescale companion below. Lifted out of the original
    // inner scope so both consumers can reuse the same value.
    float det_raw = cov2d[0][0] * cov2d[1][1] - cov2d[0][1] * cov2d[0][1];
    det_raw = max(det_raw, 1e-8);


    // SUBPIXEL CULLING (#797): minor eigenvalue from PRE-low-pass cov2d.
    // The low-pass filter adds a minimum variance floor for stability, which can
    // otherwise inflate tiny splats and defeat subpixel culling.
    {
        float trace_raw = cov2d[0][0] + cov2d[1][1];
        float disc_raw = max(trace_raw * trace_raw * 0.25 - det_raw, 0.0);
        float lambda_min_raw = max(trace_raw * 0.5 - sqrt(disc_raw), 1e-8);
        raw_min_radius = sqrt(lambda_min_raw);
    }

    float low_pass_filter = clamp(params.low_pass_filter, 0.05, 2.0);
    float trace_px = (cov2d[0][0] + low_pass_filter) + (cov2d[1][1] + low_pass_filter);
    sheet_depth = gs_sheet_depth_weight(g.scale, cov3d[2][2], projection_gap, trace_px);
    if (sheet_depth > 0.0) {
        // Only a thin candidate has a unique shortest principal axis.
        vec3 normal = g.scale.x < g.scale.y ? rotation[0] : rotation[1];
        if (g.scale.z < min(g.scale.x, g.scale.y)) {
            normal = rotation[2];
        }
        sheet_depth *= gs_sheet_incidence_weight(view_rot * normal, view_pos.xyz);
    }

    // Preserve the original extreme-eigenvalue rejection and the subpixel path.
    // The local correction is unnecessary when the full support already clears.
    if (projection_gap > 0.0 && cov3d[2][2] > 0.0 &&
            projection_gap < (MAX_SIGMA + 1.0) * sqrt(cov3d[2][2]) &&
            raw_min_radius > max(1.0, params.tiny_splat_screen_radius) && trace_px < GS_SHEET_TRACE_LIMIT &&
            params.jacobian_diag_flags.z <= 0.5 && params.jacobian_diag_flags.y <= 0.5) {
        float thin = min(g.scale.x, min(g.scale.y, g.scale.z));
        // Cheap upper bound on the centre depth after any in-support move.
        float possible_gap = projection_gap + MAX_SIGMA * sqrt(cov3d[2][2]);
        if (gs_sheet_depth_weight(g.scale, thin * thin, possible_gap, trace_px) > 0.0) {
            float raw_sigma = sqrt(max(trace_px - raw_min_radius * raw_min_radius - low_pass_filter, 0.0));
            float local_weight = gs_visible_sheet(g.scale, view_rot * rotation, view_pos.xyz, vec2(focal_x, focal_y),
                    projection_gap, trace_px, sheet_depth, raw_sigma, raw_min_radius, low_pass_filter, cov3d, J, screen_pos,
                    linear_depth, anchor_opacity, anchor_shift);
            if (local_weight > sheet_depth || anchor_shift != vec3(0.0)) {
                sheet_depth = local_weight;
                cov_proj = J * cov3d * transpose(J);
                vec3 local_cov = vec3(cov_proj[0][0], cov_proj[0][1], cov_proj[1][1]);
                if (any(isnan(local_cov)) || any(isinf(local_cov)) || any(isnan(screen_pos)) || any(isinf(screen_pos))) {
                    GS_DEBUG_INCREMENT(covariance_nan_reject);
                    return vec3(0.0);
                }
                det_raw = max(local_cov.x * local_cov.z - local_cov.y * local_cov.y, 1e-8);
                float mid = 0.5 * (local_cov.x + local_cov.z);
                raw_min_radius = min(raw_min_radius, sqrt(max(mid - sqrt(max(mid * mid - det_raw, 0.0)), 1e-8)));
                cov2d = mat2(cov_proj);
            }
        }
    }

    vec3 raw_cov = vec3(cov2d[0][0], cov2d[0][1], cov2d[1][1]); // the depth slope below is taken before the dilation
    // Low-pass filter (added to cov2d diagonal): the screen-space dilation every
    // reference adds (Inria/gsplat/aras-p: 0.3 px²). The α-rescale companion below
    // applies only to the rows the host flagged.
    cov2d[0][0] += low_pass_filter;
    cov2d[1][1] += low_pass_filter;

    float det = cov2d[0][0] * cov2d[1][1] - cov2d[0][1] * cov2d[0][1];
    det = max(det, low_pass_filter * low_pass_filter);

    // Mip-Splatting α-rescale companion (Yu et al. 2024 §3.3; gsplat
    // `antialiased` compensation). It shrinks per-splat alpha by the
    // screen-space-area ratio so the dilation preserves energy.
    alpha_rescale = compensate ? sqrt(clamp(det_raw / det, 0.0, 1.0)) : 1.0;

    float inv_det = 1.0 / det;
    vec3 conic = vec3(cov2d[1][1] * inv_det, -cov2d[0][1] * inv_det, cov2d[0][0] * inv_det);

    // Covariance of screen position and depth, times the inverse of the screen covariance before the dilation (gs_depth_slope).
    // Depth is -view z. The perspective J above is the negated Jacobian, the orthographic one is not, so the sign cancels in the
    // first case only. |J[0][0]| and |J[1][1]| are the pixels per world unit at the splat (focal / depth, or the orthographic
    // focal), so their smaller one gives the depth of one pixel for the slope's limit.
    vec2 screen_depth_cov = (J * cov3d[2]).xy * (gs_is_ortho ? -1.0 : 1.0);
    depth_slope = gs_depth_slope(raw_cov, screen_depth_cov, 1.0 / max(min(abs(J[0][0]), abs(J[1][1])), 1e-6));
    return conic;
}

#if defined(GS_HLOD_RELATIVE_PAYLOAD) && defined(GS_TILE_GLOBAL_SORT_EMIT_PASS)
// What the 5x5 grid needs to know of the shape of a splat.
struct GsReceiverShape {
    bool thin_x;
    bool thin_z;
    vec2 width;
    float yy;
    vec2 focal;
};

// The cheap part of the grid's conditions: a flat splat with a usable ellipse in front of the camera. The caller asks this
// before it forms the two end colours, so that a large round splat does not pay for a second light loop.
bool gs_receiver_shape(vec3 scale, vec3 point, vec3 conic, out GsReceiverShape shape) {
    vec3 s = abs(scale);
    shape.thin_x = s.x <= s.y && s.x <= s.z;
    shape.thin_z = !shape.thin_x && s.z < s.y;
    float thickness = shape.thin_x ? s.x : shape.thin_z ? s.z : s.y;
    shape.width = vec2(shape.thin_x ? s.y : s.x, shape.thin_z ? s.y : s.z);
    shape.yy = 0.0;
    shape.focal = vec2(params.projection_matrix[0].x, params.projection_matrix[1].y) * params.viewport_size * 0.5;
    if (!(thickness > 0.0 && 8.0 * thickness <= min(shape.width.x, shape.width.y) && conic.x > 0.0)) { return false; }
    shape.yy = conic.z - conic.y * conic.y / conic.x;
    return shape.yy > 0.0 && all(greaterThan(abs(shape.focal), vec2(1e-6))) &&
            -point.z > params.near_plane && -point.z < params.far_plane;
}

// Project a 5x5 grid in the whitened ellipse onto the receiver plane and pack
// filtered light visibility into four bits per sample. Keep the centre
// shadow from the light loop if any sample is invalid or visibility is uniform.
bool gs_receiver_grid(GsReceiverShape shape, vec4 rotation, vec3 point, vec3 normal, float bias,
        vec3 conic, float sigma2, bool omni, uint lamp, bool leaf, float centre, out uvec4 samples) {
    float yy = shape.yy;
    mat3 basis = mat3(scene_data_block.data.view_matrix);
    vec3 a = shape.thin_x ? vec3(0, 1, 0) : vec3(1, 0, 0);
    vec3 b = shape.thin_z ? vec3(0, 1, 0) : vec3(0, 0, 1);
    vec3 tangent = normalize(basis * gs_quat_rotate(rotation, a));
    vec3 bitangent = normalize(basis * gs_quat_rotate(rotation, b));
    vec3 plane = cross(tangent, bitangent);
    vec3 n = normal;
    if (!omni && dot(normal, directional_lights.data[0].direction) < 0.0) { n = -normal; }
    float xx = sqrt(conic.x);
    float grid[25];
    bool varying_light = false;
    for (uint j = 0u; j < 25u; ++j) {
        vec2 unit = (vec2(j % 5u, j / 5u) - 2.0) * GS_GRID_STEP;
        float dv = unit.y / sqrt(yy);
        float du = (unit.x - dv * conic.y / xx) / xx;
        vec3 ray = point / -point.z + vec3(vec2(du, dv) / shape.focal, 0.0);
        float denom = dot(plane, ray);
        if (!(abs(denom) > 1e-6)) { return false; }
        vec3 sample_pos = ray * (dot(plane, point) / denom);
        vec3 delta = sample_pos - point;
        vec2 local = vec2(dot(delta, tangent), dot(delta, bitangent)) / shape.width;
        if (!(-sample_pos.z > params.near_plane && -sample_pos.z < params.far_plane &&
                dot(local, local) <= sigma2)) { return false; }
        float v = centre;
        if (j != 12u) {
            if (omni) {
                // Use the ordinary atlas mapping and normal bias at the intersection,
                // including the hemisphere choice. Never normalize a zero light vector.
                vec3 to_light = omni_lights.data[lamp].position - sample_pos;
                if (!(dot(to_light, to_light) > 1e-12)) { return false; }
                vec3 facing = dot(normal, to_light) < 0.0 ? -normal : normal;
                float attenuation;
                v = gs_omni_shadow_factor(lamp, sample_pos, facing, scene_data_block.data.taa_frame_count, attenuation);
                // Beyond the light radius the atlas helper returns 1 (no occlusion),
                // not an illuminated receiver. Neither centre endpoint represents
                // this point. Keep the ordinary whole-splat colour in that case.
                if (!gs_omni_reaches(attenuation)) { return false; }
            } else {
                v = gs_directional_shadow(0u, sample_pos, n, scene_data_block.data.taa_frame_count, bias);
            }
        }
        if (!(v >= 0.0 && v <= 1.0)) { return false; }
        grid[j] = v;
        varying_light = varying_light || v != centre;
    }
    if (!varying_light) { return false; }

    // One finer cell has half the projected tangent sigma. Leaves instead
    // filter at the pixel box variance transported by the same ellipse map.
    vec2 variance = leaf ? vec2(conic.x + conic.y * conic.y / conic.x, yy) / 12.0 : vec2(0.25);
    vec2 blur = exp(vec2(-0.5 * GS_GRID_STEP * GS_GRID_STEP) / max(variance, vec2(1e-10)));
    float horiz[25];
    for (int i = 0; i < 25; ++i) {
        float accum = grid[i], total = 1.0;
        if (i % 5 > 0) { accum += blur.x * grid[i - 1]; total += blur.x; }
        if (i % 5 < 4) { accum += blur.x * grid[i + 1]; total += blur.x; }
        horiz[i] = accum / total;
    }
    samples = uvec4(0);
    for (int i = 0; i < 25; ++i) {
        float accum = horiz[i], total = 1.0;
        if (i >= 5) { accum += blur.y * horiz[i - 5]; total += blur.y; }
        if (i < 20) { accum += blur.y * horiz[i + 5]; total += blur.y; }
        samples[i / 8] |= uint(round(15.0 * clamp(accum / total, 0.0, 1.0))) << uint((i % 8) * 4);
    }
    return true;
}
#endif

// Light on a splat, in linear light like on a mesh (#1861). p_captured is the splat's own colour, sRGB-encoded; p_removed is
// the share of it that shadows remove; p_light is all light that the scene adds, in linear light. Returns the encoded colour
// for blending. A splat without light and shadow keeps its colour bit by bit.
vec3 gs_light_splat(vec3 p_captured, float p_removed, vec3 p_light) {
    if (p_removed == 0.0 && p_light == vec3(0.0)) { return p_captured; }
    // Hand NaN and Inf on to the caller's check (#1168); the curve would hide them.
    if (!gs_color_is_finite(p_captured) || !gs_color_is_finite(p_light)) { return p_captured + p_light; }
    return gs_linear_to_splat(gs_splat_to_linear(p_captured) * (1.0 - p_removed) + p_light);
}

#if defined(GS_TILE_GLOBAL_SORT_COUNT_PASS) || defined(GS_TILE_GLOBAL_SORT_EMIT_PASS)
// The tiles of one splat in the box tile_min..tile_max (inclusive): the whole footprint, or one block of it (#2011). COUNT
// counts one overlap record per covered tile; EMIT writes it into the global key/value arrays and returns how many it had.
uint gs_walk_tiles(vec2 center, vec3 conic, float sigma2, float raw_min_radius, ivec2 tile_min, ivec2 tile_max,
        uint global_idx, uint gaussian_idx, uint instance_id, float linear_depth, uint sort_tie) {
    uint walked = 0u;
    uint hotspot_pressure_threshold = gs_get_hotspot_pressure_threshold();
    float hotspot_min_radius = gs_get_hotspot_min_radius_px();
#ifdef GS_RECORD_LOSS_CAPTURE
    uint splat_ref_idx = sorted_indices.indices[global_idx];
    uint packed_atlas = splat_ref_buffer.splat_refs[splat_ref_idx].atlas_index;
#endif
    for (int ty = tile_min.y; ty <= tile_max.y; ++ty) {
        for (int tx = tile_min.x; tx <= tile_max.x; ++tx) {
            if (!gs_tile_intersects_projected_ellipse(center, conic, sigma2, tx, ty)) {
                continue;
            }
            uint tile_idx = uint(ty) * uint(params.tile_count.x) + uint(tx);
            uint prev_count = prev_tile_counts.counts[tile_idx];
            if (gs_should_hotspot_prune_overlap(prev_count, raw_min_radius,
                    hotspot_pressure_threshold, hotspot_min_radius)) {
                continue;
            }
            if (!gs_keep_overlap_record(gaussian_idx, instance_id, tile_idx)) {
                continue;
            }
            walked += 1u;
#ifdef GS_RECORD_LOSS_CAPTURE
            gs_membership_append(tile_idx, global_idx, splat_ref_idx, gaussian_idx, instance_id, packed_atlas);
#endif
#ifdef GS_TILE_GLOBAL_SORT_COUNT_PASS
            atomicAdd(tile_counts.counts[tile_idx], 1u);
#else
            uvec2 range = tile_ranges.ranges[tile_idx];
            uint local_offset = atomicAdd(tile_counts.counts[tile_idx], 1u);
#if defined(GS_TESTS_ENABLED) && defined(GS_TEST_TILE_EMIT_ORDER_PERMUTE)
            // #1544 test hook: a forced per-frame permutation of the emit order. Odd frames take the
            // tile's slots in reverse, so equal sort keys reach the sort in a different order.
            if ((debug_audit.frame_id & 1u) != 0u && local_offset < range.y) {
                local_offset = range.y - 1u - local_offset;
            }
#endif
            if (local_offset >= range.y) {
                // Undo the cursor increment so tile_counts reflects emitted (clamped) records.
                atomicAdd(tile_counts.counts[tile_idx], 0xFFFFFFFFu); // -1
#ifdef GS_RECORD_LOSS_CAPTURE
                gs_membership_drop(tile_idx, global_idx, splat_ref_idx, gaussian_idx, instance_id,
                        packed_atlas, local_offset, range, true);
#endif
                atomicAdd(overflow_stats.overflow_splats_clamped, 1u);
                atomicOr(overflow_stats.overflow_drop_signal, GS_OVERFLOW_DROP_BINNING | GS_OVERFLOW_DROP_BINNING_TILE_RANGE); // C4b: resident drop flag (per-tile capacity)
                continue;
            }
            uint record_idx = range.x + local_offset;
            uint overlap_limit = indirect_dispatch.element_count;
            if (record_idx >= overlap_limit) {
#ifdef GS_RECORD_LOSS_CAPTURE
                gs_membership_drop(tile_idx, global_idx, splat_ref_idx, gaussian_idx, instance_id,
                        packed_atlas, local_offset, range, false);
#endif
                // Global overlap budget exhausted. Do not write past the allocated key/value range.
                atomicAdd(overflow_stats.overflow_splats_clamped, 1u);
                atomicOr(overflow_stats.overflow_drop_signal, GS_OVERFLOW_DROP_BINNING | GS_OVERFLOW_DROP_BINNING_BUDGET); // C4b: resident drop flag (global overlap budget)
                continue;
            }
            global_sort_keys.keys[record_idx] = gs_pack_sort_key(tile_idx, linear_depth, sort_tie);
            global_sort_values.values[record_idx] = global_idx;
#endif
        }
    }
    return walked;
}

// One block of a listed splat (#2011).
void gs_walk_large_splat_block() {
    uint block = gl_GlobalInvocationID.x;
    uint used = large_splats.used;
    if (block >= (used & GS_LARGE_SPLAT_BLOCK_MASK)) {
        return;
    }
    LargeSplat splat = large_splats.entries[gs_find_large_splat(block, used >> GS_LARGE_SPLAT_BLOCK_BITS)];
#ifdef GS_TILE_GLOBAL_SORT_EMIT_PASS
    if ((splat.block_start & GS_LARGE_SPLAT_EMITTED) == 0u) {
        return; // EMIT left before the payload; the ordinary walk emits nothing there either.
    }
#endif
    vec2 center;
    vec3 conic;
    float sigma2;
    float raw_min_radius;
    ivec2 tile_min;
    ivec2 tile_max;
    gs_unpack_binning_footprint(splat.footprint, center, conic, sigma2, raw_min_radius, tile_min, tile_max);
    uvec2 grid = gs_large_splat_grid(tile_min, tile_max);
    block -= splat.block_start & GS_LARGE_SPLAT_BLOCK_MASK;
    ivec2 first = tile_min + ivec2(uvec2(block % grid.x, block / grid.x)) * GS_LARGE_SPLAT_BLOCK_TILES;
    ivec2 last = min(first + ivec2(GS_LARGE_SPLAT_BLOCK_TILES - 1), tile_max);
    uint walked = gs_walk_tiles(center, conic, sigma2, raw_min_radius, first, last, splat.global_idx, splat.gaussian_idx,
            splat.instance_id, uintBitsToFloat(splat.linear_depth), splat.sort_tie);
#ifdef GS_TILE_GLOBAL_SORT_EMIT_PASS
    atomicAdd(overflow_stats.overflow_splats_aggregated, walked);
#if defined(GS_HLOD_RELATIVE_PAYLOAD)
    atomicAdd(hlod_level_stats.records[splat.level_slot], walked);
#endif
#endif
}
#endif

// Compute entry point for the active tile binning pass.
void main() {
#if defined(GS_TILE_GLOBAL_SORT_COUNT_PASS) || defined(GS_TILE_GLOBAL_SORT_EMIT_PASS)
    if (GS_LARGE_SPLAT_WALK) {
        gs_walk_large_splat_block();
        return;
    }
#endif
    uint global_idx = gl_GlobalInvocationID.x;
#if defined(GS_HLOD_RELATIVE_PAYLOAD) && defined(GS_TILE_GLOBAL_SORT_COUNT_PASS)
    // COUNT precedes EMIT, including on retries. Clear before any early return.
    uint visible = instance_indirect.element_count;
    if (global_idx == 0u && gs_shadow_grid_capacity(visible, uint(projection_buffer.projected_gaussians.length())) > 0u) {
        projection_buffer.projected_gaussians[visible].data[0] = 0u;
    }
#endif

#if defined(GS_RECORD_LOSS_CAPTURE) && defined(GS_TILE_GLOBAL_SORT_EMIT_PASS)
    if (global_idx == 0u && membership_control.selection.x == 3u) {
        // Actual descriptor spans from runtime arrays, not an estimated CPU record count.
        membership_capture.words[118] = uint(global_sort_keys.keys.length());
        membership_capture.words[119] = uint(global_sort_values.values.length());
        membership_capture.words[120] = uint(GS_SORT_KEY_BITS / 8);
        membership_capture.words[121] = uint(tile_counts.counts.length());
        membership_capture.words[122] = uint(tile_ranges.ranges.length());
        membership_capture.words[123] = uint(prev_tile_counts.counts.length());
        membership_capture.words[124] = uint(subpixel_visibility.visible.length());
        membership_capture.words[125] = 1u;
    }
#endif

    if (global_idx >= gs_get_visible_gaussian_count()) {
        return;
    }

    GS_DEBUG_INCREMENT(total_processed);

    uint splat_ref_idx = sorted_indices.indices[global_idx];
    if (splat_ref_idx >= gs_get_visible_gaussian_count()) {
        GS_DEBUG_INCREMENT(index_mismatch_count);
        return;
    }
    SplatRefGPU splat_ref = splat_ref_buffer.splat_refs[splat_ref_idx];
    uint gaussian_idx = gs_splat_ref_atlas_index(splat_ref.atlas_index);
    if (gaussian_idx >= params.total_gaussians) {
        GS_DEBUG_INCREMENT(index_mismatch_count);
        return;
    }
    if (splat_ref.instance_id >= uint(instance_buffer.instances.length())) {
        GS_DEBUG_INCREMENT(index_mismatch_count);
        return;
    }
    InstanceDataGPU instance = instance_buffer.instances[splat_ref.instance_id];
    uint chunk_sh_limit = gs_splat_ref_sh_limit(splat_ref.atlas_index);

#if defined(USE_QUANTIZED_GAUSSIANS)
    GaussianQuantized src = atlas_gaussian_buffer.gaussians[gaussian_idx];
    uint quant_id = gs_quantized_chunk_index(src);
    if (quant_id >= uint(quantization_buffer.chunks.length()) || quant_id >= uint(chunk_meta_buffer.chunk_meta.length())) {
        GS_DEBUG_INCREMENT(index_mismatch_count);
        return;
    }
    ChunkQuantization quant = quantization_buffer.chunks[quant_id];
    ChunkMetaGPU chunk_meta = chunk_meta_buffer.chunk_meta[quant_id];
    vec3 local_position = dequantize_position(extract_quantized_position(src.position_chunk), quant);
    vec3 local_scale = LOAD_SCALE_QUANTIZED(src, quant);
    vec4 local_rotation = extract_rotation(src.rotation_lo, src.rotation_hi);

    Gaussian g;
    g.opacity = src.opacity;
    g.semantic = src.semantic;
    g.sh_dc = src.sh_dc;
    g.sh_metadata = gs_build_quantized_sh_metadata(24u, (chunk_meta.flags & GS_ASSET_FLAG_DC_LINEAR_RGB) != 0u);
    for (int i = 0; i < 24; ++i) {
        g.sh_encoded[i] = src.sh_encoded[i];
    }
    // Normal + stroke_age ARE carried in the 160-byte quantized payload
    // (pack_gaussian_quantized writes normal_xy / normal_z_stroke), so decode
    // them here. Zeroing g.normal used to force the thinnest-axis fallback below
    // (see normal_mode handling), which produced flat/incorrect lighting on
    // quantized assets — the "quantized = unlit" symptom (#510).
    g.normal = LOAD_NORMAL_QUANTIZED(src);
    // stroke_age / brush_axes / painterly_meta / area are no longer carried by
    // Gaussian: nothing in any shader ever read them, and three of the four were
    // only ever assigned zero here. The 160-byte payload still encodes stroke_age
    // alongside the normal (normal_z_stroke) -- it simply has no consumer, so it
    // is left undecoded rather than written into a field nobody reads. The
    // painterly path seeds its stylization from splat position, as before.
#else
    Gaussian g = atlas_gaussian_buffer.gaussians[gaussian_idx];
    vec3 local_position = g.position;
    vec3 local_scale = g.scale;
    vec4 local_rotation = g.rotation;
#endif

    float hlod_record_fade = 1.0; // S6 record fade (ADR 6.7); 1 off the HLOD route.
#if defined(GS_HLOD_RELATIVE_PAYLOAD)
    if (splat_ref_idx >= uint(hlod_draw_entry_buffer.draw_entries.length())) {
        GS_DEBUG_INCREMENT(index_mismatch_count);
        return;
    }
    uint draw_entry = hlod_draw_entry_buffer.draw_entries[splat_ref_idx];
    if (draw_entry >= hlod_draw_list_buffer.entries.length()) {
        GS_DEBUG_INCREMENT(index_mismatch_count);
        return;
    }
    DrawnNodeGPU selected = hlod_draw_list_buffer.entries[draw_entry];
    if (selected.instance_id != splat_ref.instance_id || selected.chunk_id >= chunk_meta_buffer.chunk_meta.length()) {
        GS_DEBUG_INCREMENT(index_mismatch_count);
        return;
    }
    ChunkMetaGPU selected_node = chunk_meta_buffer.chunk_meta[selected.chunk_id];
    uint reverse_slot = 0xffffffffu;
    if (selected_node.page_table_ref != 0u) {
        uint physical_page = gaussian_idx >> GS_HLOD_PAGE_SHIFT;
        if (physical_page >= uint(hlod_page_owner.owners.length())) {
            GS_DEBUG_INCREMENT(index_mismatch_count);
            return;
        }
        reverse_slot = hlod_page_owner.owners[physical_page];
    }
    uint local_splat_index;
    if (!gs_hlod_local_splat_index(gaussian_idx, reverse_slot, selected_node.page_table_ref,
            selected_node.atlas_base, selected_node.splat_count, local_splat_index)) {
        GS_DEBUG_INCREMENT(index_mismatch_count);
        return;
    }
    uint identity_hash = gs_splat_identity_hash(selected_node.reserved_node_y, local_splat_index, instance.placement_key);
    vec3 hlod_camera_offset = selected.camera_offset.xyz;
    // S6 cross-fade (ADR 6.7): a fading parent and its children are both drawn; the record's fade is an opacity factor
    // of the record. It scales the opacity every colour consumer sees (alpha clip, opacity-aware bounds, raster), so
    // COUNT and EMIT see the same value, but never the positional deformation: the legacy wind weight depends on the
    // stored opacity, and depth (sort) and the shadow caster deform with it, so the fade is applied after the deformation
    // (below). It depends on the record only, never on the atlas address (D1). The sub-pixel thinning is keyed by the
    // identity hash and decided from the footprint, so a fade never changes which splats it draws. A non-finite or
    // out-of-range value is clamped.
    hlod_record_fade = clamp(selected.fade, 0.0, 1.0);
#endif

    RegionOverrideGPU region_override = gs_region_resolve(instance, g.semantic, gaussian_idx);
    vec4 region_emissive_opacity = gs_region_emissive_opacity(region_override.emissive_opacity);
    if ((region_override.flags & GS_REGION_HIDE) != 0u || region_emissive_opacity.w == 0.0 ||
            ((instance.ids.y & GS_INSTANCE_FLAG_SHADOW_PASS) != 0u && (region_override.flags & GS_REGION_NO_SHADOW) != 0u)) { return; }

    // Optional per-splat alpha clip. It runs before world transform/projection
    // only when projects opt into an aggressive threshold. The default stays 0
    // so opacity_multiplier can still recover low-opacity real-scan splats.
    if (g.opacity * hlod_record_fade <= gs_get_alpha_clip()) {
        return;
    }

    uint instance_flags = instance.ids.y;
    float uniform_scale = abs(instance.translation_scale.w);
#if defined(GS_HLOD_RELATIVE_PAYLOAD)
    // Camera-relative frame (gs_camera_relative.glsl); T is already inside the per-draw offset.
    vec3 world_position = gs_hlod_camera_relative_position(local_position, instance_flags,
            instance.rotation, uniform_scale, hlod_camera_offset);
    vec3 frame_anchor = params.camera_position.xyz;
    vec3 frame_camera = vec3(0.0);
#else
    vec3 scaled_position = (instance_flags & GS_INSTANCE_FLAG_SCALE_IDENTITY) != 0u
            ? local_position
            : local_position * uniform_scale;
    vec3 world_position = (instance_flags & GS_INSTANCE_FLAG_ROTATION_IDENTITY) != 0u
            ? scaled_position
            : gs_quat_rotate(instance.rotation, scaled_position);
    if ((instance_flags & GS_INSTANCE_FLAG_TRANSLATION_ZERO) == 0u) {
        world_position += instance.translation_scale.xyz;
    }
    vec3 frame_anchor = vec3(0.0);
    vec3 frame_camera = params.camera_position.xyz;
#endif
    float instance_intensity = max(instance.params.z, 0.0);
    float instance_wind_mode = instance.params.w;
#if defined(GS_HLOD_RELATIVE_PAYLOAD)
    uint wind_level = selected.level == GS_DRAWN_NODE_LEVEL_NONE ? 0u : selected.level;
#else
    uint wind_level = 0u;
#endif
#ifdef GS_GAME_1_CAPTURE
    vec3 game_rest_position = world_position + frame_anchor;
#endif
    #ifdef GS_GAME_1_CAPTURE
    if (splat_ref.instance_id == 0u && (gs_game_1.header.w >> 16u) != 0u && wind_level + 1u != (gs_game_1.header.w >> 16u)) { return; }
#endif
    float deformation_fade = gs_wind_distance_level_fade(world_position - frame_camera, wind_level);
#if defined(GS_TESTS_ENABLED) && defined(GS_TEST_ADDRESS_WIND_PHASE)
    gs_test_wind_atlas_address = gaussian_idx;
#endif
    GSDeformationResult deformation = gs_apply_wind_deformation(world_position,
            g.opacity,
            gs_region_wind_semantic(g.semantic, region_override.flags),
            instance_intensity,
            instance_wind_mode,
            instance.wind_params,
            instance.effect_params,
            params.wind_dir_strength,
            params.wind_time_config,
            params.effector_meta,
            params.effector_spheres,
            params.effector_configs,
            params.effector_opacity_configs,
            frame_anchor,
            deformation_fade);
    // The record fade after the deformation: effector opacity is a product with the stored opacity, so this equals
    // deforming the faded opacity for colour while the position stays the one depth and the caster compute.
    deformation.opacity *= hlod_record_fade;
    g.opacity *= hlod_record_fade;
    world_position = deformation.position;
    vec3 world_scale =(instance_flags & GS_INSTANCE_FLAG_SCALE_IDENTITY) != 0u
            ? local_scale
            : local_scale * uniform_scale;
    vec4 world_rotation = (instance_flags & GS_INSTANCE_FLAG_ROTATION_IDENTITY) != 0u
            ? local_rotation
            : gs_quat_mul(instance.rotation, local_rotation);

    g.position = world_position;
    g.scale = world_scale;
    g.rotation = world_rotation;

    vec2 screen_pos;
    mat2 cov2d;
    float linear_depth;
    float raw_min_radius_proj;  // Pre-low-pass-filter minor radius for the sub-pixel test (#797, #1851)
    float alpha_rescale_proj;   // Mip-Splatting α-rescale companion to the cov2d low-pass.
    vec2 depth_slope;           // Depth per pixel for the clip against the scene depth (#1922)
    bool compensate_low_pass = (instance_flags & GS_INSTANCE_FLAG_ANTIALIASED) != 0u;
    // The rescale is always computed: without the flag an instance uses it only for its sub-pixel splats (#1851, below).
    float sheet_depth;
    vec3 anchor_shift;
    float anchor_opacity;
    vec3 conic = project_gaussian_2d(g, true, screen_pos, cov2d, linear_depth, raw_min_radius_proj, alpha_rescale_proj,
            anchor_shift, anchor_opacity, depth_slope, sheet_depth);
    g.opacity *= anchor_opacity;
    deformation.opacity *= anchor_opacity;
    const float low_pass_rescale = alpha_rescale_proj;
    if (!compensate_low_pass) {
        alpha_rescale_proj = 1.0;
    }
    if (conic == vec3(0.0)) {
        // Counter already incremented in project_gaussian_2d
        return;
    }

    // Stochastic distance cull. Its key is the atlas address, which on the HLOD route depends on
    // streaming completion order and residency history, so the same cut drew a different subset
    // of distant splats per process or reload (D1). The HLOD route never applies it: its cut
    // already thins with distance. The canonical route keeps it (still address-keyed; follow-up)
    // and counts every drop in distance_cull_dropped_splats, once per frame (not in COUNT).
#if !defined(GS_HLOD_RELATIVE_PAYLOAD)
    float world_dist = length(frame_camera - g.position);
    // global_idx is rank-based and changes with camera motion, so the key uses the atlas index.
    uint distance_cull_key = gaussian_idx;
    if (splat_ref.instance_id != 0u) {
        distance_cull_key = gs_hash_u32(distance_cull_key ^ (splat_ref.instance_id * 0x9e3779b9u));
    }
    if (gs_should_distance_cull(distance_cull_key, world_dist)) {
        GS_DEBUG_INCREMENT(distance_cull_reject);
#if !defined(GS_TILE_GLOBAL_SORT_COUNT_PASS)
        atomicAdd(overflow_stats.distance_cull_dropped_splats, 1u);
#endif
        return;
    }
#endif

    // The payload stores screen_pos as raw fp32 (#1153), so binning and rasterization see
    // the same centre without re-quantizing it here.

    float max_sigma = MAX_SIGMA;
    // GS_TIGHTER_BOUNDS multiplier (was MAX_SIGMA * 0.85) removed: silently
    // shrinking the binning iso below the raster alpha cutoff (1/255) produces
    // tile-aligned bands that move with camera direction. If this perf knob
    // is reintroduced, the raster-side alpha threshold must tighten in lockstep
    // (e.g. by deriving GS_RASTER_ALPHA_THRESHOLD from a paired uniform).
    // Flag wiring kept for telemetry and tier-preset compatibility.
    vec2 viewport_size = max(params.viewport_size, vec2(1.0));
    float viewport_diag = length(viewport_size);
    EigenInfo eigen = compute_eigen(cov2d, sheet_depth, viewport_size);

    // Check for skip signal from compute_eigen (astronomically large covariance)
    if (eigen.radius0 <= 0.0 || eigen.radius1 <= 0.0) {
        GS_DEBUG_INCREMENT(radius_reject);
        return;
    }
    bool rebuild_conic = eigen.clamped;

    // compute_eigen already caps eigenvalues. ALWAYS rebuild conic from the capped values
    // to ensure the rasterizer gets proper gaussian falloff for large splats.
    float r0 = eigen.radius0;
    float r1 = eigen.radius1;
    float big = max(r0, r1);
    float small = max(min(r0, r1), 1e-6);
    float aspect = big / small;

    // Track PRE-CLAMP max aspect ratio (before any clamping) - this is the raw distribution
    uint aspect_preclamp_q8 = uint(clamp(aspect * 256.0, 0.0, 65535.0));
    GS_DEBUG_MAX(max_aspect_preclamp_q8, aspect_preclamp_q8);

    // Diagnostic: track high aspect ratios before clamping
    if (aspect > 5.0) {
        GS_DEBUG_INCREMENT(high_aspect_ratio_count);
    }

    // Use configurable max aspect ratio from RenderParams.
    float max_aspect = max(params.max_conic_aspect, 1.0);  // Ensure at least 1:1
    float aspect_fade = 1.0;
    if (aspect > max_aspect) {
        // Quadratic falloff for more aggressive fade on extreme aspect ratios
        float ratio = max_aspect / aspect;
        aspect_fade = ratio * ratio;
        GS_DEBUG_INCREMENT(extreme_conic_count);
        float clamped_small = big / max_aspect;
        if (r0 < r1) {
            r0 = clamped_small;
        } else {
            r1 = clamped_small;
        }
        eigen.radius0 = r0;
        eigen.radius1 = r1;
        rebuild_conic = true;
    }

    // Track POST-CLAMP max aspect ratio (after max_aspect clamp)
    float aspect_postclamp = max(r0, r1) / max(min(r0, r1), 1e-6);
    uint aspect_postclamp_q8 = uint(clamp(aspect_postclamp * 256.0, 0.0, 65535.0));
    GS_DEBUG_MAX(max_aspect_q8, aspect_postclamp_q8);

    if (rebuild_conic) {
        // Rebuild cov2d and conic when eigenvalues are clamped to keep rasterizer inputs consistent.
        mat2 cov2d_rebuilt = mat2(
                r0 * r0 * eigen.axis0.x * eigen.axis0.x + r1 * r1 * eigen.axis1.x * eigen.axis1.x,
                r0 * r0 * eigen.axis0.x * eigen.axis0.y + r1 * r1 * eigen.axis1.x * eigen.axis1.y,
                r0 * r0 * eigen.axis0.y * eigen.axis0.x + r1 * r1 * eigen.axis1.y * eigen.axis1.x,
                r0 * r0 * eigen.axis0.y * eigen.axis0.y + r1 * r1 * eigen.axis1.y * eigen.axis1.y);
        cov2d = cov2d_rebuilt;
        float det_rebuilt = cov2d[0][0] * cov2d[1][1] - cov2d[0][1] * cov2d[0][1];
        det_rebuilt = max(det_rebuilt, 1e-6);
        float inv_det_rebuilt = 1.0 / det_rebuilt;
        conic = vec3(cov2d[1][1] * inv_det_rebuilt, -cov2d[0][1] * inv_det_rebuilt, cov2d[0][0] * inv_det_rebuilt);
    }

    // ========================================================================
    // Opacity-Aware Bounding (FlashGS Optimization)
    // ========================================================================
    // When enabled, we compute an effective sigma based on the opacity and
    // visibility threshold. Low-opacity splats get smaller bounds, reducing
    // the number of tile-Gaussian pairs by up to 94%.
    //
    // The effective sigma is: sqrt(2 * ln(alpha/tau))
    // where alpha is the splat opacity and tau is the visibility threshold.
    // ========================================================================
    float effective_sigma = max_sigma; // Default to conservative bounds

    if (gs_is_opacity_aware_culling_enabled()) {
        // Clamp the runtime binning threshold to the raster's compile-time cutoff. A user
        // may raise visibility_threshold (property range up to 0.1); without this clamp that
        // would shrink effective_sigma INSIDE the fixed GS_RASTER_ALPHA_THRESHOLD contour the
        // rasterizer actually shades, dropping visible splats. No-op at the default (both 1/255);
        // only ever widens the bound. Also keeps effective_sigma a valid upper bound for the
        // ellipse_sigma2 tightening below.
        float visibility_threshold = min(gs_get_visibility_threshold(), GS_RASTER_ALPHA_THRESHOLD);
        // Use the base opacity (before any fades) for radius calculation
        // This ensures consistent culling regardless of size/aspect fades
        float base_opacity_for_culling = clamp(max(g.opacity, deformation.opacity) * region_emissive_opacity.w * instance.params.x *
                params.opacity_multiplier, 0.0, 1.0);

        // Compute opacity-aware sigma (number of standard deviations to extend)
        effective_sigma = compute_opacity_aware_sigma(base_opacity_for_culling, visibility_threshold, max_sigma);

        // If the splat is effectively invisible (opacity <= threshold), skip it entirely
        if (effective_sigma <= 0.0) {
            GS_DEBUG_INCREMENT(radius_reject);
            return;
        }
    }

    vec2 axis_extent0 = eigen.axis0 * eigen.radius0 * effective_sigma;
    vec2 axis_extent1 = eigen.axis1 * eigen.radius1 * effective_sigma;

    float max_radius = max(eigen.radius0, eigen.radius1) * effective_sigma;
    float min_radius = min(eigen.radius0, eigen.radius1) * effective_sigma;

    // Use RAW min radius (pre-aspect-clamp) for the sub-pixel test (#797, #1851)
    // The aspect-clamped min_radius is artificially inflated (e.g., 1.8px minimum),
    // preventing effective culling of truly subpixel splats at distance.
    // Use RAW minor radius from projection (computed BEFORE low-pass filter) for the sub-pixel test (#797, #1851)
    // The low-pass floor inflates projected radii for anti-aliasing, so raw radius is the stable sub-pixel signal.
    // raw_min_radius_proj is the true screen-space minor radius before any anti-aliasing.
    float raw_min_radius_px = raw_min_radius_proj * effective_sigma;

    const float MIN_SPLAT_RADIUS = 0.1;
    float min_allowed_radius = max(MIN_SPLAT_RADIUS, params.tiny_splat_screen_radius);

    // Debug: capture sub-pixel inputs (Q8.8 fixed-point)
    uint tiny_param_q8 = uint(clamp(params.tiny_splat_screen_radius * 256.0, 0.0, 4294967295.0));
    uint min_allowed_q8 = uint(clamp(min_allowed_radius * 256.0, 0.0, 4294967295.0));
    uint raw_min_q8 = uint(clamp(raw_min_radius_px * 256.0, 0.0, 4294967295.0));
    GS_DEBUG_MAX(tiny_splat_param_q8, tiny_param_q8);
    GS_DEBUG_MAX(min_allowed_radius_q8, min_allowed_q8);
    GS_DEBUG_MAX(min_radius_min_q8_inv, 0xFFFFFFFFu - raw_min_q8);

    // Sub-pixel splats are thinned, not dropped (#1851). Dropping every splat under the edge s (tiny_splat_screen_radius,
    // raw minor radius) left a leaf of sub-pixel splats black wherever the HLOD cut draws it beside a sibling the view
    // still resolves (#1883). From s up to s + GS_SUBPIXEL_RAMP_WIDTH_PX the Mip-Splatting rescale (the share of the
    // dilated footprint's mass the splat really has) is blended in with the weight w, fully below s: the dilation widens
    // such a splat, and without the rescale it would gain that mass. An antialiased instance keeps its full rescale.
    // The thinning and the rim follow below, once the fades are known. Nothing here depends on an earlier frame.
    const float subpixel_weight = clamp((min_allowed_radius + GS_SUBPIXEL_RAMP_WIDTH_PX - raw_min_radius_px) /
            GS_SUBPIXEL_RAMP_WIDTH_PX, 0.0, 1.0);
    if (!compensate_low_pass) {
        alpha_rescale_proj = mix(1.0, low_pass_rescale, subpixel_weight);
    }

    // Blend out both volume heuristics with the same confidence as the
    // covariance cap. Measure them on the old volume radius: enlarging a
    // surface footprint must not make it *darker* in the transition.
    float volume_radius = min(max_radius, GS_VOLUME_MAX_SIGMA_PX * effective_sigma);
    float volume_weight = 1.0 - eigen.sheet_weight;
    float fade_t = smoothstep(float(TILE_SIZE) * 16.0, float(TILE_SIZE) * 32.0, volume_radius);
    float size_fade = mix(1.0, 0.7, fade_t * volume_weight);

    // Clamp extreme radii, but never below what's needed to cover the viewport.
    vec2 far_edge = max(screen_pos, viewport_size - screen_pos);
    float viewport_cover_radius = length(far_edge);
    float max_allowed_radius = max(float(TILE_SIZE) * 20.0, viewport_cover_radius);
    if (max_radius > max_allowed_radius && max_radius > 0.0) {
        float clamp_scale = max_allowed_radius / max_radius;
        // Scale radii to keep conic consistent with the clamped bbox.
        eigen.radius0 *= clamp_scale;
        eigen.radius1 *= clamp_scale;
        r0 = eigen.radius0;
        r1 = eigen.radius1;
        max_radius = max_allowed_radius;
        min_radius *= clamp_scale;
        axis_extent0 *= clamp_scale;
        axis_extent1 *= clamp_scale;

        // Rebuild cov2d and conic after clamping radii.
        cov2d = mat2(
                r0 * r0 * eigen.axis0.x * eigen.axis0.x + r1 * r1 * eigen.axis1.x * eigen.axis1.x,
                r0 * r0 * eigen.axis0.x * eigen.axis0.y + r1 * r1 * eigen.axis1.x * eigen.axis1.y,
                r0 * r0 * eigen.axis0.y * eigen.axis0.x + r1 * r1 * eigen.axis1.y * eigen.axis1.x,
                r0 * r0 * eigen.axis0.y * eigen.axis0.y + r1 * r1 * eigen.axis1.y * eigen.axis1.y);
        float det_rebuilt2 = cov2d[0][0] * cov2d[1][1] - cov2d[0][1] * cov2d[0][1];
        det_rebuilt2 = max(det_rebuilt2, 1e-6);
        float inv_det_rebuilt2 = 1.0 / det_rebuilt2;
        conic = vec3(cov2d[1][1] * inv_det_rebuilt2, -cov2d[0][1] * inv_det_rebuilt2, cov2d[0][0] * inv_det_rebuilt2);
    }

    // Suppress near-camera giant splats that create "lens dirt/fireflies" overlays.
    // Keep this soft (opacity fade) so close-up transitions remain stable.
    float close_radius_start = max(float(TILE_SIZE) * 8.0, viewport_diag * 0.22);
    float close_radius_end = max(close_radius_start + float(TILE_SIZE) * 4.0, viewport_diag * 0.55);
    float radius_pressure = smoothstep(close_radius_start, close_radius_end, min(volume_radius, max_radius));
    float near_pressure = 1.0 - smoothstep(0.006, 0.03, linear_depth);
    float lens_fade = 1.0 - (radius_pressure * near_pressure) * volume_weight;
    if (lens_fade <= 0.02) {
        GS_DEBUG_INCREMENT(radius_reject);
        return;
    }

    vec2 ellipse_half_extent = vec2(abs(axis_extent0.x) + abs(axis_extent1.x),
            abs(axis_extent0.y) + abs(axis_extent1.y));


    vec2 bbox_min = screen_pos - ellipse_half_extent;
    vec2 bbox_max = screen_pos + ellipse_half_extent;

    // Enhanced viewport bounds checking with margin for precision
    // Skip hard reject to avoid false positives that create holes; clamp instead.

    // Validate bounding box integrity
    if (bbox_min.x >= bbox_max.x || bbox_min.y >= bbox_max.y ||
        any(isnan(bbox_min)) || any(isnan(bbox_max)) ||
        any(isinf(bbox_min)) || any(isinf(bbox_max))) {
        GS_DEBUG_INCREMENT(bbox_integrity_reject);
        return; // Invalid bounding box
    }

    float inv_tile = 1.0 / float(TILE_SIZE);
    // Pad bounds before tile quantization to avoid edge cutoffs.
    // For close-up splats with large footprints, we need more padding because:
    // 1. Large splats have more numerical error in their bbox computation
    // 2. Edge tiles are sensitive to sub-pixel rounding
    // Base padding of half a tile, plus a fraction of the splat's footprint. (The
    // half-float centre quantization pad is gone: the payload centre is exact fp32, #1153.)
    float base_pad = float(TILE_SIZE) * 0.5;
    float footprint_pad = max(ellipse_half_extent.x, ellipse_half_extent.y) * 0.02;
    float tile_pad = max(base_pad, footprint_pad);
    vec2 padded_min = bbox_min - vec2(tile_pad);
    vec2 padded_max = bbox_max + vec2(tile_pad);
    int min_tile_x = int(floor(padded_min.x * inv_tile));
    int max_tile_x = int(ceil(padded_max.x * inv_tile));
    int min_tile_y = int(floor(padded_min.y * inv_tile));
    int max_tile_y = int(ceil(padded_max.y * inv_tile));

    ivec2 tile_extent = max(ivec2(params.tile_count) - ivec2(1), ivec2(0));
    min_tile_x = clamp(min_tile_x, 0, tile_extent.x);
    max_tile_x = clamp(max_tile_x, 0, tile_extent.x);
    min_tile_y = clamp(min_tile_y, 0, tile_extent.y);
    max_tile_y = clamp(max_tile_y, 0, tile_extent.y);

    if (min_tile_x > max_tile_x || min_tile_y > max_tile_y) {
        GS_DEBUG_INCREMENT(tile_extent_reject);
        return;
    }

    if (debug_audit.enabled != 0u && debug_audit.sample_count > 0u) {
        uint audit_count = min(debug_audit.sample_count, GS_DEBUG_SPLAT_AUDIT_MAX_SAMPLES);
        for (uint a = 0u; a < audit_count; ++a) {
            if (debug_audit.entries[a].global_idx == global_idx) {
                uint flags = GS_AUDIT_FLAG_PROJECTED;
                vec2 audit_viewport = max(params.viewport_size, vec2(1.0));
                if (screen_pos.x >= 0.0 && screen_pos.y >= 0.0 &&
                        screen_pos.x < audit_viewport.x && screen_pos.y < audit_viewport.y) {
                    flags |= GS_AUDIT_FLAG_IN_VIEWPORT;
                    vec2 clamped_px = clamp(floor(screen_pos), vec2(0.0), audit_viewport - vec2(1.0));
                    debug_audit.entries[a].expected_x = uint(clamped_px.x);
                    debug_audit.entries[a].expected_y = uint(clamped_px.y);
                }
                atomicOr(debug_audit.entries[a].flags, flags);
                break;
            }
        }
    }

    // Validate conic BEFORE the COUNT/EMIT split to prevent divergence.
    // Previously this check only existed in the EMIT section (after COUNT returned),
    // causing COUNT to record tile overlaps for NaN-conic gaussians that EMIT would
    // skip.  The mismatch left stale records in the overlap buffer that the radix
    // sort redistributed to random tiles, producing visible tile corruption.
    if (any(isnan(conic)) || any(isinf(conic))) {
        GS_DEBUG_INCREMENT(covariance_nan_reject);
        return;
    }

    float ellipse_sigma2 = effective_sigma * effective_sigma;

    // Sub-pixel thinning and rim (#1851), see the ramp above.
    // - Thinning: a splat whose geometric-mean sigma g (undilated footprint, px) is under the edge s is drawn only when a
    //   hash of its stable identity is under p = clamp((g / s)^2, GS_SUBPIXEL_MIN_KEEP, 1), and a drawn splat carries 1/p
    //   of the mass. g^2 is the splat's screen area in units of a splat of sigma s, so the drawn splats cover a pixel about
    //   as often as splats of sigma s would. Units: the ramp compares s with the raw minor RADIUS (minor sigma x
    //   effective_sigma, about 3), the thinning with a SIGMA. So the thinning reaches splats of a radius up to about 3 s:
    //   at the default 0.3 px a round splat at the edge (radius 0.3 px, g about 0.1 px) has (g / s)^2 = 1/9 and is kept
    //   with p = 1/4, and p reaches 1 near a radius of 0.9 px. That includes splats the old cull kept (radius 0.3 to
    //   0.9 px); the results in the #1851 pull request are for exactly this rule. p is raised until the drawn opacity stays at
    //   most GS_SUBPIXEL_MAX_THINNED_OPACITY, so an opaque small splat is never thinned (it could not carry 1/p).
    // - Rim: the raster shades no pixel under GS_RASTER_ALPHA_THRESHOLD T. A Gaussian of peak a shades the mass
    //   2 pi sigma^2 (a - T) above that floor, so the peak a r / p + T keeps its energy; T is added with the weight w, so a
    //   splat above the ramp is drawn as trained.
    // The key is the stable identity on the HLOD route (node, slot in the node, placement), so a still camera and a reload
    // draw the same splats for the same cut. Off the route it is the atlas address and instance: the same splats while the
    // asset stays resident, another equally dense subset after it is uploaded to another address. GS_ADDRESS_HISTORY (off
    // the route, or the test-only address control) selects the address.
#ifdef GS_ADDRESS_HISTORY
    uint subpixel_identity = gaussian_idx ^ (splat_ref.instance_id * 0x9e3779b9u);
#else
    uint subpixel_identity = identity_hash;
#endif
    uint subpixel_key = gs_hash_u32(subpixel_identity ^ GS_SUBPIXEL_THINNING_SALT);
    // #1393: EMIT keeps every splat COUNT counted, whatever its own arithmetic gives at the two drops below, so no reserved
    // record stays empty. A splat COUNT dropped reserved nothing and emits nothing (counted, at the EMIT footprint load).
#ifdef GS_TILE_GLOBAL_SORT_EMIT_PASS
    const bool kept_by_count = gs_is_counted(subpixel_visibility.visible[global_idx]);
#else
    const bool kept_by_count = false;
#endif
    if (subpixel_weight > 0.0) {
        // The real product: an opacity multiplier above 1 (up to 8) makes it larger than 1. Clamping it here made keep too small,
        // and the boosted alpha then saturated at the raster's 0.99 (#1957 review). The drawn alpha is clamped below.
        const float full_opacity = max(deformation.opacity * region_emissive_opacity.w * instance.params.x * params.opacity_multiplier *
                size_fade * aspect_fade * lens_fade, 0.0);
        if (full_opacity > 0.0) {
            const float sigma_ratio = sqrt(max(low_pass_rescale, 0.0) * sqrt(1.0 / max(conic.x * conic.z - conic.y * conic.y, 1e-12))) /
                    min_allowed_radius;
            const float drawn_opacity = full_opacity * alpha_rescale_proj;
            // An edge under MIN_SPLAT_RADIUS (0 included) turns the thinning off: every splat is drawn, energy-corrected.
            const bool thinning = params.tiny_splat_screen_radius >= MIN_SPLAT_RADIUS;
            const float keep = thinning ? clamp(max(clamp(sigma_ratio * sigma_ratio, GS_SUBPIXEL_MIN_KEEP, 1.0),
                    drawn_opacity / GS_SUBPIXEL_MAX_THINNED_OPACITY), 0.0, 1.0) : 1.0;
            if (keep < 1.0) {
                if (!kept_by_count && float(subpixel_key >> 8u) * (1.0 / 16777216.0) >= keep) {
                    GS_DEBUG_INCREMENT(radius_reject);
                    return;
                }
            }
            alpha_rescale_proj = min((drawn_opacity / keep + subpixel_weight * GS_RASTER_ALPHA_THRESHOLD) / full_opacity,
                    1.0 / full_opacity);
        }
    }
    // A splat whose brightest pixel stays under the raster's threshold is not binned: the raster would shade none of its
    // pixels (same peak, unorm8 half-step and fast-exp guard as the opacity-aware bound below), so the picture is unchanged.
    {
        const float shaded_peak = clamp(max(g.opacity, deformation.opacity) * region_emissive_opacity.w * instance.params.x *
                params.opacity_multiplier * size_fade * aspect_fade * lens_fade * alpha_rescale_proj, 0.0, 1.0);
#if GS_FAST_EXP
        const float fast_exp_guard = 1.0625;
#else
        const float fast_exp_guard = 1.0;
#endif
        if (!kept_by_count && min(shaded_peak + GS_RASTER_ALPHA_THRESHOLD * 0.5, 1.0) <= GS_RASTER_ALPHA_THRESHOLD / fast_exp_guard) {
            GS_DEBUG_INCREMENT(radius_reject);
            return;
        }
    }
    // The thinning's 1/keep and the rim can raise the peak above the base opacity that effective_sigma, the ellipse and the
    // tile range were built from (opacity-aware bounds, above); the tightening below only shrinks them, so such a splat was
    // cut at a tile edge (#1957 review). Widen them to the raised peak, with the same formula, before COUNT stores the
    // footprint EMIT uses. A splat whose peak did not rise keeps its bounds bit for bit.
    if (gs_is_opacity_aware_culling_enabled() && subpixel_weight > 0.0) {
        const float opacity_product = max(max(g.opacity, deformation.opacity) * region_emissive_opacity.w * instance.params.x *
                params.opacity_multiplier, 0.0);
        const float bound_peak = min(opacity_product, 1.0);
        const float raised_peak = min(opacity_product * alpha_rescale_proj, 1.0);
        if (raised_peak > bound_peak) {
            const float widened_sigma = compute_opacity_aware_sigma(raised_peak, min(gs_get_visibility_threshold(), GS_RASTER_ALPHA_THRESHOLD),
                    max_sigma);
            if (widened_sigma > effective_sigma && effective_sigma > 0.0) {
                ellipse_half_extent *= widened_sigma / effective_sigma;
                ellipse_sigma2 = widened_sigma * widened_sigma;
                bbox_min = screen_pos - ellipse_half_extent;
                bbox_max = screen_pos + ellipse_half_extent;
                footprint_pad = max(ellipse_half_extent.x, ellipse_half_extent.y) * 0.02;
                tile_pad = max(base_pad, footprint_pad);
                padded_min = bbox_min - vec2(tile_pad);
                padded_max = bbox_max + vec2(tile_pad);
                min_tile_x = clamp(int(floor(padded_min.x * inv_tile)), 0, tile_extent.x);
                max_tile_x = clamp(int(ceil(padded_max.x * inv_tile)), 0, tile_extent.x);
                min_tile_y = clamp(int(floor(padded_min.y * inv_tile)), 0, tile_extent.y);
                max_tile_y = clamp(int(ceil(padded_max.y * inv_tile)), 0, tile_extent.y);
            }
        }
    }

    // Item 8 (cut raw_total_records at COUNT/EMIT time). effective_sigma is derived from
    // BASE opacity (pre-fade) for radius-consistency, so it OVER-bounds splats the raster
    // fades down: the rendered peak alpha (base_opacity below, :~1147) folds in
    // size/aspect/lens fades + the Mip-Splatting rescale. Tighten ellipse_sigma2 to the
    // true rendered-peak contour so fewer (tile,splat) pairs enter the global sort (which
    // is the #1 GPU cost). Finalized HERE in common code, strictly BEFORE the COUNT/EMIT
    // #ifdef split, so both passes derive a bit-identical ellipse_sigma2 -> no emit-cursor
    // mismatch (same invariant as the NaN-conic hoist above). Strict superset of the
    // raster: raster_peak uses max(g.opacity, deformation.opacity) >= the rendered
    // deformation.opacity, plus a +0.5/255 unorm8 requantization half-step, so no tile the
    // raster shades >= threshold is ever dropped. All thresholds derive from
    // GS_RASTER_ALPHA_THRESHOLD (no new magic number). Gated on opacity-aware culling so
    // the max-conservative / fidelity-override path is an exact no-op.
    if (gs_is_opacity_aware_culling_enabled()) {
        float raster_peak_opacity = clamp(max(g.opacity, deformation.opacity) * region_emissive_opacity.w * instance.params.x *
                params.opacity_multiplier * size_fade * aspect_fade * lens_fade * alpha_rescale_proj, 0.0, 1.0);
        raster_peak_opacity = min(raster_peak_opacity + GS_RASTER_ALPHA_THRESHOLD * 0.5, 1.0);
        // The rasterizer evaluates alpha with gs_exp_fast (Schraudolph bit-trick, no
        // error-correcting offset; see platform_compat.glsl) BEFORE its threshold test,
        // so pixels slightly outside the exact 1/255 contour can still shade. Widen the
        // tightened contour by the approximation's TRUE overestimate bound so it stays a
        // strict superset of what the raster shades: the linear-mantissa exp2 chord lies
        // above the convex exact curve; the TRUE maximum relative over-estimate over a
        // mantissa octave is ~+6.148% at fractional exponent f ~= 0.4427 (NOT the octave
        // midpoint). Guard = 1.0625 (= +6.25%, exact in binary fp) covers it with only
        // ~0.1% margin -- do NOT tighten the guard toward the old understated 6.066%
        // figure or the cull stops being a strict superset and starts clipping. Shaded
        // iff exact_alpha >= tau/(1+eps_max) -> derive the iso against
        // that reduced threshold. Not a quality knob -- this is the raster's own exp
        // approximation error bound, and it drops to exactly 1.0 when the precise exp()
        // path is compiled (GS_SAFE_EXP).
#if GS_FAST_EXP
        const float fast_exp_alpha_guard = 1.0625;
#else
        const float fast_exp_alpha_guard = 1.0;
#endif
        float tight_sigma = compute_opacity_aware_sigma(raster_peak_opacity,
                GS_RASTER_ALPHA_THRESHOLD / fast_exp_alpha_guard, max_sigma);
        ellipse_sigma2 = min(ellipse_sigma2, tight_sigma * tight_sigma);
    }

#ifdef GS_TILE_GLOBAL_SORT_COUNT_PASS
    // Pass 1: count overlaps per tile (no keys/values emitted).
#ifdef GS_PACKED_STAGE_DATA
    // #1554: for large sheets, one half subnormal step in the cross term
    // can move the contour across a tile. Count and store the raster conic.
    conic.y = unpackHalf2x16(gs_pack_conic_y_and_index(conic.y, 0u)).x;
#endif
    // #1393: hand EMIT the exact footprint this loop counts with (see gs_store_binning_footprint).
    // The loop below uses the same local values, which round-trip the stored bits exactly.
    gs_store_binning_footprint(global_idx, screen_pos, conic, ellipse_sigma2, raw_min_radius_px,
            ivec2(min_tile_x, min_tile_y), ivec2(max_tile_x, max_tile_y));
    uint large_entry;
    if (gs_list_large_splat(global_idx, gaussian_idx, splat_ref.instance_id, ivec2(min_tile_x, min_tile_y),
                ivec2(max_tile_x, max_tile_y), large_entry)) {
        subpixel_visibility.visible[global_idx] = GS_BINNING_LARGE_SPLAT + large_entry;
        return;
    }
    subpixel_visibility.visible[global_idx] = GS_BINNING_FOOTPRINT_STORED;
    gs_walk_tiles(screen_pos, conic, ellipse_sigma2, raw_min_radius_px, ivec2(min_tile_x, min_tile_y),
            ivec2(max_tile_x, max_tile_y), global_idx, gaussian_idx, splat_ref.instance_id, 0.0, 0u);
    return;
#endif

    // Use the fade computed earlier for opacity; we already skipped if nearly invisible.
    // alpha_rescale_proj is the Mip-Splatting companion to the low-pass cov2d dilation
    // applied inside project_gaussian_2d. It is 1.0 for rows without
    // GS_INSTANCE_FLAG_ANTIALIASED (#1173, #1737).
    float base_opacity = clamp(deformation.opacity * region_emissive_opacity.w * instance.params.x * params.opacity_multiplier *
            size_fade * aspect_fade * lens_fade * alpha_rescale_proj, 0.0, 0.99);

    // Evaluate SH for view-dependent color using configurable band level.
    // #1063: the reference (Inria 3DGS computeColorFromSH, forward.cu) evaluates the basis with
    // dir = pos - campos, i.e. FROM the camera TO the splat. The basis is odd in dir for bands 1
    // and 3, so the opposite direction sign-flipped those bands against the trained coefficients.
    vec3 view_dir = normalize(g.position - frame_camera);
    vec3 view_dir_local = (instance.ids.y & GS_INSTANCE_FLAG_ROTATION_IDENTITY) != 0u
            ? view_dir
            : gs_quat_rotate(instance.inv_rotation, view_dir);
    uint sh_band_level = gs_get_sh_band_level();
    sh_band_level = min(sh_band_level, chunk_sh_limit);
#if defined(GS_SH_AMORTIZATION) && defined(GS_TILE_GLOBAL_SORT_EMIT_PASS)
    uint sh_divisor = gs_get_sh_amortization_divisor();
    uint sh_phase = gs_get_sh_amortization_phase();
    bool sh_force_update = gs_get_sh_amortization_force_update();
    vec3 sh_color = vec3(0.0);
    // The cache is per physical Gaussian and shared by every reference to it (PR #1205). Every user
    // must evaluate the same colour: the configured band, clamped to the bands this Gaussian stores.
    // Comparing against the configured band alone kept SH3 content out of the cache at bands 4 (#1678).
    uint sh_cache_band = min(gs_get_sh_band_level(), gaussian_sh_stored_band(g.sh_metadata));
    bool use_cache = sh_divisor > 1u && gs_sh_cache_allowed(chunk_sh_limit, sh_cache_band);
    bool update_sh = !use_cache || sh_force_update;
    uint cached_color = 0u;
    if (use_cache && !sh_force_update) {
        cached_color = sh_color_cache.colors[gaussian_idx];
        bool phase_match = ((gaussian_idx + sh_phase) % sh_divisor) == 0u;
        update_sh = phase_match || cached_color == 0u;
        if (!update_sh) {
            sh_color = gs_unpack_color_r11g11b10(cached_color);
            GS_DEBUG_INCREMENT(sh_cache_hits);
        }
    }
    if (update_sh) {
        if (sh_band_level > 0u && gaussian_sh_encoding_unsupported(g.sh_metadata)) {
            GS_DEBUG_INCREMENT(sh_unknown_encoding_count);
        }
        sh_color = evaluate_sh_with_bands(g, view_dir_local, sh_band_level);
        sh_color = max(sh_color, vec3(0.0));
        // Cache ungraded SH color so color grading changes immediately affect all splats
        if (use_cache) {
            // Draw the value the cache stores. A hit reads it back as R11G11B10; drawing the unrounded
            // colour in the update frame made a static camera's image repeat with the divisor's period
            // (GS-GAME-1 W1, run 48914156538: ~150k pixels per frame at divisor 8, #1678).
            uint packed_sh = gs_pack_color_r11g11b10(sh_color);
            sh_color_cache.colors[gaussian_idx] = packed_sh;
            sh_color = gs_unpack_color_r11g11b10(packed_sh);
            GS_DEBUG_INCREMENT(sh_cache_updates);
            if (sh_force_update) {
                GS_DEBUG_INCREMENT(sh_cache_forced_updates);
            }
        }
    }
    // Apply color grading after cache logic so it affects both cached and fresh SH
    sh_color = apply_color_grading_binning(sh_color, splat_ref.instance_id);
#else
    if (sh_band_level > 0u && gaussian_sh_encoding_unsupported(g.sh_metadata)) {
        GS_DEBUG_INCREMENT(sh_unknown_encoding_count);
    }
    vec3 sh_color = evaluate_sh_with_bands(g, view_dir_local, sh_band_level);
    // Clamp SH color to non-negative after evaluation
    // SH basis functions can produce negative contributions but final color should not be negative
    sh_color = max(sh_color, vec3(0.0));
    sh_color = apply_color_grading_binning(sh_color, splat_ref.instance_id);
#endif

    sh_color = gs_region_tint(sh_color, region_override.tint, region_override.flags);

    // Debug: force white albedo to isolate lighting contribution (debug_overlay_flags.w).
    if (params.debug_overlay_flags.w > 0.5) {
        sh_color = vec3(0.7);
    }
    vec3 sh_albedo = clamp(sh_color, vec3(0.0), vec3(1.0)); // Encoded; decoded below, where a light asks for it.

    vec3 view_pos_scene = (scene_data_block.data.view_matrix * vec4(g.position, GS_POSITION_FRAME_W)).xyz;
    // The local lights, directional centre sample and receiver grid all
    // use the point whose projection the rasterizer subtracts at each pixel.
    view_pos_scene += anchor_shift;
    vec3 view_dir_scene = normalize(-view_pos_scene);
    uint normal_mode = uint(params.lighting_config.w + 0.5);
    vec3 normal_view = view_dir_scene;
    if (normal_mode != 1u) {
        if (dot(g.normal, g.normal) > 1e-6) {
            // A stored normal is in object space, like the position: only the instance turns it. world_rotation also
            // has the splat's own rotation, which belongs to the axis below and not to a stored normal (#1862).
            vec3 normal_world = (instance_flags & GS_INSTANCE_FLAG_ROTATION_IDENTITY) != 0u
                    ? g.normal
                    : gs_quat_rotate(instance.rotation, g.normal);
            normal_view = normalize(mat3(scene_data_block.data.view_matrix) * normal_world);
        } else {
            // Fallback: derive a stable normal from the thinnest Gaussian axis
            // to avoid view-dependent lighting when normals are missing.
            // A round splat has no thinnest axis and takes Y, so that light from above reaches it (#1862). The 2 percent
            // are for compressed scales: each axis is rounded in its own range, so three equal scales come back unequal.
            vec3 scale_abs = abs(g.scale) * vec3(1.0, 0.98, 1.0);
            vec3 axis = vec3(0.0, 0.0, 1.0);
            if (scale_abs.y <= scale_abs.x && scale_abs.y <= scale_abs.z) {
                axis = vec3(0.0, 1.0, 0.0);
            } else if (scale_abs.x <= scale_abs.z) {
                axis = vec3(1.0, 0.0, 0.0);
            }
            vec3 normal_world = gs_quat_rotate(world_rotation, axis);
            normal_view = normalize(mat3(scene_data_block.data.view_matrix) * normal_world);
        }
    }

    // Per-splat receiver bias to reduce self-shadowing (scaled by splat radius).
    float splat_radius = max(g.scale.x, max(g.scale.y, g.scale.z));
    float receiver_bias = gs_compute_receiver_bias(splat_radius);

    uint lighting_mode = params.lighting_mode.x;
    float sh_base_scale = (lighting_mode == 0u) ? 1.0 : params.lighting_config.y;
    // Per-splat direct lighting (Option A): add real-time lights before rasterization.
    vec3 final_color = sh_color * sh_base_scale; // Encoded; gs_light_splat() below adds the light.
    // Region emission does not depend on lights. Its colour is encoded like that of a mesh material.
    vec3 emission = region_emissive_opacity.rgb;
    if (emission != vec3(0.0)) { emission = gs_splat_to_linear(emission); } // Few splats glow; black is black in both.
    vec3 added_light = emission; // Linear.
    // Fraction of the captured colour that engine shadows remove from this splat. sh_occlusion already carries the share of
    // each light (gs_captured_light_share), so a dim light removes little (#1860).
    float shadow_weight = 0.0;
    float shadow_strength = clamp(params.shadow_strength.x, 0.0, 1.0);
    bool shadow_sampling_enabled = shadow_strength > 0.0;
    float sh_occlusion = 0.0;
#if defined(GS_HLOD_RELATIVE_PAYLOAD) && defined(GS_TILE_GLOBAL_SORT_EMIT_PASS)
    bool grid_ready = false;
    uvec4 grid_samples;
    vec3 grid_dark;
    vec3 grid_lit;
    uint grid_capacity = gs_shadow_grid_capacity(instance_indirect.element_count, uint(projection_buffer.projected_gaussians.length()));
#endif
    // Direct-lighting ownership contract (must stay disjoint from tile_resolve.glsl):
    //   lighting_mode == 0u  -> resolve adds direct (this pass bakes NOTHING)
    //   lighting_mode == 1u  -> this pass (binning) bakes direct (resolve adds NOTHING)
    // The two passes must never both apply direct lighting to the same splat, or it
    // double-counts. There is intentionally no "both" mode here.
    if (params.lighting_config.z > 0.5) {
        if (lighting_mode == 1u) {
            vec3 view_pos = view_pos_scene;
            vec3 view_dir = view_dir_scene;

            vec2 uv = screen_pos / max(params.viewport_size, vec2(1.0));
            gs_frag_coord_substitute = vec4(screen_pos, 0.0, 0.0);

            hvec3 h_normal_base = hvec3(normal_view);
            hvec3 h_view = hvec3(view_dir);
            // Light needs a reflectance, and the only colour a splat has is the one it was captured with, the light of the
            // capture included. Taken as albedo it is too dark where the capture was dark. Grading and tint came first, so
            // they act on the encoded colour and lights shine on the graded one. Without any light all that the albedo
            // multiplies is 0, so it is not decoded.
            bool has_light = scene_data_block.data.directional_light_count > 0u || (params.light_counts.x | params.light_counts.y) != 0u ||
                    bool(scene_data_block.data.flags & SCENE_DATA_FLAGS_USE_AMBIENT_LIGHT);
            hvec3 h_albedo = hvec3(0.0);
            if (has_light) { h_albedo = hvec3(gs_splat_to_linear(sh_albedo)); }
            half roughness = half(1.0);
            half metallic = half(0.0);
            half specular = half(0.5);
            hvec3 f0 = F0(metallic, specular, h_albedo);
            hvec3 diffuse_light = hvec3(0.0);
            hvec3 specular_light = hvec3(0.0);
            half alpha = half(base_opacity);
            hvec3 energy_compensation = hvec3(1.0);

            uint light_mask = params.light_counts.w;
            float shadow_occlusion = 0.0;
            bool select_omni = false;
            gs_accumulate_directional_lights(view_pos_scene, normal_view, receiver_bias, shadow_sampling_enabled,
                    light_mask, h_normal_base, h_view, h_albedo, roughness, metallic, f0, alpha, uv,
                    energy_compensation, diffuse_light, specular_light, shadow_occlusion, sh_occlusion);
#if defined(GS_HLOD_RELATIVE_PAYLOAD) && defined(GS_TILE_GLOBAL_SORT_EMIT_PASS)
            // Separate directional and local occlusion only for plausible receivers.
            // Their ordinary combined occlusion is still the maximum. Lamps must not decide whether the grid is used:
            // a lamp that fades to 0 would then switch the sun's shadow edge (#1860).
            float directional_occ = sh_occlusion;
            bool sun_grid = scene_data_block.data.directional_light_count == 1u &&
                    (directional_lights.data[0].mask & light_mask) != 0u && directional_lights.data[0].shadow_opacity > 0.001 &&
                    directional_lights.data[0].energy != 0.0 && directional_lights.data[0].color != vec3(0.0);
            bool sample_grid = grid_capacity > 0u && shadow_sampling_enabled && splat_ref.instance_id == 0u &&
                    selected.level != GS_DRAWN_NODE_LEVEL_NONE && normal_mode != 1u && params.debug_hlod_level_tint == 0u &&
                    (sun_grid || params.light_counts.x > 0u) && abs(params.projection_matrix[2][3]) > 0.5 &&
                    ellipse_sigma2 >= 8.0 * GS_GRID_STEP * GS_GRID_STEP &&
                    max(cov2d[0].x, cov2d[1].y) >= float(TILE_SIZE * TILE_SIZE) / 16.0 &&
                    gs_is_counted(subpixel_visibility.visible[global_idx]);
            hvec3 directional_diffuse = diffuse_light;
            hvec3 directional_specular = specular_light;
            select_omni = sample_grid && !sun_grid;
            if (sample_grid) { sh_occlusion = 0.0; }
#endif

            bool use_clustered = gs_use_clustered_lights();
            bool shadow_modulate_sh = shadow_strength > 0.0;
            GsOmniReceiver receiver = gs_empty_receiver();
            if (use_clustered) {
                uint cluster_offset;
                uint cluster_z;
                uint cluster_type_size;
                uint max_cluster_element_count_div_32;
                gs_get_cluster_params(screen_pos, view_pos, cluster_offset, cluster_z, cluster_type_size,
                        max_cluster_element_count_div_32);
                if (shadow_modulate_sh) {
                    receiver = gs_accumulate_clustered_omni_spot_sh_occlusion(cluster_offset, cluster_z, cluster_type_size,
                            max_cluster_element_count_div_32, view_pos, normal_view, shadow_sampling_enabled, light_mask,
                            select_omni, sh_occlusion);
                }
                gs_accumulate_clustered_omni_spot_direct(cluster_offset, cluster_z, cluster_type_size,
                        max_cluster_element_count_div_32, view_pos, h_normal_base, h_view, h_albedo,
                        roughness, metallic, f0, alpha, uv, energy_compensation, light_mask,
                        diffuse_light, specular_light);
            } else {
                if (shadow_modulate_sh) {
                    receiver = gs_accumulate_unclustered_omni_spot_sh_occlusion(view_pos, normal_view, shadow_sampling_enabled,
                            light_mask, select_omni, sh_occlusion);
                }
                gs_accumulate_unclustered_omni_spot_direct(view_pos, h_normal_base, h_view, h_albedo,
                        roughness, metallic, f0, alpha, uv, energy_compensation, light_mask,
                        diffuse_light, specular_light);
            }

#if defined(GS_HLOD_RELATIVE_PAYLOAD) && defined(GS_TILE_GLOBAL_SORT_EMIT_PASS)
            vec3 grid_conic = conic;
#ifdef GS_PACKED_STAGE_DATA
            // Use the very same rounded cross term the raster will invert.
            grid_conic.y = unpackHalf2x16(gs_pack_conic_y_and_index(conic.y, 0u)).x;
#endif
            GsReceiverShape receiver_shape;
            if (select_omni && !(receiver.score > 0.0)) { sample_grid = false; }
            if (sample_grid && gs_receiver_shape(g.scale, view_pos, grid_conic, receiver_shape)) {
                // Evaluate the source without its shadow, even at centres in full shadow.
                // Dividing the accumulated light by visibility would lose the lit edge there.
                hvec3 full_diffuse = hvec3(0.0), full_specular = hvec3(0.0);
                vec3 other = vec3(0.0);
                float other_occlusion = 0.0;
                float source_share;
                if (select_omni) {
                    // Same BRDF as light_process_omni. The compute bridge disables light
                    // projectors and soft light size. Keep attenuation in both endpoints'
                    // lighting terms, and sample only visibility across the footprint.
                    LightData lamp = omni_lights.data[receiver.index];
                    vec3 to_light = lamp.position - view_pos;
                    hvec3 dir = hvec3(to_light / max(length(to_light), 1e-6));
                    hvec3 facing = dot(h_normal_base, dir) < half(0.0) ? -h_normal_base : h_normal_base;
                    light_compute(facing, dir, h_view, half(0.0), hvec3(lamp.color), false,
                            half(receiver.attenuation), f0, roughness, metallic, half(lamp.specular_amount),
                            h_albedo, alpha, uv, energy_compensation, full_diffuse, full_specular);
                    // Subtract only this lamp's centre contribution. Other lights
                    // and their shadows stay in both endpoints, including spots.
                    hvec3 centre_diffuse = hvec3(0.0), centre_specular = hvec3(0.0);
                    light_compute(facing, dir, h_view, half(0.0), hvec3(lamp.color), false,
                            half(receiver.attenuation) * half(receiver.visibility), f0, roughness, metallic, half(lamp.specular_amount),
                            h_albedo, alpha, uv, energy_compensation, centre_diffuse, centre_specular);
                    other = vec3((diffuse_light - centre_diffuse) * h_albedo +
                            (specular_light - centre_specular)) * params.lighting_config.x;
                    other_occlusion = max(directional_occ, receiver.other_occlusion);
                    source_share = clamp(receiver.attenuation, 0.0, 1.0) * gs_captured_light_share(lamp.color);
                    shadow_occlusion = 1.0 - receiver.visibility;
                } else {
                    // A sun keeps the same local light and shadow at both endpoints.
                    float unused = 0.0, unused_share = 0.0;
                    gs_accumulate_directional_lights(view_pos, normal_view, receiver_bias, false,
                            light_mask, h_normal_base, h_view, h_albedo, roughness, metallic, f0, alpha, uv,
                            energy_compensation, full_diffuse, full_specular, unused, unused_share);
                    other = vec3((diffuse_light - directional_diffuse) * h_albedo +
                            (specular_light - directional_specular)) * params.lighting_config.x;
                    other_occlusion = sh_occlusion;
                    source_share = gs_captured_light_share(directional_lights.data[0].color * directional_lights.data[0].energy);
                }
                vec3 direct_open = vec3(full_diffuse * h_albedo + full_specular) * params.lighting_config.x;
                vec3 ambient = bool(scene_data_block.data.flags & SCENE_DATA_FLAGS_USE_AMBIENT_LIGHT)
                        ? scene_data_block.data.ambient_light_color_energy.rgb * vec3(h_albedo) : vec3(0.0);
                float indirect = clamp(params.lighting_config.y, 0.0, 1.0);
                vec3 base = other + emission;
                vec3 captured = gs_splat_to_linear(final_color);
                float lit_weight = shadow_strength * clamp(other_occlusion, 0.0, 1.0);
                float dark_weight = max(lit_weight, shadow_strength * source_share);
                grid_dark = base + captured * (1.0 - dark_weight) + ambient * ((1.0 - indirect) + indirect * dark_weight);
                grid_lit = base + captured * (1.0 - lit_weight) + direct_open + ambient * ((1.0 - indirect) + indirect * lit_weight);
                // For an omni the raster can interpolate max(other, (1 - visibility) * share)
                // only if the other shadow is zero or always wins. Otherwise keep the
                // centre colour to avoid over-darkening partial shadows.
                grid_ready = grid_dark != grid_lit && gs_shadow_grid_endpoints(grid_dark, grid_lit) &&
                        (!select_omni || lit_weight == 0.0 || lit_weight == dark_weight) &&
                        gs_receiver_grid(receiver_shape, world_rotation, view_pos, normal_view, receiver_bias, grid_conic, ellipse_sigma2,
                                select_omni, receiver.index,
                                selected.level == 0u, 1.0 - shadow_occlusion, grid_samples);
            }
            sh_occlusion = max(sh_occlusion, directional_occ);
#endif
            if (shadow_strength > 0.0 && sh_occlusion > 0.0) {
                shadow_weight = shadow_strength * clamp(sh_occlusion, 0.0, 1.0);
            }

            // Match Godot's forward path: diffuse light is multiplied by albedo at the end.
            diffuse_light *= h_albedo;
            diffuse_light *= (half(1.0) - metallic);
            vec3 direct = vec3(diffuse_light + specular_light) * params.lighting_config.x;
            added_light += direct;

            // Blend engine ambient out as SH indirect approaches full strength to avoid
            // double-counting baked indirect from the SH DC term.
            // #1055: the share of baked SH radiance that a shadow removed is replaced by
            // engine ambient. Without this, a fully shadowed splat at the default
            // indirect_sh_scale = 1 received neither SH nor ambient and rendered pure
            // black. Unshadowed splats are unchanged (shadow_weight == 0).
            // Limits: only the flat ambient colour (ambient_light_color_energy.rgb) is
            // available here. With sky-sourced ambient the engine leaves that colour at
            // its (default black) value and meshes sample the sky cubemap instead, which
            // this pass does not bind, so a shadowed splat under sky ambient still goes
            // dark. The weight clamps k to [0, 1]
            // on purpose: ambient is not scaled by the SH gain when k > 1.
            SceneData scene_data = scene_data_block.data;
            if (bool(scene_data.flags & SCENE_DATA_FLAGS_USE_AMBIENT_LIGHT)) {
                float sh_indirect = clamp(params.lighting_config.y, 0.0, 1.0);
                float ambient_blend = (1.0 - sh_indirect) + sh_indirect * shadow_weight;
                if (ambient_blend > 0.0) {
                    vec3 ambient = scene_data.ambient_light_color_energy.rgb;
                    added_light += ambient * vec3(h_albedo) * ambient_blend;
                }
            }
        }
    }

    final_color = gs_light_splat(final_color, shadow_weight, added_light);
#if defined(GS_HLOD_RELATIVE_PAYLOAD) && defined(GS_TILE_GLOBAL_SORT_EMIT_PASS)
    grid_ready = grid_ready && gs_color_is_finite(final_color);
#endif

    // #1168: a NaN/Inf colour (degenerate light direction, extreme grade) would survive the
    // R11G11B10 pack and the raster would accumulate it over the splat's whole footprint;
    // max()/clamp() with a NaN operand are undefined in GLSL. Zero it and count it.
    if (!gs_color_is_finite(final_color)) {
        GS_DEBUG_INCREMENT(color_nonfinite_count);
        final_color = vec3(0.0);
    }
    sh_color = max(final_color, vec3(0.0));

#if defined(GS_HLOD_RELATIVE_PAYLOAD)
    // Debug view: tint each splat by its draw record's HLOD level (node height, 0 = leaf).
    // Colour only, after COUNT returned, so tile coverage and the COUNT/EMIT contract are
    // unchanged. Off (0) by default; the branch is uniform across the dispatch.
    if (params.debug_hlod_level_tint != 0u) {
        sh_color = gs_hlod_level_tint_color(sh_color, selected.level);
    }
#endif

    // PERF-8 (#679): Redundant safety net — the primary NaN/Inf conic check now lives
    // before the COUNT/EMIT split to prevent divergence.  Kept as defence-in-depth.
    if (any(isnan(conic)) || any(isinf(conic))) {
        GS_DEBUG_INCREMENT(covariance_nan_reject);
        return;
    }

#if defined(GS_GAME_1_CAPTURE) && defined(GS_HLOD_RELATIVE_PAYLOAD)
    uint game_slot = gs_game_1_slot(selected.chunk_id, local_splat_index, splat_ref.instance_id);
    if (game_slot != 0xffffffffu && gs_game_1.header.y != 0u && gs_game_1.samples[game_slot].meta.x == 0u) {
        gs_game_1.samples[game_slot].local_rest = vec4(local_position, 1.0);
        gs_game_1.samples[game_slot].rest = vec4(game_rest_position, g.opacity);
        gs_game_1.samples[game_slot].colour = vec4(world_position + frame_anchor, uintBitsToFloat(gs_game_1.samples[0].key.w));
        gs_game_1.samples[game_slot].screen = vec4(screen_pos, base_opacity, uintBitsToFloat(gaussian_idx));
        gs_game_1.samples[game_slot].tint = vec4(sh_color, 1.0);
        gs_game_1.samples[game_slot].meta.x = gs_game_1.header.y;
        gs_game_1.samples[game_slot].meta.z = g.semantic;
        gs_game_1.samples[game_slot].meta.w = wind_level;
    }
#endif

#ifdef GS_TILE_GLOBAL_SORT_EMIT_PASS
    // #1393: bin from COUNT's footprint, read before the payload overwrites the slot. A splat COUNT
    // did not reach its count loop with reserved nothing, so it emits nothing (it is still shaded
    // nowhere, as before: without records the raster never visits it).
    uint count_decision = subpixel_visibility.visible[global_idx];
    bool counted = gs_is_counted(count_decision);
    vec2 fp_center = vec2(0.0);
    vec3 fp_conic = vec3(0.0);
    float fp_sigma2 = 0.0;
    float fp_raw_min_radius = 0.0;
    ivec2 fp_tile_min = ivec2(1);
    ivec2 fp_tile_max = ivec2(0); // empty range unless COUNT stored one
    if (counted) {
        gs_load_binning_footprint(global_idx, fp_center, fp_conic, fp_sigma2, fp_raw_min_radius, fp_tile_min, fp_tile_max);
#ifdef GS_PACKED_STAGE_DATA
        // Use the counted conic for the payload too. Recomputing it in a
        // separate pipeline could round the cross term to the adjacent half.
        conic = fp_conic;
#endif
    }

    // Pack ProjectedGaussian payload using the active layout (packed or full).
    ProjectedGaussian payload;
    gs_pack_projected_gaussian(payload, screen_pos, linear_depth, base_opacity, sh_color, normal_view, conic, global_idx, depth_slope);
#ifdef GS_HLOD_RELATIVE_PAYLOAD
    if (grid_ready && counted) {
        uint visible = instance_indirect.element_count;
        uint slot = atomicAdd(projection_buffer.projected_gaussians[visible].data[0], 1u);
        if (slot < grid_capacity) {
            uint words[7] = uint[7](payload.data[2], gs_pack_color_r11g11b10(grid_dark),
                    gs_pack_color_r11g11b10(grid_lit), grid_samples.x, grid_samples.y, grid_samples.z,
                    grid_samples.w | (global_idx << 4u));
            for (uint j = 0u; j < GS_GRID_WORDS; ++j) {
                uint at = slot * GS_GRID_WORDS + j;
                projection_buffer.projected_gaussians[visible + 1u + at / 9u].data[at % 9u] = words[j];
            }
            payload.data[2] = slot;
            payload.data[GS_GRID_FLAG_WORD] |= GS_GRID_FLAG;
        }
    }
#endif
    projection_buffer.projected_gaussians[global_idx] = payload;
#ifdef GS_TILE_IDENTITY_ORDER
    uint sort_tie = gs_identity_tile_tie(depth_identity.keys[splat_ref_idx].x, instance.placement_key,
            (instance.ids.y & GS_INSTANCE_SORT_ASSET_BITS_MASK) >> GS_INSTANCE_SORT_ASSET_BITS_SHIFT,
            selected_node.reserved_node_z >> GS_CHUNK_INDEX_BITS_SHIFT, uint(GS_SORT_TIE_BITS));
#else
    uint sort_tie = global_idx;
#endif
#if defined(GS_HLOD_RELATIVE_PAYLOAD)
    uint level_slot = gs_hlod_level_stat_slot(selected.level);
    atomicAdd(hlod_level_stats.splats[level_slot], 1u);
#else
    uint level_slot = 0u;
#endif

    // Pass 2: emit one overlap record per covered tile into the global key/value arrays.
    if (count_decision >= GS_BINNING_LARGE_SPLAT) {
        uint entry = count_decision - GS_BINNING_LARGE_SPLAT;
        if (entry < large_splats.entry_capacity) { // COUNT lists no splat beyond it
            large_splats.entries[entry].linear_depth = floatBitsToUint(linear_depth);
            large_splats.entries[entry].sort_tie = sort_tie;
            large_splats.entries[entry].level_slot = level_slot;
            large_splats.entries[entry].block_start |= GS_LARGE_SPLAT_EMITTED;
        }
    } else {
        uint emitted_overlap_count = gs_walk_tiles(fp_center, fp_conic, fp_sigma2, fp_raw_min_radius, fp_tile_min, fp_tile_max,
                global_idx, gaussian_idx, splat_ref.instance_id, linear_depth, sort_tie);
        atomicAdd(overflow_stats.overflow_splats_aggregated, emitted_overlap_count);
#if defined(GS_HLOD_RELATIVE_PAYLOAD)
        atomicAdd(hlod_level_stats.records[level_slot], emitted_overlap_count);
#endif
    }
    GS_DEBUG_INCREMENT(success_count);
    return;
#endif
}
