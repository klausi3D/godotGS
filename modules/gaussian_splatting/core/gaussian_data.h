/**
 * @file gaussian_data.h
 * @brief Core data structures for Gaussian Splatting representation.
 *
 * This file defines the primary data types used throughout the Gaussian Splatting
 * module: the GPU-aligned Gaussian struct for rendering, the GaussianData namespace
 * structures for CPU-side manipulation, and the GaussianData Resource class for
 * Godot integration.
 */

#ifndef GAUSSIAN_DATA_H
#define GAUSSIAN_DATA_H

#include <atomic>
#include <cstddef>

#include "core/io/resource.h"
#include "core/os/mutex.h"
#include "core/os/rw_lock.h"
#include "core/variant/variant.h"
#include "core/math/plane.h"
#include "core/math/projection.h"
#include "core/math/transform_3d.h"
#include "core/math/quaternion.h"
#include "core/math/vector2.h"
#include "core/math/vector3.h"
#include "core/math/color.h"
#include "core/math/aabb.h"
#include "core/templates/local_vector.h"
#include "core/templates/vector.h"
#include "servers/rendering_server.h"
#include "../animation/animation_state_machine.h"
#include "../persistence/incremental_saver.h"
#include "../resources/color_grading_resource.h"
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace GaussianSplatting {

/**
 * @struct PainterlyMetadata
 * @brief Per-splat metadata for painterly rendering effects.
 *
 * Stores parameters that control stylized rendering such as brush stroke
 * appearance, temporal stability, and noise-based variation.
 */
struct PainterlyMetadata {
    Vector2 jitter;
    Vector2 blue_noise;
    float stroke_scale;
    float stroke_angle;
    uint32_t temporal_seed;
    float stability;

    PainterlyMetadata()
        : jitter(Vector2()),
          blue_noise(Vector2()),
          stroke_scale(1.0f),
          stroke_angle(0.0f),
          temporal_seed(0),
          stability(1.0f) {}
};

/**
 * @struct GaussianData
 * @brief CPU-side representation of a single Gaussian splat.
 *
 * This structure holds the full state of a Gaussian splat for CPU manipulation
 * and editing. It is used during asset loading, editor painting, and animation.
 * For GPU rendering, data is packed into the Gaussian struct which has stricter
 * alignment requirements.
 *
 * @note The covariance array stores the upper triangle of the 3x3 covariance
 *       matrix in row-major order: [xx, xy, xz, yy, yz, zz]. This is used for
 *       CPU-side operations only; the GPU Gaussian struct computes covariance
 *       from rotation and scale at runtime rather than storing it directly.
 */
struct GaussianData {
    Vector3 position;       ///< World-space center position.
    Color color;            ///< RGBA color with alpha as opacity.
    Quaternion rotation;    ///< Orientation quaternion.
    Vector3 scale;          ///< Per-axis scale factors.
    Vector3 normal;         ///< Surface normal for 2D/surfel mode.
    float area;             ///< Projected area hint for culling.
    float covariance[6] = {};    ///< Upper-triangle 3D covariance matrix.
    uint32_t index;         ///< Original index in source data.
    float importance;       ///< LOD importance weight (0-1).
    PainterlyMetadata painterly; ///< Painterly rendering metadata.

    GaussianData()
        : position(Vector3()),
          color(Color(1, 1, 1, 1)),
          rotation(Quaternion()),
          scale(Vector3(1, 1, 1)),
          normal(Vector3(0, 1, 0)),
          area(1.0f),
          index(0),
          importance(1.0f) {
    }

    /**
     * @brief Computes the bounding radius of this Gaussian.
     * @return Radius encompassing approximately 99.7% of the Gaussian distribution (3 sigma).
     *
     * Uses the maximum absolute scale component to compute a conservative bounding
     * sphere radius for frustum culling and spatial queries.
     */
    float compute_radius() const {
        // Use absolute values to handle negative scales
        float max_scale = MAX(MAX(Math::abs(scale.x), Math::abs(scale.y)), Math::abs(scale.z));
        if (max_scale <= 0.0f) {
            max_scale = 1.0f;
        }
        return max_scale * 3.0f;
    }
};

} // namespace GaussianSplatting

/**
 * @struct Gaussian
 * @brief GPU-aligned structure for efficient splat rendering.
 *
 * This struct is designed for direct GPU upload with std430 layout compatibility.
 * It packs all per-splat data needed by the tile-based rasterizer including
 * position, orientation, spherical harmonics, and painterly extensions.
 *
 * @note Must remain 16-byte aligned (144 bytes total). Do not reorder fields
 *       without updating the corresponding GLSL struct definition.
 */
enum GaussianDCEncoding : uint32_t {
    GAUSSIAN_DC_ENCODING_LEGACY_BIAS = 0u,
    GAUSSIAN_DC_ENCODING_LINEAR_RGB = 1u,
};

static constexpr uint32_t GAUSSIAN_RENDER_META_DC_ENCODING_MASK = 0x1u;

constexpr uint32_t gaussian_set_dc_encoding(uint32_t p_render_meta, GaussianDCEncoding p_encoding) {
    return (p_render_meta & ~GAUSSIAN_RENDER_META_DC_ENCODING_MASK) |
            (uint32_t(p_encoding) & GAUSSIAN_RENDER_META_DC_ENCODING_MASK);
}

constexpr GaussianDCEncoding gaussian_get_dc_encoding(uint32_t p_render_meta) {
    return (p_render_meta & GAUSSIAN_RENDER_META_DC_ENCODING_MASK) != 0u
            ? GAUSSIAN_DC_ENCODING_LINEAR_RGB
            : GAUSSIAN_DC_ENCODING_LEGACY_BIAS;
}

// Every member must carry a default initializer. Callers routinely build a
// Gaussian by declaration ("Gaussian g;") and assign only the fields they care
// about, so a member without one silently inherits whatever occupied that
// storage: area and stroke_age are range-checked by
// GaussianData::_validate_gpu_payload_locked() and a garbage value makes
// create_gpu_buffer() return a null RID, while painterly_meta and the former _padding were
// not validated at all and reached the GPU or serialized payload verbatim.
// That old padding is now semantic; layout-1 readers must always overwrite it.
// Godot's Vector2/Vector3/Quaternion/Color zero themselves through their own
// union initializers, so only the scalars and arrays need one here. See #687.
#include "gaussian_semantic.h"

struct Gaussian {
    Vector3 position;
    float opacity = 0.0f;

    Vector3 scale;
    float area = 0.0f;

    Quaternion rotation;

    // Spherical harmonics coefficients
    Color sh_dc;            // DC term
    Vector3 sh_1[3] = {};   // First-order SH

    // 2D Gaussian support (surfels)
    Vector3 normal;
    float stroke_age = 0.0f;

    // Padding for alignment
    uint32_t semantic = 0; // ADR dynamics §6.2.1; brush_axes stays 8-byte aligned

    // Painterly rendering extensions (packed for GPU alignment)
    Vector2 brush_axes;
    uint32_t painterly_meta = 0; // lower 16 bits: palette id, upper 16 bits: painterly flags / brush override ids

    // Render metadata and final padding to reach 144 bytes.
    uint32_t render_meta = 0; // lower bit stores GaussianDCEncoding
    float _padding2[2] = { 0.0f, 0.0f };
};

// NOTE: 144 is this AUTHORING struct's size. It is deliberately no longer the
// GPU layout size -- `PackedGaussian` is 176 bytes and is the only thing a
// shader reads. The two were equal by coincidence, never by contract: even
// while both were 144 the field layouts differed (`Vector3 sh_1[3]` here, 36
// bytes, against `sh_encoded[12]` there, 48), so this struct was never safe to
// upload raw. Go through `pack_gaussian()`. Keeping the size pinned is still
// worthwhile -- it keeps the 16-byte alignment and catches accidental growth --
// but do not read it as a GPU-compatibility guarantee.
static_assert(sizeof(Gaussian) % 16 == 0, "Gaussian struct must remain 16-byte aligned");
static_assert(sizeof(Gaussian) == 144, "Gaussian authoring struct size changed; it is NOT the GPU layout (see PackedGaussian)");
static_assert(offsetof(Gaussian, brush_axes) % 8 == 0, "Gaussian::brush_axes must stay 8-byte aligned for std430 layout");

// Persisted layout fingerprint (#1172).
//
// `.gsplatworld` (and the `.gsplatcache` PLY sidecar, which is a .gsplatworld)
// and legacy GSF v1/v2 GAUSSIAN_DATA chunks store this struct as raw bytes.
// Canonical GSF payloads have their own schema and explicit field encoding. The size
// assert above cannot see a same-size change -- swapping painterly_meta and
// render_meta, or repurposing a padding slot as happened when render_meta took
// part of _padding2 -- and such a change would misdecode every existing file
// without any check firing. So every writer records
// GAUSSIAN_STRUCT_LAYOUT_VERSION in its header and every reader rejects a
// payload recorded under a different layout.
//
// The asserts below pin every member's offset and type. If one fails you are
// changing the persisted layout or the meaning of a field: bump
// GAUSSIAN_STRUCT_LAYOUT_VERSION, update the asserts, and decide what happens
// to files written under the old layout (they are rejected by default). Do not
// edit the asserts without the bump.
static constexpr uint32_t GAUSSIAN_STRUCT_LAYOUT_VERSION = 2u;

// Files written before the layout word existed (.gsplatworld v1 and HLOD v2, GSF headers
// whose layout word is 0) were all written with layout 1. They resolve to that
// version. Readers migrate their former padding to semantic = 0.
// Never change this value.
static constexpr uint32_t GAUSSIAN_STRUCT_LAYOUT_VERSION_UNRECORDED = 1u;

// Layout a persisted payload is decoded with: the recorded word, or the legacy
// layout when the writer predates the word (0).
constexpr uint32_t gaussian_resolve_persisted_layout_version(uint32_t p_recorded) {
    return p_recorded == 0u ? GAUSSIAN_STRUCT_LAYOUT_VERSION_UNRECORDED : p_recorded;
}

constexpr bool gaussian_persisted_layout_supported(uint32_t p_layout) {
    return p_layout == 1u || p_layout == GAUSSIAN_STRUCT_LAYOUT_VERSION;
}

// Never inspect layout-1 padding: before #687 it could contain arbitrary bytes.
// Validate the whole payload before publishing; callers discard it on failure.
inline bool gaussian_prepare_persisted_payload(Gaussian *p_gaussians, uint32_t p_count,
        uint32_t p_layout, String *r_reason = nullptr) {
    if (!gaussian_persisted_layout_supported(p_layout)) {
        if (r_reason) { *r_reason = "gaussian_layout_unsupported"; }
        return false;
    }
    for (uint32_t i = 0; i < p_count; ++i) {
        if (gaussian_resolve_persisted_layout_version(p_layout) == 1u) {
            p_gaussians[i].semantic = 0;
        } else if (!gaussian_semantic_validate(p_gaussians[i].semantic)) {
            if (r_reason) { *r_reason = GAUSSIAN_SEMANTIC_RESERVED_REASON; }
            return false;
        }
    }
    return true;
}

#define GS_PIN_GAUSSIAN_FIELD(m_field, m_type, m_offset) \
    static_assert(offsetof(Gaussian, m_field) == (m_offset), \
            "Gaussian::" #m_field " moved: bump GAUSSIAN_STRUCT_LAYOUT_VERSION (#1172)"); \
    static_assert(std::is_same<decltype(Gaussian::m_field), m_type>::value, \
            "Gaussian::" #m_field " changed type: bump GAUSSIAN_STRUCT_LAYOUT_VERSION (#1172)")
GS_PIN_GAUSSIAN_FIELD(position, Vector3, 0);
GS_PIN_GAUSSIAN_FIELD(opacity, float, 12);
GS_PIN_GAUSSIAN_FIELD(scale, Vector3, 16);
GS_PIN_GAUSSIAN_FIELD(area, float, 28);
GS_PIN_GAUSSIAN_FIELD(rotation, Quaternion, 32);
GS_PIN_GAUSSIAN_FIELD(sh_dc, Color, 48);
GS_PIN_GAUSSIAN_FIELD(sh_1, Vector3[3], 64);
GS_PIN_GAUSSIAN_FIELD(normal, Vector3, 100);
GS_PIN_GAUSSIAN_FIELD(stroke_age, float, 112);
GS_PIN_GAUSSIAN_FIELD(semantic, uint32_t, 116);
GS_PIN_GAUSSIAN_FIELD(brush_axes, Vector2, 120);
GS_PIN_GAUSSIAN_FIELD(painterly_meta, uint32_t, 128);
GS_PIN_GAUSSIAN_FIELD(render_meta, uint32_t, 132);
GS_PIN_GAUSSIAN_FIELD(_padding2, float[2], 136);
#undef GS_PIN_GAUSSIAN_FIELD
static_assert(GAUSSIAN_STRUCT_LAYOUT_VERSION != 0u, "0 means 'not recorded' in persisted headers");

/**
 * @brief True when every render-critical field of ONE splat is finite.
 *
 * The fields the rasterizer consumes directly: position, scale, rotation, opacity,
 * the DC colour and the first-order SH coefficients. One definition shared by the
 * load-time gate (GaussianData::all_render_fields_finite()) and the GPU packers
 * (pack_gaussian() / pack_gaussian_quantized(), #1175), so the file-load paths and
 * the upload boundary can never disagree on what "finite" means.
 */
inline bool gaussian_render_fields_finite(const Gaussian &p_g) {
    return Math::is_finite(p_g.position.x) && Math::is_finite(p_g.position.y) && Math::is_finite(p_g.position.z) &&
            Math::is_finite(p_g.scale.x) && Math::is_finite(p_g.scale.y) && Math::is_finite(p_g.scale.z) &&
            Math::is_finite(p_g.rotation.x) && Math::is_finite(p_g.rotation.y) &&
            Math::is_finite(p_g.rotation.z) && Math::is_finite(p_g.rotation.w) &&
            Math::is_finite(p_g.opacity) &&
            Math::is_finite(p_g.sh_dc.r) && Math::is_finite(p_g.sh_dc.g) &&
            Math::is_finite(p_g.sh_dc.b) && Math::is_finite(p_g.sh_dc.a) &&
            Math::is_finite(p_g.sh_1[0].x) && Math::is_finite(p_g.sh_1[0].y) && Math::is_finite(p_g.sh_1[0].z) &&
            Math::is_finite(p_g.sh_1[1].x) && Math::is_finite(p_g.sh_1[1].y) && Math::is_finite(p_g.sh_1[1].z) &&
            Math::is_finite(p_g.sh_1[2].x) && Math::is_finite(p_g.sh_1[2].y) && Math::is_finite(p_g.sh_1[2].z);
}

/**
 * @brief Packs palette ID and painterly flags into a single uint32.
 * @param palette_id 16-bit palette index for color lookup.
 * @param flags 16-bit bitfield for painterly rendering options or brush override IDs.
 * @return Packed metadata value for Gaussian::painterly_meta.
 */
constexpr uint32_t gaussian_pack_painterly_meta(uint16_t palette_id, uint16_t flags = 0) {
    return (uint32_t(flags) << 16) | uint32_t(palette_id);
}

/**
 * @brief Updates the palette ID in a packed painterly metadata value.
 * @param meta Existing packed metadata.
 * @param palette_id New 16-bit palette index.
 * @return Updated metadata with new palette ID.
 */
constexpr uint32_t gaussian_set_palette_id(uint32_t meta, uint16_t palette_id) {
    return (meta & 0xFFFF0000u) | uint32_t(palette_id);
}

/**
 * @brief Updates the painterly flags in a packed metadata value.
 * @param meta Existing packed metadata.
 * @param flags New 16-bit painterly flags bitfield or brush override ID.
 * @return Updated metadata with new flags.
 */
constexpr uint32_t gaussian_set_painterly_flags(uint32_t meta, uint16_t flags) {
    return (meta & 0x0000FFFFu) | (uint32_t(flags) << 16);
}

/**
 * @brief Extracts the palette ID from a packed painterly metadata value.
 * @param meta Packed metadata from Gaussian::painterly_meta.
 * @return 16-bit palette index.
 */
constexpr uint16_t gaussian_get_palette_id(uint32_t meta) {
    return uint16_t(meta & 0xFFFFu);
}

/**
 * @brief Extracts the painterly flags from a packed metadata value.
 * @param meta Packed metadata from Gaussian::painterly_meta.
 * @return 16-bit painterly flags bitfield or brush override ID.
 */
constexpr uint16_t gaussian_get_painterly_flags(uint32_t meta) {
    return uint16_t((meta >> 16) & 0xFFFFu);
}

/**
 * @brief Updates the brush override ID stored in the painterly flags lane.
 * @param meta Existing packed metadata.
 * @param override_id New 16-bit brush override ID.
 * @return Updated metadata with new brush override ID.
 */
constexpr uint32_t gaussian_set_brush_override_id(uint32_t meta, uint16_t override_id) {
    return gaussian_set_painterly_flags(meta, override_id);
}

/**
 * @brief Extracts the brush override ID stored in the painterly flags lane.
 * @param meta Packed metadata from Gaussian::painterly_meta.
 * @return 16-bit brush override ID.
 */
constexpr uint16_t gaussian_get_brush_override_id(uint32_t meta) {
    return gaussian_get_painterly_flags(meta);
}

/**
 * @class GaussianData
 * @brief Resource class for storing and managing Gaussian splat data.
 *
 * GaussianData is the primary data container for Gaussian Splatting assets in Godot.
 * It manages the storage, loading, and GPU upload of splat data, and provides
 * spatial query acceleration via an internal octree structure.
 *
 * Key features:
 * - Load/save PLY and SPLAT file formats
 * - Spherical harmonics support (degree 0-3)
 * - Runtime modification overlay for non-destructive editing
 * - Hot render payload separated from cold editor/runtime overlay metadata
 * - Animation system integration for animated splats
 * - Octree-based spatial queries for frustum culling
 *
 * @note Thread safety: Gaussian payload, SH metadata, brush history, and
 *       GaussianData-owned animation refs/state are serialized by
 *       `data_rwlock` (RWLock — readers may run concurrently, writers are
 *       exclusive). Animation state-machine sampling/update and animation
 *       caches are protected by a separate `animation_cache_mutex`. Async
 *       streaming pack jobs must read chunk data through capture_chunk_snapshot()
 *       only, which captures under the read lock.
 */
class GaussianData : public Resource {
    GDCLASS(GaussianData, Resource);

private:
    friend class GaussianSplatWorld;
    AABB _get_aabb_locked() const; // The caller holds data_rwlock.
    LocalVector<Gaussian> gaussians;
    std::atomic<uint64_t> content_revision{0};
    uint32_t sh_degree = 0;
    uint32_t sh_first_order_count = 0;
    uint32_t sh_high_order_count = 0;
    uint32_t sh_high_order_capacity = 0; // Slack-factored capacity to avoid reallocation thrashing
    LocalVector<Vector3> sh_high_order_coefficients;
    mutable RWLock data_rwlock;
    bool is_2d_mode = false;
    // Asset rasterization semantics, protected by data_rwlock.
    bool is_antialiased = false;

    struct BrushStroke {
        Vector3 center;
        float radius = 0.0f;
        Color color;
        float opacity = 1.0f;
        float hardness = 1.0f;
        uint64_t timestamp_us = 0;
    };

    // Cold/editor-side state intentionally split from hot render payload.
    struct EditMetadataState {
        LocalVector<Vector3> runtime_positions;      // Modified positions overlay
        LocalVector<Color> runtime_colors;           // Modified colors overlay
        LocalVector<float> runtime_opacities;        // Modified opacities overlay
        LocalVector<bool> runtime_position_flags;    // Tracks which positions were overridden
        LocalVector<bool> runtime_color_flags;       // Tracks which colors were overridden
        LocalVector<bool> runtime_opacity_flags;     // Tracks which opacities were overridden
        LocalVector<bool> modified_flags;            // Per-splat modification tracking
        bool has_runtime_modifications = false;      // Global modification flag
        Vector<BrushStroke> recorded_brush_strokes;
    };
    EditMetadataState edit_state;

    static Dictionary _brush_stroke_to_dict(const BrushStroke &p_stroke);
    static BrushStroke _brush_stroke_from_dict(const Dictionary &p_dict);

    // Animation system integration (v0.6.0).
    //
    // Opt-in feature surface: the engine runtime never auto-instantiates a
    // GaussianAnimationStateMachine here. This Ref defaults to null and only becomes active
    // when a project explicitly assigns one through set_animation_state_machine() (typically
    // from GDScript) or the public C++ API. See docs/features/animation.md for the
    // user-facing introduction.
    Ref<GaussianSplatting::GaussianAnimationStateMachine> animation_state_machine;
    Ref<GaussianSplatting::GaussianIncrementalSaver> incremental_saver;
    bool animation_enabled = true;
    mutable Mutex animation_cache_mutex; ///< Serializes animation sampling/update and protects cache fields below.
    mutable LocalVector<Vector3> animated_positions_cache;
    mutable LocalVector<Color> animated_colors_cache;
    mutable LocalVector<float> animated_opacities_cache;
    mutable LocalVector<bool> animated_positions_valid_cache;
    mutable LocalVector<bool> animated_colors_valid_cache;
    mutable LocalVector<bool> animated_opacities_valid_cache;

    // Cached RenderingDevice singleton to prevent recreation
    static RenderingDevice *cached_rd;

    // Color grading baking system
    struct ColorGradingBakeInfo {
        bool is_baked = false;
        Ref<class ColorGradingResource> applied_grading;
        LocalVector<Color> original_sh_dc;  // Backup of DC coefficients
    };
    ColorGradingBakeInfo bake_info;

    Color apply_color_grading_cpu(const Color &p_color, const Ref<class ColorGradingResource> &p_grading);

    // Spatial acceleration structure
    struct OctreeNode {
        AABB bounds;
        LocalVector<uint32_t> indices;
        uint32_t children[8];  // Changed from uint8_t to support >255 nodes
        uint8_t level;
    };
    LocalVector<OctreeNode> octree;

    // Streaming-chunk bake mirror (Phase B.1). Populated by
    // GaussianSplatAsset::populate_gaussian_data() so the runtime streaming
    // system can read it via `Ref<GaussianData>` without re-fetching the asset.
    // Empty when the source asset has no bake (older imports).
    PackedByteArray streaming_chunk_records;
    PackedInt32Array streaming_primary_source_indices;
    PackedByteArray streaming_quantization_records;
    uint32_t streaming_chunk_size_used = 0;

    // Private octree helper
    void _subdivide_octree_node(uint32_t node_idx, int max_depth, uint32_t min_gaussians = 32);
    void _on_gaussian_storage_changed();
    void _on_gaussian_storage_changed_locked();
    // Lighter invalidation for per-property bulk mutators (positions, scales,
    // rotations, etc.): the underlying gaussian array is reused in place, so
    // SH layout and runtime overlays are preserved, but octree/animation
    // caches derived from splat state must be flushed.
    void _invalidate_derived_caches_locked();
    // Clears the streaming-chunk bake mirror. Any mutation that changes splat
    // positions/scales/colors/count must drop the cached bake so the streaming
    // system rebuilds chunks against the mutated data instead of reusing stale
    // centers/bounds/quantization records. Caller must hold the write lock.
    void _invalidate_streaming_bake_locked();
    // PERSIST-001: any bulk/structural mutation that routes through the invalidation
    // helpers above (or that reshapes the array, e.g. prune) cannot be expressed as
    // per-index deltas. Fail the attached incremental saver closed so save_changes()
    // refuses to write a lossy/empty delta until a full re-baseline. Guarded by
    // is_applying() so delta REPLAY (which mutates via set_gaussian) never self-marks.
    // Caller must hold the write lock.
    void _invalidate_incremental_delta_locked();
    void _bump_content_revision() { content_revision.fetch_add(1, std::memory_order_relaxed); }
    void _set_spherical_harmonics_locked(int p_index, const float *p_coeffs, int p_count);
    bool _clear_runtime_modifications_locked();
    void _clear_brush_strokes_locked();
    void _set_runtime_position_locked(int p_idx, const Vector3& p_pos);
    void _set_runtime_color_locked(int p_idx, const Color& p_col);
    void _set_runtime_opacity_locked(int p_idx, float p_opacity);
    static bool _is_finite_and_bounded(float p_value, float p_abs_max);
    static bool _is_finite_vector2(const Vector2 &p_value, float p_abs_max);
    static bool _is_finite_vector3(const Vector3 &p_value, float p_abs_max);
    static bool _is_finite_quaternion(const Quaternion &p_value, float p_abs_max);
    static bool _is_finite_color(const Color &p_value, float p_abs_max);
    bool _validate_gpu_payload_locked(String *r_error_message = nullptr) const;

protected:
    static void _bind_methods();
    // With the splats, which are no property. An animation and a saver belong to the original.
    Ref<Resource> _duplicate(const DuplicateParams &p_params) const override;

public:
    GaussianData();
    ~GaussianData();

    /// @name Core Data Management
    /// @{

    /**
     * @brief Resizes the internal Gaussian storage.
     * @param p_count New number of Gaussians to allocate.
     *
     * @warning All entries are default-initialized. Existing data is NOT preserved.
     */
    void resize(int p_count);

    /**
     * @brief Replaces all Gaussian data.
     * @param p_gaussians Source data to copy.
     */
    void set_gaussians(const LocalVector<Gaussian> &p_gaussians);

    /// @overload
    void set_gaussians(const Vector<Gaussian> &p_gaussians);

    /**
     * @brief Replaces Gaussian payload and SH metadata in one bulk operation.
     * @param p_gaussians Source Gaussian storage.
     * @param p_sh_high_order_coefficients High-order SH coefficients (flattened per splat).
     * @param p_sh_first_order_count Number of first-order SH vectors per splat (0-3).
     * @param p_sh_high_order_count Number of high-order SH vectors per splat.
     * @param p_is_2d_mode Whether the dataset should be flagged as 2D mode.
     *
     * This bypasses per-splat SH setter loops and is intended for large pre-baked
     * payloads (for example gsplatworld cache loads).
     */
    void set_gaussian_payload(const LocalVector<Gaussian> &p_gaussians,
            const LocalVector<Vector3> &p_sh_high_order_coefficients,
            uint32_t p_sh_first_order_count,
            uint32_t p_sh_high_order_count,
            bool p_is_2d_mode, bool p_antialiased); // No default: every clone states its AA semantics.

    /**
     * @brief Destructively drops low-importance splats, keeping the highest-ranked subset.
     * @param p_keep_ratio Fraction of splats to keep by importance, in (0, 1]. `1.0` = keep all.
     * @param p_importance_threshold Absolute importance floor (>= 0). Splats below it are dropped;
     *        `0.0` = no threshold.
     * @return The number of splats kept after pruning.
     *
     * Import-time contribution-aware reduction, reusing the shared #420 metric
     * (`ResidentAtlasBudget::gaussian_importance()` + `select_top_k_indices()`). The keep-set is
     * the intersection of two ranked keep-sets: the `round(count * keep_ratio)` highest-importance
     * splats (floored to 1) AND the subset of those whose importance is `>= threshold`. Both keep
     * lists are ascending source indices, so the intersection is ascending and compaction is
     * forward-in-place. If the intersection is empty, the single highest-importance splat is kept
     * (with a warning) so an asset is never pruned to zero.
     *
     * @note **No-op fast path (default, lossless):** when `p_keep_ratio >= 1.0` AND
     *       `p_importance_threshold <= 0.0`, returns the current count WITHOUT touching storage
     *       (byte-identical output, content revision unchanged). Deterministic: identical input +
     *       options yield identical output (ascending-index tie-break in `select_top_k_indices()`).
     *       Compacts the Gaussian payload and its strided high-order SH block together; runtime
     *       overlays, brush history, octree, streaming bake, and animation caches are invalidated.
     */
    uint32_t prune_by_importance(double p_keep_ratio, float p_importance_threshold);

    /**
     * @brief Sets a single Gaussian at the specified index.
     * @param p_index Zero-based index (must be < get_count()).
     * @param p_gaussian Data to assign.
     */
    void set_gaussian(int p_index, const Gaussian &p_gaussian);

    /**
     * @brief Retrieves a copy of a Gaussian at the specified index.
     * @param p_index Zero-based index (must be < get_count()).
     * @return Copy of the Gaussian data.
     */
    Gaussian get_gaussian(int p_index) const;

    /**
     * @brief Full-payload finiteness sweep of the render-critical fields.
     *
     * Scans EVERY splat's position, scale, rotation, and opacity for NaN/Inf.
     * Import validation historically sampled only splat 0, so a corrupt value
     * anywhere past index 0 passed the gate and reached the GPU (#518). This is
     * the shared validator both PLY and SPZ importers route through so no bad
     * splat can slip in behind a clean splat 0.
     *
     * @param r_first_bad_index Optional out-param: set to the first non-finite
     *        splat index on failure, or -1 when the whole payload is finite
     *        (including the empty payload, which is vacuously finite).
     * @return true when every splat's render fields are finite, false otherwise.
     */
    bool all_render_fields_finite(int *r_first_bad_index = nullptr) const;

    /**
     * @brief Returns a pointer to the raw Gaussian array.
     * @return Pointer to contiguous Gaussian storage, or nullptr if empty.
     *
     * @warning Raw accessor. Caller must be on the render/main thread OR hold a
     *          read lock. Async worker threads MUST use
     *          capture_chunk_snapshot() / capture_indexed_chunk_snapshot()
     *          instead. This method trips a once-per-process dev-build
     *          diagnostic if obvious misuse is detected.
     */
    const Gaussian *get_gaussians() const;

    /// @}

    /// @name Batch Operations
    /// @brief High-performance bulk setters for updating multiple properties at once.
    /// @{

    /**
     * @brief Sets positions for all Gaussians.
     * @param p_positions Array of 3D positions (must match get_count()).
     */
    void set_positions(const PackedVector3Array &p_positions);

    /**
     * @brief Sets scales for all Gaussians.
     * @param p_scales Array of per-axis scale vectors (must match get_count()).
     */
    void set_scales(const PackedVector3Array &p_scales);

    /**
     * @brief Sets rotations for all Gaussians.
     * @param p_rotations Array of orientation quaternions (must match get_count()).
     */
    void set_rotations(const TypedArray<Quaternion> &p_rotations);

    /**
     * @brief Sets opacities for all Gaussians.
     * @param p_opacities Array of opacity values in [0, 1] (must match get_count()).
     */
    void set_opacities(const PackedFloat32Array &p_opacities);

    /**
     * @brief Sets spherical harmonics coefficients for all Gaussians.
     * @param p_sh_data Packed float array with SH data for all splats.
     *
     * The array layout depends on the SH degree being used (set via the file loader).
     */
    void set_spherical_harmonics(const PackedFloat32Array &p_sh_data);

    /// @overload Set SH for a single Gaussian.
    void set_spherical_harmonics(int p_index, const float *p_coeffs, int p_count);

    /**
     * @brief Sets palette IDs for painterly rendering.
     * @param p_palette_ids Array of palette indices (must match get_count()).
     */
    void set_palette_ids(const PackedInt32Array &p_palette_ids);

    /**
     * @brief Sets painterly flags for stylized rendering.
     * @param p_flags Array of flag bitfields (must match get_count()).
     */
    void set_painterly_flags(const PackedInt32Array &p_flags);

    /**
     * @brief Gets brush override IDs stored in the painterly flags lane.
     * @return Array of 16-bit brush override IDs, one per splat.
     */
    PackedInt32Array get_brush_override_ids() const;

    /**
     * @brief Gets sanitized brush override IDs stored in the painterly flags lane.
     * @return Array of clamped 16-bit brush override IDs, one per splat.
     */
    PackedInt32Array get_brush_override_ids_buffer() const { return get_brush_override_ids(); }

    /**
     * @brief Sets brush override IDs using the painterly flags lane.
     * @param p_override_ids Array of override IDs (must match get_count()).
     */
    void set_brush_override_ids(const PackedInt32Array &p_override_ids);

    /**
     * @brief Sets brush axis vectors for painterly stroke orientation.
     * @param p_brush_axes Array of 2D axis vectors (must match get_count()).
     */
    void set_brush_axes(const PackedVector2Array &p_brush_axes);

    /**
     * @brief Sets stroke ages for painterly rendering animation.
     * @param p_stroke_ages Array of age values (must match get_count()).
     */
    void set_stroke_ages(const PackedFloat32Array &p_stroke_ages);

    /// @}

    /// @name 2D Gaussian (Surfel) Support
    /// @{

    /**
     * @brief Sets the 2D Gaussian (surfel) flag. METADATA ONLY (#1185).
     *
     * No renderer path reads the flag: splats are still projected as 3D ellipsoids.
     * Its only effect is that save_to_file() writes nx/ny/nz columns and declares the
     * mode in the PLY header. Enabling it warns once.
     * @param p_enabled Flag value to store.
     */
    void set_2d_mode(bool p_enabled);
    bool get_2d_mode() const { return is_2d_mode; }
    void set_antialiased(bool p_enabled);
    bool get_antialiased() const;

    /**
     * @brief Sets per-splat surface normals (shading normals; they do not change the
     *        projected footprint, see set_2d_mode()).
     * @param p_normals Array of unit normal vectors (must match get_count()).
     */
    void set_normals(const PackedVector3Array &p_normals);

    /// @}

    /// @name File I/O
    /// @{

    /**
     * @brief Loads Gaussian data from a PLY or SPLAT file.
     * @param p_path Absolute or res:// path to the file.
     * @return OK on success, or an error code.
     */
    Error load_from_file(const String &p_path);
    Error populate_from_asset(const Ref<class GaussianSplatAsset> &p_asset);

    /**
     * @brief Saves current Gaussian data to a binary PLY file.
     *
     * The default output is the canonical Inria 3DGS layout: position, optional
     * normals (2D mode), f_dc_0..2, f_rest_0..44 (channel-major, written when any
     * band-1..3 SH is stored), opacity, scale and rotation. The payload is
     * snapshotted under data_rwlock before any byte is written.
     *
     * @param p_path Destination path.
     * @param p_include_painterly_fields Also write the GodotGS-only painterly
     *        columns (palette_id, brush_override_id, brush_axis_u/v, stroke_age).
     *        Off by default because third-party viewers expect the Inria layout.
     * @return OK on success, or an error code.
     */
    Error save_to_file(const String &p_path, bool p_include_painterly_fields = false) const;

    /// @}

    /// @name Spatial Queries
    /// @{

    /**
     * @brief Builds or rebuilds the internal octree for spatial queries.
     * @param p_max_depth Maximum octree subdivision depth (default 8).
     * @param p_min_gaussians Minimum splats per node before subdivision stops.
     */
    void build_octree(int p_max_depth = 8, uint32_t p_min_gaussians = 32);

    /**
     * @brief Queries the octree for Gaussians intersecting the given bounds.
     * @param p_bounds Axis-aligned bounding box to query.
     * @return Array of Gaussian indices that may intersect the bounds.
     */
    TypedArray<int> query_octree(const AABB &p_bounds) const;

    /**
     * @brief Gathers indices of Gaussians inside a frustum.
     * @param p_planes Frustum planes (typically 6 planes from a camera projection).
     * @param[out] r_indices Output vector receiving indices of visible Gaussians.
     */
    void gather_frustum_indices(const Vector<Plane> &p_planes, LocalVector<uint32_t> &r_indices) const;

    /** @brief Direct access to internal storage. Render-thread only.
     *  Worker threads must use capture_chunk_snapshot() instead.
     *
     *  In dev builds this emits a once-per-process diagnostic if it is
     *  called from a context that looks like obvious misuse (off main
     *  thread without an explicit render-thread opt-in). This is a
     *  tripwire, not a hard block — legitimate render-thread consumers
     *  remain functional. */
    const LocalVector<Gaussian> &get_gaussian_storage() const {
        _debug_check_raw_storage_access("get_gaussian_storage");
        return gaussians;
    }

    /**
     * @brief Debug-only diagnostic for raw storage accessors.
     *
     * Fires once per process (in DEV_ENABLED builds) when the caller is
     * off-main-thread. Intended to surface long-tail worker-thread readers
     * that should be migrated to capture_chunk_snapshot(). In release
     * builds this compiles to a no-op.
     */
    static void _debug_check_raw_storage_access(const char *p_method);

    // Owned, read-only payload used by full save. It never aliases mutable
    // GaussianData storage; every field is captured under data_rwlock.
    class SaveSnapshot {
        friend class GaussianData;
        Vector<Gaussian> payload;
        Vector<Vector3> high_order;
        uint32_t degree = 0;
        uint32_t first_order_count = 0;
        uint32_t high_order_count = 0;
        bool mode_2d = false;
        bool antialiased = false;
        uint64_t revision = 0;
        AABB bounds;

    public:
        const Vector<Gaussian> &get_gaussians() const { return payload; }
        const Vector<Vector3> &get_sh_high_order() const { return high_order; }
        uint32_t get_sh_degree() const { return degree; }
        uint32_t get_sh_first_order_count() const { return first_order_count; }
        uint32_t get_sh_high_order_count() const { return high_order_count; }
        bool get_2d_mode() const { return mode_2d; }
        bool get_antialiased() const { return antialiased; }
        uint64_t get_content_revision() const { return revision; }
        const AABB &get_aabb() const { return bounds; }
    };

#ifdef TESTS_ENABLED
    // Configure only before worker start and clear after worker join. These
    // instance-scoped observations never exist in non-test builds.
    enum class SaveSnapshotTestCheckpoint {
        CAPTURE_READ_LOCKED,
        REPLACEMENT_ENTERED,
    };
    using SaveSnapshotTestHook = void (*)(void *, SaveSnapshotTestCheckpoint);
    SaveSnapshotTestHook save_snapshot_test_hook = nullptr;
    void *save_snapshot_test_userdata = nullptr;
#endif

    // On failure, the previous caller-owned snapshot remains unchanged.
    Error capture_save_snapshot(SaveSnapshot &r_snapshot) const;
    // Reads the splat and SH sidecar extents a full save would capture, under one
    // data_rwlock read and without copying the payload. Fails like
    // capture_save_snapshot() when the sidecar is shorter than its declared extent.
    Error capture_save_layout(uint32_t &r_splat_count, uint32_t &r_sh_high_order_count) const;

    struct ChunkSnapshotMetadata {
        uint64_t content_revision = 0;
        uint32_t sh_degree = 0;
        bool is_2d_mode = false;
        bool is_antialiased = false;
    };

private:
    // Caller holds data_rwlock; the world uses this for a complete bake snapshot.
    bool _capture_chunk_snapshot_locked(uint32_t p_start, uint32_t p_count,
            LocalVector<Gaussian> &r_gaussians, LocalVector<Vector3> &r_sh_high_order,
            uint32_t &r_sh_first_order_count, uint32_t &r_sh_high_order_count,
            ChunkSnapshotMetadata *r_metadata) const;

public:
    /**
     * @brief Captures a coherent chunk snapshot for async pack jobs.
     *
     * This is the only supported async pack read path. The snapshot captures
     * Gaussian payload and SH data under a single lock so worker threads never
     * read mutable storage directly.
     *
     * @param p_start First Gaussian index in the chunk.
     * @param p_count Number of Gaussians to capture.
     * @param[out] r_gaussians Snapshot of Gaussian payload.
     * @param[out] r_sh_high_order Snapshot of high-order SH coefficients for the chunk.
     * @param[out] r_sh_first_order_count First-order SH coefficient count.
     * @param[out] r_sh_high_order_count High-order SH coefficient count.
     * @param[out] r_metadata Optional header state and revision, captured under data_rwlock with the payload.
     * @return True when a valid snapshot was captured.
     */
    bool capture_chunk_snapshot(uint32_t p_start, uint32_t p_count,
            LocalVector<Gaussian> &r_gaussians,
            LocalVector<Vector3> &r_sh_high_order,
            uint32_t &r_sh_first_order_count,
            uint32_t &r_sh_high_order_count,
            ChunkSnapshotMetadata *r_metadata = nullptr) const;

    bool capture_indexed_chunk_snapshot(const uint32_t *p_indices, uint32_t p_count,
            LocalVector<Gaussian> &r_gaussians,
            LocalVector<Vector3> &r_sh_high_order,
            uint32_t &r_sh_first_order_count,
            uint32_t &r_sh_high_order_count) const;

    /// @}

    /// @name Streaming Chunk Bake (Phase B.1)
    /// @{

    // Mirror of GaussianSplatAsset's baked streaming-chunk records, copied at
    // populate time. Empty when the source asset predates the bake schema.
    void set_streaming_chunk_bake(const PackedByteArray &p_records,
            const PackedInt32Array &p_primary_indices,
            const PackedByteArray &p_quantization,
            uint32_t p_chunk_size_used);
    bool has_baked_streaming_chunks() const {
        return streaming_chunk_size_used > 0 && !streaming_chunk_records.is_empty();
    }
    // True only when the baked primary-source remap is full-length and thus
    // safe to adopt without losing tail splats. Importers that skip Morton
    // sort leave this empty, in which case the fast path must defer to the
    // full rebuild so callers requesting primary spatial still get one.
    bool has_baked_primary_source_indices() const {
        return !streaming_primary_source_indices.is_empty() &&
                streaming_primary_source_indices.size() == int(gaussians.size());
    }
    uint32_t get_baked_chunk_size() const { return streaming_chunk_size_used; }
    const PackedByteArray &get_streaming_chunk_records_raw() const { return streaming_chunk_records; }
    const PackedInt32Array &get_streaming_primary_source_indices_raw() const { return streaming_primary_source_indices; }
    const PackedByteArray &get_streaming_quantization_records_raw() const { return streaming_quantization_records; }

    /// @}

    /// @name Spherical Harmonics
    /// @{

    /** @brief Returns the spherical harmonics degree (0-3). */
    uint32_t get_sh_degree() const { return sh_degree; }

    /** @brief Returns the count of first-order SH coefficients per Gaussian. */
    uint32_t get_sh_first_order_count() const { return sh_first_order_count; }

    /** @brief Returns the count of higher-order SH coefficients per Gaussian. */
    uint32_t get_sh_high_order_count() const { return sh_high_order_count; }

    /**
     * @brief Returns a pointer to the high-order SH coefficient storage.
     * @return Pointer to Vector3 array, or nullptr if no high-order SH data.
     */
    const Vector3 *get_sh_high_order_coefficients_ptr() const;

    /**
     * @brief Retrieves all SH coefficients for a single Gaussian.
     * @param p_index Gaussian index (must be < get_count()).
     * @return Packed array of SH coefficients.
     */
    PackedFloat32Array get_spherical_harmonics(int p_index) const;

    /** @brief Returns true if higher-order SH coefficients are available. */
    bool has_full_sh() const;

    /// @}

    /// @name Statistics
    /// @{

    /** @brief Returns the number of Gaussians in this resource. */
    int get_count() const { return gaussians.size(); }

    uint64_t get_content_revision() const { return content_revision.load(std::memory_order_relaxed); }

    /** @brief Returns the axis-aligned bounding box of all Gaussians. */
    AABB get_aabb() const;

    /** @brief Recomputes and returns the AABB (use when data has changed). */
    AABB compute_aabb() const;

    /** @brief Estimates memory usage in bytes. */
    float get_memory_usage() const;

    /// @}

    /// @name GPU Buffer Management
    /// @{

    /**
     * @brief Creates a GPU buffer containing all Gaussian data.
     * @param p_rd RenderingDevice to use, or nullptr for the default device.
     * @return RID of the created storage buffer.
     *
     * @note The caller is responsible for freeing the returned buffer.
     */
    RID create_gpu_buffer(RenderingDevice *p_rd = nullptr) const;

    /**
     * @brief Updates an existing GPU buffer with current data.
     * @param p_buffer Buffer RID previously created with create_gpu_buffer().
     * @param p_rd RenderingDevice to use, or nullptr for the default device.
     */
    void update_gpu_buffer(RID p_buffer, RenderingDevice *p_rd = nullptr) const;

    /**
     * @brief Validates that the current payload is finite and within GPU-safe ranges.
     * @param r_error_message Optional detailed reason when validation fails.
     * @return OK if payload is upload-safe, ERR_INVALID_DATA otherwise.
     */
    Error validate_gpu_payload(String *r_error_message = nullptr) const;

    /// @}

    /// @name Runtime Modification API
    /// @brief Non-destructive overlay system for editor painting and live editing.
    /// @{

    /**
     * @brief Sets a temporary position override for a Gaussian.
     * @param p_idx Gaussian index.
     * @param p_pos New position (applied as overlay, not committed to base data).
     */
    void set_runtime_position(int p_idx, const Vector3& p_pos);
    /**
     * @brief Sets a temporary color override for a Gaussian.
     * @param p_idx Gaussian index.
     * @param p_col New color (applied as overlay, not committed to base data).
     */
    void set_runtime_color(int p_idx, const Color& p_col);

    /**
     * @brief Sets a temporary opacity override for a Gaussian.
     * @param p_idx Gaussian index.
     * @param p_opacity New opacity in [0, 1] (applied as overlay).
     */
    void set_runtime_opacity(int p_idx, float p_opacity);

    /**
     * @brief Applies a color to a range of Gaussians.
     * @param p_start Starting index.
     * @param p_count Number of Gaussians to modify.
     * @param p_col Color to apply.
     */
    void apply_color_range(int p_start, int p_count, const Color& p_col);

    /**
     * @brief Marks a range of Gaussians as requiring GPU re-upload.
     * @param p_start Starting index.
     * @param p_count Number of Gaussians to mark dirty.
     */
    void mark_range_dirty(int p_start, int p_count);

    /** @brief Commits all runtime modifications to the base Gaussian data. */
    void commit_runtime_changes();

    /** @brief Discards all runtime modifications, reverting to base data. */
    void revert_runtime_changes();

    /**
     * @brief Applies a paint brush stroke to Gaussians within a radius.
     * @param p_center World-space center of the brush.
     * @param p_radius Brush radius in world units.
     * @param p_color Stroke color.
     * @param p_opacity Stroke opacity in [0, 1].
     * @param p_hardness Edge hardness in [0, 1] (1 = hard edge, 0 = soft falloff).
     */
    void apply_brush_stroke(const Vector3 &p_center, float p_radius, const Color &p_color, float p_opacity, float p_hardness);

    /**
     * @brief Returns all recorded brush strokes as an Array of Dictionaries.
     * @return Array of brush stroke data for serialization/undo.
     */
    Array get_brush_strokes() const;

    /** @brief Clears all recorded brush strokes. */
    void clear_brush_strokes();

    /**
     * @brief Restores brush strokes from a previously saved Array.
     * @param p_strokes Array of brush stroke Dictionaries.
     */
    void set_brush_strokes(const Array &p_strokes);

    /**
     * @brief Captures the current state of Gaussians within a brush radius for undo.
     * @param p_center World-space center of the brush.
     * @param p_radius Brush radius in world units.
     * @return Dictionary with keys: "indices", "colors", "opacities" for affected splats.
     */
    Dictionary capture_brush_affected_state(const Vector3 &p_center, float p_radius) const;

    /**
     * @brief Restores previously captured brush stroke state (for undo).
     * @param p_saved_state Dictionary produced by capture_brush_affected_state().
     */
    void restore_brush_stroke(const Dictionary &p_saved_state);

    /** @brief Returns true if there are uncommitted runtime modifications. */
    bool has_modifications() const { return edit_state.has_runtime_modifications; }

    /// @}

    /// @name Animation System
    /// @brief Integration with GaussianAnimationStateMachine for animated splats.
    /// @{

    /**
     * @brief Sets the animation state machine for animated splats.
     * @param p_animation Animation state machine resource.
     */
    void set_animation_state_machine(const Ref<GaussianSplatting::GaussianAnimationStateMachine>& p_animation);

    /** @brief Returns the current animation state machine. */
    Ref<GaussianSplatting::GaussianAnimationStateMachine> get_animation_state_machine() const;

    /** @brief Returns true if an animation state machine is assigned. */
    bool has_animation() const;

    /**
     * @brief Sets the incremental saver for progressive save operations.
     * @param p_saver Incremental saver resource.
     */
    void set_incremental_saver(const Ref<GaussianSplatting::GaussianIncrementalSaver>& p_saver);

    /** @brief Returns the current incremental saver. */
    Ref<GaussianSplatting::GaussianIncrementalSaver> get_incremental_saver() const;

    /**
     * @brief Updates animation state by the given delta time.
     * @param p_delta Time in seconds since the last update.
     */
    void update_animation(float p_delta);

    // apply_animation_at_time() was removed: it destructively wrote sampled
    // animation values back into the base Gaussian payload, which collapsed
    // the distinction between base state and animated view. Animation is now
    // strictly a non-destructive view; use the get_animated_*() accessors to
    // sample a pose at a given time without mutating the splat data.

    /** @brief Enables or disables animation playback. */
    void set_animation_enabled(bool p_enabled);

    /** @brief Returns true if animation playback is enabled. */
    bool is_animation_enabled() const;

    /**
     * @brief Gets the animated position for a Gaussian.
     * @param p_index Gaussian index.
     * @param p_time Animation time, or -1 to use the current cached time.
     * @return Animated position, or base position if no animation is active.
     */
    Vector3 get_animated_position(int p_index, float p_time = -1.0f) const;
    /**
     * @brief Gets the animated color for a Gaussian.
     * @param p_index Gaussian index.
     * @param p_time Animation time, or -1 to use the current cached time.
     * @return Animated color, or base color if no animation is active.
     */
    Color get_animated_color(int p_index, float p_time = -1.0f) const;

    /**
     * @brief Gets the animated opacity for a Gaussian.
     * @param p_index Gaussian index.
     * @param p_time Animation time, or -1 to use the current cached time.
     * @return Animated opacity, or base opacity if no animation is active.
     */
    float get_animated_opacity(int p_index, float p_time = -1.0f) const;

    /**
     * @brief Gets the animated scale for a Gaussian.
     * @param p_index Gaussian index.
     * @param p_time Animation time, or -1 to use the current cached time.
     * @return Animated scale, or base scale if no animation is active.
     */
    Vector3 get_animated_scale(int p_index, float p_time = -1.0f) const;

    /**
     * @brief Gets the animated rotation for a Gaussian.
     * @param p_index Gaussian index.
     * @param p_time Animation time, or -1 to use the current cached time.
     * @return Animated rotation, or base rotation if no animation is active.
     */
    Quaternion get_animated_rotation(int p_index, float p_time = -1.0f) const;

    /// @}

    /// @name Color Grading Baking
    /// @{

    /**
     * @brief Bakes color grading into the Gaussian SH DC coefficients.
     * @param p_grading Color grading settings to bake.
     * @return OK on success, error code on failure.
     *
     * This permanently modifies the base color (SH DC coefficients) of each Gaussian
     * by applying the specified color grading. The original colors are backed up
     * and can be restored via restore_original_colors().
     *
     * @note Baking color grading has zero runtime cost - the modified colors are
     *       "frozen" into the splat data. Real-time color grading in the shader
     *       has a small cost (~0.2ms for 1M splats).
     */
    Error bake_color_grading(const Ref<class ColorGradingResource> &p_grading);

    /**
     * @brief Restores the original colors before any color grading was baked.
     *
     * This reverts all Gaussian SH DC coefficients to their state before the first
     * bake_color_grading() call. Does nothing (OK) if no baking has been applied.
     * @return OK, or ERR_INVALID_DATA when the splat count changed since the bake
     *         (the backup no longer matches); nothing is restored in that case.
     */
    Error restore_original_colors();

    /** @brief Returns true if color grading has been baked into the data. */
    bool is_color_grading_baked() const { return bake_info.is_baked; }

    /** @brief Returns the color grading settings that were baked, or null if none. */
    Ref<class ColorGradingResource> get_baked_grading() const { return bake_info.applied_grading; }

    /// @}

    /**
     * @brief Returns a cached RenderingDevice singleton.
     * @return RenderingDevice pointer, or nullptr if unavailable.
     */
    static RenderingDevice* get_rendering_device();
};

#endif // GAUSSIAN_DATA_H
