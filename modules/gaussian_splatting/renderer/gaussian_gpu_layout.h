#ifndef GAUSSIAN_GPU_LAYOUT_H
#define GAUSSIAN_GPU_LAYOUT_H

#include "core/templates/local_vector.h"
#include "core/templates/vector.h"
#include "../core/gaussian_data.h"
#include <cstddef>
#include <cstdint>

static constexpr uint32_t GS_RENDER_PARAMS_LAYOUT_VERSION = 21; // Keep in sync with shaders/includes/gs_render_params.glsl
static constexpr uint32_t GS_MAX_ASSET_LODS = 8;
// Hard runtime bound for scene/global sphere effectors consumed per pass.
// Keep this explicit until every producer/consumer supports a larger fixed ABI.
static constexpr uint32_t GS_MAX_SPHERE_EFFECTORS = 4;
static constexpr uint32_t GS_SH_METADATA_FIRST_ORDER_MASK = 0x000000FFu;
static constexpr uint32_t GS_SH_METADATA_HIGH_ORDER_MASK = 0x0000FF00u;
static constexpr uint32_t GS_SH_METADATA_ENCODED_COUNT_MASK = 0x00FF0000u;
static constexpr uint32_t GS_SH_METADATA_ENCODING_MASK = 0x7F000000u;
static constexpr uint32_t GS_SH_METADATA_DC_ENCODING_MASK = 0x80000000u;
// Retired (#1054): unsigned shared-exponent RGB9E5 clamped every negative SH coefficient to
// zero. Kept only so the id is never reused; no packer emits it and no shader decodes it.
static constexpr uint32_t GS_SH_ENCODING_RGB9E5 = 1u;
// Signed SH storage (docs/architecture/adr-splat-colour-encoding.md, option E): each
// coefficient triplet is three 10-bit two's-complement integers in bits 0-9 / 10-19 / 20-29
// (bits 30-31 zero), scaled by one per-splat magnitude stored in the sh_dc.w lane:
// coeff = q * (scale / 511). Mirrored by decode_sh_snorm10() in shaders/includes/gs_sh_binning.glsl.
static constexpr uint32_t GS_SH_ENCODING_SNORM10_SPLAT_SCALE = 2u;
static constexpr int32_t GS_SH_SNORM10_MAX = 511;

// C++ mirror of the GLSL decoder (host round-trip tests; the layout-sync guard pins both).
inline Vector3 gs_decode_sh_snorm10(uint32_t p_packed, float p_scale) {
    const auto extract = [](uint32_t p_word, uint32_t p_offset) -> int32_t {
        const int32_t q = int32_t((p_word >> p_offset) & 0x3FFu);
        return (q & 0x200) ? q - 0x400 : q; // sign-extend 10 bits
    };
    const float step = p_scale * (1.0f / float(GS_SH_SNORM10_MAX));
    return Vector3(float(extract(p_packed, 0u)) * step,
            float(extract(p_packed, 10u)) * step,
            float(extract(p_packed, 20u)) * step);
}
static constexpr uint32_t GS_GPU_ASSET_FLAG_IS_2D = 1u << 0u;
static constexpr uint32_t GS_GPU_ASSET_FLAG_DC_LINEAR_RGB = 1u << 1u;
static constexpr uint32_t GS_GPU_CHUNK_FLAG_DENSE_OBJECT = 1u << 2u; // HLOD object chunks only.

inline uint32_t gs_pack_sh_metadata(uint32_t p_stored_first, uint32_t p_stored_high, uint32_t p_encoded_total,
        GaussianDCEncoding p_dc_encoding, uint32_t p_sh_encoding) {
    p_stored_first = MIN(p_stored_first, 0xFFu);
    p_stored_high = MIN(p_stored_high, 0xFFu);
    p_encoded_total = MIN(p_encoded_total, 0xFFu);
    p_sh_encoding &= 0x7Fu;
    const uint32_t dc_encoding_bit = p_dc_encoding == GAUSSIAN_DC_ENCODING_LINEAR_RGB ? GS_SH_METADATA_DC_ENCODING_MASK : 0u;
    return (p_stored_first & GS_SH_METADATA_FIRST_ORDER_MASK) |
            ((p_stored_high << 8u) & GS_SH_METADATA_HIGH_ORDER_MASK) |
            ((p_encoded_total << 16u) & GS_SH_METADATA_ENCODED_COUNT_MASK) |
            ((p_sh_encoding << 24u) & GS_SH_METADATA_ENCODING_MASK) |
            dc_encoding_bit;
}

inline uint32_t gs_get_sh_encoding(uint32_t p_metadata) {
    return (p_metadata & GS_SH_METADATA_ENCODING_MASK) >> 24u;
}

inline GaussianDCEncoding gs_get_dc_encoding(uint32_t p_metadata) {
    return (p_metadata & GS_SH_METADATA_DC_ENCODING_MASK) != 0u
            ? GAUSSIAN_DC_ENCODING_LINEAR_RGB
            : GAUSSIAN_DC_ENCODING_LEGACY_BIAS;
}

inline uint32_t gs_pack_asset_gpu_flags(bool p_is_2d, GaussianDCEncoding p_dc_encoding) {
    uint32_t flags = p_is_2d ? GS_GPU_ASSET_FLAG_IS_2D : 0u;
    if (p_dc_encoding == GAUSSIAN_DC_ENCODING_LINEAR_RGB) {
        flags |= GS_GPU_ASSET_FLAG_DC_LINEAR_RGB;
    }
    return flags;
}

// Instance pipeline only: uses SplatRef indirection and asset-local quantization.

struct SHCompressionMetrics {
    uint64_t raw_bytes = 0;
    uint64_t compressed_bytes = 0;
    uint32_t coefficient_count = 0;
    // #1175: records this pack rejected because a render-critical field
    // (gaussian_render_fields_finite()) was NaN/Inf. A rejected record is uploaded
    // finite and fully transparent (opacity 0) instead of its poisoned values.
    uint32_t non_finite_rejected = 0;
    // #1158: non-DC SH coefficients the source splats carried that the GPU layout has no slot
    // for, summed over packed splats. The 128-byte layout stores 12 of a degree-3 splat's 15
    // (band 3, m = +1..+3 are dropped); the 80-byte quantized layout stores 6 (two band-2 and
    // all seven band-3 coefficients are dropped). A narrower coefficient_limit passed by the
    // caller is a deliberate choice and is not counted here.
    uint64_t dropped_coefficient_count = 0;
};

// #1175: process-wide total of records any GPU packer rejected as non-finite
// (the sum of every SHCompressionMetrics::non_finite_rejected ever produced).
uint64_t gs_get_non_finite_pack_rejection_count();

// #1300: process-wide count of ProjectSettings reads made by the per-splat debug trace in the
// non-quantized packer. It must stay O(1), not O(splats): the trace runs on the streaming pack
// workers, and each read takes engine-wide locks. Test-only (absent from release builds); it counts
// calls of the packer's own wrapper, not arbitrary ProjectSettings reads.
#ifdef TESTS_ENABLED
uint64_t gs_get_pack_data_log_probe_count();
// #1300: number of debug-trace samples the packers' one-shot latch has let through, and a seam to
// force the latch counters (e.g. to the state the old signed counter wrapped to).
uint64_t gs_get_pack_trace_slots_taken();
void gs_set_pack_trace_counters_for_test(uint32_t p_sh_counter, uint32_t p_range_counter);
#endif

// ============================================================================
// Instance Pipeline GPU Layout (std430)
// ============================================================================

// Per-instance data (uniform scale enforced).
struct alignas(16) InstanceDataGPU {
    float rotation[4];           // quat (x,y,z,w)
    float inv_rotation[4];       // quat inverse
    float translation_scale[4];  // xyz = translation, w = uniform_scale
    float params[4];             // x = opacity, y = lod_bias, z = wind_intensity, w = wind_mode
    uint32_t ids[2];             // x = asset_id, y = flags plus cached A2 sort metadata
    uint32_t lod[2];             // x = resolved_lod_level, y = region override segment base (0xFFFFFFFF = none)
    float wind_params[4];        // xyz = wind direction override (0,0,0=infer global), w = wind frequency scale
    float effect_params[4];      // x = position response scale, y = opacity response scale,
                                 // z = scene effector mask bits, w = bound scene effector count snapshot
    uint32_t placement_key[2];   // low/high halves of the stable placement ObjectID; world row = 0
    uint32_t placement_pad[2];   // x = region segment length, y = dense-remap generation
};

// Instance flag bits (ids[1]).
static constexpr uint32_t GS_INSTANCE_FLAG_IS_2D = 1u << 0;
static constexpr uint32_t GS_INSTANCE_FLAG_ROTATION_IDENTITY = 1u << 1;
static constexpr uint32_t GS_INSTANCE_FLAG_SCALE_IDENTITY = 1u << 2;
static constexpr uint32_t GS_INSTANCE_FLAG_TRANSLATION_ZERO = 1u << 3;
// Set when the host decided to compensate the low-pass: the asset was trained with
// antialiasing (#1173), or it is a classic scan without merged HLOD levels (#1737).
// It does not say how the asset was trained. Binning then rescales opacity by
// sqrt(det(cov2d_raw) / det(cov2d_filtered)); clear adds the low-pass with no
// compensation. Shadow casters do not read it. Resolved on the host:
// core/gs_low_pass_compensation.h, for node, world and bootstrap rows.
static constexpr uint32_t GS_INSTANCE_FLAG_ANTIALIASED = 1u << 4;
static constexpr uint32_t GS_INSTANCE_FLAG_SHADOW_PASS = 1u << 5;
// A2 sort metadata in previously unused flag bits; InstanceDataGPU stays 128 B.
static constexpr uint32_t GS_INSTANCE_FLAGS_MASK = 0x3fu;
static constexpr uint32_t GS_INSTANCE_SORT_ASSET_BITS_SHIFT = 6u;
static constexpr uint32_t GS_INSTANCE_SORT_ASSET_BITS_MASK = 0x7c0u;
static constexpr uint32_t GS_INSTANCE_SORT_MAX_LOCAL_BITS = 16u;
static constexpr uint32_t GS_INSTANCE_SORT_SINGLE_CHUNK = 0x800u;
static constexpr uint32_t GS_INSTANCE_SORT_PREFIX_MASK = 0xffffc000u;
static constexpr uint32_t GS_INSTANCE_TEST_OVERRIDE_BY_ADDRESS = 1u << 12u;
static constexpr uint32_t GS_INSTANCE_TEST_HIDE_ONLY_IN_RASTER = 1u << 13u;


// Instance wind override modes (InstanceDataGPU.params.w).
static constexpr uint32_t GS_INSTANCE_WIND_MODE_INHERIT = 0u;
static constexpr uint32_t GS_INSTANCE_WIND_MODE_FORCE_DISABLED = 1u;
static constexpr uint32_t GS_INSTANCE_WIND_MODE_FORCE_ENABLED = 2u;
static constexpr uint32_t GS_INSTANCE_WIND_MODE_SEMANTIC_INHERIT = 3u;

static_assert(alignof(InstanceDataGPU) == 16, "InstanceDataGPU must be 16-byte aligned");
static_assert(sizeof(InstanceDataGPU) == 128, "InstanceDataGPU must be 128 bytes");
static_assert(offsetof(InstanceDataGPU, rotation) == 0, "InstanceDataGPU.rotation offset mismatch");
static_assert(offsetof(InstanceDataGPU, inv_rotation) == 16, "InstanceDataGPU.inv_rotation offset mismatch");
static_assert(offsetof(InstanceDataGPU, translation_scale) == 32, "InstanceDataGPU.translation_scale offset mismatch");
static_assert(offsetof(InstanceDataGPU, params) == 48, "InstanceDataGPU.params offset mismatch");
static_assert(offsetof(InstanceDataGPU, ids) == 64, "InstanceDataGPU.ids offset mismatch");
static_assert(offsetof(InstanceDataGPU, lod) == 72, "InstanceDataGPU.lod offset mismatch");
static_assert(offsetof(InstanceDataGPU, wind_params) == 80, "InstanceDataGPU.wind_params offset mismatch");
static_assert(offsetof(InstanceDataGPU, effect_params) == 96, "InstanceDataGPU.effect_params offset mismatch");
static_assert(offsetof(InstanceDataGPU, placement_key) == 112, "InstanceDataGPU.placement_key offset mismatch");
static_assert(offsetof(InstanceDataGPU, placement_pad) == 120, "InstanceDataGPU.placement_pad offset mismatch");

static constexpr float GS_SPHERE_EFFECTOR_WOBBLE = 1.0f;
static constexpr float GS_SPHERE_EFFECTOR_STEADY_PUSH = 2.0f;
struct alignas(16) SphereEffectorGPU {
    float sphere[4];         // xyz = center (world), w = radius
    float config[4];         // x = disabled/wobble/steady push (0/1/2), y = strength, z = falloff, w = frequency
    float opacity_config[4]; // x = affect_position, y = affect_opacity, z = opacity_strength, w = target_opacity
};

static_assert(alignof(SphereEffectorGPU) == 16, "SphereEffectorGPU must be 16-byte aligned");
static_assert(sizeof(SphereEffectorGPU) == 48, "SphereEffectorGPU must be 48 bytes");
static_assert(offsetof(SphereEffectorGPU, sphere) == 0, "SphereEffectorGPU.sphere offset mismatch");
static_assert(offsetof(SphereEffectorGPU, config) == 16, "SphereEffectorGPU.config offset mismatch");
static_assert(offsetof(SphereEffectorGPU, opacity_config) == 32, "SphereEffectorGPU.opacity_config offset mismatch");

// Runtime semantic override, std430. Float API values are packed on upload.
struct alignas(16) RegionOverrideGPU {
    float tint[4];
    uint32_t emissive_opacity[2];
    uint32_t flags;
    uint32_t padding;
};
static_assert(sizeof(RegionOverrideGPU) == 32, "RegionOverrideGPU must be 32 bytes");
static_assert(alignof(RegionOverrideGPU) == 16, "RegionOverrideGPU alignment mismatch");
static_assert(offsetof(RegionOverrideGPU, tint) == 0, "RegionOverrideGPU.tint offset mismatch");
static_assert(offsetof(RegionOverrideGPU, emissive_opacity) == 16, "RegionOverrideGPU.emissive_opacity offset mismatch");
static_assert(offsetof(RegionOverrideGPU, flags) == 24, "RegionOverrideGPU.flags offset mismatch");
static_assert(offsetof(RegionOverrideGPU, padding) == 28, "RegionOverrideGPU.padding offset mismatch");
static constexpr uint32_t GS_REGION_HIDE = 1u;
static constexpr uint32_t GS_REGION_NO_WIND = 2u;
static constexpr uint32_t GS_REGION_HIGHLIGHT = 4u;
static constexpr uint32_t GS_REGION_NO_SHADOW = 8u;

// Per-instance color grading (std430). Indexed by SplatRefGPU.instance_id, parallel to
// InstanceDataGPU. Populated by GaussianSplatSceneDirector::build_instance_grading_buffer_for_renderer.
//
// primary:   x = enabled (0/1), y = exposure, z = contrast, w = saturation
// secondary: x = temperature,   y = tint,     z = hue_shift, w = reserved
struct InstanceGradingGPU {
    float primary[4];
    float secondary[4];
};

static_assert(sizeof(InstanceGradingGPU) == 32, "InstanceGradingGPU must be 32 bytes");
static_assert(alignof(InstanceGradingGPU) <= 16, "InstanceGradingGPU alignment must not exceed 16 bytes");
static_assert(offsetof(InstanceGradingGPU, primary) == 0, "InstanceGradingGPU.primary offset mismatch");
static_assert(offsetof(InstanceGradingGPU, secondary) == 16, "InstanceGradingGPU.secondary offset mismatch");

// Per-asset metadata table.
struct AssetLodRangeGPU {
    uint32_t base;               // base into AssetChunkIndexBuffer
    uint32_t count;              // number of chunk indices for this LOD
};

static_assert(sizeof(AssetLodRangeGPU) == 8, "AssetLodRangeGPU must be 8 bytes");
static_assert(offsetof(AssetLodRangeGPU, base) == 0, "AssetLodRangeGPU.base offset mismatch");
static_assert(offsetof(AssetLodRangeGPU, count) == 4, "AssetLodRangeGPU.count offset mismatch");

struct alignas(16) AssetMetaGPU {
    uint32_t lod_count;
    uint32_t sh_degree;          // max SH bands for asset
    uint32_t flags;              // GS_GPU_ASSET_FLAG_* metadata shared with chunk flags
    uint32_t pad0;

    float bounds_center_local[3];
    float bounds_radius_local;

    uint32_t chunk_index_base;   // base into AssetChunkIndexBuffer (all LODs)
    uint32_t chunk_index_count;  // total indices across all LODs
    uint32_t quant_chunk_base;   // base into QuantizationChunkBuffer (asset-wide range)
    uint32_t quant_chunk_count;  // total quant chunks for asset (informational)

    AssetLodRangeGPU lod_ranges[GS_MAX_ASSET_LODS];
};

static_assert(alignof(AssetMetaGPU) == 16, "AssetMetaGPU must be 16-byte aligned");
static_assert(sizeof(AssetMetaGPU) == 48 + sizeof(AssetLodRangeGPU) * GS_MAX_ASSET_LODS,
        "AssetMetaGPU size mismatch");
static_assert(offsetof(AssetMetaGPU, lod_count) == 0, "AssetMetaGPU.lod_count offset mismatch");
static_assert(offsetof(AssetMetaGPU, bounds_center_local) == 16, "AssetMetaGPU.bounds_center_local offset mismatch");
static_assert(offsetof(AssetMetaGPU, bounds_radius_local) == 28, "AssetMetaGPU.bounds_radius_local offset mismatch");
static_assert(offsetof(AssetMetaGPU, chunk_index_base) == 32, "AssetMetaGPU.chunk_index_base offset mismatch");
static_assert(offsetof(AssetMetaGPU, lod_ranges) == 48, "AssetMetaGPU.lod_ranges offset mismatch");

// Global chunk metadata table (asset-local bounds).
struct alignas(16) ChunkMetaGPU {
    uint32_t atlas_base;         // start index into global atlas buffer
    uint32_t splat_count;
    uint32_t quant_base;         // absolute base into QuantizationChunkBuffer (authoritative)
    uint32_t quant_count;

    float bounds_center_local[3];
    float bounds_radius_local;

    uint32_t asset_id;
    uint32_t lod_level;
    uint32_t flags;
    uint32_t sh_limit;           // per-chunk SH band limit (optional)
    uint32_t page_table_ref;     // 0: contiguous; otherwise forward-table base + 1.
    uint32_t reserved_node_y; // Baked node id (world) / asset-local chunk id (instances).
    uint32_t reserved_node_z; // World local-index bit width; bit 8 = canonical singleton;
                              // from GS_CHUNK_INDEX_BITS_SHIFT: bits of the asset's splat index (HLOD instances).
    uint32_t _tail_padding;   // Named, so ChunkMetaGPU{} zeroes it: unnamed, the upload carried whatever the memory held.
};

static_assert(alignof(ChunkMetaGPU) == 16, "ChunkMetaGPU must be 16-byte aligned");
static_assert(sizeof(ChunkMetaGPU) == 64, "ChunkMetaGPU must be 64 bytes");
static_assert(offsetof(ChunkMetaGPU, atlas_base) == 0, "ChunkMetaGPU.atlas_base offset mismatch");
static_assert(offsetof(ChunkMetaGPU, bounds_center_local) == 16, "ChunkMetaGPU.bounds_center_local offset mismatch");
static_assert(offsetof(ChunkMetaGPU, bounds_radius_local) == 28, "ChunkMetaGPU.bounds_radius_local offset mismatch");
static_assert(offsetof(ChunkMetaGPU, asset_id) == 32, "ChunkMetaGPU.asset_id offset mismatch");
static_assert(offsetof(ChunkMetaGPU, page_table_ref) == 48, "ChunkMetaGPU.page_table_ref offset mismatch");
static constexpr uint32_t GS_CHUNK_INDEX_BITS_SHIFT = 16u;
static_assert(offsetof(ChunkMetaGPU, reserved_node_y) == 52, "ChunkMetaGPU.reserved_node_y offset mismatch");
static_assert(offsetof(ChunkMetaGPU, reserved_node_z) == 56, "ChunkMetaGPU.reserved_node_z offset mismatch");
static_assert(offsetof(ChunkMetaGPU, _tail_padding) + sizeof(uint32_t) == sizeof(ChunkMetaGPU), "ChunkMetaGPU must have no unnamed padding");

// Global chunk index indirection (dense).
struct AssetChunkIndexGPU {
    uint32_t chunk_id;           // index into ChunkMetaGPU[]
};

static_assert(sizeof(AssetChunkIndexGPU) == 4, "AssetChunkIndexGPU must be 4 bytes");
static_assert(offsetof(AssetChunkIndexGPU, chunk_id) == 0, "AssetChunkIndexGPU.chunk_id offset mismatch");

// Visible chunk list emitted by Stage A.
struct VisibleChunkRefGPU {
    uint32_t instance_id;
    uint32_t chunk_id;
};

static_assert(sizeof(VisibleChunkRefGPU) == 8, "VisibleChunkRefGPU must be 8 bytes");
static_assert(offsetof(VisibleChunkRefGPU, instance_id) == 0, "VisibleChunkRefGPU.instance_id offset mismatch");
static_assert(offsetof(VisibleChunkRefGPU, chunk_id) == 4, "VisibleChunkRefGPU.chunk_id offset mismatch");

// Per-draw record of the HLOD route: replaces VisibleChunkRefGPU there and is written by the CPU. The first two
// words keep VisibleChunkRefGPU's order. camera_offset (= R s c + T - camera, formed in double, float last) is view
// dependent, so it lives here and never in the shared ChunkMetaGPU payload. 32 B so the S6 fade needs no relayout.
struct alignas(16) DrawnNodeGPU {
    uint32_t instance_id;
    uint32_t chunk_id;
    float fade;                  // S6/S6b fade (ADR 6.7, 6.7.1): opacity factor of the record; 1 when not blending
    uint32_t level;              // BV-04b: HLOD level (node height, 0 = leaf); GS_DRAWN_NODE_LEVEL_NONE for object records
    float camera_offset[4];      // xyz = camera-relative node offset, w = 0
};

static_assert(alignof(DrawnNodeGPU) == 16, "DrawnNodeGPU must be 16-byte aligned");
static_assert(sizeof(DrawnNodeGPU) == 32, "DrawnNodeGPU must be 32 bytes");
static_assert(offsetof(DrawnNodeGPU, instance_id) == 0, "DrawnNodeGPU.instance_id offset mismatch");
static_assert(offsetof(DrawnNodeGPU, chunk_id) == 4, "DrawnNodeGPU.chunk_id offset mismatch");
static_assert(offsetof(DrawnNodeGPU, fade) == 8, "DrawnNodeGPU.fade offset mismatch");
static_assert(offsetof(DrawnNodeGPU, level) == 12, "DrawnNodeGPU.level offset mismatch");

// S6 cross-fade, shadow casters (ADR 6.7): the caster raster is a binary alpha-threshold occluder, so scaling a fading
// pair's opacity would open holes in the shadow mid-fade. A record casts iff its fade >= this value: the parent casts
// until t = 0.5 and its children from t = 0.5 (both at exactly 0.5). When a region restarts mid-blend (S6b) its old and
// new weights can both sit below 0.5 for a few frames; the caster then misses that region briefly (known limitation). Mirrors GS_HLOD_SHADOW_CASTER_MIN_FADE in
// shaders/includes/gs_instance_layout.glsl; the shadow refresh digest hashes the same predicate.
static constexpr float GS_HLOD_SHADOW_CASTER_MIN_FADE = 0.5f;

// BV-04b: records per splat per HLOD level. The tile_binning EMIT pass of the HLOD route adds, per
// splat that reaches it, its emitted overlap records and 1 to the slot of its draw record's level
// (binding 24, HlodLevelRecordStats in tile_binning.glsl). Levels 0..GS_HLOD_LEVEL_STAT_SLOTS-3 have
// their own slot, deeper levels share slot GS_HLOD_LEVEL_STAT_SLOTS-2 ("this level and above"), and
// object (instance) records use the last slot. Mirrors GS_HLOD_LEVEL_STAT_SLOTS /
// GS_DRAWN_NODE_LEVEL_NONE in shaders/includes/gs_instance_layout.glsl.
static constexpr uint32_t GS_HLOD_LEVEL_STAT_SLOTS = 16;
static constexpr uint32_t GS_DRAWN_NODE_LEVEL_NONE = 0xFFFFFFFFu;
static constexpr uint32_t GS_HLOD_LEVEL_STAT_OBJECT_SLOT = GS_HLOD_LEVEL_STAT_SLOTS - 1u;
static constexpr uint32_t GS_HLOD_LEVEL_STAT_DEEPEST_SLOT = GS_HLOD_LEVEL_STAT_SLOTS - 2u;

inline uint32_t gs_hlod_level_stat_slot(uint32_t p_level) {
    if (p_level == GS_DRAWN_NODE_LEVEL_NONE) {
        return GS_HLOD_LEVEL_STAT_OBJECT_SLOT;
    }
    return p_level < GS_HLOD_LEVEL_STAT_DEEPEST_SLOT ? p_level : GS_HLOD_LEVEL_STAT_DEEPEST_SLOT;
}

struct HlodLevelRecordStatsGPU {
    uint32_t records[GS_HLOD_LEVEL_STAT_SLOTS]; // overlap records emitted (incl. ones dropped at capacity)
    uint32_t splats[GS_HLOD_LEVEL_STAT_SLOTS];  // splats that reached the emit loop
};
static_assert(sizeof(HlodLevelRecordStatsGPU) == 128, "HlodLevelRecordStatsGPU must be 128 bytes (std430, 2 x 16 uint)");
static_assert(offsetof(DrawnNodeGPU, camera_offset) == 16, "DrawnNodeGPU.camera_offset offset mismatch");

// Visible splat list emitted by Stage B.
struct SplatRefGPU {
    uint32_t instance_id;
    uint32_t atlas_index; // Encoded physical index + SH limit; use splat_ref_encoding.h.
};

static_assert(sizeof(SplatRefGPU) == 8, "SplatRefGPU must be 8 bytes");
static_assert(offsetof(SplatRefGPU, instance_id) == 0, "SplatRefGPU.instance_id offset mismatch");
static_assert(offsetof(SplatRefGPU, atlas_index) == 4, "SplatRefGPU.atlas_index offset mismatch");

/**
 * @struct QuantizationChunkGPU
 * @brief Per-chunk quantization data for GPU access.
 *
 * Each chunk stores a center point that positions are relative to,
 * improving Float16 precision for position data.
 */
struct alignas(16) QuantizationChunkGPU {
    float center[3];                // Asset-local center (instance transform applied later)
    uint32_t start_index;           // First Gaussian index
    float max_extent;               // Maximum distance from center
    uint32_t count;                 // Number of Gaussians
    uint32_t _padding[2];           // Align to 32 bytes
};

static_assert(sizeof(QuantizationChunkGPU) == 32, "QuantizationChunkGPU must be 32 bytes");

struct alignas(16) PackedSphericalHarmonics {
    static constexpr uint32_t MAX_ENCODED_COEFFICIENTS = 24;

    float dc[4];
    uint32_t encoded[MAX_ENCODED_COEFFICIENTS]; // #1054: raw SNORM10 SH words (uint, never float-typed)

    void clear();
};

struct alignas(16) PackedGaussian {
    float position[3];
    float opacity;

    float scale[3];
    // ADR dynamics semantic word in the former alignment slot. Rotation stays
    // at offset 32 on both host and GLSL; wind consumption belongs to B3.
    uint32_t semantic;

    float rotation[4];

    PackedSphericalHarmonics sh;

    float normal[3];
    uint32_t sh_metadata;
};

static_assert(sizeof(PackedGaussian) == 176, "PackedGaussian must match shader layout (176 bytes)");
static_assert(offsetof(PackedGaussian, position) == 0, "PackedGaussian.position offset mismatch");
static_assert(offsetof(PackedGaussian, opacity) == 12, "PackedGaussian.opacity offset mismatch");
static_assert(offsetof(PackedGaussian, scale) == 16, "PackedGaussian.scale offset mismatch");
static_assert(offsetof(PackedGaussian, rotation) == 32, "PackedGaussian.rotation offset mismatch");
static_assert(offsetof(PackedGaussian, sh) == 48, "PackedGaussian.sh offset mismatch");
static_assert(offsetof(PackedGaussian, normal) == 160, "PackedGaussian.normal offset mismatch");
static_assert(offsetof(PackedGaussian, semantic) == 28, "PackedGaussian semantic offset mismatch");
static_assert(offsetof(PackedGaussian, sh_metadata) == 172, "PackedGaussian.sh_metadata offset mismatch");

/**
 * @struct PackedGaussianQuantized
 * @brief Per-chunk quantized Gaussian for maximum compression (Unity technique).
 *
 * Uses per-chunk min/max bounds to normalize positions and scales,
 * achieving up to 4x compression ratio with minimal quality loss.
 *
 * Memory layout (160 bytes, 16-byte aligned): geometry occupies 32 bytes,
 * FP32 DC plus scale 16 bytes, 24 signed SH1–4 words 96 bytes, normal/stroke
 * 8 bytes and deterministic trailing padding 8 bytes. SH metadata is
 * synthesized by the quantized shader path; unused words are zero.
 * Position/scale precision remains controlled by the per-chunk bounds.
 */
struct alignas(16) PackedGaussianQuantized {
    uint16_t quantized_position[3]; // 6 bytes @0 - Normalized position per-chunk
    uint16_t chunk_id;              // 2 bytes @6 - Bits 0..15 of the index into the ChunkQuantizationGPU buffer

    float opacity;                  // 4 bytes @8

    uint16_t quantized_scale[3];    // 6 bytes @12 - Normalized scale (0 if not quantized)
    uint16_t area_fp16;             // 2 bytes @18 - Area as float16

    uint16_t rotation[4];           // 8 bytes @20 - Quaternion as float16

    // #1413: bits 16..31 of the chunk index. An HLOD node id is the chunk index and a tree can hold far more
    // than 65,535 nodes; the 16-bit field alone truncated it silently. The shader rebuilds the 32-bit index
    // (quantization_dequant.glsl gs_quantized_chunk_index). Stored in the former alignment padding, so the
    // record stays 160 bytes and every record packed with a chunk index below 65,536 is bit-identical.
    uint16_t chunk_id_hi;           // 2 bytes @28
    uint16_t _pre_sh_padding;       // 2 bytes @30 - Align to 32

    float sh_dc[4];                 // 16 bytes @32 - DC coefficients (FP32)
    uint32_t sh_encoded[24];        // 96 bytes @48 - SH0–4 SNORM10 words (scale in sh_dc[3])

    uint32_t normal_xy;             // 4 bytes @144 - packHalf2x16(nx, ny)
    uint32_t normal_z_stroke;       // 4 bytes @148 - packHalf2x16(nz, stroke_age)
    uint32_t semantic;          // 4 bytes @152 - identical to authoring semantic
    uint32_t _tail_padding;      // 4 bytes @156 - explicit std430 stride padding
};

static_assert(offsetof(PackedGaussianQuantized, semantic) == 152, "Quantized semantic offset mismatch");
static_assert(sizeof(PackedGaussianQuantized) == 160, "PackedGaussianQuantized must be 160 bytes");
static_assert(sizeof(PackedGaussianQuantized) % 16 == 0, "PackedGaussianQuantized must be 16-byte aligned");
static_assert(offsetof(PackedGaussianQuantized, chunk_id) == 6, "PackedGaussianQuantized.chunk_id offset mismatch");
static_assert(offsetof(PackedGaussianQuantized, chunk_id_hi) == 28, "PackedGaussianQuantized.chunk_id_hi offset mismatch");
static_assert(offsetof(PackedGaussianQuantized, sh_dc) == 32, "PackedGaussianQuantized.sh_dc offset mismatch");

// The 32-bit chunk index of a quantized record, as the shader rebuilds it (gs_quantized_chunk_index).
inline uint32_t gs_quantized_chunk_index(const PackedGaussianQuantized &p_record) {
    return uint32_t(p_record.chunk_id) | (uint32_t(p_record.chunk_id_hi) << 16);
}

// The quantized layout stores position and scale in uint16 slots, so both bit depths are
// hard-capped at 16 regardless of the (8..24) project-setting range. A larger position_bits
// would make quantize_position() emit a value the packer truncates to 16 bits while the GPU
// dequantizes at the full depth — collapsing every position toward the chunk minimum. Callers
// that build the quantized atlas must clamp the configured bit depths to this maximum.
static constexpr uint32_t GS_QUANTIZED_BITS_MAX = 16u;

struct alignas(16) TileRenderParamsGPU {
    float view_matrix[16];
    float inv_view_matrix[16];
    float projection_matrix[16];
    float inv_projection_matrix[16];
    float viewport_size[2];
    float tile_count[2];
    uint32_t total_gaussians;
    uint32_t visible_gaussians;
    float near_plane;
    float far_plane;
    float debug_flags[4];
    float debug_overlay_opacity;
    float opacity_multiplier;
    float _pad_before_camera[2]; // std140: align camera_position to 16 bytes
    float camera_position[4]; // xyz used, w reserved
    float alpha_floor;
    uint32_t force_solid_coverage;
    uint32_t overlap_record_count;
    uint32_t debug_hlod_level_tint; // Nonzero tints HLOD splats by draw-record level (debug view; was std140 padding)
    float cull_far_tolerance;
    float tiny_splat_screen_radius;
    float max_conic_aspect;
    float low_pass_filter; // Mip-Splatting projection low-pass / cov2d diagonal floor; also aligns jacobian_diag_flags (vec4) to 16 bytes
    float jacobian_diag_flags[4];
    float debug_overlay_flags[4];
    // Spherical Harmonics configuration:
    // x=sh_bands (0-4), y=amortization_divisor, z=amortization_phase, w=force_full_update
    // sh_bands: 0=DC only, 1=1st order, 2=2nd order, 3=3rd order (full)
    float sh_config[4];
    // SH decode configuration is reserved; runtime decode now comes from per-gaussian metadata.
    float sh_decode_config[4];
    // Opacity-aware culling (FlashGS): x=enabled (bool), y=visibility_threshold (tau),
    // z=alpha_clip (optional per-splat hard cull at projection),
    // w=automatic coverage for dense placed objects
    // When enabled, splat radii are calculated as: r = sqrt(2 * ln(alpha/tau) * lambda_max)
    // This reduces tile-Gaussian pairs by ~94% for low-opacity splats
    float opacity_culling_config[4];
    // LOD blending configuration (LODGE technique):
    // x=lod_blend_factor (0-1, global blend factor for the frame)
    // y=lod_blend_enabled (0 or 1)
    // z=lod_blend_distance (world units)
    // w=reserved
    float lod_blend_config[4];
    // Distance-based culling configuration:
    // x=start_distance, y=max_cull_rate, z=enabled, w=reserved
    float distance_cull_config[4];
    // Color grading parameters (aligned to vec4):
    // color_grading_primary: x=enabled (0/1), y=exposure, z=contrast, w=saturation
    // color_grading_secondary: x=temperature, y=tint, z=hue_shift, w=reserved
    float color_grading_primary[4];
    float color_grading_secondary[4];
    // Lighting configuration:
    // lighting_config: x=direct_light_scale, y=indirect_sh_scale, z=enable_direct_lighting,
    // w=normal_mode (0=depth gradients, 1=view dir, 2=depth gradients with fallback)
    float lighting_config[4];
    // Shadow configuration:
    // shadow_strength: x=shadow_strength (0..1), yzw=reserved
    float shadow_strength[4];
    // Shadow receiver bias configuration:
    // shadow_bias_config: x=receiver_bias_scale (per-splat radius multiplier),
    // y=receiver_bias_min, z=receiver_bias_max (0=disabled), w=reserved
    float shadow_bias_config[4];
    // Lighting mode:
    // lighting_mode: x=direct_lighting_mode (0=resolve adds direct, 1=per-splat binning
    // bakes direct), yz=raster pixel -> light-cluster grid pixel scale as float bits
    // (#1078; 1.0 when the raster runs at the engine render size), w=reserved.
    // The two passes own DISJOINT modes; no "both" mode.
    uint32_t lighting_mode[4];
    // Light counts:
    // light_counts: x=omni_light_count, y=spot_light_count, z=cluster_enabled, w=light_mask
    uint32_t light_counts[4];
    // Cluster configuration:
    // cluster_config: x=cluster_shift, y=cluster_width, z=cluster_type_size, w=max_cluster_element_count_div_32
    uint32_t cluster_config[4];
    // Instance rotation inverse for SH view direction correction (mat3 stored as 3 vec4s for std140).
    // When a GaussianSplatNode3D has a rotation transform, we need to transform view directions
    // back to the original coordinate frame (where SH coefficients were computed).
    // instance_rotation_inv_col0.xyz = first column of rotation inverse matrix
    // instance_rotation_inv_col1.xyz = second column
    // instance_rotation_inv_col2.xyz = third column
    // w components reserved for future use
    float instance_rotation_inv_col0[4];
    float instance_rotation_inv_col1[4];
    float instance_rotation_inv_col2[4];
    float wind_dir_strength[4];
    float wind_time_config[4];
    // Bounded sphere effector payload shared across tile and depth passes.
    // effector_meta: x=active_count, y=max_supported_count, z=requested_count, w=scene_binding_present
    float effector_meta[4];
    float effector_spheres[GS_MAX_SPHERE_EFFECTORS][4];
    float effector_configs[GS_MAX_SPHERE_EFFECTORS][4];
    float effector_opacity_configs[GS_MAX_SPHERE_EFFECTORS][4];
    // Hotspot-aware pre-raster cull (deterministic, shared by COUNT and EMIT):
    // x = hotspot_pressure_threshold (absolute previous-frame tile count above which
    //     the per-tile prune fires; 0 disables the cull entirely)
    // y = hotspot_min_radius_px (raw minor-axis screen radius threshold; splats with
    //     raw_min_radius_px below this are pruned from hot tiles)
    // z,w = reserved
    float hotspot_cull_config[4];
    // Per-splat scene-depth clip (mesh<->splat interleave, compositing slice D):
    // scene_depth_clip_config:  x = enabled (0/1), y = eps_norm (composite depth epsilon
    //                           normalized into GS linear-depth space), z/w = the scene
    //                           projection's depth_linearize mul/add (perspective).
    // scene_depth_clip_config2: x = scene z_near, y = scene z_far (ortho pair),
    //                           z = is_orthogonal (0/1), w = explicit pad (this struct is
    //                           byte-hashed by _upload_param_buffer; must never be
    //                           uninitialized).
    float scene_depth_clip_config[4];
    float scene_depth_clip_config2[4];
};

static_assert(sizeof(TileRenderParamsGPU) == 944, "TileRenderParamsGPU must match RenderParams std140 layout (944 bytes)");
static_assert(alignof(TileRenderParamsGPU) == 16, "TileRenderParamsGPU must be 16-byte aligned");
static_assert(offsetof(TileRenderParamsGPU, view_matrix) == 0, "TileRenderParamsGPU.view_matrix offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, inv_view_matrix) == 64, "TileRenderParamsGPU.inv_view_matrix offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, projection_matrix) == 128, "TileRenderParamsGPU.projection_matrix offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, inv_projection_matrix) == 192, "TileRenderParamsGPU.inv_projection_matrix offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, viewport_size) == 256, "TileRenderParamsGPU.viewport_size offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, tile_count) == 264, "TileRenderParamsGPU.tile_count offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, total_gaussians) == 272, "TileRenderParamsGPU.total_gaussians offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, visible_gaussians) == 276, "TileRenderParamsGPU.visible_gaussians offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, near_plane) == 280, "TileRenderParamsGPU.near_plane offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, far_plane) == 284, "TileRenderParamsGPU.far_plane offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, debug_flags) == 288, "TileRenderParamsGPU.debug_flags offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, debug_overlay_opacity) == 304, "TileRenderParamsGPU.debug_overlay_opacity offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, opacity_multiplier) == 308, "TileRenderParamsGPU.opacity_multiplier offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, _pad_before_camera) == 312, "TileRenderParamsGPU._pad_before_camera offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, camera_position) == 320, "TileRenderParamsGPU.camera_position offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, alpha_floor) == 336, "TileRenderParamsGPU.alpha_floor offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, force_solid_coverage) == 340, "TileRenderParamsGPU.force_solid_coverage offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, overlap_record_count) == 344, "TileRenderParamsGPU.overlap_record_count offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, debug_hlod_level_tint) == 348, "TileRenderParamsGPU.debug_hlod_level_tint offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, cull_far_tolerance) == 352, "TileRenderParamsGPU.cull_far_tolerance offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, tiny_splat_screen_radius) == 356, "TileRenderParamsGPU.tiny_splat_screen_radius offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, max_conic_aspect) == 360, "TileRenderParamsGPU.max_conic_aspect offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, low_pass_filter) == 364, "TileRenderParamsGPU.low_pass_filter offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, jacobian_diag_flags) == 368, "TileRenderParamsGPU.jacobian_diag_flags offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, debug_overlay_flags) == 384, "TileRenderParamsGPU.debug_overlay_flags offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, sh_config) == 400, "TileRenderParamsGPU.sh_config offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, sh_decode_config) == 416, "TileRenderParamsGPU.sh_decode_config offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, opacity_culling_config) == 432, "TileRenderParamsGPU.opacity_culling_config offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, lod_blend_config) == 448, "TileRenderParamsGPU.lod_blend_config offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, distance_cull_config) == 464, "TileRenderParamsGPU.distance_cull_config offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, color_grading_primary) == 480, "TileRenderParamsGPU.color_grading_primary offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, color_grading_secondary) == 496, "TileRenderParamsGPU.color_grading_secondary offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, lighting_config) == 512, "TileRenderParamsGPU.lighting_config offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, shadow_strength) == 528, "TileRenderParamsGPU.shadow_strength offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, shadow_bias_config) == 544, "TileRenderParamsGPU.shadow_bias_config offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, lighting_mode) == 560, "TileRenderParamsGPU.lighting_mode offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, light_counts) == 576, "TileRenderParamsGPU.light_counts offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, cluster_config) == 592, "TileRenderParamsGPU.cluster_config offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, instance_rotation_inv_col0) == 608, "TileRenderParamsGPU.instance_rotation_inv_col0 offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, instance_rotation_inv_col1) == 624, "TileRenderParamsGPU.instance_rotation_inv_col1 offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, instance_rotation_inv_col2) == 640, "TileRenderParamsGPU.instance_rotation_inv_col2 offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, wind_dir_strength) == 656, "TileRenderParamsGPU.wind_dir_strength offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, wind_time_config) == 672, "TileRenderParamsGPU.wind_time_config offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, effector_meta) == 688, "TileRenderParamsGPU.effector_meta offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, effector_spheres) == 704, "TileRenderParamsGPU.effector_spheres offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, effector_configs) == 768, "TileRenderParamsGPU.effector_configs offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, effector_opacity_configs) == 832, "TileRenderParamsGPU.effector_opacity_configs offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, hotspot_cull_config) == 896, "TileRenderParamsGPU.hotspot_cull_config offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, scene_depth_clip_config) == 912, "TileRenderParamsGPU.scene_depth_clip_config offset mismatch");
static_assert(offsetof(TileRenderParamsGPU, scene_depth_clip_config2) == 928, "TileRenderParamsGPU.scene_depth_clip_config2 offset mismatch");

struct alignas(16) FrustumCullParamsGPU {
    static constexpr uint32_t kFrustumPlaneCount = 6;

    float view_matrix[16];
    float proj_matrix[16];
    float frustum_planes[kFrustumPlaneCount][4];
    float camera_position[3];
    float pixel_scale_y;
    float near_tolerance;
    float min_screen_size;
    float max_distance_sq;
    float importance_threshold;
    float radius_multiplier;
    float far_tolerance;
    float tiny_splat_screen_radius;
    float frustum_plane_slack;
    uint32_t total_splats;
    uint32_t max_visible;
    uint32_t enable_frustum;
    uint32_t orthographic;
    uint32_t use_consolidated_readback; // 1 = write to consolidated buffer for single readback
};

static_assert(alignof(FrustumCullParamsGPU) == 16, "FrustumCullParamsGPU must be 16-byte aligned");
static_assert(sizeof(FrustumCullParamsGPU) == 304, "FrustumCullParamsGPU must match std140 layout (304 bytes)");
static_assert(sizeof(FrustumCullParamsGPU) % 16 == 0, "FrustumCullParamsGPU must align to 16 bytes for std140");
static_assert(offsetof(FrustumCullParamsGPU, view_matrix) == 0, "FrustumCullParamsGPU.view_matrix offset mismatch");
static_assert(offsetof(FrustumCullParamsGPU, proj_matrix) == 64, "FrustumCullParamsGPU.proj_matrix offset mismatch");
static_assert(offsetof(FrustumCullParamsGPU, frustum_planes) == 128, "FrustumCullParamsGPU.frustum_planes offset mismatch");
static_assert(offsetof(FrustumCullParamsGPU, camera_position) == 224, "FrustumCullParamsGPU.camera_position offset mismatch");
static_assert(offsetof(FrustumCullParamsGPU, pixel_scale_y) == 236, "FrustumCullParamsGPU.pixel_scale_y offset mismatch");
static_assert(offsetof(FrustumCullParamsGPU, near_tolerance) == 240, "FrustumCullParamsGPU.near_tolerance offset mismatch");
static_assert(offsetof(FrustumCullParamsGPU, min_screen_size) == 244, "FrustumCullParamsGPU.min_screen_size offset mismatch");
static_assert(offsetof(FrustumCullParamsGPU, max_distance_sq) == 248, "FrustumCullParamsGPU.max_distance_sq offset mismatch");
static_assert(offsetof(FrustumCullParamsGPU, importance_threshold) == 252, "FrustumCullParamsGPU.importance_threshold offset mismatch");
static_assert(offsetof(FrustumCullParamsGPU, radius_multiplier) == 256, "FrustumCullParamsGPU.radius_multiplier offset mismatch");
static_assert(offsetof(FrustumCullParamsGPU, far_tolerance) == 260, "FrustumCullParamsGPU.far_tolerance offset mismatch");
static_assert(offsetof(FrustumCullParamsGPU, tiny_splat_screen_radius) == 264, "FrustumCullParamsGPU.tiny_splat_screen_radius offset mismatch");
static_assert(offsetof(FrustumCullParamsGPU, frustum_plane_slack) == 268, "FrustumCullParamsGPU.frustum_plane_slack offset mismatch");
static_assert(offsetof(FrustumCullParamsGPU, total_splats) == 272, "FrustumCullParamsGPU.total_splats offset mismatch");
static_assert(offsetof(FrustumCullParamsGPU, max_visible) == 276, "FrustumCullParamsGPU.max_visible offset mismatch");
static_assert(offsetof(FrustumCullParamsGPU, enable_frustum) == 280, "FrustumCullParamsGPU.enable_frustum offset mismatch");
static_assert(offsetof(FrustumCullParamsGPU, orthographic) == 284, "FrustumCullParamsGPU.orthographic offset mismatch");
static_assert(offsetof(FrustumCullParamsGPU, use_consolidated_readback) == 288, "FrustumCullParamsGPU.use_consolidated_readback offset mismatch");

struct alignas(16) InstanceCullParamsGPU {
    static constexpr uint32_t kFrustumPlaneCount = 6;

    float view_matrix[16];
    float proj_matrix[16];
    float frustum_planes[kFrustumPlaneCount][4];
    float frustum_plane_slack;
    uint32_t instance_count;
    uint32_t max_visible_chunks;
    uint32_t enable_frustum;
};

static_assert(alignof(InstanceCullParamsGPU) == 16, "InstanceCullParamsGPU must be 16-byte aligned");
static_assert(sizeof(InstanceCullParamsGPU) == 240, "InstanceCullParamsGPU must match std140 layout (240 bytes)");
static_assert(sizeof(InstanceCullParamsGPU) % 16 == 0, "InstanceCullParamsGPU must align to 16 bytes for std140");
static_assert(offsetof(InstanceCullParamsGPU, view_matrix) == 0, "InstanceCullParamsGPU.view_matrix offset mismatch");
static_assert(offsetof(InstanceCullParamsGPU, proj_matrix) == 64, "InstanceCullParamsGPU.proj_matrix offset mismatch");
static_assert(offsetof(InstanceCullParamsGPU, frustum_planes) == 128, "InstanceCullParamsGPU.frustum_planes offset mismatch");
static_assert(offsetof(InstanceCullParamsGPU, frustum_plane_slack) == 224, "InstanceCullParamsGPU.frustum_plane_slack offset mismatch");
static_assert(offsetof(InstanceCullParamsGPU, instance_count) == 228, "InstanceCullParamsGPU.instance_count offset mismatch");
static_assert(offsetof(InstanceCullParamsGPU, max_visible_chunks) == 232, "InstanceCullParamsGPU.max_visible_chunks offset mismatch");
static_assert(offsetof(InstanceCullParamsGPU, enable_frustum) == 236, "InstanceCullParamsGPU.enable_frustum offset mismatch");

struct alignas(16) InstanceDepthParamsGPU {
    float view_matrix[16];
    uint32_t visible_chunk_count;
    uint32_t max_visible_splats;
    uint32_t pad0; // Used as dispatch_group_x for instance chunk indirect dispatch.
    // C4b (G4), Channel B: consume signal for the instance-count clamp's STICKY
    // overflow_flag. 1 => the CPU sampled the sticky flag on the previous instance
    // pipeline run, so the clamp shader resets the accumulation this frame; 0 => the
    // clamp shader accumulates (atomicMax) so a clamp on a frame whose async readback
    // is skipped (gated on !pending) is not lost. Read only by instance_count_clamp.glsl;
    // the depth/chunk-dispatch shaders that share this UBO ignore it.
    uint32_t consume_overflow_flag;
    float wind_dir_strength[4];
    float wind_time_config[4];
    float effector_meta[4];
    float effector_spheres[GS_MAX_SPHERE_EFFECTORS][4];
    float effector_configs[GS_MAX_SPHERE_EFFECTORS][4];
    float effector_opacity_configs[GS_MAX_SPHERE_EFFECTORS][4];
    float frustum_planes[InstanceCullParamsGPU::kFrustumPlaneCount][4];
    float camera_position_ortho[4]; // xyz = camera position, w = orthographic flag (1.0 or 0.0)
    float cull_screen_distance[4]; // x = pixel_scale_y, y = tiny_splat_radius_px, z = min_screen_threshold_px, w = max_distance_sq
    float cull_frustum_radius[4]; // x = radius_multiplier, y = frustum_plane_slack, z = enable_frustum, w = instance SH policy (gs_pack_instance_sh_policy)
    // x = the records the atlas buffer holds (0 = unknown: the shader falls back to the array length); y = automatic object size filter,
    // z = allow dense objects to bypass the default tiny radius in the depth pass, w unused.
    // depth_compute.glsl bounds the HLOD page lookup with it instead of atlas_gaussian_buffer.gaussians.length(): on the
    // RTX 3090 (Windows, Vulkan) the array length of an atlas binding above 2^31 bytes is wrong and every splat was
    // rejected (BV-17). The other shaders that share this UBO declare only its prefix.
    uint32_t atlas_info[4];
};

static_assert(alignof(InstanceDepthParamsGPU) == 16, "InstanceDepthParamsGPU must be 16-byte aligned");
static_assert(sizeof(InstanceDepthParamsGPU) == 480, "InstanceDepthParamsGPU must match std140 layout (480 bytes)");
static_assert(sizeof(InstanceDepthParamsGPU) % 16 == 0, "InstanceDepthParamsGPU must align to 16 bytes for std140");
static_assert(offsetof(InstanceDepthParamsGPU, view_matrix) == 0, "InstanceDepthParamsGPU.view_matrix offset mismatch");
static_assert(offsetof(InstanceDepthParamsGPU, visible_chunk_count) == 64, "InstanceDepthParamsGPU.visible_chunk_count offset mismatch");
static_assert(offsetof(InstanceDepthParamsGPU, max_visible_splats) == 68, "InstanceDepthParamsGPU.max_visible_splats offset mismatch");
static_assert(offsetof(InstanceDepthParamsGPU, pad0) == 72, "InstanceDepthParamsGPU.pad0 offset mismatch");
static_assert(offsetof(InstanceDepthParamsGPU, consume_overflow_flag) == 76, "InstanceDepthParamsGPU.consume_overflow_flag offset mismatch");
static_assert(offsetof(InstanceDepthParamsGPU, wind_dir_strength) == 80, "InstanceDepthParamsGPU.wind_dir_strength offset mismatch");
static_assert(offsetof(InstanceDepthParamsGPU, wind_time_config) == 96, "InstanceDepthParamsGPU.wind_time_config offset mismatch");
static_assert(offsetof(InstanceDepthParamsGPU, effector_meta) == 112, "InstanceDepthParamsGPU.effector_meta offset mismatch");
static_assert(offsetof(InstanceDepthParamsGPU, effector_spheres) == 128, "InstanceDepthParamsGPU.effector_spheres offset mismatch");
static_assert(offsetof(InstanceDepthParamsGPU, effector_configs) == 192, "InstanceDepthParamsGPU.effector_configs offset mismatch");
static_assert(offsetof(InstanceDepthParamsGPU, effector_opacity_configs) == 256, "InstanceDepthParamsGPU.effector_opacity_configs offset mismatch");
static_assert(offsetof(InstanceDepthParamsGPU, frustum_planes) == 320, "InstanceDepthParamsGPU.frustum_planes offset mismatch");
static_assert(offsetof(InstanceDepthParamsGPU, camera_position_ortho) == 416, "InstanceDepthParamsGPU.camera_position_ortho offset mismatch");
static_assert(offsetof(InstanceDepthParamsGPU, cull_screen_distance) == 432, "InstanceDepthParamsGPU.cull_screen_distance offset mismatch");
static_assert(offsetof(InstanceDepthParamsGPU, cull_frustum_radius) == 448, "InstanceDepthParamsGPU.cull_frustum_radius offset mismatch");
static_assert(offsetof(InstanceDepthParamsGPU, atlas_info) == 464, "InstanceDepthParamsGPU.atlas_info offset mismatch");

// Per-chunk quantization bounds (defined in core/streaming_quantization.h).
struct ChunkQuantizationInfo;

// #1175: non-finite input is the GPU boundary's problem, not the caller's. A splat whose
// render-critical fields (gaussian_render_fields_finite()) are not all finite is packed
// finite and fully transparent and counted in metrics.non_finite_rejected.
// #1158: number of non-DC SH coefficients per splat (first-order count clamped to 3, plus the
// higher-order count) that a GPU layout cannot store. p_quantized_layout selects the 80-byte
// PackedGaussianQuantized slot count instead of PackedSphericalHarmonics' 12.
uint32_t gs_sh_layout_dropped_coefficients(uint32_t p_first_order_count, uint32_t p_higher_order_count, bool p_quantized_layout);

// #1158: warns once per (asset key, layout) when the asset's SH does not fit the layout, so a
// degree-3 asset rendering partial third-order SH is not silent. Thread-safe. Returns true
// only for the call that printed the warning. p_asset_key must be unique per asset (an
// ObjectID); p_asset_label only appears in the message.
bool gs_warn_sh_layout_truncation_once(uint64_t p_asset_key, const String &p_asset_label,
        uint32_t p_first_order_count, uint32_t p_higher_order_count, bool p_quantized_layout);
// Same, keyed by the GaussianData's ObjectID and labelled with its resource path.
bool gs_warn_sh_layout_truncation_once(const GaussianData &p_data,
        uint32_t p_first_order_count, uint32_t p_higher_order_count, bool p_quantized_layout);

void pack_gaussian(const Gaussian &src,
        PackedGaussian &dst,
        SHCompressionMetrics &metrics,
        const Vector3 *higher_order_coeffs = nullptr,
        uint32_t first_order_count = 3,
        uint32_t higher_order_count = 0,
        uint32_t coefficient_limit = PackedSphericalHarmonics::MAX_ENCODED_COEFFICIENTS);

// Pack a Gaussian into the 80-byte per-chunk quantized layout (PackedGaussianQuantized).
// chunk_quant supplies the position/scale normalization bounds and bit depths; chunk_id
// is the global index into the ChunkQuantizationGPU buffer the shader dereferences (all
// 32 bits are stored, #1413).
// Bit-matches the GLSL dequantization in shaders/includes/quantization_dequant.glsl.
// Opacity and sh_dc stay FP32 by design; non-finite inputs are floored deterministically,
// and a non-finite render-critical field rejects the splat (opacity 0, counted; #1175).
void pack_gaussian_quantized(const Gaussian &src,
        const ChunkQuantizationInfo &chunk_quant,
        uint32_t chunk_id,
        PackedGaussianQuantized &dst,
        SHCompressionMetrics &metrics,
        const Vector3 *higher_order_coeffs = nullptr,
        uint32_t first_order_count = 3,
        uint32_t higher_order_count = 0,
        uint32_t coefficient_limit = PackedSphericalHarmonics::MAX_ENCODED_COEFFICIENTS);

void pack_gaussians_range_quantized(const LocalVector<Gaussian> &src,
        uint32_t start,
        uint32_t count,
        const ChunkQuantizationInfo &chunk_quant,
        uint32_t chunk_id,
        PackedGaussianQuantized *dst,
        SHCompressionMetrics &metrics,
        const Vector3 *higher_order_coeffs = nullptr,
        uint32_t first_order_count = 3,
        uint32_t higher_order_count = 0,
        uint32_t coefficient_limit = PackedSphericalHarmonics::MAX_ENCODED_COEFFICIENTS);

// #787: these return false when the destination could not be allocated. The result is
// [[nodiscard]] on purpose -- a caller that packs into a Vector and then reports/uploads
// `count` elements regardless would turn an allocation failure into an invalid host read
// or bogus GPU atlas metadata, which is worse than the bounds trap this replaced.
[[nodiscard]] bool pack_gaussians_range(const LocalVector<Gaussian> &src,
        uint32_t start,
        uint32_t count,
        Vector<PackedGaussian> &dst,
        SHCompressionMetrics &metrics,
        const Vector3 *higher_order_coeffs = nullptr,
        uint32_t first_order_count = 3,
        uint32_t higher_order_count = 0,
        uint32_t coefficient_limit = PackedSphericalHarmonics::MAX_ENCODED_COEFFICIENTS);

void pack_gaussians_range_raw(const LocalVector<Gaussian> &src,
        uint32_t start,
        uint32_t count,
        PackedGaussian *dst,
        SHCompressionMetrics &metrics,
        const Vector3 *higher_order_coeffs = nullptr,
        uint32_t first_order_count = 3,
        uint32_t higher_order_count = 0,
        uint32_t coefficient_limit = PackedSphericalHarmonics::MAX_ENCODED_COEFFICIENTS);

void pack_gaussians_range_raw(const Gaussian *src,
        uint32_t start,
        uint32_t count,
        PackedGaussian *dst,
        SHCompressionMetrics &metrics,
        const Vector3 *higher_order_coeffs = nullptr,
        uint32_t first_order_count = 3,
        uint32_t higher_order_count = 0,
        uint32_t coefficient_limit = PackedSphericalHarmonics::MAX_ENCODED_COEFFICIENTS);

[[nodiscard]] bool pack_gaussians_range_limited(const LocalVector<Gaussian> &src,
        uint32_t start,
        uint32_t count,
        Vector<PackedGaussian> &dst,
        SHCompressionMetrics &metrics,
        const Vector3 *higher_order_coeffs,
        uint32_t first_order_count,
        uint32_t higher_order_count,
        const uint8_t *coefficient_limits,
        uint32_t coefficient_limit = PackedSphericalHarmonics::MAX_ENCODED_COEFFICIENTS);

#endif // GAUSSIAN_GPU_LAYOUT_H
