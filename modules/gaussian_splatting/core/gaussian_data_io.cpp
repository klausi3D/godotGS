/**
 * gaussian_data_io.cpp -- Companion .cpp for gaussian_data.h.
 *
 * Contains the file I/O methods of GaussianData:
 *   - load_from_file
 *   - populate_from_asset
 *   - save_to_file
 *
 * These were extracted from gaussian_data.cpp to keep the main translation
 * unit focused on core data operations while isolating serialisation /
 * deserialisation logic here.
 */

#include "gaussian_data.h"
#include "gaussian_splat_asset.h"
#include "core/io/file_access_memory.h"
#include "core/io/resource_uid.h"
#include "core/math/math_funcs.h"
#include "../io/gaussian_data_loader.h"
#include "../io/gs_atomic_file_transaction.h"
#include "../logger/gs_logger.h"
#include <cmath>

// ---------------------------------------------------------------------------
// Anonymous-namespace helpers used only by the I/O methods in this TU.
// ---------------------------------------------------------------------------
namespace {

template <typename T, typename Container>
void copy_local_vector(LocalVector<T> &r_target, const Container &p_source) {
    int count = (int)p_source.size();
    r_target.resize(count);
    for (int i = 0; i < count; i++) {
        r_target[i] = p_source[i];
    }
}

} // namespace

namespace {

static constexpr float SAVE_TO_FILE_SH_C0_INV = 1.0f / 0.28209479177387814f;
static constexpr float SAVE_TO_FILE_MIN_SCALE = 1.0e-6f;
static constexpr float SAVE_TO_FILE_MIN_OPACITY = 0.001f;
static constexpr float SAVE_TO_FILE_MAX_OPACITY = 0.999f;
static constexpr float SAVE_TO_FILE_FALLBACK_OPACITY = 0.5f;

// PLY f_rest layout written by save_to_file (#1170). The canonical Inria 3DGS
// export stores the T non-DC coefficients per channel channel-major: f_rest_[0..T)
// are the R values of SH terms 1..T, f_rest_[T..2T) the G values and
// f_rest_[2T..3T) the B values. This is the exact inverse of
// PLYLoader::assemble_sh_coefficients(), which reads term t (1-based) channel c
// from f_rest_[(t - 1) + c * T], T being the per-channel term count it derives
// from the file's f_rest count (#1546).
//
// T is 15 (degree 3, 45 columns) for every payload up to degree 3: a payload of
// degree < 3 is written zero-padded to all 45 columns, which every 3DGS reader
// (including ours) decodes as a degree-3 asset whose missing bands are exactly
// zero, i.e. the same radiance. (Before #1546 our loader assumed T = 15 for
// every file, so this padding was also the only layout it read correctly.) A
// payload that carries band 4 is written with T = 24 (degree 4, 72 columns), so
// no coefficient is dropped (#1568); the loader accepts degree 4 since #1546.
static constexpr int SAVE_TO_FILE_SH_REST_TERMS_DEGREE3 = 15;
static constexpr int SAVE_TO_FILE_SH_REST_TERMS_DEGREE4 = 24;
static constexpr int SAVE_TO_FILE_SH_REST_MAX_COMPONENTS = SAVE_TO_FILE_SH_REST_TERMS_DEGREE4 * 3;
static constexpr uint32_t SAVE_TO_FILE_SH_FIRST_ORDER_TERMS = 3u;

// Per-channel f_rest term count T for a payload with `p_high_order_count`
// band-2+ terms: 15 up to degree 3, 24 when band 4 is present.
static uint32_t _sh_rest_terms_per_channel(uint32_t p_high_order_count) {
    const uint32_t degree3_high = uint32_t(SAVE_TO_FILE_SH_REST_TERMS_DEGREE3) - SAVE_TO_FILE_SH_FIRST_ORDER_TERMS;
    return p_high_order_count > degree3_high ? uint32_t(SAVE_TO_FILE_SH_REST_TERMS_DEGREE4)
                                             : uint32_t(SAVE_TO_FILE_SH_REST_TERMS_DEGREE3);
}

struct SaveToFileSnapshot {
    LocalVector<Gaussian> gaussians;
    // High-order (band 2-4) SH sidecar, stride sh_high_order_count per splat.
    LocalVector<Vector3> sh_high_order;
    uint32_t sh_first_order_count = 0;
    uint32_t sh_high_order_count = 0;
    bool is_2d_mode = false;
};

// Fill the 3 * p_terms channel-major f_rest values for one splat (see layout
// note above). save_to_file has refused any payload whose high-order terms do
// not fit p_terms, so every coefficient lands in a column.
static void _build_sh_rest_row(const SaveToFileSnapshot &p_snapshot, uint32_t p_index, uint32_t p_terms,
        float r_rest[SAVE_TO_FILE_SH_REST_MAX_COMPONENTS]) {
    for (int i = 0; i < SAVE_TO_FILE_SH_REST_MAX_COMPONENTS; i++) {
        r_rest[i] = 0.0f;
    }
    const Gaussian &g = p_snapshot.gaussians[p_index];
    const uint32_t first = MIN(p_snapshot.sh_first_order_count, SAVE_TO_FILE_SH_FIRST_ORDER_TERMS);
    for (uint32_t term = 0; term < first; term++) {
        r_rest[term] = g.sh_1[term].x;
        r_rest[term + p_terms] = g.sh_1[term].y;
        r_rest[term + 2 * p_terms] = g.sh_1[term].z;
    }
    // High-order terms always start at rest index 3 (SH term 4), independent of
    // how many first-order terms are populated -- the loader's convention.
    const uint32_t high_slots = p_terms - SAVE_TO_FILE_SH_FIRST_ORDER_TERMS;
    const uint32_t high = MIN(p_snapshot.sh_high_order_count, high_slots);
    const size_t base = size_t(p_index) * size_t(p_snapshot.sh_high_order_count);
    for (uint32_t term = 0; term < high; term++) {
        const Vector3 &coeff = p_snapshot.sh_high_order[base + term];
        const uint32_t rest_index = SAVE_TO_FILE_SH_FIRST_ORDER_TERMS + term;
        r_rest[rest_index] = coeff.x;
        r_rest[rest_index + p_terms] = coeff.y;
        r_rest[rest_index + 2 * p_terms] = coeff.z;
    }
}

static float _sanitize_scale_for_serialization(float p_scale, uint32_t &r_invalid_count) {
    if (!Math::is_finite(p_scale) || p_scale <= 0.0f) {
        r_invalid_count++;
        return SAVE_TO_FILE_MIN_SCALE;
    }
    return MAX(p_scale, SAVE_TO_FILE_MIN_SCALE);
}

static float _sanitize_opacity_for_serialization(float p_opacity, uint32_t &r_invalid_count) {
    if (!Math::is_finite(p_opacity)) {
        r_invalid_count++;
        return SAVE_TO_FILE_FALLBACK_OPACITY;
    }

    const float clamped = CLAMP(p_opacity, SAVE_TO_FILE_MIN_OPACITY, SAVE_TO_FILE_MAX_OPACITY);
    if (!Math::is_equal_approx(clamped, p_opacity)) {
        r_invalid_count++;
    }
    return clamped;
}

static bool _validate_asset_buffer_size(const char *p_label, int p_actual_size, int p_expected_size, Error &r_error) {
    if (p_actual_size == p_expected_size) {
        return true;
    }

    GS_LOG_ERROR_DEFAULT(vformat(
            "[GaussianData] populate_from_asset rejected malformed %s buffer: expected=%d actual=%d",
            p_label, p_expected_size, p_actual_size));
    r_error = ERR_INVALID_DATA;
    return false;
}

static GaussianDCEncoding _resolve_dc_encoding_from_metadata(const Dictionary &p_import_metadata) {
    if (p_import_metadata.has(StringName("dc_encoding"))) {
        const String dc_encoding = String(p_import_metadata[StringName("dc_encoding")]).to_lower();
        if (dc_encoding == "legacy_bias") {
            return GAUSSIAN_DC_ENCODING_LEGACY_BIAS;
        }
    }
    return GAUSSIAN_DC_ENCODING_LINEAR_RGB;
}

} // namespace

// ---------------------------------------------------------------------------
// GaussianData -- file I/O methods
// ---------------------------------------------------------------------------

Error GaussianData::load_from_file(const String &p_path) {
    GaussianDataLoadResult load_result;
    Error err = load_gaussian_data_from_file(p_path, load_result);
    if (err != OK) {
        GS_LOG_ERROR_DEFAULT("Failed to load splat file: " + p_path);
        return err;
    }

    if (load_result.used_ply && !load_result.missing_required.is_empty()) {
        String missing_required_text;
        for (int i = 0; i < load_result.missing_required.size(); i++) {
            if (i > 0) {
                missing_required_text += ", ";
            }
            missing_required_text += load_result.missing_required[i];
        }
        GS_LOG_ERROR_DEFAULT(vformat("PLY file missing required properties: %s", missing_required_text));
        return ERR_FILE_CORRUPT;
    }

    Ref<::GaussianData> loaded_data = load_result.data;
    if (loaded_data.is_null()) {
        GS_LOG_ERROR_DEFAULT("No data loaded from splat file");
        return ERR_INVALID_DATA;
    }

    // Finiteness corruption guard (#518, Codex #756): reject a NaN/Inf in any
    // splat's render-critical fields before publishing. This is the low-level
    // ClassDB-bound GaussianData raw-load API; like GaussianSplatAsset::
    // load_from_file() and the PLY/SPZ importers it must never hand non-finite
    // data to the low-level renderer/streaming path.
    {
        int nonfinite_index = -1;
        if (!loaded_data->all_render_fields_finite(&nonfinite_index)) {
            GS_LOG_ERROR_DEFAULT(vformat(
                    "Splat load rejected: Non-finite (NaN/Inf) position/scale/rotation/opacity at splat %d in %s",
                    nonfinite_index, p_path));
            return ERR_FILE_CORRUPT;
        }
    }

    // Copy metadata
    LocalVector<Gaussian> loaded_gaussians;
    LocalVector<Vector3> loaded_high_coeffs;
    uint32_t loaded_first_order = 0;
    uint32_t loaded_high_order = 0;
    bool loaded_is_2d_mode = false;
    bool loaded_antialiased = false;
    {
        RWLockRead loaded_lock(loaded_data->data_rwlock);
        loaded_gaussians = loaded_data->gaussians;
        loaded_first_order = loaded_data->sh_first_order_count;
        loaded_high_order = loaded_data->sh_high_order_count;
        loaded_high_coeffs = loaded_data->sh_high_order_coefficients;
        loaded_is_2d_mode = loaded_data->is_2d_mode;
        loaded_antialiased = loaded_data->is_antialiased;
    }

    // Route through the bulk payload setter to ensure full storage invalidation.
    set_gaussian_payload(loaded_gaussians, loaded_high_coeffs, loaded_first_order, loaded_high_order, loaded_is_2d_mode,
            loaded_antialiased);

    const int count = static_cast<int>(loaded_gaussians.size());

    GS_LOG_INFO_DEFAULT(vformat("[GaussianData] Loaded %d splats from: %s", count, p_path));
    return OK;
}

Error GaussianData::populate_from_asset(const Ref<GaussianSplatAsset> &p_asset) {
    if (p_asset.is_null()) {
        GS_LOG_ERROR_DEFAULT("populate_from_asset called with invalid GaussianSplatAsset reference");
        return ERR_INVALID_PARAMETER;
    }

    const int splat_count = p_asset->get_splat_count();
    if (splat_count <= 0) {
        GS_LOG_ERROR_DEFAULT("GaussianSplatAsset contains no splats");
        return ERR_FILE_CORRUPT;
    }

    const PackedVector3Array positions = p_asset->get_position_vectors();
    const PackedVector3Array scales = p_asset->get_scale_vectors();
    const TypedArray<Quaternion> rotations = p_asset->get_rotation_quaternions();
    const PackedFloat32Array spherical_harmonics = p_asset->get_spherical_harmonics_buffer();
    const PackedFloat32Array opacities = p_asset->get_opacities();
    const PackedInt32Array palette_ids = p_asset->get_palette_ids_buffer();
    const PackedInt32Array brush_override_ids = p_asset->get_brush_override_ids_buffer();
    const PackedVector3Array normals = p_asset->get_normal_vectors();
    const PackedVector2Array brush_axes = p_asset->get_brush_axes_vector2();
    const PackedFloat32Array stroke_ages = p_asset->get_stroke_ages_buffer();

    Error validation_error = OK;
    const bool sizes_valid =
            _validate_asset_buffer_size("positions", positions.size(), splat_count, validation_error) &&
            _validate_asset_buffer_size("scales", scales.size(), splat_count, validation_error) &&
            _validate_asset_buffer_size("rotations", rotations.size(), splat_count, validation_error) &&
            _validate_asset_buffer_size("opacities", opacities.size(), splat_count, validation_error) &&
            _validate_asset_buffer_size("palette_ids", palette_ids.size(), splat_count, validation_error) &&
            _validate_asset_buffer_size("brush_override_ids", brush_override_ids.size(), splat_count, validation_error) &&
            _validate_asset_buffer_size("normals", normals.size(), splat_count, validation_error) &&
            _validate_asset_buffer_size("brush_axes", brush_axes.size(), splat_count, validation_error) &&
            _validate_asset_buffer_size("stroke_ages", stroke_ages.size(), splat_count, validation_error);
    if (!sizes_valid) {
        return validation_error;
    }

    if (spherical_harmonics.is_empty() || spherical_harmonics.size() % splat_count != 0) {
        GS_LOG_ERROR_DEFAULT(vformat(
                "[GaussianData] populate_from_asset rejected malformed spherical harmonics buffer: splats=%d coeffs=%d",
                splat_count, spherical_harmonics.size()));
        return ERR_INVALID_DATA;
    }

    const int floats_per_splat = spherical_harmonics.size() / splat_count;
    if (floats_per_splat < 3 || (floats_per_splat % 3) != 0) {
        GS_LOG_ERROR_DEFAULT(vformat(
                "[GaussianData] populate_from_asset rejected malformed spherical harmonics layout: floats_per_splat=%d",
                floats_per_splat));
        return ERR_INVALID_DATA;
    }

    const uint32_t total_sh_terms = uint32_t(floats_per_splat / 3);
    const uint32_t staged_first_order_count = MIN<uint32_t>(total_sh_terms > 0 ? total_sh_terms - 1 : 0, 3u);
    const uint32_t staged_high_order_count = total_sh_terms > (1u + staged_first_order_count)
            ? total_sh_terms - 1u - staged_first_order_count
            : 0u;

    LocalVector<Gaussian> staged_gaussians;
    staged_gaussians.resize(splat_count);

    LocalVector<Vector3> staged_high_order_coefficients;
    if (staged_high_order_count > 0) {
        staged_high_order_coefficients.resize(size_t(splat_count) * staged_high_order_count);
    }

    const float *sh_read = spherical_harmonics.ptr();
    for (int i = 0; i < splat_count; i++) {
        Gaussian &g = staged_gaussians[i];
        g.position = positions[i];
        g.opacity = opacities[i];
        g.scale = scales[i];
        g.area = 1.0f;
        g.rotation = rotations[i];
        g.sh_dc = Color(
                sh_read[i * floats_per_splat + 0],
                sh_read[i * floats_per_splat + 1],
                sh_read[i * floats_per_splat + 2],
                1.0f);

        for (uint32_t term = 0; term < 3; term++) {
            g.sh_1[term] = Vector3();
            if (term < staged_first_order_count) {
                const int coeff_base = i * floats_per_splat + 3 + int(term) * 3;
                g.sh_1[term] = Vector3(
                        sh_read[coeff_base + 0],
                        sh_read[coeff_base + 1],
                        sh_read[coeff_base + 2]);
            }
        }

        g.normal = normals[i];
        g.stroke_age = stroke_ages[i];
        g.semantic = 0u;
        g.brush_axes = brush_axes[i];
        g.painterly_meta = gaussian_pack_painterly_meta(
                uint16_t(CLAMP(palette_ids[i], 0, 65535)),
                uint16_t(CLAMP(brush_override_ids[i], 0, 65535)));
        // _padding2 shrank from float[3] to float[2] when render_meta
        // claimed the third slot; a stale `_padding2[2] = 0.0f` write here
        // corrupted the next staged Gaussian and crashed populate_from_asset.
        g._padding2[0] = 0.0f;
        g._padding2[1] = 0.0f;

        for (uint32_t high_term = 0; high_term < staged_high_order_count; high_term++) {
            const int coeff_base = i * floats_per_splat + 3 + int(staged_first_order_count + high_term) * 3;
            staged_high_order_coefficients[size_t(i) * staged_high_order_count + high_term] = Vector3(
                    sh_read[coeff_base + 0],
                    sh_read[coeff_base + 1],
                    sh_read[coeff_base + 2]);
        }
    }

    Dictionary import_metadata = p_asset->get_import_metadata();
    const Variant semantic_value = import_metadata.get("gs_ply_semantics", Dictionary());
    ERR_FAIL_COND_V_MSG(semantic_value.get_type() != Variant::DICTIONARY, ERR_INVALID_DATA, "semantic_ply_side_data_type");
    const Dictionary semantic_side = semantic_value;
    ERR_FAIL_COND_V_MSG(semantic_side.has("semantic_words") && semantic_side["semantic_words"].get_type() != Variant::PACKED_INT32_ARRAY, ERR_INVALID_DATA, "semantic_ply_side_data_type");
    const PackedInt32Array semantic_words = semantic_side.get("semantic_words", PackedInt32Array());
    ERR_FAIL_COND_V_MSG(!semantic_side.is_empty() && semantic_words.size() != splat_count, ERR_INVALID_DATA, "semantic_ply_side_data_count");
    for (int i = 0; i < semantic_words.size(); ++i) {
        const uint32_t word = uint32_t(semantic_words[i]);
        ERR_FAIL_COND_V_MSG(!gaussian_semantic_validate(word), ERR_INVALID_DATA, "semantic_reserved_bits");
        staged_gaussians[i].semantic = word;
    }
    const GaussianDCEncoding staged_dc_encoding = _resolve_dc_encoding_from_metadata(import_metadata);
    for (int i = 0; i < splat_count; i++) {
        staged_gaussians[i].render_meta =
                gaussian_set_dc_encoding(staged_gaussians[i].render_meta, staged_dc_encoding);
    }

    bool staged_is_2d_mode = false;
    if (import_metadata.has(StringName("gaussian_2d_mode"))) {
        staged_is_2d_mode = (bool)import_metadata[StringName("gaussian_2d_mode")];
    }

    set_gaussian_payload(
            staged_gaussians,
            staged_high_order_coefficients,
            staged_first_order_count,
            staged_high_order_count,
            staged_is_2d_mode,
            GaussianSplatAsset::resolve_antialiased_from_metadata(import_metadata));
    if (!semantic_side.is_empty()) { set_meta("gs_ply_semantics", semantic_side); }
    else { remove_meta("gs_ply_semantics"); }
    return OK;
}

#ifdef TESTS_ENABLED
// Inject a failure only in the calling thread, after a real partial write.
namespace TestGSAtomicFileTransaction {
thread_local bool interrupt_ply_write = false;
}
#endif

Error GaussianData::save_to_file(const String &p_path, bool p_include_painterly_fields) const {
    // One coherent snapshot under the read lock (#774 / #1170): the payload, the
    // SH band counts and the high-order sidecar must come from the same revision,
    // or a concurrent structural setter could pair splat i with another
    // revision's coefficients. Nothing below touches live storage.
    SaveToFileSnapshot snapshot;
    {
        RWLockRead lock(data_rwlock);
        copy_local_vector(snapshot.gaussians, gaussians);
        snapshot.is_2d_mode = is_2d_mode;
        snapshot.sh_first_order_count = sh_first_order_count;
        snapshot.sh_high_order_count = sh_high_order_count;
        if (sh_high_order_count > 0) {
            const uint64_t required = uint64_t(gaussians.size()) * uint64_t(sh_high_order_count);
            if (uint64_t(sh_high_order_coefficients.size()) < required) {
                GS_LOG_ERROR_DEFAULT(vformat(
                        "[GaussianData] save_to_file refused %s: high-order SH sidecar holds %d coefficients but %d splats x %d terms need %d.",
                        p_path, int64_t(sh_high_order_coefficients.size()), int64_t(gaussians.size()),
                        int64_t(sh_high_order_count), int64_t(required)));
                return ERR_INVALID_DATA;
            }
            copy_local_vector(snapshot.sh_high_order, sh_high_order_coefficients);
        }
    }

    for (const Gaussian &g : snapshot.gaussians) {
        ERR_FAIL_COND_V_MSG(g.semantic != 0u, ERR_UNAVAILABLE,
                "semantic_export_unsupported: PLY export cannot carry the semantic word; save GSF or gsplatworld.");
    }
    // Degree 3 (15 non-DC terms per channel) unless band 4 is present (24, #1568).
    const uint32_t rest_terms = _sh_rest_terms_per_channel(snapshot.sh_high_order_count);
    const uint32_t rest_components = rest_terms * 3u;
    const uint32_t high_order_slots = rest_terms - SAVE_TO_FILE_SH_FIRST_ORDER_TERMS;
    if (snapshot.sh_high_order_count > high_order_slots) {
        // A PLY (and our loader) has room for degree 4 (24 non-DC terms). Anything
        // above that cannot be expressed; refuse rather than drop it silently.
        GS_LOG_ERROR_DEFAULT(vformat(
                "[GaussianData] save_to_file refused %s: %d high-order SH terms exceed the PLY degree-4 limit (%d).",
                p_path, snapshot.sh_high_order_count, high_order_slots));
        return ERR_INVALID_DATA;
    }
    const bool write_sh_rest = snapshot.sh_first_order_count > 0 || snapshot.sh_high_order_count > 0;

    // DC encoding (#1170). Every in-tree producer stores sh_dc = SH_C0 * f_dc:
    // the PLY loader does so for both tags (an untagged PLYLoader payload carries
    // render_meta == 0, i.e. LEGACY_BIAS, and pre-v4 PLY imports were tagged
    // legacy_bias explicitly). The tag only selects the in-engine display
    // transfer:
    //   LINEAR_RGB : colour = sh_dc + 0.5          (canonical Inria SH2RGB)
    //   LEGACY_BIAS: colour = 1.5 * sigmoid(sh_dc) - 0.25
    // so the inverse that restores the source coefficients is f_dc = sh_dc / SH_C0
    // for both tags, and a canonical viewer renders the export exactly as GodotGS
    // renders a LINEAR_RGB payload. For LEGACY_BIAS splats that is NOT what this
    // engine displays today; converting through the sigmoid would instead corrupt
    // every untagged PLY round-trip, so the export keeps the source coefficients
    // and says so loudly rather than changing them without telling the caller.
    uint32_t legacy_bias_splats = 0;
    for (uint32_t i = 0; i < snapshot.gaussians.size(); i++) {
        if (gaussian_get_dc_encoding(snapshot.gaussians[i].render_meta) == GAUSSIAN_DC_ENCODING_LEGACY_BIAS) {
            legacy_bias_splats++;
        }
    }
    if (legacy_bias_splats > 0) {
        GS_LOG_WARN_DEFAULT(vformat(
                "[GaussianData] save_to_file %s: %d of %d splats carry the legacy_bias DC tag (or no tag). f_dc is written as sh_dc / SH_C0, "
                "which restores the source PLY coefficients; GodotGS displays legacy_bias DC through 1.5*sigmoid(x)-0.25, so the "
                "exported colours will look different in canonical 3DGS viewers than they do in this engine.",
                p_path, legacy_bias_splats, int64_t(snapshot.gaussians.size())));
    }

    // Keep FileAccess's binary encoding, but only in a bounded memory block.
    // The destination is replaced only after every block, sync and close succeeded.
    // Resolve the destination before deriving its sibling, since a UID with
    // a temporary suffix no longer identifies the resource.
    String target = p_path.replace_char('\\', '/');
    if (target.begins_with("uid://")) {
        ResourceUID *uids = ResourceUID::get_singleton();
        if (!uids || !uids->has_id(uids->text_to_id(target))) {
            GS_LOG_WARN_DEFAULT("Cannot export PLY to an unknown UID: " + target);
            return ERR_FILE_BAD_PATH;
        }
        target = ResourceUID::ensure_path(target).replace_char('\\', '/');
    }
    if (target.is_empty() || target.begins_with("pipe://")) {
        return ERR_FILE_BAD_PATH;
    }
    GSAtomicFileTransaction output;
    const Error opened = output.begin(target, GSAtomicFileTransaction::TargetPolicy::WRITABLE_REGULAR);
    if (opened != OK) {
        GS_LOG_WARN_DEFAULT(output.get_error_message());
        return opened;
    }
    Vector<uint8_t> block;
    if (block.resize(64 * 1024) != OK) {
        return ERR_OUT_OF_MEMORY;
    }
    Ref<FileAccessMemory> file;
    file.instantiate();
    if (file->open_custom(block.ptrw(), block.size()) != OK) {
        return ERR_FILE_CANT_WRITE;
    }
    auto append_block = [&]() -> Error {
        // FileAccessMemory saturates at capacity on a short store. Check it
        // before any seek, which would otherwise clear that error.
        if (file->get_error() != OK) {
            GS_LOG_WARN_DEFAULT("PLY export exceeded its encoding buffer.");
            return ERR_FILE_CANT_WRITE;
        }
        if (output.append(block.ptr(), file->get_position()) != OK) {
            GS_LOG_WARN_DEFAULT(output.get_error_message());
            return ERR_FILE_CANT_WRITE;
        }
#ifdef TESTS_ENABLED
        if (TestGSAtomicFileTransaction::interrupt_ply_write) {
            TestGSAtomicFileTransaction::interrupt_ply_write = false;
            return ERR_FILE_CANT_WRITE;
        }
#endif
        file->seek(0);
        return OK;
    };

    const int count = snapshot.gaussians.size();

    // Write PLY header
    file->store_string("ply\n");
    file->store_string("format binary_little_endian 1.0\n");
    if (snapshot.is_2d_mode) {
        // #1185: the loader sets 2D mode only from this declaration, never from
        // the presence of the normal columns below.
        file->store_string("comment gs_2d_mode\n");
    }
    file->store_string(vformat("element vertex %d\n", count));

    // Position properties
    file->store_string("property float x\n");
    file->store_string("property float y\n");
    file->store_string("property float z\n");

    // Normal properties for 2D mode
    if (snapshot.is_2d_mode) {
        file->store_string("property float nx\n");
        file->store_string("property float ny\n");
        file->store_string("property float nz\n");
    }

    // Color properties (SH DC coefficients)
    file->store_string("property float f_dc_0\n");
    file->store_string("property float f_dc_1\n");
    file->store_string("property float f_dc_2\n");

    // View-dependent SH (bands 1-3, or 1-4), channel-major. See the f_rest layout note.
    if (write_sh_rest) {
        for (uint32_t i = 0; i < rest_components; i++) {
            file->store_string(vformat("property float f_rest_%d\n", i));
        }
    }

    // Scale properties (log scale)
    file->store_string("property float scale_0\n");
    file->store_string("property float scale_1\n");
    file->store_string("property float scale_2\n");

    // Rotation properties (quaternion)
    file->store_string("property float rot_0\n");
    file->store_string("property float rot_1\n");
    file->store_string("property float rot_2\n");
    file->store_string("property float rot_3\n");

    // Opacity (logit)
    file->store_string("property float opacity\n");

    // Painterly fields are GodotGS-only and opt-in: the default export is the
    // canonical Inria layout that third-party 3DGS viewers expect (#1170).
    if (p_include_painterly_fields) {
        file->store_string("property ushort palette_id\n");
        file->store_string("property ushort brush_override_id\n");
        file->store_string("property float brush_axis_u\n");
        file->store_string("property float brush_axis_v\n");
        file->store_string("property float stroke_age\n");
    }

    file->store_string("end_header\n");

    uint32_t invalid_scale_components = 0;
    uint32_t invalid_opacity_values = 0;

    // Write binary data
    for (int i = 0; i < count; i++) {
        const Gaussian &g = snapshot.gaussians[i];

        // Position
        file->store_float(g.position.x);
        file->store_float(g.position.y);
        file->store_float(g.position.z);

        // Normal (2D mode)
        if (snapshot.is_2d_mode) {
            file->store_float(g.normal.x);
            file->store_float(g.normal.y);
            file->store_float(g.normal.z);
        }

        // DC: f_dc = sh_dc / SH_C0 for both DC tags (see the encoding note above).
        file->store_float(g.sh_dc.r * SAVE_TO_FILE_SH_C0_INV);
        file->store_float(g.sh_dc.g * SAVE_TO_FILE_SH_C0_INV);
        file->store_float(g.sh_dc.b * SAVE_TO_FILE_SH_C0_INV);

        if (write_sh_rest) {
            float sh_rest[SAVE_TO_FILE_SH_REST_MAX_COMPONENTS];
            _build_sh_rest_row(snapshot, uint32_t(i), rest_terms, sh_rest);
            for (uint32_t j = 0; j < rest_components; j++) {
                file->store_float(sh_rest[j]);
            }
        }

        // Scale (convert to log scale)
        const float scale_x = _sanitize_scale_for_serialization(g.scale.x, invalid_scale_components);
        const float scale_y = _sanitize_scale_for_serialization(g.scale.y, invalid_scale_components);
        const float scale_z = _sanitize_scale_for_serialization(g.scale.z, invalid_scale_components);
        file->store_float(log(scale_x));
        file->store_float(log(scale_y));
        file->store_float(log(scale_z));

        // Rotation (quaternion)
        file->store_float(g.rotation.w);
        file->store_float(g.rotation.x);
        file->store_float(g.rotation.y);
        file->store_float(g.rotation.z);

        // Opacity (convert to logit)
        const float clamped_opacity = _sanitize_opacity_for_serialization(g.opacity, invalid_opacity_values);
        file->store_float(log(clamped_opacity / (1.0f - clamped_opacity)));

        // Painterly properties (opt-in, see header)
        if (p_include_painterly_fields) {
            uint16_t palette = gaussian_get_palette_id(g.painterly_meta);
            uint8_t palette_bytes[2] = { (uint8_t)(palette & 0xFF), (uint8_t)((palette >> 8) & 0xFF) };
            file->store_buffer(palette_bytes, 2);
            uint16_t brush_override_id = gaussian_get_brush_override_id(g.painterly_meta);
            uint8_t brush_override_bytes[2] = { (uint8_t)(brush_override_id & 0xFF), (uint8_t)((brush_override_id >> 8) & 0xFF) };
            file->store_buffer(brush_override_bytes, 2);
            file->store_float(g.brush_axes.x);
            file->store_float(g.brush_axes.y);
            file->store_float(g.stroke_age);
        }

        // Leave room for the next complete row (at most 372 bytes, including
        // normals, degree-4 SH and painterly fields).
        if (file->get_length() - file->get_position() < 1024) {
            if (append_block() != OK) {
                return ERR_FILE_CANT_WRITE;
            }
        }
    }

    if (invalid_scale_components > 0 || invalid_opacity_values > 0) {
        GS_LOG_WARN_DEFAULT(vformat(
                "[GaussianData] save_to_file sanitized invalid source data for %s (scale_components=%d, opacities=%d)",
                p_path, invalid_scale_components, invalid_opacity_values));
    }

    if (append_block() != OK) {
        return ERR_FILE_CANT_WRITE;
    }
    if (output.commit() != OK) {
        GS_LOG_WARN_DEFAULT(output.get_error_message());
        return ERR_FILE_CANT_WRITE;
    }

    GS_LOG_INFO_DEFAULT(vformat("[GaussianData] Saved %d splats to: %s (sh_rest=%s, first_order=%d, high_order=%d, painterly=%s)",
            count, p_path, write_sh_rest ? "yes" : "no", snapshot.sh_first_order_count, snapshot.sh_high_order_count,
            p_include_painterly_fields ? "yes" : "no"));
    return OK;
}
