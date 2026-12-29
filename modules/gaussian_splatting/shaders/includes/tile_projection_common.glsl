#ifndef TILE_PROJECTION_COMMON_GLSL
#define TILE_PROJECTION_COMMON_GLSL

// C4b (G4) channel bits of the resident OverflowStats.overflow_drop_signal word (binding 3).
// Every writer uses atomicOr so channels accumulate instead of masking each other. Host
// mirror: OVERFLOW_DROP_SIGNAL_* in renderer/tile_render_types.h (keep the values equal).
#define GS_OVERFLOW_DROP_BINNING 1u          // tile-binning EMIT dropped an overlap record
#define GS_OVERFLOW_DROP_RASTER_TILE_CAP 2u  // a rasterizer truncated a tile at GS_MAX_RASTER_SPLATS_PER_TILE (#1137)
// #1393: which binning drop site fired. Always set together with GS_OVERFLOW_DROP_BINNING, so a
// reader that knows only bit 1 still sees every binning drop.
#define GS_OVERFLOW_DROP_BINNING_TILE_RANGE 4u // EMIT wrote more records into a tile than COUNT reserved
#define GS_OVERFLOW_DROP_BINNING_BUDGET 8u     // the tile's range lies past the global overlap budget

// ProjectedGaussian payload layout. The packed variant trades precision and index range
// for reduced bandwidth; it is enabled via GS_PACKED_STAGE_DATA.
//
// data[1] carries the per-splat linear depth as RAW fp32 (floatBitsToUint). It used to be
// f16-packed, but the f16 far-field quantization (~2.4e-4 x depth range) exceeds the
// composite's depth_epsilon and caused silhouette shimmer when depth-testing splats
// against mesh depth. Opacity sits in the high half of GS_PG_OPACITY_WORD.
//
// The screen centre is RAW fp32 too (#1153): x in data[0], y in the last word
// (GS_PG_SCREEN_Y_WORD). It used to be packHalf2x16 in pixels, whose spacing is 1 px for
// x in [1024, 2048) and 2 px above, so the right half of a 1080p frame rasterized every
// centre snapped to an integer pixel and sub-pixel TAA jitter could not move it. A
// viewport-normalised unorm16 would have kept the stride but clamps off-screen centres,
// which large splats overlapping the screen edge legitimately have. Strides: 40 B full,
// 36 B packed (host mirror: TileProjectionLayout in renderer/tile_render_types.h).
//
// Two words hold three things, because a longer payload costs memory that a tight budget does not have (#1922):
//   GS_PG_NORMAL_WORD:  bits 0-23 normal (octahedral, 2 x 12), bits 24-31 depth slope bits 0-7
//   GS_PG_OPACITY_WORD: bits 0-15 depth slope bits 8-23, bits 16-23 opacity, bit 24 GS_GRID_FLAG, bits 25-31 depth slope bits 24-30
// The depth slope is how the view depth of the splat changes across the screen, in world units per pixel along x and y. data[1]
// is the depth of the centre only; gs_splat_behind_scene() (tile_raster_common.glsl) needs the depth at the pixel.
#ifdef GS_PACKED_STAGE_DATA
#define GS_PG_SCREEN_Y_WORD 8
#define GS_PG_NORMAL_WORD 6
#define GS_PG_OPACITY_WORD 7
struct ProjectedGaussian {
    uint data[9];
};
#else
#define GS_PG_SCREEN_Y_WORD 9
#define GS_PG_NORMAL_WORD 7
#define GS_PG_OPACITY_WORD 8
struct ProjectedGaussian {
    uint data[10];
};
#endif

#ifdef GS_HLOD_RELATIVE_PAYLOAD
// Use only the logical slack above the visible prefix. A larger allocation retained by a
// previous view must not change the shading. V is the header and V+1 starts a sequence of
// seven-word records. Both payload strides offer at least nine words per spare element.
const uint GS_GRID_WORDS = 7u;
const uint GS_GRID_MAX_SLOTS = 8192u;
const uint GS_GRID_FLAG = 1u << 24u;
const uint GS_GRID_FLAG_WORD = uint(GS_PG_OPACITY_WORD);
const float GS_GRID_STEP = 0.7;

// Round the visible count up to a power of two to bound the shadow grid table.
uint gs_shadow_grid_limit(uint visible) {
    // Called with 1 < visible < 2^28. The high 28 bits of the last word hold the owner.
    return 1u << uint(findMSB(visible - 1u) + 1);
}

// Count seven-word records that fit after the visible projections and the demand
// counter. Both layouts use nine words per spare projection within the logical limit.
uint gs_shadow_grid_capacity(uint visible, uint physical) {
    if (visible <= 1u || visible >= (1u << 28u)) { return 0u; }
    uint limit = gs_shadow_grid_limit(visible);
    if (limit > physical || limit <= visible + 1u) { return 0u; }
    return min(GS_GRID_MAX_SLOTS, (limit - visible - 1u) * 9u / GS_GRID_WORDS);
}

// Verify that the current dispatch issued this slot to the expected projection.
bool gs_shadow_grid_match(uint owner, uint slot, uint capacity, uint demand, uint tag) {
    return slot < capacity && slot < demand && (tag >> 4u) == owner;
}

// Bound the contribution near exhaustion on either side of a power of two. At
// saturation even entries that received a slot use the original centre colour.
float gs_shadow_grid_weight(uint visible, uint capacity, uint demand) {
    if (capacity <= 1u || demand >= capacity) { return 0.0; }
    uint limit = gs_shadow_grid_limit(visible);
    if (limit <= visible + 2u) { return 0.0; }
    float fill = float(demand) / float(capacity);
    // At limit - 2 there is room for a single record, already saturated by
    // one receiver. Fade towards that boundary even for a sparse scene.
    uint distance_to_edge = min(visible - (limit >> 1u), limit - visible - 2u);
    return (1.0 - smoothstep(0.75, 1.0, fill)) * smoothstep(0.0, 1024.0, float(distance_to_edge));
}
#endif

// Pack a unit normal as octahedral 2 x 12 bits, at most 0.06 degrees off. Only tile_resolve.glsl reads it: its per-pixel lighting,
// which no route uses (direct_lighting_mode is 1), and the debug view of the shadows. A zero or
// non-finite normal becomes +Z, towards the camera.
uint gs_pack_normal_oct24(vec3 normal) {
    if (any(isnan(normal)) || any(isinf(normal))) {
        normal = vec3(0.0, 0.0, 1.0);
    }
    float sum = abs(normal.x) + abs(normal.y) + abs(normal.z);
    if (sum < 1e-6) {
        normal = vec3(0.0, 0.0, 1.0);
        sum = 1.0;
    }
    float x = normal.x / sum;
    float y = normal.y / sum;
    if (normal.z < 0.0) {
        float folded_x = 1.0 - abs(y);
        float folded_y = 1.0 - abs(x);
        if (x < 0.0) { folded_x = -folded_x; }
        if (y < 0.0) { folded_y = -folded_y; }
        x = folded_x;
        y = folded_y;
    }
    uint x_bits = uint(floor(clamp(x, -1.0, 1.0) * 2047.0 + 2048.5));
    uint y_bits = uint(floor(clamp(y, -1.0, 1.0) * 2047.0 + 2048.5));
    return x_bits | (y_bits << 12u);
}

// Unpack the low 24 bits of a word written by gs_pack_normal_oct24 into a unit vector.
vec3 gs_unpack_normal_oct24(uint packed) {
    float x = (float(packed & 0xFFFu) - 2048.0) / 2047.0;
    float y = (float((packed >> 12u) & 0xFFFu) - 2048.0) / 2047.0;
    float z = 1.0 - abs(x) - abs(y);
    float fold = max(-z, 0.0);
    if (x >= 0.0) { x -= fold; } else { x += fold; }
    if (y >= 0.0) { y -= fold; } else { y += fold; }
    return normalize(vec3(x, y, z));
}

// Pack the depth slope into 31 bits: 13 bits per component on a common scale of 2^(e - 19), and the 5-bit e in bits 26-30. The
// error of a component is at most 1/4095 of the larger one. A slope above the range is shortened and keeps its direction, so
// it can only drop less; a non-finite one becomes 0, the depth of the centre.
uint gs_pack_depth_slope(vec2 slope) {
    if (any(isnan(slope)) || any(isinf(slope))) {
        slope = vec2(0.0, 0.0);
    }
    float largest = max(abs(slope.x), abs(slope.y));
    if (largest > 4095.0) {
        slope = slope * (4095.0 / largest);
        largest = 4095.0;
    }
    uint e = clamp(floatBitsToUint(largest) >> 23u, 107u, 138u) - 107u; // the power of two at or below `largest`, from 2^-20
    float steps = 4095.0 / uintBitsToFloat((e + 108u) << 23u);
    uint x_bits = uint(floor(clamp(slope.x * steps, -4095.0, 4095.0) + 4096.5));
    uint y_bits = uint(floor(clamp(slope.y * steps, -4095.0, 4095.0) + 4096.5));
    return x_bits | (y_bits << 13u) | (e << 26u);
}

vec2 gs_unpack_depth_slope(uint packed) {
    float quantum = uintBitsToFloat((((packed >> 26u) & 31u) + 108u) << 23u) / 4095.0;
    return vec2(float(packed & 0x1FFFu) - 4096.0, float((packed >> 13u) & 0x1FFFu) - 4096.0) * quantum;
}

// Round an fp16 bit pattern to nearest (ties to even) at `drop_bits` below its mantissa
// LSB, so the caller's right shift keeps the nearest value instead of truncating
// (#1168: truncation biased every payload colour dark; over [0.5, 1) by about -0.9 / -1.9
// 8-bit LSB on average on R,G / B, and by up to one full quantum). A carry out of the mantissa bumps the exponent, which is the correct
// rounding; the result saturates at the max finite half (0x7BFF) so 65504 cannot round
// into the infinity exponent.
uint gs_round_f16_for_shift(uint h, uint drop_bits) {
    uint half_step = ((1u << (drop_bits - 1u)) - 1u) + ((h >> drop_bits) & 1u);
    return min(h + half_step, 0x7BFFu);
}

// True when every channel is a finite number. A NaN/Inf colour must not reach
// gs_pack_color_r11g11b10: clamp() on NaN is undefined and the R11G11B10 pack keeps the
// fp16 NaN/Inf exponent, which the raster then accumulates over the whole footprint.
bool gs_color_is_finite(vec3 color) {
    return !(any(isnan(color)) || any(isinf(color)));
}

#ifdef GS_HLOD_RELATIVE_PAYLOAD
// Clamping either endpoint before interpolation changes the colour of
// partially shadowed receivers (e.g. negative lights). R/G store six
// mantissa bits and B five, all with the maximum unbiased exponent 15.
bool gs_shadow_grid_encodable(vec3 color) {
    return gs_color_is_finite(color) && color.x >= 0.0 && color.x <= 65024.0 &&
            color.y >= 0.0 && color.y <= 65024.0 && color.z >= 0.0 && color.z <= 64512.0;
}

// Require both the shadowed and fully lit colours to fit the unsigned HDR format.
bool gs_shadow_grid_endpoints(vec3 dark, vec3 lit) {
    return gs_shadow_grid_encodable(dark) && gs_shadow_grid_encodable(lit);
}
#endif

// Pack linear RGB into the tile color payload format. Callers must pass a finite colour
// (see gs_color_is_finite).
uint gs_pack_color_r11g11b10(vec3 color) {
    // Pack using RGB11F/10F style encoding stored in 16-bit halves.
    color = clamp(color, vec3(0.0), vec3(65504.0));

    uint rg_packed = packHalf2x16(color.rg);
    uint b_packed = packHalf2x16(vec2(color.b, 0.0));

    uint r_f16 = gs_round_f16_for_shift(rg_packed & 0xFFFFu, 4u);
    uint g_f16 = gs_round_f16_for_shift((rg_packed >> 16u) & 0xFFFFu, 4u);
    uint b_f16 = gs_round_f16_for_shift(b_packed & 0xFFFFu, 5u);

    uint r_exp = (r_f16 >> 10u) & 0x1Fu;
    uint r_mant = (r_f16 & 0x3FFu) >> 4u;
    uint g_exp = (g_f16 >> 10u) & 0x1Fu;
    uint g_mant = (g_f16 & 0x3FFu) >> 4u;
    uint b_exp = (b_f16 >> 10u) & 0x1Fu;
    uint b_mant = (b_f16 & 0x3FFu) >> 5u;

    uint r11 = (r_exp << 6u) | r_mant;
    uint g11 = (g_exp << 6u) | g_mant;
    uint b10 = (b_exp << 5u) | b_mant;

    return r11 | (g11 << 11u) | (b10 << 22u);
}

// Legacy function kept for API compatibility.
//
// IMPORTANT: this packs `global_idx` into the high 16 bits and the rasterizer
// (tile_raster_common.glsl, `if (stored_global_idx != sorted_idx) continue;`)
// will silently reject any visible splat whose actual global_idx exceeds
// UINT16_MAX = 65535. Callers must ensure `enable_packed_stage_data` is only
// used when the packed-stage payload count is <= 65535. Runtime enforcement is
// the TileRenderer disable gate (renderer/tile_renderer.cpp ~ line 415), which
// has the scene payload count; PipelineFeatureSet only carries the shared
// PACKED_STAGE_MAX_TOTAL_SPLATS = 65535 capability constant. The
// GS_PACKED_STAGE_DATA define is emitted only after the TileRenderer gate.
// Do not relax these without redesigning the packed payload to carry a full
// 32-bit global_idx.
uint gs_pack_conic_y_and_index(float conic_y, uint global_idx) {
    uint conic_y_bits = packHalf2x16(vec2(conic_y, 0.0)) & 0xFFFFu;
    uint idx_bits = (global_idx & 0xFFFFu);
    return conic_y_bits | (idx_bits << 16u);
}

// Unpack the tile color payload back into linear RGB.
vec3 gs_unpack_color_r11g11b10(uint packed) {
    uint r11 = packed & 0x7FFu;
    uint g11 = (packed >> 11u) & 0x7FFu;
    uint b10 = (packed >> 22u) & 0x3FFu;

    uint r_exp = (r11 >> 6u) & 0x1Fu;
    uint r_mant = (r11 & 0x3Fu) << 4u;
    uint g_exp = (g11 >> 6u) & 0x1Fu;
    uint g_mant = (g11 & 0x3Fu) << 4u;
    uint b_exp = (b10 >> 5u) & 0x1Fu;
    uint b_mant = (b10 & 0x1Fu) << 5u;

    uint r_f16 = (r_exp << 10u) | r_mant;
    uint g_f16 = (g_exp << 10u) | g_mant;
    uint b_f16 = (b_exp << 10u) | b_mant;

    vec2 rg = unpackHalf2x16(r_f16 | (g_f16 << 16u));
    float b = unpackHalf2x16(b_f16).x;

    return vec3(rg, b);
}

// Legacy function kept for API compatibility
void gs_unpack_conic_y_and_index(uint packed, out float conic_y, out uint global_idx) {
    conic_y = unpackHalf2x16(packed & 0xFFFFu).x;
    global_idx = (packed >> 16u) & 0xFFFFu;
}

// The normal of a payload. Unpacked where a pixel uses it: most splats of a tile do not reach a given pixel.
vec3 gs_projected_gaussian_normal(ProjectedGaussian pg) {
    return gs_unpack_normal_oct24(pg.data[GS_PG_NORMAL_WORD]);
}

// The depth slope of a payload, from its three places.
vec2 gs_projected_gaussian_depth_slope(ProjectedGaussian pg) {
    uint opacity_word = pg.data[GS_PG_OPACITY_WORD];
    return gs_unpack_depth_slope((pg.data[GS_PG_NORMAL_WORD] >> 24u) | ((opacity_word & 0xFFFFu) << 8u) | ((opacity_word >> 25u) << 24u));
}

// Unpack a projected Gaussian payload into raster-friendly fields.
void gs_unpack_projected_gaussian(in ProjectedGaussian pg,
        out vec2 screen_pos, out float depth, out float opacity,
        out vec3 color, out vec3 conic, out uint global_idx) {
    screen_pos = vec2(uintBitsToFloat(pg.data[0]), uintBitsToFloat(pg.data[GS_PG_SCREEN_Y_WORD]));

    depth = uintBitsToFloat(pg.data[1]);

    color = gs_unpack_color_r11g11b10(pg.data[2]);

    conic.x = uintBitsToFloat(pg.data[3]);
    conic.z = uintBitsToFloat(pg.data[4]);
    opacity = float((pg.data[GS_PG_OPACITY_WORD] >> 16u) & 0xFFu) / 255.0;

#ifdef GS_PACKED_STAGE_DATA
    gs_unpack_conic_y_and_index(pg.data[5], conic.y, global_idx);
#else
    conic.y = uintBitsToFloat(pg.data[5]);
    global_idx = pg.data[6];
#endif
}

// The binning rejection and the raster payload must round at the same boundary.
uint gs_pack_opacity_unorm8(float opacity) {
    return uint(clamp(opacity, 0.0, 1.0) * 255.0 + 0.5) & 0xFFu;
}

// Pack raster-ready projected Gaussian fields into the payload layout. The shadow grid flag starts at 0.
void gs_pack_projected_gaussian(out ProjectedGaussian pg,
        vec2 screen_pos, float depth, float opacity,
        vec3 color, vec3 normal, vec3 conic, uint global_idx, vec2 depth_slope) {
    pg.data[0] = floatBitsToUint(screen_pos.x);
    pg.data[GS_PG_SCREEN_Y_WORD] = floatBitsToUint(screen_pos.y);
    pg.data[1] = floatBitsToUint(depth);
    pg.data[2] = gs_pack_color_r11g11b10(color);
    pg.data[3] = floatBitsToUint(conic.x);
    pg.data[4] = floatBitsToUint(conic.z);
#ifdef GS_PACKED_STAGE_DATA
    pg.data[5] = gs_pack_conic_y_and_index(conic.y, global_idx);
#else
    pg.data[5] = floatBitsToUint(conic.y);
    pg.data[6] = global_idx;
#endif
    uint slope_bits = gs_pack_depth_slope(depth_slope);
    uint opacity_bits = gs_pack_opacity_unorm8(opacity);
    pg.data[GS_PG_NORMAL_WORD] = gs_pack_normal_oct24(normal) | ((slope_bits & 0xFFu) << 24u);
    pg.data[GS_PG_OPACITY_WORD] = ((slope_bits >> 8u) & 0xFFFFu) | (opacity_bits << 16u) | ((slope_bits >> 24u) << 25u);
}

// The steepest depth slope a splat keeps, as the cotangent of the angle between its plane and the view ray: a plane seen at
// about 3.6 degrees. Only a splat seen almost edge-on reaches it.
const float GS_DEPTH_SLOPE_MAX_COT = 16.0;

// #1922: the depth slope of a splat, in depth per pixel, from its projected covariance BEFORE the low-pass dilation: the conditional
// mean of the depth across the screen, raw_cov^-1 * screen_depth_cov (raw_cov = (xx, xy, yy) in px^2, screen_depth_cov in px x depth).
// The dilation widens a splat far below a pixel without changing its depth; a slope from the dilated covariance shrinks by about
// sigma^2 / (sigma^2 + 0.3), so the widened footprint lay at the depth of the centre and a floor showed through a rug just above it.
// The slope from the raw covariance continues the splat's own plane under the widened footprint. It is held at
// GS_DEPTH_SLOPE_MAX_COT x depth_per_pixel (the depth of one pixel's width at the splat's distance over the focal length), so a
// splat seen edge-on, whose raw covariance is nearly singular, keeps a bounded slope; a non-finite one becomes 0.
vec2 gs_depth_slope(vec3 raw_cov, vec2 screen_depth_cov, float depth_per_pixel) {
    float det = raw_cov.x * raw_cov.z - raw_cov.y * raw_cov.y;
    if (!(det > 0.0)) {
        return vec2(0.0, 0.0);
    }
    vec2 slope = vec2(raw_cov.z * screen_depth_cov.x - raw_cov.y * screen_depth_cov.y,
            raw_cov.x * screen_depth_cov.y - raw_cov.y * screen_depth_cov.x) / det;
    if (any(isnan(slope)) || any(isinf(slope))) {
        return vec2(0.0, 0.0);
    }
    float limit = GS_DEPTH_SLOPE_MAX_COT * max(depth_per_pixel, 0.0);
    float size = sqrt(slope.x * slope.x + slope.y * slope.y);
    if (size > limit) {
        slope = slope * (limit / size); // size > limit >= 0
    }
    return slope;
}

// #1922: is the depth of a splat at a pixel more than `room` behind the depth of its centre? `offset` is the depth slope of the
// payload (gs_depth_slope) times the distance of the pixel from the centre.
//
// Under perspective 1 / depth, not depth, is linear on a plane, so a flat splat is offset * centre / (centre - offset) behind its
// centre. That factor differs from 1 only where the offset is a sizeable part of the distance; there it is held at 2. Written
// without the division.
bool gs_depth_offset_exceeds(float offset, float centre, float room, bool orthographic) {
    float remaining = max(centre - offset, 0.5 * centre);
    if (orthographic) {
        remaining = centre;
    }
    return offset * centre > room * remaining;
}

// How far the splat lies behind the depth of its centre at that pixel, in world units; negative in front of it. The same offset and
// the same limits as in gs_depth_offset_exceeds().
float gs_depth_behind_centre(float offset, float centre, bool orthographic) {
    float remaining = max(centre - offset, 0.5 * centre);
    if (orthographic) {
        remaining = centre;
    }
    return offset * centre / max(remaining, 1e-6);
}

// Compute the linear index for a tile/slot pair in the projection buffer.
uint tile_projection_index(uint tile_index, uint slot_index) {
    return tile_index * uint(SPLATS_PER_TILE) + slot_index;
}

#endif // TILE_PROJECTION_COMMON_GLSL
