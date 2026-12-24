#pragma once

#include "test_macros.h"

#ifdef TOOLS_ENABLED

#include "../io/resource_importer_ply.h"
#include "../io/resource_importer_spz.h"
#include "../io/resource_importer_gsplatworld.h"
#include "../io/gaussian_splat_world_io.h"
#include "../io/ply_loader.h"
#include "../io/spz_loader.h"
#include "../editor/gaussian_import_dialog.h"
#include "../editor/gaussian_editor_plugin.h"
#include "../editor/gaussian_import_settings_dialog.h"
#include "../editor/gaussian_resource_preview_generator.h"
#include "../editor/gaussian_thumbnail_generator.h"
#include "../core/gaussian_splat_asset.h"
#include "../core/gaussian_splat_world.h"
#include "../renderer/gaussian_gpu_layout.h"
#include "../nodes/gaussian_splat_node_3d.h"

#include "core/io/compression.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_saver.h"
#include "core/io/resource_uid.h"
#include "core/config/project_settings.h"
#include "core/templates/hash_map.h"
#include "core/math/math_funcs.h"
#include "core/object/message_queue.h"
#include "core/os/os.h"
#include "core/os/semaphore.h"
#include "core/os/thread.h"
#include "editor/editor_node.h"
#include "editor/inspector/editor_inspector.h"
#include "core/string/ustring.h"
#include "scene/main/node.h"

#include <cstring>

#include "gs_test_setting_guard.h"

namespace {

String _load_text_fixture_or_empty(const String &p_path) {
    Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::READ);
    if (file.is_null()) {
        return String();
    }
    return file->get_as_text();
}

Error _write_missing_opacity_ascii_ply(const String &p_path) {
    static const char *k_missing_opacity_ascii_ply = R"(ply
format ascii 1.0
element vertex 1
property float x
property float y
property float z
property float scale_0
property float scale_1
property float scale_2
property float rot_0
property float rot_1
property float rot_2
property float rot_3
property float f_dc_0
property float f_dc_1
property float f_dc_2
end_header
0 0 0 0 0 0 1 0 0 0 0.25 0.5 0.75
)";

    Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::WRITE);
    if (file.is_null()) {
        return ERR_CANT_CREATE;
    }

    file->store_string(k_missing_opacity_ascii_ply);
    file.unref();
    return OK;
}

Error _write_minimal_ascii_ply(const String &p_path) {
    static const char *k_minimal_ascii_ply = R"(ply
format ascii 1.0
element vertex 1
property float x
property float y
property float z
property float scale_0
property float scale_1
property float scale_2
property float rot_0
property float rot_1
property float rot_2
property float rot_3
property float opacity
property float f_dc_0
property float f_dc_1
property float f_dc_2
end_header
0 0 0 0 0 0 1 0 0 0 0 0.25 0.5 0.75
)";

    Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::WRITE);
    if (file.is_null()) {
        return ERR_CANT_CREATE;
    }

    file->store_string(k_minimal_ascii_ply);
    file.unref();
    return OK;
}

// Binary little-endian PLY with TWO splats: splat 0 is well-formed, splat 1
// carries a NaN in position.x. Binary encoding is mandatory here — the ASCII
// loader rejects non-numeric tokens via `is_valid_float()` before validation
// ever runs, so a textual "nan" could never reach the importer's finiteness
// gate. This fixture reproduces #518: the pre-fix importer samples only splat 0
// (clean) and therefore accepts the whole file. Values for splat 0 mirror the
// known-good `_write_minimal_ascii_ply` row so it passes the splat-0 heuristics.
Error _write_binary_ply_with_nan_past_index_0(const String &p_path) {
    static const char *k_header =
            "ply\n"
            "format binary_little_endian 1.0\n"
            "element vertex 2\n"
            "property float x\n"
            "property float y\n"
            "property float z\n"
            "property float scale_0\n"
            "property float scale_1\n"
            "property float scale_2\n"
            "property float rot_0\n"
            "property float rot_1\n"
            "property float rot_2\n"
            "property float rot_3\n"
            "property float opacity\n"
            "property float f_dc_0\n"
            "property float f_dc_1\n"
            "property float f_dc_2\n"
            "end_header\n";

    Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::WRITE);
    if (file.is_null()) {
        return ERR_CANT_CREATE;
    }

    file->store_string(k_header);

    // Append a float as 4 explicit little-endian bytes, independent of host
    // endianness (CI is x86, but keep the fixture unambiguous regardless).
    auto append_float_le = [](PackedByteArray &r_bytes, float p_value) {
        uint32_t bits = 0;
        memcpy(&bits, &p_value, sizeof(bits));
        r_bytes.push_back(uint8_t(bits & 0xFFu));
        r_bytes.push_back(uint8_t((bits >> 8) & 0xFFu));
        r_bytes.push_back(uint8_t((bits >> 16) & 0xFFu));
        r_bytes.push_back(uint8_t((bits >> 24) & 0xFFu));
    };

    // Quiet NaN bit pattern (0x7FC00000) built explicitly so the fixture does
    // not depend on the platform `NAN` macro.
    float nan_value = 0.0f;
    const uint32_t nan_bits = 0x7FC00000u;
    memcpy(&nan_value, &nan_bits, sizeof(nan_value));

    // 14 floats per vertex, in the exact order the header declares them.
    const float valid_row[14] = {
        0.0f, 0.0f, 0.0f,          // x, y, z
        0.0f, 0.0f, 0.0f,          // scale_0..2 (loader applies exp -> 1.0)
        1.0f, 0.0f, 0.0f, 0.0f,    // rot_0..3 (normalizes to identity)
        0.0f,                      // opacity (loader applies sigmoid -> 0.5)
        0.25f, 0.5f, 0.75f         // f_dc_0..2
    };

    PackedByteArray payload;
    // Splat 0: fully valid — the pre-fix validator only ever inspects this one.
    for (int i = 0; i < 14; i++) {
        append_float_le(payload, valid_row[i]);
    }
    // Splat 1: identical except a NaN at position.x (corruption past index 0).
    for (int i = 0; i < 14; i++) {
        append_float_le(payload, i == 0 ? nan_value : valid_row[i]);
    }

    file->store_buffer(payload.ptr(), payload.size());
    file.unref();
    return OK;
}

// PLY fixture with one splat that carries DC plus full Inria SH3 layout
// (45 f_rest_* properties). The PLY loader (PLYLoader::assemble_sh_coefficients)
// treats f_rest_* as channel-major with the stride the f_rest count implies
// (45 / 3 = 15 here; #1546), then
// repacks into coefficient-major RGB triplets. Only band 1 (terms 0/1/2) is
// populated with non-zero values; bands 2-3 are zero but declared so the
// `present` map flags them and the loader infers high_order_count = 12.
//
// Channel layout in this fixture (45 floats):
//   R band-1 (terms 0,1,2):  f_rest_0..2  = 0.10 0.20 0.30
//   R band-2..3:             f_rest_3..14 = 0
//   G band-1:                f_rest_15..17 = 0.40 0.50 0.60
//   G band-2..3:             f_rest_18..29 = 0
//   B band-1:                f_rest_30..32 = 0.70 0.80 0.90
//   B band-2..3:             f_rest_33..44 = 0
// After loader repack:
//   g.sh_1[0] = (0.10, 0.40, 0.70)
//   g.sh_1[1] = (0.20, 0.50, 0.80)
//   g.sh_1[2] = (0.30, 0.60, 0.90)
Error _write_ascii_ply_with_first_order_sh(const String &p_path) {
    Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::WRITE);
    if (file.is_null()) {
        return ERR_CANT_CREATE;
    }

    String header;
    header += "ply\n";
    header += "format ascii 1.0\n";
    header += "element vertex 1\n";
    header += "property float x\n";
    header += "property float y\n";
    header += "property float z\n";
    header += "property float scale_0\n";
    header += "property float scale_1\n";
    header += "property float scale_2\n";
    header += "property float rot_0\n";
    header += "property float rot_1\n";
    header += "property float rot_2\n";
    header += "property float rot_3\n";
    header += "property float opacity\n";
    header += "property float f_dc_0\n";
    header += "property float f_dc_1\n";
    header += "property float f_dc_2\n";
    for (int i = 0; i < 45; i++) {
        header += vformat("property float f_rest_%d\n", i);
    }
    header += "end_header\n";

    String row = "0 0 0 0 0 0 1 0 0 0 0 0.25 0.5 0.75";
    for (int i = 0; i < 45; i++) {
        float value = 0.0f;
        // R channel band-1 lives at f_rest_0..2.
        if (i == 0) value = 0.10f;
        else if (i == 1) value = 0.20f;
        else if (i == 2) value = 0.30f;
        // G channel band-1 lives at f_rest_15..17.
        else if (i == 15) value = 0.40f;
        else if (i == 16) value = 0.50f;
        else if (i == 17) value = 0.60f;
        // B channel band-1 lives at f_rest_30..32.
        else if (i == 30) value = 0.70f;
        else if (i == 31) value = 0.80f;
        else if (i == 32) value = 0.90f;
        row += " " + String::num(value, 2);
    }
    row += "\n";

    file->store_string(header);
    file->store_string(row);
    file.unref();
    return OK;
}

Error _write_invalid_gsplatworld(const String &p_path) {
    Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::WRITE);
    if (file.is_null()) {
        return ERR_CANT_CREATE;
    }

    // Header-sized payload with invalid magic/version to verify import-time validation.
    PackedByteArray bytes;
    bytes.resize(104);
    bytes.fill(0);
    file->store_buffer(bytes.ptr(), bytes.size());
    file.unref();
    return OK;
}

Error _write_truncated_copy(const String &p_source_path, const String &p_dest_path, uint64_t p_trim_bytes) {
    Error read_err = OK;
    Ref<FileAccess> src = FileAccess::open(p_source_path, FileAccess::READ, &read_err);
    if (src.is_null()) {
        return read_err != OK ? read_err : ERR_CANT_OPEN;
    }

    const uint64_t src_size = src->get_length();
    if (src_size <= p_trim_bytes) {
        return ERR_FILE_CORRUPT;
    }

    const uint64_t out_size = src_size - p_trim_bytes;
    PackedByteArray out_data;
    out_data.resize(out_size);
    const uint64_t read = src->get_buffer(out_data.ptrw(), out_size);
    if (read != out_size) {
        return ERR_FILE_CORRUPT;
    }

    Error write_err = OK;
    Ref<FileAccess> dst = FileAccess::open(p_dest_path, FileAccess::WRITE, &write_err);
    if (dst.is_null()) {
        return write_err != OK ? write_err : ERR_CANT_CREATE;
    }

    if (!dst->store_buffer(out_data.ptr(), out_data.size())) {
        const Error dst_err = dst->get_error();
        return dst_err != OK ? dst_err : ERR_FILE_CANT_WRITE;
    }

    return OK;
}

Error _corrupt_gsplatworld_for_decode_failure(const String &p_path) {
    Error open_err = OK;
    Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::READ_WRITE, &open_err);
    if (file.is_null()) {
        return open_err != OK ? open_err : ERR_CANT_OPEN;
    }

    if (file->get_length() < 104) {
        return ERR_FILE_CORRUPT;
    }

    constexpr uint64_t flags_offset = 8u;
    constexpr uint64_t gaussian_offset_field = 56u;
    constexpr uint32_t compressed_flag = 1u << 4u;

    file->seek(flags_offset);
    uint32_t flags = file->get_32();
    flags |= compressed_flag;
    file->seek(flags_offset);
    file->store_32(flags);

    file->seek(gaussian_offset_field);
    const uint64_t gaussian_offset = file->get_64();
    if (gaussian_offset + 9u > file->get_length()) {
        return ERR_FILE_CORRUPT;
    }

    file->seek(gaussian_offset);
    file->store_64(1u); // compressed size (invalid for expected payload)
    file->store_8(0u); // compressed payload byte

    const Error write_err = file->get_error();
    return write_err != OK ? write_err : OK;
}

void _remove_user_file(const String &p_user_path) {
    Ref<DirAccess> dir = DirAccess::create(DirAccess::ACCESS_USERDATA);
    if (dir.is_null()) {
        return;
    }

    dir->remove(p_user_path.get_file());
}

Error _write_import_sidecar(const String &p_source_path, const Dictionary &p_options) {
    Ref<ConfigFile> config;
    config.instantiate();

    Array keys = p_options.keys();
    for (int i = 0; i < keys.size(); i++) {
        const StringName key = keys[i];
        config->set_value("params", String(key), p_options[keys[i]]);
    }

    return config->save(p_source_path + ".import");
}

Ref<GaussianSplatAsset> _make_editor_test_asset(const String &p_source_path, int p_splat_count, const Dictionary &p_options,
        uint32_t p_compression_flags = GaussianSplatAsset::COMPRESSION_NONE, int64_t p_memory_estimate_bytes = 0) {
    Ref<GaussianSplatAsset> asset;
    asset.instantiate();
    asset->set_source_path(p_source_path);
    asset->set_splat_count(MAX(p_splat_count, 0));

    PackedFloat32Array positions;
    positions.resize(MAX(p_splat_count, 0) * 3);
    for (int i = 0; i < p_splat_count; i++) {
        positions.set(i * 3 + 0, float(i));
        positions.set(i * 3 + 1, float(i) * 0.5f);
        positions.set(i * 3 + 2, 0.0f);
    }
    asset->set_positions(positions);
    asset->set_compression_flags(p_compression_flags);

    Dictionary metadata;
    metadata[StringName("options")] = p_options;
    metadata[StringName("source_path")] = p_source_path;
    if (p_memory_estimate_bytes > 0) {
        metadata[StringName("memory_estimate_bytes")] = p_memory_estimate_bytes;
    }
    asset->set_import_metadata(metadata);
    return asset;
}

class TestGaussianImportSettingsDialog : public GaussianImportSettingsDialog {
public:
    Dictionary current_import_options;
    Ref<GaussianSplatAsset> current_asset;
    int reimport_request_count = 0;
    String last_importer_name;
    HashMap<StringName, Variant> last_reimport_params;

protected:
    Dictionary _load_import_options_for_path(const String &p_path) const override {
        (void)p_path;
        return current_import_options;
    }

    Ref<GaussianSplatAsset> _load_asset_for_path(const String &p_path, bool p_force_reload) const override {
        (void)p_path;
        (void)p_force_reload;
        return current_asset;
    }

    Error _perform_reimport_request(const String &p_source_path, const String &p_importer_name,
            const HashMap<StringName, Variant> &p_params) override {
        (void)p_source_path;
        reimport_request_count += 1;
        last_importer_name = p_importer_name;
        last_reimport_params = p_params;
        return OK;
    }

    // The real EditorInspector cannot be filled without an EditorNode (see the
    // base declaration), so record what the dialog hands it instead.
    void _show_settings_in_inspector(Object *p_settings) override {
        inspector_show_count += 1;
        inspector_settings = p_settings;
    }

public:
    int inspector_show_count = 0;
    Object *inspector_settings = nullptr;
};

// True when p_object lists p_name as an inspector-visible property, which is
// what EditorInspector::update_tree() builds an EditorProperty for.
bool _settings_expose_editor_property(Object *p_object, const StringName &p_name) {
    if (!p_object) {
        return false;
    }
    List<PropertyInfo> plist;
    p_object->get_property_list(&plist, true);
    for (const PropertyInfo &info : plist) {
        if (info.name == p_name) {
            return (info.usage & PROPERTY_USAGE_EDITOR) != 0;
        }
    }
    return false;
}

PackedByteArray _make_spz_header(uint32_t p_version, uint32_t p_num_points, uint8_t p_sh_degree, uint8_t p_fractional_bits, uint8_t p_flags = 0, uint8_t p_reserved = 0) {
    PackedByteArray header;
    header.resize(sizeof(SPZLoader::SPZHeader));
    uint8_t *w = header.ptrw();

    auto write_u32 = [&](int p_offset, uint32_t p_value) {
        w[p_offset + 0] = uint8_t(p_value & 0xFF);
        w[p_offset + 1] = uint8_t((p_value >> 8) & 0xFF);
        w[p_offset + 2] = uint8_t((p_value >> 16) & 0xFF);
        w[p_offset + 3] = uint8_t((p_value >> 24) & 0xFF);
    };

    write_u32(0, SPZLoader::SPZ_MAGIC);
    write_u32(4, p_version);
    write_u32(8, p_num_points);
    w[12] = p_sh_degree;
    w[13] = p_fractional_bits;
    w[14] = p_flags;
    w[15] = p_reserved;

    return header;
}

PackedByteArray _gzip_compress(const PackedByteArray &p_input) {
    const int64_t max_size = Compression::get_max_compressed_buffer_size(p_input.size(), Compression::MODE_GZIP);
    PackedByteArray out;
    out.resize(max_size);
    const int64_t compressed_size = Compression::compress(out.ptrw(), p_input.ptr(), p_input.size(), Compression::MODE_GZIP);
    if (compressed_size <= 0) {
        out.clear();
        return out;
    }
    out.resize(compressed_size);
    return out;
}

PackedByteArray _make_spz_v2_single_point_payload(uint8_t p_alpha, uint8_t p_r, uint8_t p_g, uint8_t p_b) {
    PackedByteArray payload;
    payload.resize(19);
    payload.fill(0);

    uint8_t *w = payload.ptrw();
    // Positions are zeroed (9 bytes).
    w[9] = p_alpha;
    w[10] = p_r;
    w[11] = p_g;
    w[12] = p_b;
    // log_scale = encoded / 16 - 10, so 160 decodes to exp(0) = 1.0
    w[13] = 160;
    w[14] = 160;
    w[15] = 160;
    // Rotation (v2): byte 128 is a zero component under the reference
    // (byte - 127.5) / 127.5 decode, so 128/128/128 is the identity (#1154).
    w[16] = 128;
    w[17] = 128;
    w[18] = 128;
    return payload;
}

Error _write_binary_file(const String &p_path, const PackedByteArray &p_bytes) {
    Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::WRITE);
    if (file.is_null()) {
        return ERR_CANT_CREATE;
    }
    file->store_buffer(p_bytes);
    file.unref();
    return OK;
}

Error _write_text_file(const String &p_path, const String &p_text) {
    Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::WRITE);
    if (file.is_null()) {
        return ERR_CANT_CREATE;
    }

    file->store_string(p_text);
    file.unref();
    return OK;
}

Ref<Image> _make_thumbnail_test_image() {
    Ref<Image> image = Image::create_empty(2, 2, false, Image::FORMAT_RGBA8);
    image->fill(Color(0.0f, 0.0f, 0.0f, 0.0f));
    image->set_pixel(0, 0, Color(0.9f, 0.2f, 0.1f, 1.0f));
    image->set_pixel(1, 0, Color(0.1f, 0.8f, 0.3f, 1.0f));
    image->set_pixel(0, 1, Color(0.2f, 0.4f, 0.9f, 1.0f));
    image->set_pixel(1, 1, Color(1.0f, 0.9f, 0.2f, 1.0f));
    return image;
}

bool _color_approx_eq(const Color &p_a, const Color &p_b, float p_epsilon = 0.01f) {
    return Math::abs(p_a.r - p_b.r) <= p_epsilon &&
            Math::abs(p_a.g - p_b.g) <= p_epsilon &&
            Math::abs(p_a.b - p_b.b) <= p_epsilon &&
            Math::abs(p_a.a - p_b.a) <= p_epsilon;
}

// #814: GaussianThumbnailGenerator keeps a disk cache, by default under
// res://.godot/cache/gaussian_thumbnails. Under doctest res:// is the working directory, i.e. the
// repository tree, so the generator cases wrote PNGs into the tree, and every run after the first
// read the previous run's PNGs: the cache case then counted disk hits instead of misses and failed
// (0 >= 2) on every run but the first in a tree. This scope points the generator at a per-case
// directory under user://, empties it on entry and on exit, and so makes each run start cold and
// leave nothing behind.
int _count_png_files(const String &p_dir) {
    Ref<DirAccess> dir = DirAccess::open(p_dir);
    if (dir.is_null()) {
        return 0;
    }
    int count = 0;
    dir->list_dir_begin();
    for (String name = dir->get_next(); !name.is_empty(); name = dir->get_next()) {
        if (!dir->current_is_dir() && name.ends_with(".png")) {
            count++;
        }
    }
    dir->list_dir_end();
    return count;
}

class ScopedIsolatedThumbnailDiskCache {
    Ref<GaussianThumbnailGenerator> generator;

public:
    String dir;

    ScopedIsolatedThumbnailDiskCache(const Ref<GaussianThumbnailGenerator> &p_generator, const String &p_case_tag) :
            generator(p_generator),
            dir("user://gs_test_thumbnail_disk_cache/" + p_case_tag) {
        if (generator.is_valid()) {
            generator->test_set_disk_cache_dir(dir);
            generator->clear_disk_cache();
        }
    }
    ~ScopedIsolatedThumbnailDiskCache() {
        if (generator.is_valid()) {
            generator->clear_disk_cache();
        }
    }
};

Ref<GaussianSplatAsset> _make_thumbnail_fixture_asset(int p_splat_count = 6) {
    Ref<GaussianSplatAsset> asset;
    asset.instantiate();
    asset->set_splat_count(p_splat_count);
    asset->set_asset_type(GaussianSplatAsset::ASSET_TYPE_STATIC);
    asset->set_source_path("res://thumbnail_fixture.ply");

    PackedFloat32Array positions;
    positions.resize(p_splat_count * 3);
    {
        float *positions_w = positions.ptrw();
        for (int i = 0; i < p_splat_count; i++) {
            positions_w[i * 3 + 0] = i * 0.5f;
            positions_w[i * 3 + 1] = Math::sin(float(i));
            positions_w[i * 3 + 2] = Math::cos(float(i));
        }
    }

    PackedColorArray colors;
    colors.resize(p_splat_count);
    {
        Color *colors_w = colors.ptrw();
        for (int i = 0; i < p_splat_count; i++) {
            colors_w[i] = Color(0.2f * i, 0.3f, 0.5f, 0.8f);
        }
    }

    PackedFloat32Array scales;
    scales.resize(p_splat_count * 3);
    {
        float *scales_w = scales.ptrw();
        for (int i = 0; i < p_splat_count; i++) {
            scales_w[i * 3 + 0] = 0.5f;
            scales_w[i * 3 + 1] = 0.75f;
            scales_w[i * 3 + 2] = 1.0f;
        }
    }

    PackedFloat32Array rotations;
    rotations.resize(p_splat_count * 4);
    {
        float *rotations_w = rotations.ptrw();
        for (int i = 0; i < p_splat_count; i++) {
            rotations_w[i * 4 + 0] = 1.0f;
            rotations_w[i * 4 + 1] = 0.0f;
            rotations_w[i * 4 + 2] = 0.0f;
            rotations_w[i * 4 + 3] = 0.0f;
        }
    }

    asset->set_positions(positions);
    asset->set_colors(colors);
    asset->set_scales(scales);
    asset->set_rotations(rotations);
    return asset;
}

struct _PreviewGeneratorThreadContext {
    Ref<GaussianSplatAsset> asset;
    // Optional: a pre-configured generator (e.g. with a test-shrunk
    // test_set_wait_timeout_usec(), or pre-aborted). If left null, the
    // worker instantiates a fresh default-timeout generator, matching the
    // original (pre-#592-regression-test) behavior.
    Ref<GaussianSplatAssetPreviewGenerator> generator;
    Ref<Texture2D> texture;
    Dictionary metadata;
    Semaphore done;
    bool ran_on_worker = false;
};

static void _preview_generator_thread(void *p_userdata) {
    _PreviewGeneratorThreadContext *ctx = static_cast<_PreviewGeneratorThreadContext *>(p_userdata);
    ctx->ran_on_worker = !Thread::is_main_thread();

    Ref<GaussianSplatAssetPreviewGenerator> generator = ctx->generator;
    if (generator.is_null()) {
        generator.instantiate();
    }
    ctx->texture = generator->generate(ctx->asset, Size2(96, 96), ctx->metadata);
    ctx->done.post();
}

} // namespace

TEST_CASE("[GaussianSplatting][Importer] PLY importer produces metadata and preview images") {
    const String source_path = "user://test_fixture_metadata_thumb.ply";
    {
        Error ply_err = _write_minimal_ascii_ply(source_path);
        REQUIRE_MESSAGE(ply_err == OK, "Failed to create synthetic PLY fixture.");
    }

    Ref<ResourceImporterPLY> importer;
    importer.instantiate();

    const String save_base_path = "user://gaussian_import_test";

    HashMap<StringName, Variant> options;
    options.insert(StringName("general/asset_type"), 0);
    options.insert(StringName("quality/preset"), String("desktop"));
    options.insert(StringName("compression/quantize_positions"), true);
    options.insert(StringName("compression/quantize_colors"), false);
    options.insert(StringName("compression/quantize_scales"), true);
    options.insert(StringName("compression/quantize_rotations"), false);
    options.insert(StringName("compression/pack_opacity"), true); // force customization
    options.insert(StringName("preview/generate_thumbnail"), true);
    options.insert(StringName("preview/thumbnail_style"),
            int(GaussianThumbnailGenerator::THUMBNAIL_STYLE_HEATMAP));
    options.insert(StringName("preview/thumbnail_size"), 128);
    options.insert(StringName("metadata/include_memory_estimate"), true);

    Variant metadata_variant;
    Error import_err = importer->import(ResourceUID::INVALID_ID, source_path, save_base_path, options, nullptr, nullptr,
            &metadata_variant);
    CHECK_MESSAGE(import_err == OK, "ResourceImporterPLY should successfully import the test PLY file.");
    if (import_err != OK) {
        return;
    }

    Ref<GaussianSplatAsset> asset = ResourceLoader::load(save_base_path + String(".res"));
    CHECK_MESSAGE(asset.is_valid(), "Imported GaussianSplatAsset should be loadable from disk.");
    if (!asset.is_valid()) {
        return;
    }

    CHECK(asset->get_splat_count() > 0);
    CHECK(asset->get_import_quality_preset() == String("desktop"));
    CHECK((asset->get_compression_flags() & GaussianSplatAsset::COMPRESSION_POSITIONS) != 0);
    CHECK_MESSAGE(asset->get_preview_image().is_valid(), "Importer should store a preview image for the Gaussian asset.");
    CHECK(asset->get_source_path() == source_path);

    Dictionary metadata = metadata_variant;
    CHECK(metadata.has(StringName("options")));
    Dictionary option_dict = metadata.get(StringName("options"), Dictionary());
    CHECK(option_dict.has(StringName("compression/pack_opacity")));
    CHECK(bool(option_dict[StringName("compression/pack_opacity")]) == true);
    CHECK(metadata.has(StringName("memory_estimate_mb")));
    CHECK((double)metadata[StringName("memory_estimate_mb")] > 0.0);
    CHECK(metadata.get(StringName("quality_customized"), false));
    CHECK(String(metadata.get(StringName("thumbnail_style_name"), String())) ==
            GaussianThumbnailGenerator::style_to_display_name(GaussianThumbnailGenerator::THUMBNAIL_STYLE_HEATMAP));

    _remove_user_file(source_path);
}

TEST_CASE("[GaussianSplatting][Importer] Reimport updates quality options") {
    const String source_path = "user://test_fixture_reimport.ply";
    {
        Error ply_err = _write_minimal_ascii_ply(source_path);
        REQUIRE_MESSAGE(ply_err == OK, "Failed to create synthetic PLY fixture.");
    }

    Ref<ResourceImporterPLY> importer;
    importer.instantiate();

    const String save_base_path = "user://gaussian_reimport_test";

    HashMap<StringName, Variant> options;
    options.insert(StringName("general/asset_type"), 0);
    options.insert(StringName("quality/preset"), String("high"));
    options.insert(StringName("preview/generate_thumbnail"), true);
    options.insert(StringName("metadata/include_statistics"), true);

    Variant metadata_variant;
    Error first_err = importer->import(ResourceUID::INVALID_ID, source_path, save_base_path, options, nullptr, nullptr,
            &metadata_variant);
    CHECK(first_err == OK);
    if (first_err != OK) {
        return;
    }

    // Reimport with modified preset and disabled thumbnail generation.
    options.insert(StringName("quality/preset"), String("mobile"));
    options.insert(StringName("preview/generate_thumbnail"), false);
    options.insert(StringName("metadata/include_memory_estimate"), false);

    Variant second_metadata_variant;
    Error second_err = importer->import(ResourceUID::INVALID_ID, source_path, save_base_path, options, nullptr, nullptr,
            &second_metadata_variant);
    CHECK(second_err == OK);
    if (second_err != OK) {
        return;
    }

    Ref<GaussianSplatAsset> asset = ResourceLoader::load(save_base_path + String(".res"));
    CHECK(asset.is_valid());
    if (!asset.is_valid()) {
        return;
    }

    CHECK(asset->get_import_quality_preset() == String("mobile"));
    CHECK(!asset->get_preview_image().is_valid());

    Dictionary metadata = second_metadata_variant;
    CHECK(String(metadata.get(StringName("quality_preset"), String())) == String("mobile"));
    CHECK(!metadata.get(StringName("thumbnail_generated"), true));
    Dictionary option_dict = metadata.get(StringName("options"), Dictionary());
    CHECK(String(option_dict.get(StringName("quality/preset"), String())) == String("mobile"));

    _remove_user_file(source_path);
}

TEST_CASE("[GaussianSplatting][Importer] Ultra quality preset preserves full PLY splat count") {
    const String source_path = "user://test_fixture_ultra_count.ply";
    {
        Error ply_err = _write_minimal_ascii_ply(source_path);
        REQUIRE_MESSAGE(ply_err == OK, "Failed to create synthetic PLY fixture.");
    }

    Ref<PLYLoader> loader;
    loader.instantiate();
    const Error load_err = loader->load_file(source_path);
    REQUIRE_MESSAGE(load_err == OK, "Fixture PLY must load before testing ultra-quality import.");
    const Ref<::GaussianData> source_data = loader->get_gaussian_data();
    REQUIRE_MESSAGE(source_data.is_valid(), "Fixture PLY should produce GaussianData.");
    const int source_count = source_data->get_count();
    REQUIRE_MESSAGE(source_count > 0, "Fixture PLY should contain at least one splat.");

    Ref<ResourceImporterPLY> importer;
    importer.instantiate();

    const String save_base_path = "user://gaussian_ultra_quality_preserve_count";
    HashMap<StringName, Variant> options;
    options.insert(StringName("quality/preset"), String("ultra"));
    options.insert(StringName("quality/max_splats"), 0);
    options.insert(StringName("quality/density_multiplier"), 1.0);
    options.insert(StringName("preview/generate_thumbnail"), false);

    Variant metadata_variant;
    const Error import_err = importer->import(ResourceUID::INVALID_ID, source_path, save_base_path, options,
            nullptr, nullptr, &metadata_variant);
    CHECK_MESSAGE(import_err == OK, "Ultra preset import should succeed for fixture PLY.");
    if (import_err != OK) {
        return;
    }

    Ref<GaussianSplatAsset> asset = ResourceLoader::load(save_base_path + String(".res"));
    CHECK_MESSAGE(asset.is_valid(), "Ultra preset import should produce a loadable asset.");
    if (asset.is_null()) {
        _remove_user_file(save_base_path + ".res");
        return;
    }

    CHECK_MESSAGE(int(asset->get_splat_count()) == source_count,
            "Ultra preset should preserve all source splats when density is 1 and max_splats is unlimited.");

    const Dictionary metadata = metadata_variant;
    CHECK(int64_t(metadata.get(StringName("original_splat_count"), int64_t(-1))) == source_count);
    CHECK(int64_t(metadata.get(StringName("splat_count"), int64_t(-1))) == source_count);
    CHECK(String(metadata.get(StringName("quality_preset"), String())) == String("ultra"));

    _remove_user_file(source_path);
    _remove_user_file(save_base_path + ".res");
}

TEST_CASE("[GaussianSplatting][Importer] Imported fidelity defaults do not override customized node quality") {
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    REQUIRE_MESSAGE(project_settings != nullptr, "ProjectSettings singleton must exist for customized node regression.");
    ProjectSettingGuard tier_preset_guard(project_settings, "rendering/gaussian_splatting/quality/tier_preset");
    ProjectSettingGuard tier_apply_guard(project_settings, "rendering/gaussian_splatting/quality/tier_apply_streaming_budgets");
    project_settings->set_setting("rendering/gaussian_splatting/quality/tier_preset", "custom");
    project_settings->set_setting("rendering/gaussian_splatting/quality/tier_apply_streaming_budgets", false);

    Ref<ResourceImporterPLY> importer;
    importer.instantiate();

    const String source_path = "user://test_fixture_customized_node.ply";
    {
        Error ply_err = _write_minimal_ascii_ply(source_path);
        REQUIRE_MESSAGE(ply_err == OK, "Failed to create synthetic PLY fixture.");
    }

    const String save_base_path = "user://gaussian_customized_node_runtime";
    HashMap<StringName, Variant> options;
    options.insert(StringName("quality/preset"), String("ultra"));
    options.insert(StringName("quality/max_splats"), 0);
    options.insert(StringName("quality/density_multiplier"), 1.0);
    options.insert(StringName("preview/generate_thumbnail"), false);

    Variant metadata_variant;
    const Error import_err = importer->import(ResourceUID::INVALID_ID, source_path, save_base_path, options,
            nullptr, nullptr, &metadata_variant);
    REQUIRE_MESSAGE(import_err == OK, "Ultra preset import should succeed for customized node regression.");

    Ref<GaussianSplatAsset> asset = ResourceLoader::load(save_base_path + String(".res"));
    REQUIRE_MESSAGE(asset.is_valid(), "Imported asset should be loadable for customized node regression.");

    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
    node->set_quality_preset(GaussianSplatNode3D::QUALITY_PERFORMANCE);

    node->set_splat_asset(asset);

    CHECK(node->get_quality_preset() == GaussianSplatNode3D::QUALITY_PERFORMANCE);
    CHECK(node->get_max_splat_count() == 200000);

    memdelete(node);
    _remove_user_file(source_path);
    _remove_user_file(save_base_path + ".res");
}

TEST_CASE("[GaussianSplatting][Importer][MalformedCorpus] Missing required PLY properties fail consistently across strict paths") {
    const String source_path = "user://gaussian_missing_required_opacity.ply";
    const String save_base_path = "user://gaussian_missing_required_opacity_import";

    Error write_err = _write_missing_opacity_ascii_ply(source_path);
    CHECK_MESSAGE(write_err == OK, "Failed to create malformed PLY test fixture.");
    if (write_err != OK) {
        return;
    }

    Ref<PLYLoader> loader;
    loader.instantiate();
    Error loader_err = loader->load_file(source_path);
    CHECK(loader_err == OK);
    if (loader_err == OK) {
        PackedStringArray missing_required;
        PackedStringArray missing_optional;
        loader->get_property_deficiencies(missing_required, missing_optional);
        CHECK(missing_required.find("opacity") != -1);
    }

    Ref<ResourceImporterPLY> importer;
    importer.instantiate();

    HashMap<StringName, Variant> options;
    options.insert(StringName("validation/validate_required_properties"), true);
    options.insert(StringName("validation/warn_missing_optional"), false);
    options.insert(StringName("preview/generate_thumbnail"), false);

    Variant metadata_variant;
    Error import_err = importer->import(ResourceUID::INVALID_ID, source_path, save_base_path, options, nullptr, nullptr,
            &metadata_variant);
    CHECK_MESSAGE(import_err == ERR_FILE_CORRUPT,
            "ResourceImporterPLY should reject files missing required properties when strict validation is enabled.");

    Ref<GaussianSplatAsset> asset;
    asset.instantiate();
    Error asset_err = asset->load_from_file(source_path);
    CHECK_MESSAGE(asset_err == ERR_FILE_CORRUPT,
            "GaussianSplatAsset::load_from_file should reject the same malformed PLY file.");

    _remove_user_file(source_path);
    _remove_user_file(save_base_path + ".res");
}

// #518 discriminating repro. Corruption lives at splat index 1; splat 0 is
// clean. On unpatched master, validate_ply_properties inspects only
// get_gaussian(0), so import() runs to completion and returns OK — the NaN
// ships. With the full-asset finiteness sweep, import() rejects the file with
// ERR_FILE_CORRUPT. That difference is exactly what this asserts, so the case
// is RED on base (returns OK, != ERR_FILE_CORRUPT) and GREEN with the fix.
TEST_CASE("[GaussianSplatting][Importer][MalformedCorpus] PLY import rejects NaN past splat 0 (#518)") {
    const String source_path = "user://gaussian_nan_past_index0.ply";
    const String save_base_path = "user://gaussian_nan_past_index0_import";

    Error write_err = _write_binary_ply_with_nan_past_index_0(source_path);
    CHECK_MESSAGE(write_err == OK, "Failed to create binary NaN PLY test fixture.");
    if (write_err != OK) {
        return;
    }

    // Establish the discrimination premise: the loader parses BOTH splats, splat
    // 0 is finite (so base validation accepts the file) and splat 1 really does
    // carry the injected NaN (so a full-asset sweep must reject it).
    {
        Ref<PLYLoader> loader;
        loader.instantiate();
        Error loader_err = loader->load_file(source_path);
        CHECK(loader_err == OK);
        Ref<::GaussianData> data = loader->get_gaussian_data();
        if (!data.is_valid()) {
            FAIL("PLY loader must produce GaussianData for the NaN fixture.");
            _remove_user_file(source_path);
            return;
        }
        CHECK(data->get_count() == 2);
        const Gaussian clean = data->get_gaussian(0);
        const Gaussian corrupt = data->get_gaussian(1);
        CHECK_MESSAGE(Math::is_finite(clean.position.x),
                "Splat 0 must be finite so base validation accepts the file.");
        CHECK_MESSAGE(!Math::is_finite(corrupt.position.x),
                "Splat 1 must carry the injected NaN (fixture precondition).");
    }

    Ref<ResourceImporterPLY> importer;
    importer.instantiate();

    HashMap<StringName, Variant> options;
    options.insert(StringName("validation/validate_required_properties"), true);
    options.insert(StringName("validation/warn_missing_optional"), false);
    options.insert(StringName("preview/generate_thumbnail"), false);

    Variant metadata_variant;
    Error import_err = importer->import(ResourceUID::INVALID_ID, source_path, save_base_path, options, nullptr, nullptr,
            &metadata_variant);
    CHECK_MESSAGE(import_err == ERR_FILE_CORRUPT,
            "ResourceImporterPLY must reject a PLY whose only NaN is at index >= 1 (#518). "
            "On unpatched master this returns OK because validation samples only splat 0.");

    _remove_user_file(source_path);
    _remove_user_file(save_base_path + ".res");
}

// #518 RAW-path coverage gap (PR #756 follow-up). The importer-side sweep tested
// above only guards ResourceImporterPLY. The node legacy-path migration, reload,
// and drag-drop workflows reach the renderer through
// GaussianSplatAsset::load_from_file() (gaussian_splat_node_3d.cpp:608/1839/2820)
// -> PLYLoader, bypassing the importer entirely. Before this fix that raw path ran
// NO finiteness sweep, so a NaN behind a clean splat 0 still shipped to the GPU.
//
// Discrimination: on the pre-fix branch load_from_file() has no full-asset sweep,
// so this fixture (splat 0 finite, splat 1 NaN) loads successfully and returns OK
// -- the ERR_FILE_CORRUPT CHECK below fails (RED). With the shared validator wired
// into load_from_file() it returns ERR_FILE_CORRUPT and never populates the asset
// (GREEN). Flip the fixture's splat-1 value from NaN back to finite and the case
// stops discriminating (load succeeds on both branches) -- proving the assert is
// pinned to the corruption, not vacuous.
TEST_CASE("[GaussianSplatting][Importer][MalformedCorpus] RAW load_from_file rejects NaN past splat 0 (#518)") {
    const String source_path = "user://gaussian_nan_past_index0_raw.ply";

    Error write_err = _write_binary_ply_with_nan_past_index_0(source_path);
    CHECK_MESSAGE(write_err == OK, "Failed to create binary NaN PLY test fixture.");
    if (write_err != OK) {
        return;
    }

    // Precondition: the loader parses BOTH splats, splat 0 is finite (so the
    // pre-fix raw path accepts the file) and splat 1 really carries the NaN (so
    // the full-asset sweep must reject it). This makes the fixture, not luck, the
    // reason the case discriminates.
    {
        Ref<PLYLoader> loader;
        loader.instantiate();
        Error loader_err = loader->load_file(source_path);
        CHECK(loader_err == OK);
        Ref<::GaussianData> data = loader->get_gaussian_data();
        if (data.is_null()) {
            FAIL("PLY loader must produce GaussianData for the NaN fixture.");
            _remove_user_file(source_path);
            return;
        }
        CHECK(data->get_count() == 2);
        CHECK_MESSAGE(Math::is_finite(data->get_gaussian(0).position.x),
                "Splat 0 must be finite so the pre-fix raw path would accept the file.");
        CHECK_MESSAGE(!Math::is_finite(data->get_gaussian(1).position.x),
                "Splat 1 must carry the injected NaN (fixture precondition).");
    }

    // The RAW/runtime entry point that node migration, reload, and drag-drop all
    // funnel through before handing the asset to the renderer.
    Ref<GaussianSplatAsset> asset;
    asset.instantiate();
    const Error load_err = asset->load_from_file(source_path);
    CHECK_MESSAGE(load_err == ERR_FILE_CORRUPT,
            "GaussianSplatAsset::load_from_file must reject a PLY whose only NaN is at "
            "index >= 1 (#518). On the pre-fix branch this returns OK because the raw "
            "path ran no finiteness sweep, so the NaN reached the renderer.");

    // Rejection happens before populate_from_gaussian_data(), so nothing is cached
    // or handed to the renderer: the asset stays empty. (This also discriminates --
    // the pre-fix branch would populate splat_count == 2.)
    CHECK_MESSAGE(asset->get_splat_count() == 0,
            "A rejected load must not populate the asset; no splat data reaches the renderer.");

    _remove_user_file(source_path);
}

TEST_CASE("[GaussianSplatting][Importer][MalformedCorpus] GaussianData::load_from_file rejects NaN past splat 0 (#518)") {
    // GaussianData::load_from_file() is the low-level ClassDB-bound raw-load API:
    // scripts/tools load a raw PLY/SPZ into a GaussianData and can hand it to the
    // low-level renderer/streaming path without ever going through
    // GaussianSplatAsset. It must reject a NaN past splat 0 too, matching the
    // asset path and the PLY/SPZ importers (Codex #756).
    const String source_path = "user://gaussian_nan_past_index0_gdata.ply";

    Error write_err = _write_binary_ply_with_nan_past_index_0(source_path);
    CHECK_MESSAGE(write_err == OK, "Failed to create binary NaN PLY test fixture.");
    if (write_err != OK) {
        return;
    }

    Ref<::GaussianData> data;
    data.instantiate();
    const Error load_err = data->load_from_file(source_path);
    CHECK_MESSAGE(load_err == ERR_FILE_CORRUPT,
            "GaussianData::load_from_file must reject a PLY whose only NaN is at index >= 1 (#518). "
            "On the pre-fix branch this returns OK because the raw GaussianData path ran no finiteness sweep.");
    CHECK_MESSAGE(data->get_count() == 0,
            "A rejected raw GaussianData load must not publish the payload; get_count() stays 0.");

    _remove_user_file(source_path);
}

// Direct unit coverage for the shared validator itself: it must report the
// FIRST offending index, treat the empty payload as vacuously finite, and pass
// a fully clean payload.
TEST_CASE("[GaussianSplatting][Importer] all_render_fields_finite sweeps the whole payload (#518)") {
    Ref<::GaussianData> data;
    data.instantiate();
    data->resize(4);

    // resize() default-initializes every splat to finite values.
    int bad_index = 123;
    CHECK(data->all_render_fields_finite(&bad_index));
    CHECK(bad_index == -1);

    // Inject a NaN into scale.y of splat 2 (past index 0, and in a different
    // field than the PLY fixture to prove the sweep covers all render fields).
    // Build the NaN as a 32-bit float then assign — a float->real_t assignment
    // preserves NaN in both single- and double-precision builds.
    float nan_value = 0.0f;
    const uint32_t nan_bits = 0x7FC00000u;
    memcpy(&nan_value, &nan_bits, sizeof(nan_value));
    Gaussian corrupt = data->get_gaussian(2);
    corrupt.scale.y = nan_value;
    data->set_gaussian(2, corrupt);

    bad_index = -1;
    CHECK_FALSE(data->all_render_fields_finite(&bad_index));
    CHECK_MESSAGE(bad_index == 2, "Validator must report the first non-finite splat index.");

    // Also cover the DC color (sh_dc): inject a NaN into splat 1's color channel.
    // Splat 1 (index < 2) now becomes the FIRST offending splat, so the validator
    // must report index 1 — proving the sweep covers the color/SH payload, not
    // just geometry (Codex #756). Without the sh_dc check it would skip splat 1
    // and still report the splat-2 geometry NaN above (bad_index == 2).
    Gaussian color_corrupt = data->get_gaussian(1);
    color_corrupt.sh_dc.g = nan_value;
    data->set_gaussian(1, color_corrupt);
    bad_index = -1;
    CHECK_FALSE(data->all_render_fields_finite(&bad_index));
    CHECK_MESSAGE(bad_index == 1, "Validator must catch a NaN in sh_dc (color/SH) at splat 1, before the splat-2 geometry NaN.");

    // Empty payload is vacuously finite (must not false-positive on 0 splats).
    Ref<::GaussianData> empty;
    empty.instantiate();
    bad_index = 7;
    CHECK(empty->all_render_fields_finite(&bad_index));
    CHECK(bad_index == -1);
}

TEST_CASE("[GaussianSplatting][Thumbnail] Generator produces preview images for each style") {
    Ref<GaussianSplatAsset> asset = _make_thumbnail_fixture_asset();
    const int splat_count = asset->get_splat_count();

    Ref<GaussianThumbnailGenerator> generator;
    generator.instantiate();
    // #814: keep the disk cache out of the repository tree (see ScopedIsolatedThumbnailDiskCache).
    ScopedIsolatedThumbnailDiskCache isolated_cache(generator, "preview_images_for_each_style");

    for (int style = 0; style < 4; style++) {
        Ref<Image> image = generator->generate_thumbnail_image(asset, 96,
                GaussianThumbnailGenerator::style_from_int(style));
        CHECK_MESSAGE(image.is_valid(), "Thumbnail generator should return a valid image for each style.");
    }

    Dictionary memory = generator->compute_memory_statistics(splat_count, GaussianSplatAsset::COMPRESSION_NONE, false);
    CHECK(float(memory.get(StringName("total_mb"), 0.0)) > 0.0f);
}

TEST_CASE("[GaussianSplatting][Thumbnail] Generator caches deterministic asset+settings keys") {
    Ref<GaussianSplatAsset> asset = _make_thumbnail_fixture_asset();

    Ref<GaussianThumbnailGenerator> generator;
    generator.instantiate();
    // #814: a cold, private disk cache per run. Without it the second run in a tree read the first
    // run's PNGs from res://.godot/cache/gaussian_thumbnails, counted them as disk hits, and the
    // misses check below failed (0 >= 2) on every run but the first.
    ScopedIsolatedThumbnailDiskCache isolated_cache(generator, "caches_deterministic_keys");
    REQUIRE(generator->test_get_disk_cache_dir() == isolated_cache.dir);
    CHECK(_count_png_files(isolated_cache.dir) == 0);

    Ref<Image> first = generator->generate_thumbnail_image(asset, 96, GaussianThumbnailGenerator::THUMBNAIL_STYLE_COLOR);
    Ref<Image> second = generator->generate_thumbnail_image(asset, 96, GaussianThumbnailGenerator::THUMBNAIL_STYLE_COLOR);
    Ref<Image> alternate_style = generator->generate_thumbnail_image(asset, 96, GaussianThumbnailGenerator::THUMBNAIL_STYLE_HEATMAP);
    CHECK(first.is_valid());
    CHECK(second.is_valid());
    CHECK(alternate_style.is_valid());
    CHECK(first == second);

    Dictionary stats = generator->get_cache_statistics();
    CHECK(int(stats.get(StringName("entries"), 0)) == 2);
    CHECK(int64_t(stats.get(StringName("hits"), int64_t(0))) >= 1);
    CHECK(int64_t(stats.get(StringName("misses"), int64_t(0))) >= 2);
    // A cold private cache cannot produce a disk hit; a disk hit here means the run read PNGs it
    // did not write.
    CHECK(int64_t(stats.get(StringName("disk_hits"), int64_t(-1))) == 0);

    asset->set_source_path("res://thumbnail_fixture_reimported.ply");
    Ref<Image> after_source_change = generator->generate_thumbnail_image(asset, 96, GaussianThumbnailGenerator::THUMBNAIL_STYLE_COLOR);
    CHECK(after_source_change.is_valid());

    stats = generator->get_cache_statistics();
    CHECK(int(stats.get(StringName("entries"), 0)) == 3);
    // The three generated thumbnails (two styles, then the re-sourced asset) went to the isolated
    // directory, and so not to res://: the generator writes to exactly one directory.
    CHECK(_count_png_files(isolated_cache.dir) == 3);
}

// [SceneTree] is required, not decorative: on a worker thread
// GaussianSplatAssetPreviewGenerator::generate() routes through
// _create_preview_texture_from_image(), which marshals ImageTexture creation
// onto the main thread via MessageQueue::get_main_singleton() and hard-fails
// when that queue is absent (gaussian_resource_preview_generator.cpp:95-97).
// tests/test_main.cpp only constructs the main MessageQueue (and the
// RenderingServer that ImageTexture needs) for cases whose name contains
// [SceneTree] or [Editor]. [SceneTree] is the lighter of the two and is
// sufficient here -- nothing on this path reads EditorSettings/EditorPaths.
TEST_CASE("[GaussianSplatting][Thumbnail][SceneTree] Editor preview generator uses stored images on worker threads") {
#ifndef THREADS_ENABLED
    MESSAGE("Skipping - THREADS_ENABLED is not enabled in this build");
    return;
#else
    // Fail loudly if the fixture is ever lost (e.g. the tag is renamed away)
    // instead of degrading into a test that silently asserts nothing.
    REQUIRE_MESSAGE(MessageQueue::get_main_singleton() != nullptr,
            "Main MessageQueue must exist (provided by the [SceneTree] tag); without it the "
            "worker-thread preview path cannot create a texture and this test is meaningless.");

    Ref<GaussianSplatAsset> asset;
    asset.instantiate();
    asset->set_splat_count(1);
    asset->set_source_path("res://preview_worker_fixture.ply");
    asset->set_preview_image(_make_thumbnail_test_image());

    _PreviewGeneratorThreadContext ctx;
    ctx.asset = asset;

    Thread worker;
    worker.start(_preview_generator_thread, &ctx);
    CHECK(worker.is_started());
    if (worker.is_started()) {
        while (!ctx.done.try_wait()) {
            CallQueue *main_queue = MessageQueue::get_main_singleton();
            if (main_queue) {
                main_queue->flush();
            }
            OS::get_singleton()->delay_usec(1000);
        }
        worker.wait_to_finish();
    }

    CHECK(ctx.ran_on_worker);
    CHECK(ctx.texture.is_valid());
    CHECK(String(ctx.metadata.get(StringName("gaussian_preview_source"), String())) == "stored_thumbnail");
#endif
}

// #592 residual gap (external review): the happy-path test above proves the
// bounded wait completes when the main queue IS flushed. It never exercised
// the two reasons the wait was bounded in the first place: main-queue
// starvation (the timeout firing) and editor shutdown (abort() firing). Both
// are proven below. Neither test ever flushes the main message queue, so
// the worker's request can only be resolved by timeout or by abort() -- the
// exact starved/aborted conditions #592 was written to survive.
// Tagged [Editor] (not just [Thumbnail]) so Godot's doctest harness
// (tests/test_main.cpp's GodotTestCaseListener::test_case_start(), which
// gates on the literal substring "[Editor]"/"[SceneTree]" in the test name)
// stands up a MessageQueue main singleton for the duration of this test.
// Without it, MessageQueue::get_main_singleton() is null, so
// _create_preview_texture_from_image() takes its
// ERR_FAIL_NULL_V_MSG(main_queue, ...) early-out on the very first line and
// never reaches the wait/poll/timeout logic this test exists to exercise --
// this is not hypothetical: dropping the tag makes this test pass for the
// wrong reason (an instant early return, not an honored timeout).
TEST_CASE("[GaussianSplatting][Thumbnail][Editor] Editor preview generator gives up (not hang) when the main queue is starved (#592)") {
#ifndef THREADS_ENABLED
    MESSAGE("Skipping - THREADS_ENABLED is not enabled in this build");
    return;
#else
    // A fixture with no stored preview image: get_preview_image() is null, so
    // the "stored thumbnail" attempt short-circuits instantly and the worker
    // falls through to generating (and then trying to texture-ify) a fresh
    // thumbnail -- the same wait/poll/timeout code path as the stored-image
    // case, just reached the other way.
    Ref<GaussianSplatAsset> asset = _make_thumbnail_fixture_asset(1);
    asset->set_source_path("res://preview_worker_starvation_fixture.ply");

    Ref<GaussianSplatAssetPreviewGenerator> generator;
    generator.instantiate();
    // Shrink the bounded wait so this test proves the timeout actually fires
    // without waiting out the real 10s production backstop. Production code
    // never calls this setter (see gaussian_editor_plugin.cpp registration);
    // it exists solely for this regression test.
    const uint64_t test_timeout_usec = 30 * 1000; // 30 ms.
    generator->test_set_wait_timeout_usec(test_timeout_usec);

    _PreviewGeneratorThreadContext ctx;
    ctx.asset = asset;
    ctx.generator = generator;

    Thread worker;
    const uint64_t start_usec = OS::get_singleton()->get_ticks_usec();
    worker.start(_preview_generator_thread, &ctx);
    CHECK(worker.is_started());
    if (worker.is_started()) {
        // Deliberately never flush the main queue: this simulates main-queue
        // starvation. If the worker still blocked in wait() (the pre-#592
        // bug) or never re-checked its deadline, this call would hang the
        // whole test binary.
        worker.wait_to_finish();
    }
    const uint64_t elapsed_usec = OS::get_singleton()->get_ticks_usec() - start_usec;

    // The worker must return (not hang), honoring roughly the configured
    // timeout -- not returning instantly (which would mean the timeout was
    // not honored at all) and nowhere near the real 10s production default.
    CHECK(elapsed_usec >= test_timeout_usec);
    CHECK(elapsed_usec < 5 * 1000 * 1000); // Generous bound, still far below the 10s prod backstop.

    CHECK(ctx.ran_on_worker);
    CHECK_FALSE(ctx.texture.is_valid());
    CHECK(String(ctx.metadata.get(StringName("gaussian_preview_source"), String())) != "stored_thumbnail");

    // Lifetime contract from #592: abandoning the wait must not free the
    // shared request out from under the still-queued main-thread callable.
    // The message is still sitting in the main queue (never flushed above);
    // flush it now and prove running it is still safe (no crash, no UAF)
    // even though nothing reads its result anymore.
    CallQueue *main_queue = MessageQueue::get_main_singleton();
    if (main_queue) {
        main_queue->flush();
    }
#endif
}

// See the [Editor] tag note on the starvation test above: this test needs
// the same MessageQueue main singleton, for the same reason.
TEST_CASE("[GaussianSplatting][Thumbnail][Editor] Editor preview generator aborts promptly instead of waiting out the timeout (#592)") {
#ifndef THREADS_ENABLED
    MESSAGE("Skipping - THREADS_ENABLED is not enabled in this build");
    return;
#else
    // Self-protection against a vacuous pass. Unlike the starvation test above
    // -- whose `elapsed_usec >= test_timeout_usec` assertion cannot hold if the
    // worker returned instantly -- EVERY assertion in this test also holds on
    // an early return: a fast elapsed time, ran_on_worker, and a null texture
    // are exactly what _create_preview_texture_from_image()'s
    // ERR_FAIL_NULL_V_MSG(main_queue, ...) early-out produces. So if the
    // [Editor] tag were ever dropped from this test's name, the harness would
    // not create the MessageQueue main singleton, the worker would bail on the
    // first line, and this test would go green while proving nothing about
    // abort(). Fail loudly on that precondition instead.
    REQUIRE_MESSAGE(MessageQueue::get_main_singleton() != nullptr,
            "This test requires the [Editor] tag in its name: tests/test_main.cpp's "
            "GodotTestCaseListener gates MessageQueue main-singleton setup on the "
            "literal substring \"[Editor]\"/\"[SceneTree]\". Without it the worker "
            "early-returns and every assertion below passes for the wrong reason.");

    Ref<GaussianSplatAsset> asset = _make_thumbnail_fixture_asset(1);
    asset->set_source_path("res://preview_worker_abort_fixture.ply");

    Ref<GaussianSplatAssetPreviewGenerator> generator;
    generator.instantiate();
    // Deliberately leave the wait timeout at its real production default: this
    // test must prove abort() unblocks the worker almost immediately
    // regardless of the timeout value, exactly as
    // EditorResourcePreview::stop() needs during editor shutdown.
    REQUIRE(generator->test_get_wait_timeout_usec() == GaussianSplatAssetPreviewGenerator::DEFAULT_WAIT_TIMEOUT_USEC);

    // Call abort() before the worker even starts. The wait loop re-checks
    // aborted.is_set() every poll iteration regardless of when it was set,
    // so this is a deterministic stand-in for EditorResourcePreview::stop()
    // racing with (or preceding) an in-flight generate() call -- it removes
    // any dependence on thread-scheduling timing from this test.
    generator->abort();

    _PreviewGeneratorThreadContext ctx;
    ctx.asset = asset;
    ctx.generator = generator;

    Thread worker;
    const uint64_t start_usec = OS::get_singleton()->get_ticks_usec();
    worker.start(_preview_generator_thread, &ctx);
    CHECK(worker.is_started());
    if (worker.is_started()) {
        // Main queue is deliberately never flushed: only abort() can unblock
        // this worker.
        worker.wait_to_finish();
    }
    const uint64_t elapsed_usec = OS::get_singleton()->get_ticks_usec() - start_usec;

    // abort() must short-circuit the wait almost immediately: nowhere near
    // the 10s production timeout (and this generator was never given a
    // shrunk timeout, so a pass here cannot be explained by the timeout
    // firing instead of the abort signal).
    CHECK(elapsed_usec < 2 * 1000 * 1000); // Well under 2s, let alone 10s.
    CHECK(ctx.ran_on_worker);
    CHECK_FALSE(ctx.texture.is_valid());

    // Same lifetime contract as the starvation test above: flushing the
    // still-queued callable after the wait was abandoned must not crash or
    // use freed memory.
    CallQueue *main_queue = MessageQueue::get_main_singleton();
    if (main_queue) {
        main_queue->flush();
    }
#endif
}

TEST_CASE("[GaussianSplatting][Importer] GaussianSplatAsset serializes preview images without ImageTexture state") {
    const String save_path = "user://gaussian_asset_preview_image_roundtrip.tres";

    Ref<GaussianSplatAsset> asset;
    asset.instantiate();
    asset->set_splat_count(1);
    asset->set_source_path("res://preview_image_fixture.ply");
    asset->set_preview_image(_make_thumbnail_test_image());

    const Error save_err = ResourceSaver::save(asset, save_path);
    CHECK_MESSAGE(save_err == OK, "Saving a GaussianSplatAsset with a preview image should succeed.");
    if (save_err != OK) {
        _remove_user_file(save_path);
        return;
    }

    const String saved_text = _load_text_fixture_or_empty(save_path);
    CHECK_MESSAGE(saved_text.contains("import/thumbnail = SubResource("),
            "Serialized GaussianSplatAsset should persist the preview image property.");
    CHECK_MESSAGE(!saved_text.contains("type=\"ImageTexture\""),
            "Serialized GaussianSplatAsset should not embed an ImageTexture subresource.");
    CHECK_MESSAGE(!saved_text.contains("rid://"),
            "Serialized GaussianSplatAsset should not persist texture RID state.");

    Ref<GaussianSplatAsset> loaded = ResourceLoader::load(save_path, "GaussianSplatAsset");
    CHECK_MESSAGE(loaded.is_valid(), "Roundtripped GaussianSplatAsset should load from disk.");
    if (loaded.is_valid()) {
        Ref<Image> preview = loaded->get_preview_image();
        CHECK(preview.is_valid());
        if (preview.is_valid()) {
            CHECK(preview->get_width() == 2);
            CHECK(preview->get_height() == 2);
            CHECK(_color_approx_eq(preview->get_pixel(0, 0), Color(0.9f, 0.2f, 0.1f, 1.0f)));
        }
    }

    _remove_user_file(save_path);
}

TEST_CASE("[GaussianSplatting][Importer][SceneTree] GaussianSplatAsset loads legacy ImageTexture thumbnails") {
    // #1123: this case needs a RenderingServer, not a GPU device. Loading the legacy fixture
    // instantiates an ImageTexture, and ImageTexture::set_image() calls
    // RenderingServer::get_singleton()->texture_2d_create() unconditionally. Tagged
    // [RequiresGPU] without [SceneTree], it got no RenderingServer under --gs-gpu-test and
    // crashed with SIGSEGV inside ResourceLoader::load(). [SceneTree] makes the test listener
    // create one (the dummy rasterizer under --headless --test), so the case runs in the strict
    // headless [Importer] and [SceneTree] lanes. A missing RenderingServer fails the case.
    if (RenderingServer::get_singleton() == nullptr) {
        FAIL("RenderingServer is unavailable; the legacy ImageTexture fixture cannot be loaded without one.");
        return;
    }

    const String modern_path = "user://gaussian_asset_preview_modern.tres";
    const String legacy_path = "user://gaussian_asset_preview_legacy.tres";

    Ref<GaussianSplatAsset> asset;
    asset.instantiate();
    asset->set_splat_count(1);
    asset->set_source_path("res://legacy_preview_fixture.ply");
    asset->set_preview_image(_make_thumbnail_test_image());

    const Error save_err = ResourceSaver::save(asset, modern_path);
    CHECK_MESSAGE(save_err == OK, "Saving the modern preview-image asset should succeed.");
    if (save_err != OK) {
        _remove_user_file(modern_path);
        _remove_user_file(legacy_path);
        return;
    }

    String legacy_text = _load_text_fixture_or_empty(modern_path);
    const String property_prefix = "import/thumbnail = SubResource(\"";
    const int property_pos = legacy_text.find(property_prefix);
    REQUIRE_MESSAGE(property_pos >= 0, "Modern GaussianSplatAsset should serialize preview image subresources.");
    const int id_start = property_pos + property_prefix.length();
    const int id_end = legacy_text.find("\")", id_start);
    REQUIRE_MESSAGE(id_end > id_start, "Modern preview image subresource id should be parseable.");
    const String image_id = legacy_text.substr(id_start, id_end - id_start);

    legacy_text = legacy_text.replace(String("import/thumbnail = SubResource(\"") + image_id + "\")",
            "import/thumbnail = SubResource(\"ImageTexture_legacy_preview\")");

    const int resource_pos = legacy_text.find("[resource]");
    REQUIRE_MESSAGE(resource_pos >= 0, "Modern GaussianSplatAsset text resource should contain a [resource] block.");
    const String legacy_subresource =
            "[sub_resource type=\"ImageTexture\" id=\"ImageTexture_legacy_preview\"]\n"
            "image = SubResource(\"" + image_id + "\")\n\n";
    legacy_text = legacy_text.insert(resource_pos, legacy_subresource);

    const Error legacy_write_err = _write_text_file(legacy_path, legacy_text);
    CHECK_MESSAGE(legacy_write_err == OK, "Writing the legacy ImageTexture fixture should succeed.");
    if (legacy_write_err != OK) {
        _remove_user_file(modern_path);
        _remove_user_file(legacy_path);
        return;
    }

    Ref<GaussianSplatAsset> loaded = ResourceLoader::load(legacy_path, "GaussianSplatAsset");
    CHECK_MESSAGE(loaded.is_valid(), "Legacy ImageTexture-backed GaussianSplatAsset should still load.");
    if (loaded.is_valid()) {
        Ref<Image> preview = loaded->get_preview_image();
        CHECK(preview.is_valid());
        if (preview.is_valid()) {
            CHECK(_color_approx_eq(preview->get_pixel(1, 1), Color(1.0f, 0.9f, 0.2f, 1.0f)));
        }

        const String resaved_path = "user://gaussian_asset_preview_legacy_resaved.tres";
        const Error resave_err = ResourceSaver::save(loaded, resaved_path);
        CHECK_MESSAGE(resave_err == OK, "Resaving a legacy GaussianSplatAsset should migrate the preview to Image storage.");
        if (resave_err == OK) {
            const String resaved_text = _load_text_fixture_or_empty(resaved_path);
            CHECK(!resaved_text.contains("type=\"ImageTexture\""));
            _remove_user_file(resaved_path);
        } else {
            _remove_user_file(resaved_path);
        }
    }

    _remove_user_file(modern_path);
    _remove_user_file(legacy_path);
}

TEST_CASE("[GaussianSplatting][Editor] Import dialog respects metadata baselines") {
    GaussianImportDialog *dialog = memnew(GaussianImportDialog);

    Dictionary baseline_options;
    baseline_options[StringName("quality/preset")] = String("desktop");
    baseline_options[StringName("compression/quantize_positions")] = true;
    baseline_options[StringName("preview/generate_thumbnail")] = true;

    Ref<GaussianSplatAsset> asset;
    asset.instantiate();
    asset->set_import_quality_preset("desktop");
    asset->set_compression_flags(GaussianSplatAsset::COMPRESSION_POSITIONS);
    asset->set_source_path("res://test_splats.ply");
    Dictionary metadata;
    metadata[StringName("options")] = baseline_options;
    metadata[StringName("quality_preset")] = String("desktop");
    metadata[StringName("source_path")] = String("res://test_splats.ply");
    asset->set_import_metadata(metadata);

    dialog->configure_for_file("res://test_splats.ply", asset, true, Dictionary());

    Dictionary selected = dialog->get_selected_options();
    CHECK(String(selected.get(StringName("quality/preset"), String())) == String("desktop"));
    CHECK(selected.has(StringName("compression/quantize_positions")));
    CHECK(bool(selected[StringName("compression/quantize_positions")]) == true);

    GaussianImportDialog::ImportConfiguration config = dialog->get_configuration();
    CHECK(config.preset == "desktop");
    CHECK(config.custom_settings == false);

    memdelete(dialog);
}

TEST_CASE("[GaussianSplatting][Editor] Import dialog applies quality override options") {
    GaussianImportDialog *dialog = memnew(GaussianImportDialog);

    Dictionary baseline_options;
    baseline_options[StringName("quality/preset")] = String("desktop");
    baseline_options[StringName("quality/max_splats")] = 250000;
    baseline_options[StringName("quality/density_multiplier")] = 0.5;

    Ref<GaussianSplatAsset> asset;
    asset.instantiate();
    asset->set_import_quality_preset("desktop");
    asset->set_source_path("res://test_splats.ply");

    Dictionary metadata;
    metadata[StringName("options")] = baseline_options;
    metadata[StringName("quality_preset")] = String("desktop");
    metadata[StringName("source_path")] = String("res://test_splats.ply");
    asset->set_import_metadata(metadata);

    Dictionary override_options;
    override_options[StringName("quality/preset")] = String("ultra");
    override_options[StringName("quality/max_splats")] = 0;
    override_options[StringName("quality/density_multiplier")] = 1.0;

    dialog->configure_for_file("res://test_splats.ply", asset, true, override_options);

    const Dictionary selected = dialog->get_selected_options();
    CHECK(String(selected.get(StringName("quality/preset"), String())) == String("ultra"));
    CHECK(int(selected.get(StringName("quality/max_splats"), -1)) == 0);
    CHECK((double)selected.get(StringName("quality/density_multiplier"), -1.0) == doctest::Approx(1.0));

    const GaussianImportDialog::ImportConfiguration config = dialog->get_configuration();
    CHECK(config.preset == "ultra");
    CHECK(config.max_splats == 0);
    CHECK(config.density_multiplier == doctest::Approx(1.0));

    memdelete(dialog);
}

// ============================================================================
// SPZ Importer Tests
// ============================================================================

TEST_CASE("[GaussianSplatting][Importer] SPZ importer basic configuration") {
    Ref<ResourceImporterSPZ> importer;
    importer.instantiate();

    CHECK(importer->get_importer_name() == "gaussian_splat_spz");
    CHECK(importer->get_visible_name() == "Gaussian Splat SPZ");
    CHECK(importer->get_resource_type() == "GaussianSplatAsset");
    CHECK(importer->get_save_extension() == "res");
    CHECK(importer->can_import_threaded() == true);

    List<String> extensions;
    importer->get_recognized_extensions(&extensions);
    CHECK(extensions.size() == 1);
    CHECK(extensions.front()->get() == "spz");

    CHECK(importer->get_preset_count() > 0);
    for (int i = 0; i < importer->get_preset_count(); i++) {
        CHECK(!importer->get_preset_name(i).is_empty());
    }
}

TEST_CASE("[GaussianSplatting][Importer] SPZ importer provides import options") {
    Ref<ResourceImporterSPZ> importer;
    importer.instantiate();

    List<ResourceImporter::ImportOption> options;
    importer->get_import_options("res://test.spz", &options, 0);

    bool has_preset_option = false;
    bool has_thumbnail_option = false;
    bool has_compression_option = false;
    bool has_metadata_option = false;

    for (const ResourceImporter::ImportOption &opt : options) {
        String name = String(opt.option.name);
        if (name == "quality/preset") {
            has_preset_option = true;
        } else if (name == "preview/generate_thumbnail") {
            has_thumbnail_option = true;
        } else if (name == "compression/quantize_positions") {
            has_compression_option = true;
        } else if (name == "metadata/include_statistics") {
            has_metadata_option = true;
        }
    }

    CHECK_MESSAGE(has_preset_option, "SPZ importer should provide quality/preset option");
    CHECK_MESSAGE(has_thumbnail_option, "SPZ importer should provide thumbnail generation option");
    CHECK_MESSAGE(has_compression_option, "SPZ importer should provide compression options");
    CHECK_MESSAGE(has_metadata_option, "SPZ importer should provide metadata options");
}

TEST_CASE("[GaussianSplatting][Importer] SPZ importer handles missing file gracefully") {
    Ref<ResourceImporterSPZ> importer;
    importer.instantiate();

    const String source_path = "res://nonexistent_test.spz";
    const String save_base_path = "user://gaussian_spz_missing_test";

    HashMap<StringName, Variant> options;
    options.insert(StringName("quality/preset"), String("desktop"));
    options.insert(StringName("preview/generate_thumbnail"), false);

    Variant metadata_variant;
    Error import_err = importer->import(ResourceUID::INVALID_ID, source_path, save_base_path, options, nullptr, nullptr,
            &metadata_variant);
    CHECK_MESSAGE(import_err == ERR_FILE_NOT_FOUND, "SPZ importer should return ERR_FILE_NOT_FOUND for missing files.");
}

TEST_CASE("[GaussianSplatting][Importer][MalformedCorpus] SPZ loader rejects truncated payload sections") {
    const String source_path = "user://gaussian_spz_truncated_payload.spz";

    // Version 2, 2 points, SH degree 0. Minimum payload is 38 bytes; provide 37 bytes.
    PackedByteArray payload;
    payload.resize(37);
    memset(payload.ptrw(), 0, payload.size());

    PackedByteArray compressed_payload = _gzip_compress(payload);
    REQUIRE_MESSAGE(!compressed_payload.is_empty(), "Failed to gzip-compress truncated SPZ payload fixture");

    PackedByteArray file_data = _make_spz_header(SPZLoader::SPZ_VERSION_2, 2, 0, 12);
    const int header_size = file_data.size();
    file_data.resize(header_size + compressed_payload.size());
    memcpy(file_data.ptrw() + header_size, compressed_payload.ptr(), compressed_payload.size());

    Error write_err = _write_binary_file(source_path, file_data);
    REQUIRE_MESSAGE(write_err == OK, "Failed to write truncated SPZ fixture");

    Ref<SPZLoader> loader;
    loader.instantiate();
    Error load_err = loader->load_file(source_path);
    CHECK_MESSAGE(load_err == ERR_FILE_CORRUPT, "Truncated SPZ payload must be rejected as corrupt");

    _remove_user_file(source_path);
}

TEST_CASE("[GaussianSplatting][Importer] SPZ loader marks the once-scaled DC contribution as linear RGB") {
    const String source_path = "user://gaussian_spz_linear_dc.spz";

    PackedByteArray payload = _make_spz_v2_single_point_payload(255, 64, 128, 255);
    PackedByteArray compressed_payload = _gzip_compress(payload);
    REQUIRE_MESSAGE(!compressed_payload.is_empty(), "Failed to gzip-compress SPZ linear-DC fixture");

    PackedByteArray file_data = _make_spz_header(SPZLoader::SPZ_VERSION_2, 1, 0, 12);
    const int header_size = file_data.size();
    file_data.resize(header_size + compressed_payload.size());
    memcpy(file_data.ptrw() + header_size, compressed_payload.ptr(), compressed_payload.size());

    Error write_err = _write_binary_file(source_path, file_data);
    REQUIRE_MESSAGE(write_err == OK, "Failed to write SPZ linear-DC fixture");

    Ref<SPZLoader> loader;
    loader.instantiate();
    Error load_err = loader->load_file(source_path);
    REQUIRE_MESSAGE(load_err == OK, "SPZ loader should accept valid single-point payload");

    Ref<::GaussianData> data = loader->get_gaussian_data();
    REQUIRE_MESSAGE(data.is_valid(), "SPZ loader must produce GaussianData");
    REQUIRE_MESSAGE(data->get_count() == 1, "SPZ loader must load the single-point payload");

    // The bytes are the reference SH DC packing byte = 255 * (0.5 + 0.15 * f_dc),
    // decoded to the centred sh_dc = SH_C0 * (byte / 255 - 0.5) / 0.15 (#1056).
    // Values computed offline from that formula: 64 -> -0.468314,
    // 128 -> 0.003688 (mid-grey: dc = 0 packs to 127.5, rounded to 128),
    // 255 -> SH_C0 * 0.5 / 0.15 = 0.940316. The pre-#1056 decode stored byte / 255.
    const Gaussian g = data->get_gaussian(0);
    CHECK(gaussian_get_dc_encoding(g.render_meta) == GAUSSIAN_DC_ENCODING_LINEAR_RGB);
    // Official packed color is a quantized SH-DC coefficient, not RGB.
    // The raster route adds 0.5 after this once-only C0 scaling.
    constexpr float c0 = 0.28209479177387814f;
    CHECK(Math::is_equal_approx(g.sh_dc.r, c0 * ((64.0f / 255.0f - 0.5f) / 0.15f)));
    CHECK(Math::is_equal_approx(g.sh_dc.g, c0 * ((128.0f / 255.0f - 0.5f) / 0.15f)));
    CHECK(Math::is_equal_approx(g.sh_dc.b, c0 * (0.5f / 0.15f)));

    _remove_user_file(source_path);
}

// #1173: the raw-load route (GaussianSplatAsset::load_from_file) must record the SPZ
// header's antialiased flag as spz_antialiased, as ResourceImporterSPZ does;
// GaussianSplatNode3D's Auto antialiasing compensation reads that key.
TEST_CASE("[GaussianSplatting][Importer] SPZ raw load records the antialiased training flag in import metadata") {
    PackedByteArray payload = _make_spz_v2_single_point_payload(255, 64, 128, 255);
    PackedByteArray compressed_payload = _gzip_compress(payload);
    if (compressed_payload.is_empty()) {
        FAIL("Failed to gzip-compress SPZ antialiased-flag fixture");
        return;
    }
    for (int flagged = 0; flagged < 2; flagged++) {
        const String source_path = vformat("user://gaussian_spz_antialiased_flag_%d.spz", flagged);
        PackedByteArray file_data = _make_spz_header(SPZLoader::SPZ_VERSION_2, 1, 0, 12,
                flagged ? SPZLoader::SPZ_FLAG_ANTIALIASED : 0);
        const int header_size = file_data.size();
        file_data.resize(header_size + compressed_payload.size());
        memcpy(file_data.ptrw() + header_size, compressed_payload.ptr(), compressed_payload.size());
        if (_write_binary_file(source_path, file_data) != OK) {
            FAIL("Failed to write SPZ antialiased-flag fixture");
            return;
        }

        Ref<GaussianSplatAsset> asset;
        asset.instantiate();
        const Error load_err = asset->load_from_file(source_path);
        CHECK_MESSAGE(load_err == OK, "SPZ raw load should accept the single-point fixture");
        const Dictionary metadata = asset->get_import_metadata();
        CHECK_MESSAGE(metadata.has(StringName("spz_antialiased")), "raw SPZ load must record spz_antialiased");
        CHECK_EQ((bool)metadata.get(StringName("spz_antialiased"), !flagged), flagged == 1);
        _remove_user_file(source_path);
    }
}

// Records the asset's spz_antialiased flag at every `changed` emission.
struct GSAntialiasedChangeProbe : public Object {
    Ref<GaussianSplatAsset> asset;
    int count = 0;
    int last_flag = -1; // -1 = key absent
    void on_changed() {
        count++;
        const Dictionary metadata = asset->get_import_metadata();
        last_flag = metadata.has(StringName("spz_antialiased")) ? int((bool)metadata[StringName("spz_antialiased")]) : -1;
    }
};

// #1173 (Codex P2 on #1230): reloading an existing asset through load_from_file must
// notify `changed` AFTER the training flag is recorded, or a GaussianSplatNode3D in
// Auto mode re-registers its instance with the stale flag.
TEST_CASE("[GaussianSplatting][Importer] SPZ raw reload notifies changed after the antialiased flag is recorded") {
    PackedByteArray payload = _make_spz_v2_single_point_payload(255, 64, 128, 255);
    PackedByteArray compressed_payload = _gzip_compress(payload);
    if (compressed_payload.is_empty()) {
        FAIL("Failed to gzip-compress SPZ fixture");
        return;
    }
    String paths[2];
    for (int flagged = 0; flagged < 2; flagged++) {
        paths[flagged] = vformat("user://gaussian_spz_aa_notify_%d.spz", flagged);
        PackedByteArray file_data = _make_spz_header(SPZLoader::SPZ_VERSION_2, 1, 0, 12,
                flagged ? SPZLoader::SPZ_FLAG_ANTIALIASED : 0);
        const int header_size = file_data.size();
        file_data.resize(header_size + compressed_payload.size());
        memcpy(file_data.ptrw() + header_size, compressed_payload.ptr(), compressed_payload.size());
        if (_write_binary_file(paths[flagged], file_data) != OK) {
            FAIL("Failed to write SPZ fixture");
            return;
        }
    }

    Ref<GaussianSplatAsset> asset;
    asset.instantiate();
    CHECK(asset->load_from_file(paths[0]) == OK);
    GSAntialiasedChangeProbe *probe = memnew(GSAntialiasedChangeProbe);
    probe->asset = asset;
    asset->connect("changed", callable_mp(probe, &GSAntialiasedChangeProbe::on_changed));

    CHECK(asset->load_from_file(paths[1]) == OK);
    CHECK_MESSAGE(probe->count > 0, "reload must emit changed");
    CHECK_MESSAGE(probe->last_flag == 1, "the last changed notification must carry the new flag (classic -> antialiased)");

    CHECK(asset->load_from_file(paths[0]) == OK);
    CHECK_MESSAGE(probe->last_flag == 0, "the last changed notification must carry the new flag (antialiased -> classic)");

    asset->disconnect("changed", callable_mp(probe, &GSAntialiasedChangeProbe::on_changed));
    probe->asset.unref();
    memdelete(probe);
    _remove_user_file(paths[0]);
    _remove_user_file(paths[1]);
}

TEST_CASE("[GaussianSplatting][Importer][MalformedCorpus] SPZ loader rejects out-of-range fractional_bits") {
    // A2 regression: fractional_bits is used as `1 << fractional_bits` in
    // fixed_to_float(); >= 31 is shift UB and > 24 is nonsensical for the 24-bit
    // fixed-point positions. Craft a structurally VALID single-point v2 file (the
    // same payload the linear-DC test above loads OK) but with fractional_bits =
    // 40. The header/payload-size guards all pass, so before the fix the loader
    // reached fixed_to_float with a bogus shift; the new range check must reject
    // it as corrupt first.
    const String source_path = "user://gaussian_spz_bad_fractional_bits.spz";

    PackedByteArray payload = _make_spz_v2_single_point_payload(255, 64, 128, 255);
    PackedByteArray compressed_payload = _gzip_compress(payload);
    REQUIRE_MESSAGE(!compressed_payload.is_empty(), "Failed to gzip-compress SPZ bad-fractional-bits fixture");

    PackedByteArray file_data = _make_spz_header(SPZLoader::SPZ_VERSION_2, 1, 0, 40);
    const int header_size = file_data.size();
    file_data.resize(header_size + compressed_payload.size());
    memcpy(file_data.ptrw() + header_size, compressed_payload.ptr(), compressed_payload.size());

    Error write_err = _write_binary_file(source_path, file_data);
    REQUIRE_MESSAGE(write_err == OK, "Failed to write SPZ bad-fractional-bits fixture");

    Ref<SPZLoader> loader;
    loader.instantiate();
    Error load_err = loader->load_file(source_path);
    CHECK_MESSAGE(load_err == ERR_FILE_CORRUPT, "SPZ with fractional_bits > 24 must be rejected as corrupt");

    // Sanity: the SAME fixture with a valid fractional_bits (12) loads OK, proving
    // the fractional_bits field is the sole defect (no other guard pre-empts it).
    const String valid_path = "user://gaussian_spz_good_fractional_bits.spz";
    PackedByteArray valid_file = _make_spz_header(SPZLoader::SPZ_VERSION_2, 1, 0, 12);
    const int valid_header_size = valid_file.size();
    valid_file.resize(valid_header_size + compressed_payload.size());
    memcpy(valid_file.ptrw() + valid_header_size, compressed_payload.ptr(), compressed_payload.size());
    REQUIRE_MESSAGE(_write_binary_file(valid_path, valid_file) == OK, "Failed to write SPZ good-fractional-bits fixture");
    Ref<SPZLoader> valid_loader;
    valid_loader.instantiate();
    CHECK_MESSAGE(valid_loader->load_file(valid_path) == OK, "SPZ with fractional_bits = 12 must load");

    _remove_user_file(valid_path);
    _remove_user_file(source_path);
}

TEST_CASE("[GaussianSplatting][Importer] SPZ importer persists linear DC encoding metadata") {
    const String source_path = "user://gaussian_spz_linear_dc_import.spz";
    const String save_base_path = "user://gaussian_spz_linear_dc_imported";

    PackedByteArray payload = _make_spz_v2_single_point_payload(255, 64, 128, 255);
    PackedByteArray compressed_payload = _gzip_compress(payload);
    REQUIRE_MESSAGE(!compressed_payload.is_empty(), "Failed to gzip-compress SPZ import fixture");

    PackedByteArray file_data = _make_spz_header(SPZLoader::SPZ_VERSION_2, 1, 0, 12);
    const int header_size = file_data.size();
    file_data.resize(header_size + compressed_payload.size());
    memcpy(file_data.ptrw() + header_size, compressed_payload.ptr(), compressed_payload.size());

    Error write_err = _write_binary_file(source_path, file_data);
    REQUIRE_MESSAGE(write_err == OK, "Failed to write SPZ import fixture");

    Ref<ResourceImporterSPZ> importer;
    importer.instantiate();

    HashMap<StringName, Variant> options;
    options.insert(StringName("quality/preset"), String("desktop"));
    options.insert(StringName("preview/generate_thumbnail"), false);

    Variant metadata_variant;
    const Error import_err = importer->import(ResourceUID::INVALID_ID, source_path, save_base_path, options,
            nullptr, nullptr, &metadata_variant);
    REQUIRE_MESSAGE(import_err == OK, "SPZ importer should succeed for linear-DC fixture");

    Ref<GaussianSplatAsset> asset = ResourceLoader::load(save_base_path + ".res");
    REQUIRE_MESSAGE(asset.is_valid(), "SPZ importer should emit a loadable GaussianSplatAsset");

    const Dictionary metadata = asset->get_import_metadata();
    CHECK(String(metadata.get(StringName("dc_encoding"), String())) == String("linear_rgb"));

    Ref<::GaussianData> data;
    data.instantiate();
    REQUIRE_MESSAGE(data.is_valid(), "GaussianData must instantiate");
    REQUIRE_MESSAGE(data->populate_from_asset(asset) == OK, "populate_from_asset should accept imported SPZ asset");
    REQUIRE_MESSAGE(data->get_count() == 1, "Imported SPZ asset should materialize one gaussian");

    const Gaussian g = data->get_gaussian(0);
    CHECK(gaussian_get_dc_encoding(g.render_meta) == GAUSSIAN_DC_ENCODING_LINEAR_RGB);

    _remove_user_file(source_path);
    _remove_user_file(save_base_path + ".res");
}

TEST_CASE("[GaussianSplatting][Importer] PLY importer tags new assets as linear DC by default") {
    // Regression guard for the DC-encoding default flip, through the importer:
    // ResourceImporterPLY writes "dc_encoding": "linear_rgb" into the import
    // metadata and populate_from_asset applies it (gaussian_data_io.cpp). Since
    // #1056 PLYLoader also tags every splat itself, so the raw load path agrees;
    // that half is pinned in test_ply_importer.h.
    const String source_path = "user://gaussian_ply_default_dc.ply";
    const String save_base_path = "user://gaussian_ply_default_dc_imported";
    Error write_err = _write_minimal_ascii_ply(source_path);
    REQUIRE_MESSAGE(write_err == OK, "Failed to write minimal PLY fixture");

    Ref<ResourceImporterPLY> importer;
    importer.instantiate();

    HashMap<StringName, Variant> options;
    options.insert(StringName("quality/preset"), String("ultra"));
    options.insert(StringName("preview/generate_thumbnail"), false);

    const Error import_err = importer->import(ResourceUID::INVALID_ID, source_path, save_base_path, options,
            nullptr, nullptr, nullptr);
    REQUIRE_MESSAGE(import_err == OK, "PLY importer should succeed for minimal fixture");

    Ref<GaussianSplatAsset> asset = ResourceLoader::load(save_base_path + ".res");
    REQUIRE_MESSAGE(asset.is_valid(), "PLY importer should emit a loadable GaussianSplatAsset");

    const Dictionary metadata = asset->get_import_metadata();
    CHECK(String(metadata.get(StringName("dc_encoding"), String())) == String("linear_rgb"));

    Ref<::GaussianData> data;
    data.instantiate();
    REQUIRE_MESSAGE(data->populate_from_asset(asset) == OK,
            "populate_from_asset should accept default-imported PLY asset");
    REQUIRE_MESSAGE(data->get_count() == 1, "Imported PLY asset should materialize one gaussian");

    const Gaussian g = data->get_gaussian(0);
    CHECK(gaussian_get_dc_encoding(g.render_meta) == GAUSSIAN_DC_ENCODING_LINEAR_RGB);

    _remove_user_file(source_path);
    _remove_user_file(save_base_path + ".res");
}

TEST_CASE("[GaussianSplatting][Importer] PLY importer propagates SH band-1 coefficients into asset") {
    const String source_path = "user://gaussian_ply_first_order_sh.ply";
    const String save_base_path = "user://gaussian_ply_first_order_sh_imported";
    Error write_err = _write_ascii_ply_with_first_order_sh(source_path);
    REQUIRE_MESSAGE(write_err == OK, "Failed to write band-1 SH PLY fixture");

    Ref<ResourceImporterPLY> importer;
    importer.instantiate();

    HashMap<StringName, Variant> options;
    options.insert(StringName("quality/preset"), String("ultra"));
    options.insert(StringName("preview/generate_thumbnail"), false);

    const Error import_err = importer->import(ResourceUID::INVALID_ID, source_path, save_base_path, options,
            nullptr, nullptr, nullptr);
    REQUIRE_MESSAGE(import_err == OK, "PLY importer should succeed for band-1 SH fixture");

    Ref<GaussianSplatAsset> asset = ResourceLoader::load(save_base_path + ".res");
    REQUIRE_MESSAGE(asset.is_valid(), "PLY importer should emit a loadable GaussianSplatAsset");

    // Band 1 = 3 first-order terms; layout is per-splat, per-term, RGB triplet.
    const PackedFloat32Array first_order = asset->get_sh_first_order_coefficients();
    REQUIRE_MESSAGE(first_order.size() == 1 * 3 * 3,
            "Asset should carry 9 floats of first-order SH for one splat with 3 terms");

    // Inria channel-major -> coefficient-major repack:
    //   PLY input: [R0 R1 R2 G0 G1 G2 B0 B1 B2] = [0.10 0.20 0.30 0.40 0.50 0.60 0.70 0.80 0.90]
    //   Asset out: [R0 G0 B0 R1 G1 B1 R2 G2 B2] = [0.10 0.40 0.70 0.20 0.50 0.80 0.30 0.60 0.90]
    CHECK(Math::is_equal_approx(first_order[0], 0.10f));
    CHECK(Math::is_equal_approx(first_order[1], 0.40f));
    CHECK(Math::is_equal_approx(first_order[2], 0.70f));
    CHECK(Math::is_equal_approx(first_order[3], 0.20f));
    CHECK(Math::is_equal_approx(first_order[4], 0.50f));
    CHECK(Math::is_equal_approx(first_order[5], 0.80f));
    CHECK(Math::is_equal_approx(first_order[6], 0.30f));
    CHECK(Math::is_equal_approx(first_order[7], 0.60f));
    CHECK(Math::is_equal_approx(first_order[8], 0.90f));

    Ref<::GaussianData> data;
    data.instantiate();
    REQUIRE_MESSAGE(data->populate_from_asset(asset) == OK,
            "populate_from_asset should accept SH-enriched PLY asset");
    REQUIRE_MESSAGE(data->get_count() == 1, "Imported PLY asset should materialize one gaussian");
    CHECK(data->get_sh_first_order_count() == 3u);

    const Gaussian round_tripped = data->get_gaussian(0);
    CHECK(Math::is_equal_approx(round_tripped.sh_1[0].x, 0.10f));
    CHECK(Math::is_equal_approx(round_tripped.sh_1[0].y, 0.40f));
    CHECK(Math::is_equal_approx(round_tripped.sh_1[0].z, 0.70f));
    CHECK(Math::is_equal_approx(round_tripped.sh_1[2].x, 0.30f));
    CHECK(Math::is_equal_approx(round_tripped.sh_1[2].z, 0.90f));

    _remove_user_file(source_path);
    _remove_user_file(save_base_path + ".res");
}

TEST_CASE("[GaussianSplatting][Importer][MalformedCorpus] PLY ASCII loader hard-fails on malformed rows") {
    // Behavior change: previously a project-setting could downgrade malformed-row
    // handling to a warn-and-skip. That path has been removed — malformed ASCII
    // rows now always return ERR_FILE_CORRUPT.
    const String source_path = "user://gaussian_ply_malformed_row.ply";

    static const char *k_malformed_ascii_ply = R"(ply
format ascii 1.0
element vertex 2
property float x
property float y
property float z
property float scale_0
property float scale_1
property float scale_2
property float rot_0
property float rot_1
property float rot_2
property float rot_3
property float opacity
property float f_dc_0
property float f_dc_1
property float f_dc_2
end_header
0 0 0 0 0 0 1 0 0 0 0 0.25 0.5 0.75
0 0 0 1 2 3
)";

    Ref<FileAccess> file = FileAccess::open(source_path, FileAccess::WRITE);
    REQUIRE(file.is_valid());
    file->store_string(k_malformed_ascii_ply);
    file.unref();

    Ref<PLYLoader> loader;
    loader.instantiate();
    Error load_err = loader->load_file(source_path);
    CHECK_MESSAGE(load_err == ERR_FILE_CORRUPT,
            "PLY ASCII loader must reject malformed rows with ERR_FILE_CORRUPT (no more silent row skipping).");

    _remove_user_file(source_path);
}

TEST_CASE("[GaussianSplatting][Importer][MalformedCorpus] GaussianSplatAsset::load_from_file hard-fails on unknown raw extensions") {
    // Behavior change: unknown raw extensions previously fell through to the PLY loader.
    // They now hard-fail with ERR_FILE_UNRECOGNIZED instead of probing loosely.
    const String source_path = "user://gaussian_asset_unknown_ext.xyz";
    Ref<FileAccess> file = FileAccess::open(source_path, FileAccess::WRITE);
    REQUIRE(file.is_valid());
    file->store_string("not a real splat file");
    file.unref();

    Ref<GaussianSplatAsset> asset;
    asset.instantiate();
    const Error err = asset->load_from_file(source_path);
    CHECK_MESSAGE(err == ERR_FILE_UNRECOGNIZED,
            "GaussianSplatAsset::load_from_file must hard-fail on unknown raw extensions, not probe as PLY.");

    _remove_user_file(source_path);
}

TEST_CASE("[GaussianSplatting][Renderer] SH metadata preserves DC encoding mode") {
    SHCompressionMetrics metrics;
    PackedGaussian packed = {};

    Gaussian legacy = {};
    legacy.rotation = Quaternion();
    legacy.scale = Vector3(1.0f, 1.0f, 1.0f);
    legacy.opacity = 1.0f;
    legacy.sh_dc = Color(0.25f, 0.5f, 0.75f, 1.0f);
    legacy.render_meta = gaussian_set_dc_encoding(0u, GAUSSIAN_DC_ENCODING_LEGACY_BIAS);
    pack_gaussian(legacy, packed, metrics, nullptr, 0, 0);
    CHECK(gs_get_dc_encoding(packed.sh_metadata) == GAUSSIAN_DC_ENCODING_LEGACY_BIAS);
    CHECK(gs_get_sh_encoding(packed.sh_metadata) == GS_SH_ENCODING_SNORM10_SPLAT_SCALE); // #1054: signed SH storage

    Gaussian linear = legacy;
    linear.render_meta = gaussian_set_dc_encoding(0u, GAUSSIAN_DC_ENCODING_LINEAR_RGB);
    pack_gaussian(linear, packed, metrics, nullptr, 0, 0);
    CHECK(gs_get_dc_encoding(packed.sh_metadata) == GAUSSIAN_DC_ENCODING_LINEAR_RGB);
    CHECK(gs_get_sh_encoding(packed.sh_metadata) == GS_SH_ENCODING_SNORM10_SPLAT_SCALE); // #1054: signed SH storage
}

TEST_CASE("[GaussianSplatting][Renderer] Shader SH metadata masks match host DC encoding contract") {
    const String common_source = _load_text_fixture_or_empty("res://modules/gaussian_splatting/shaders/includes/gaussian_splat_common_inc.glsl");
    REQUIRE_MESSAGE(!common_source.is_empty(), "gaussian_splat_common_inc.glsl must be readable in test environment");
    CHECK(common_source.contains("const uint SH_METADATA_ENCODING_MASK = 0x7F000000u;"));
    CHECK(common_source.contains("const uint SH_METADATA_DC_ENCODING_MASK = 0x80000000u;"));

    const String binning_source = _load_text_fixture_or_empty("res://modules/gaussian_splatting/shaders/includes/gs_sh_binning.glsl");
    REQUIRE_MESSAGE(!binning_source.is_empty(), "gs_sh_binning.glsl must be readable in test environment");
    CHECK(binning_source.contains("const uint SH_METADATA_ENCODING_MASK = 0x7F000000u;"));
    CHECK(binning_source.contains("const uint SH_METADATA_DC_ENCODING_MASK = 0x80000000u;"));
}

TEST_CASE("[GaussianSplatting][Renderer] Quantized SH metadata preserves DC encoding through asset flags") {
    const uint32_t legacy_flags = gs_pack_asset_gpu_flags(false, GAUSSIAN_DC_ENCODING_LEGACY_BIAS);
    const uint32_t linear_flags = gs_pack_asset_gpu_flags(false, GAUSSIAN_DC_ENCODING_LINEAR_RGB);
    const uint32_t is_2d_linear_flags = gs_pack_asset_gpu_flags(true, GAUSSIAN_DC_ENCODING_LINEAR_RGB);
    CHECK((legacy_flags & GS_GPU_ASSET_FLAG_DC_LINEAR_RGB) == 0u);
    CHECK((linear_flags & GS_GPU_ASSET_FLAG_DC_LINEAR_RGB) != 0u);
    CHECK((is_2d_linear_flags & GS_GPU_ASSET_FLAG_IS_2D) != 0u);

    const String instance_layout_source = _load_text_fixture_or_empty("res://modules/gaussian_splatting/shaders/includes/gs_instance_layout.glsl");
    REQUIRE_MESSAGE(!instance_layout_source.is_empty(), "gs_instance_layout.glsl must be readable in test environment");
    CHECK(instance_layout_source.contains("const uint GS_ASSET_FLAG_DC_LINEAR_RGB = 1u << 1u;"));

    const String tile_binning_source = _load_text_fixture_or_empty("res://modules/gaussian_splatting/shaders/tile_binning.glsl");
    REQUIRE_MESSAGE(!tile_binning_source.is_empty(), "tile_binning.glsl must be readable in test environment");
    CHECK(tile_binning_source.contains("uint gs_build_quantized_sh_metadata(uint encoded_total, bool dc_linear_rgb)"));
    CHECK(tile_binning_source.contains("chunk_meta.flags & GS_ASSET_FLAG_DC_LINEAR_RGB"));
}

TEST_CASE("[GaussianSplatting][Importer] populate_from_asset preserves DC encoding metadata") {
    Ref<GaussianSplatAsset> asset = _make_thumbnail_fixture_asset(1);
    REQUIRE_MESSAGE(asset.is_valid(), "Fixture asset must be created");

    Dictionary metadata = asset->get_import_metadata();
    metadata[StringName("dc_encoding")] = "linear_rgb";
    asset->set_import_metadata(metadata);

    Ref<::GaussianData> data;
    data.instantiate();
    REQUIRE_MESSAGE(data.is_valid(), "GaussianData must instantiate");

    const Error err = data->populate_from_asset(asset);
    REQUIRE_MESSAGE(err == OK, "populate_from_asset should accept fixture asset");
    REQUIRE_MESSAGE(data->get_count() == 1, "populate_from_asset should materialize the fixture");

    const Gaussian g = data->get_gaussian(0);
    CHECK(gaussian_get_dc_encoding(g.render_meta) == GAUSSIAN_DC_ENCODING_LINEAR_RGB);
}

TEST_CASE("[GaussianSplatting][Importer] populate_gaussian_data restores DC encoding from asset metadata") {
    Ref<GaussianSplatAsset> asset = _make_thumbnail_fixture_asset(1);
    REQUIRE_MESSAGE(asset.is_valid(), "Fixture asset must be created");

    Dictionary metadata = asset->get_import_metadata();
    metadata[StringName("dc_encoding")] = "linear_rgb";
    asset->set_import_metadata(metadata);

    Ref<::GaussianData> data;
    data.instantiate();
    REQUIRE_MESSAGE(data.is_valid(), "GaussianData must instantiate");

    const bool ok = asset->populate_gaussian_data(data);
    REQUIRE_MESSAGE(ok, "populate_gaussian_data should accept fixture asset");
    REQUIRE_MESSAGE(data->get_count() == 1, "populate_gaussian_data should materialize the fixture");

    const Gaussian g = data->get_gaussian(0);
    CHECK(gaussian_get_dc_encoding(g.render_meta) == GAUSSIAN_DC_ENCODING_LINEAR_RGB);
}

TEST_CASE("[GaussianSplatting][Importer] populate_gaussian_data defaults missing DC metadata to linear RGB") {
    Ref<GaussianSplatAsset> asset = _make_thumbnail_fixture_asset(1);
    REQUIRE_MESSAGE(asset.is_valid(), "Fixture asset must be created");
    REQUIRE_MESSAGE(!asset->get_import_metadata().has(StringName("dc_encoding")),
            "Fixture must not carry explicit DC metadata");

    Ref<::GaussianData> data;
    data.instantiate();
    REQUIRE_MESSAGE(data.is_valid(), "GaussianData must instantiate");

    const bool ok = asset->populate_gaussian_data(data);
    REQUIRE_MESSAGE(ok, "populate_gaussian_data should accept fixture asset");
    REQUIRE_MESSAGE(data->get_count() == 1, "populate_gaussian_data should materialize the fixture");

    const Gaussian g = data->get_gaussian(0);
    CHECK(gaussian_get_dc_encoding(g.render_meta) == GAUSSIAN_DC_ENCODING_LINEAR_RGB);
}

TEST_CASE("[GaussianSplatting][Importer][MalformedCorpus] SPZ loader rejects oversized payload sections") {
    const String source_path = "user://gaussian_spz_oversized_payload.spz";

    // Version 2, 1 point, SH degree 0. Exact payload is 19 bytes; provide 20 bytes.
    PackedByteArray payload;
    payload.resize(20);
    memset(payload.ptrw(), 0, payload.size());

    PackedByteArray compressed_payload = _gzip_compress(payload);
    REQUIRE_MESSAGE(!compressed_payload.is_empty(), "Failed to gzip-compress oversized SPZ payload fixture");

    PackedByteArray file_data = _make_spz_header(SPZLoader::SPZ_VERSION_2, 1, 0, 12);
    const int header_size = file_data.size();
    file_data.resize(header_size + compressed_payload.size());
    memcpy(file_data.ptrw() + header_size, compressed_payload.ptr(), compressed_payload.size());

    Error write_err = _write_binary_file(source_path, file_data);
    REQUIRE_MESSAGE(write_err == OK, "Failed to write oversized SPZ fixture");

    Ref<SPZLoader> loader;
    loader.instantiate();
    Error load_err = loader->load_file(source_path);
    CHECK_MESSAGE(load_err == ERR_FILE_CORRUPT, "Oversized SPZ payload must be rejected as corrupt");

    _remove_user_file(source_path);
}

TEST_CASE("[GaussianSplatting][Importer][MalformedCorpus] SPZ loader rejects oversized decompression claims") {
    const String source_path = "user://gaussian_spz_oversized_claim.spz";

    // Minimal gzip-like stream with ISIZE trailer set to 2 GiB - 1.
    PackedByteArray fake_gzip;
    fake_gzip.resize(20);
    uint8_t *w = fake_gzip.ptrw();
    w[0] = 0x1F;
    w[1] = 0x8B;
    w[2] = 0x08; // DEFLATE
    w[3] = 0x00; // flags
    w[4] = 0x00; w[5] = 0x00; w[6] = 0x00; w[7] = 0x00; // mtime
    w[8] = 0x00; // xfl
    w[9] = 0x03; // os
    w[10] = 0x03; // empty DEFLATE block
    w[11] = 0x00;
    w[12] = 0x00; w[13] = 0x00; w[14] = 0x00; w[15] = 0x00; // crc32
    w[16] = 0xFF; w[17] = 0xFF; w[18] = 0xFF; w[19] = 0x7F; // isize = 2147483647

    PackedByteArray file_data = _make_spz_header(SPZLoader::SPZ_VERSION_2, 1, 0, 12);
    const int header_size = file_data.size();
    file_data.resize(header_size + fake_gzip.size());
    memcpy(file_data.ptrw() + header_size, fake_gzip.ptr(), fake_gzip.size());

    Error write_err = _write_binary_file(source_path, file_data);
    REQUIRE_MESSAGE(write_err == OK, "Failed to write oversized-claim SPZ fixture");

    Ref<SPZLoader> loader;
    loader.instantiate();
    Error load_err = loader->load_file(source_path);
    CHECK_MESSAGE(load_err == ERR_FILE_CORRUPT, "Oversized SPZ decompression claims must be rejected");

    _remove_user_file(source_path);
}

TEST_CASE("[GaussianSplatting][Importer][MalformedCorpus] SPZ loader rejects malformed gzip optional headers") {
    const String source_path = "user://gaussian_spz_malformed_gzip_header.spz";

    PackedByteArray malformed_gzip;
    malformed_gzip.resize(20);
    uint8_t *w = malformed_gzip.ptrw();
    w[0] = 0x1F;
    w[1] = 0x8B;
    w[2] = 0x08; // DEFLATE
    w[3] = 0x08; // FNAME set, but no null terminator before trailer
    w[4] = 0x00; w[5] = 0x00; w[6] = 0x00; w[7] = 0x00; // mtime
    w[8] = 0x00; // xfl
    w[9] = 0x03; // os
    w[10] = 0x61; // filename bytes without terminator
    w[11] = 0x62;
    w[12] = 0x00; w[13] = 0x00; w[14] = 0x00; w[15] = 0x00; // crc32
    w[16] = 0x13; w[17] = 0x00; w[18] = 0x00; w[19] = 0x00; // isize = 19

    PackedByteArray file_data = _make_spz_header(SPZLoader::SPZ_VERSION_2, 1, 0, 12);
    const int header_size = file_data.size();
    file_data.resize(header_size + malformed_gzip.size());
    memcpy(file_data.ptrw() + header_size, malformed_gzip.ptr(), malformed_gzip.size());

    Error write_err = _write_binary_file(source_path, file_data);
    REQUIRE_MESSAGE(write_err == OK, "Failed to write malformed-gzip SPZ fixture");

    Ref<SPZLoader> loader;
    loader.instantiate();
    Error load_err = loader->load_file(source_path);
    CHECK_MESSAGE(load_err == ERR_FILE_CORRUPT, "Malformed gzip optional headers must be rejected");

    _remove_user_file(source_path);
}

TEST_CASE("[GaussianSplatting][Importer][MalformedCorpus] SPZ loader enforces header-derived decompression cap") {
    const String source_path = "user://gaussian_spz_payload_cap.spz";

    // Version 2, SH degree 3, 20M points => expected payload exceeds 1 GiB cap.
    PackedByteArray file_data = _make_spz_header(SPZLoader::SPZ_VERSION_2, 20000000u, 3, 12);
    file_data.push_back(0x00); // Ensure file is larger than header.

    Error write_err = _write_binary_file(source_path, file_data);
    REQUIRE_MESSAGE(write_err == OK, "Failed to write cap-enforcement SPZ fixture");

    Ref<SPZLoader> loader;
    loader.instantiate();
    Error load_err = loader->load_file(source_path);
    CHECK_MESSAGE(load_err == ERR_FILE_CORRUPT, "Payloads that exceed decompression caps must be rejected");

    _remove_user_file(source_path);
}

// Note: Full SPZ import test requires an SPZ test fixture file.
// To create one, use the SPZ encoder from https://github.com/nianticlabs/spz
// with a minimal Gaussian data set. The test fixture should be placed at:
//   res://test_splats.spz (in test project)
// Required SPZ fixture attributes:
//   - Valid SPZ header with version >= 1
//   - At least 1 Gaussian with position, scale, rotation, color data
//   - SH degree 0 is sufficient for basic testing

// ============================================================================
// Importer Selection Tests (extension-based routing)
// ============================================================================

TEST_CASE("[GaussianSplatting][Importer] Extension-based importer selection logic") {
    // Test the extension detection logic used by _import_from_path and _load_preview_asset

    SUBCASE("PLY extension selects PLY importer") {
        String path = "res://models/test_scene.ply";
        String extension = path.get_extension().to_lower();
        CHECK(extension == "ply");

        String importer_name;
        if (extension == "ply") {
            importer_name = "gaussian_splat_ply";
        } else if (extension == "spz") {
            importer_name = "gaussian_splat_spz";
        }
        CHECK(importer_name == "gaussian_splat_ply");
    }

    SUBCASE("SPZ extension selects SPZ importer") {
        String path = "res://models/compressed_scene.spz";
        String extension = path.get_extension().to_lower();
        CHECK(extension == "spz");

        String importer_name;
        if (extension == "ply") {
            importer_name = "gaussian_splat_ply";
        } else if (extension == "spz") {
            importer_name = "gaussian_splat_spz";
        }
        CHECK(importer_name == "gaussian_splat_spz");
    }

    SUBCASE("Unknown extension is detected correctly") {
        String path = "res://models/invalid_format.xyz";
        String extension = path.get_extension().to_lower();
        CHECK(extension == "xyz");

        bool is_supported = (extension == "ply" || extension == "spz");
        CHECK_MESSAGE(!is_supported, "Unknown extension .xyz should not be recognized as supported");
    }

    SUBCASE("Case insensitive extension handling") {
        String path_upper = "res://models/test.PLY";
        String path_mixed = "res://models/test.SpZ";

        String ext_upper = path_upper.get_extension().to_lower();
        String ext_mixed = path_mixed.get_extension().to_lower();

        CHECK(ext_upper == "ply");
        CHECK(ext_mixed == "spz");
    }

    SUBCASE("Path with multiple dots handles extension correctly") {
        String path = "res://models/my.scene.v2.ply";
        String extension = path.get_extension().to_lower();
        CHECK(extension == "ply");
    }
}

TEST_CASE("[GaussianSplatting][Importer] PLY and SPZ importers have distinct names") {
    Ref<ResourceImporterPLY> ply_importer;
    ply_importer.instantiate();

    Ref<ResourceImporterSPZ> spz_importer;
    spz_importer.instantiate();

    CHECK(ply_importer->get_importer_name() == "gaussian_splat_ply");
    CHECK(spz_importer->get_importer_name() == "gaussian_splat_spz");
    CHECK(ply_importer->get_importer_name() != spz_importer->get_importer_name());

    // Both should produce the same resource type
    CHECK(ply_importer->get_resource_type() == spz_importer->get_resource_type());
    CHECK(ply_importer->get_resource_type() == "GaussianSplatAsset");
}

TEST_CASE("[GaussianSplatting][Importer] gsplatworld importer preserves payload and chunks") {
    Ref<GaussianData> data;
    data.instantiate();
    data->resize(2);

    PackedVector3Array positions;
    positions.push_back(Vector3(0.0f, 0.0f, 0.0f));
    positions.push_back(Vector3(1.0f, 0.0f, 0.0f));
    data->set_positions(positions);

    PackedVector3Array scales;
    scales.push_back(Vector3(1.0f, 1.0f, 1.0f));
    scales.push_back(Vector3(1.0f, 1.0f, 1.0f));
    data->set_scales(scales);

    TypedArray<Quaternion> rotations;
    rotations.push_back(Quaternion(0.0f, 0.0f, 0.0f, 1.0f));
    rotations.push_back(Quaternion(0.0f, 0.0f, 0.0f, 1.0f));
    data->set_rotations(rotations);

    PackedFloat32Array opacities;
    opacities.push_back(1.0f);
    opacities.push_back(1.0f);
    data->set_opacities(opacities);

    PackedFloat32Array sh_dc;
    sh_dc.push_back(1.0f);
    sh_dc.push_back(0.0f);
    sh_dc.push_back(0.0f);
    sh_dc.push_back(0.0f);
    sh_dc.push_back(1.0f);
    sh_dc.push_back(0.0f);
    data->set_spherical_harmonics(sh_dc);

    Ref<GaussianSplatWorld> source_world;
    source_world.instantiate();
    source_world->set_gaussian_data(data);
    source_world->set_bounds(AABB(Vector3(-1.0f, -1.0f, -1.0f), Vector3(4.0f, 4.0f, 4.0f)));

    Vector<GaussianSplatRenderer::StaticChunk> chunks;
    chunks.resize(1);
    chunks.write[0].bounds = AABB(Vector3(-1.0f, -1.0f, -1.0f), Vector3(3.0f, 3.0f, 3.0f));
    chunks.write[0].center = Vector3(0.5f, 0.0f, 0.0f);
    chunks.write[0].radius = 2.0f;
    chunks.write[0].indices.push_back(0);
    chunks.write[0].indices.push_back(1);
    source_world->set_static_chunks(chunks);

    const String source_path = "user://gsplatworld_importer_source.gsplatworld";
    const String save_base_path = "user://gsplatworld_importer_roundtrip";
    const String imported_path = save_base_path + ".gsplatworld";

    Error save_source_err = ResourceSaver::save(source_world, source_path);
    CHECK_MESSAGE(save_source_err == OK, "Saving source gsplatworld should succeed.");
    if (save_source_err != OK) {
        return;
    }

    Ref<ResourceImporterGSplatWorld> importer;
    importer.instantiate();
    CHECK(importer->get_save_extension() == "gsplatworld");
    // 3 since HLOD slice S1a: v1 sources are baked into a v2 imported copy.
    // 4: v2 header world bounds must enclose the HLOD root.
    // 5: plain/HLOD world v3 records the raw struct layout.
    // 6: the bake snaps leaf centres to the HLOD route's exact form (#1582).
    // 7: V4 paged packages import (#1549).
    // 8: the default output is a paged V4 package (N1).
    CHECK(importer->get_format_version() == 8);

    HashMap<StringName, Variant> options;
    options[StringName(ResourceImporterGSplatWorld::OPTION_WORLD_FORMAT)] = int(ResourceImporterGSplatWorld::OUTPUT_FORMAT_STREAMABLE); // the case is about the old output
    Variant import_metadata_variant;
    Error import_err = importer->import(ResourceUID::INVALID_ID, source_path, save_base_path, options,
            nullptr, nullptr, &import_metadata_variant);
    CHECK_MESSAGE(import_err == OK, "ResourceImporterGSplatWorld import should succeed.");
    if (import_err != OK) {
        _remove_user_file(source_path);
        _remove_user_file(imported_path);
        return;
    }

    Ref<GaussianSplatWorld> imported_world = ResourceLoader::load(imported_path, "GaussianSplatWorld");
    CHECK_MESSAGE(imported_world.is_valid(), "Imported gsplatworld should be loadable.");
    CHECK(import_metadata_variant.get_type() == Variant::DICTIONARY);
    if (import_metadata_variant.get_type() == Variant::DICTIONARY) {
        Dictionary import_metadata = import_metadata_variant;
        CHECK(String(import_metadata.get(StringName("payload_mode"), String())) == String("streamable_uncompressed"));
        CHECK(bool(import_metadata.get(StringName("streamable"), false)));
        CHECK_FALSE(bool(import_metadata.get(StringName("compressed"), true)));
        CHECK(int64_t(import_metadata.get(StringName("splat_count"), int64_t(0))) == 2);
        CHECK(int64_t(import_metadata.get(StringName("chunk_count"), int64_t(0))) == 1);
    }
    if (imported_world.is_valid()) {
        CHECK_FALSE(imported_world->has_resident_gaussian_data());
        CHECK(imported_world->has_chunk_payload_source());
        CHECK(imported_world->is_streamable_payload());
        CHECK(imported_world->get_payload_mode() == String("streamable_uncompressed"));
        CHECK(imported_world->get_splat_count() == 2);
        CHECK(imported_world->materialize_resident_gaussian_data() == OK);
        Ref<GaussianData> imported_data = imported_world->get_gaussian_data();
        CHECK(imported_data.is_valid());
        if (imported_data.is_valid()) {
            CHECK(imported_data->get_count() == 2);
        }
        CHECK(imported_world->get_chunk_count() == 1);
        PackedInt32Array chunk_sizes = imported_world->get_chunk_sizes();
        CHECK(chunk_sizes.size() == 1);
        if (chunk_sizes.size() == 1) {
            CHECK(chunk_sizes[0] == 2);
        }
    }

    _remove_user_file(source_path);
    _remove_user_file(imported_path);
}

TEST_CASE("[GaussianSplatting][Importer][MalformedCorpus] gsplatworld importer rejects invalid payloads") {
    const String source_path = "user://gsplatworld_importer_invalid_source.gsplatworld";
    const String save_base_path = "user://gsplatworld_importer_invalid";
    const String imported_path = save_base_path + ".gsplatworld";

    Error write_err = _write_invalid_gsplatworld(source_path);
    CHECK_MESSAGE(write_err == OK, "Writing invalid gsplatworld test payload should succeed.");
    if (write_err != OK) {
        return;
    }

    Ref<ResourceImporterGSplatWorld> importer;
    importer.instantiate();

    HashMap<StringName, Variant> options;
    Error import_err = importer->import(ResourceUID::INVALID_ID, source_path, save_base_path, options,
            nullptr, nullptr, nullptr);
    CHECK_MESSAGE(import_err != OK, "ResourceImporterGSplatWorld should reject malformed source payloads.");
    CHECK_MESSAGE(!FileAccess::exists(imported_path),
            "Importer should not emit an output file when source payload validation fails.");

    _remove_user_file(source_path);
    _remove_user_file(imported_path);
}

TEST_CASE("[GaussianSplatting][Importer][MalformedCorpus] gsplatworld importer rejects truncated payloads") {
    Ref<GaussianData> data;
    data.instantiate();
    data->resize(2);

    PackedVector3Array positions;
    positions.push_back(Vector3(0.0f, 0.0f, 0.0f));
    positions.push_back(Vector3(1.0f, 0.0f, 0.0f));
    data->set_positions(positions);

    PackedVector3Array scales;
    scales.push_back(Vector3(1.0f, 1.0f, 1.0f));
    scales.push_back(Vector3(1.0f, 1.0f, 1.0f));
    data->set_scales(scales);

    TypedArray<Quaternion> rotations;
    rotations.push_back(Quaternion(0.0f, 0.0f, 0.0f, 1.0f));
    rotations.push_back(Quaternion(0.0f, 0.0f, 0.0f, 1.0f));
    data->set_rotations(rotations);

    PackedFloat32Array opacities;
    opacities.push_back(1.0f);
    opacities.push_back(1.0f);
    data->set_opacities(opacities);

    PackedFloat32Array sh_dc;
    sh_dc.push_back(1.0f);
    sh_dc.push_back(0.0f);
    sh_dc.push_back(0.0f);
    sh_dc.push_back(0.0f);
    sh_dc.push_back(1.0f);
    sh_dc.push_back(0.0f);
    data->set_spherical_harmonics(sh_dc);

    Ref<GaussianSplatWorld> source_world;
    source_world.instantiate();
    source_world->set_gaussian_data(data);
    source_world->set_bounds(AABB(Vector3(-1.0f, -1.0f, -1.0f), Vector3(4.0f, 4.0f, 4.0f)));

    const String source_path = "user://gsplatworld_importer_truncated_source.gsplatworld";
    const String truncated_source_path = "user://gsplatworld_importer_truncated_input.gsplatworld";
    const String save_base_path = "user://gsplatworld_importer_truncated";
    const String imported_path = save_base_path + ".gsplatworld";

    Error save_err = ResourceSaver::save(source_world, source_path);
    CHECK_MESSAGE(save_err == OK, "Saving source gsplatworld for truncation test should succeed.");
    if (save_err != OK) {
        return;
    }

    Error trunc_err = _write_truncated_copy(source_path, truncated_source_path, 16);
    CHECK_MESSAGE(trunc_err == OK, "Creating truncated gsplatworld input should succeed.");
    if (trunc_err != OK) {
        _remove_user_file(source_path);
        _remove_user_file(truncated_source_path);
        _remove_user_file(imported_path);
        return;
    }

    Ref<ResourceImporterGSplatWorld> importer;
    importer.instantiate();

    HashMap<StringName, Variant> options;
    Error import_err = importer->import(ResourceUID::INVALID_ID, truncated_source_path, save_base_path, options,
            nullptr, nullptr, nullptr);
    CHECK_MESSAGE(import_err != OK,
            "ResourceImporterGSplatWorld should reject payloads truncated after a valid header.");
    CHECK_MESSAGE(!FileAccess::exists(imported_path),
            "Importer should not emit an output file when payload size validation fails.");

    _remove_user_file(source_path);
    _remove_user_file(truncated_source_path);
    _remove_user_file(imported_path);
}

TEST_CASE("[GaussianSplatting][Importer][MalformedCorpus] gsplatworld importer rejects decode-invalid payloads") {
    Ref<GaussianData> data;
    data.instantiate();
    data->resize(2);

    PackedVector3Array positions;
    positions.push_back(Vector3(0.0f, 0.0f, 0.0f));
    positions.push_back(Vector3(1.0f, 0.0f, 0.0f));
    data->set_positions(positions);

    PackedVector3Array scales;
    scales.push_back(Vector3(1.0f, 1.0f, 1.0f));
    scales.push_back(Vector3(1.0f, 1.0f, 1.0f));
    data->set_scales(scales);

    TypedArray<Quaternion> rotations;
    rotations.push_back(Quaternion(0.0f, 0.0f, 0.0f, 1.0f));
    rotations.push_back(Quaternion(0.0f, 0.0f, 0.0f, 1.0f));
    data->set_rotations(rotations);

    PackedFloat32Array opacities;
    opacities.push_back(1.0f);
    opacities.push_back(1.0f);
    data->set_opacities(opacities);

    PackedFloat32Array sh_dc;
    sh_dc.push_back(1.0f);
    sh_dc.push_back(0.0f);
    sh_dc.push_back(0.0f);
    sh_dc.push_back(0.0f);
    sh_dc.push_back(1.0f);
    sh_dc.push_back(0.0f);
    data->set_spherical_harmonics(sh_dc);

    Ref<GaussianSplatWorld> source_world;
    source_world.instantiate();
    source_world->set_gaussian_data(data);
    source_world->set_bounds(AABB(Vector3(-1.0f, -1.0f, -1.0f), Vector3(4.0f, 4.0f, 4.0f)));

    const String source_path = "user://gsplatworld_importer_decode_source.gsplatworld";
    const String corrupt_path = "user://gsplatworld_importer_decode_corrupt_input.gsplatworld";
    const String save_base_path = "user://gsplatworld_importer_decode_invalid";
    const String imported_path = save_base_path + ".gsplatworld";

    Error save_err = ResourceSaver::save(source_world, source_path);
    CHECK_MESSAGE(save_err == OK, "Saving source gsplatworld for decode corruption test should succeed.");
    if (save_err != OK) {
        return;
    }

    Error copy_err = _write_truncated_copy(source_path, corrupt_path, 0);
    CHECK_MESSAGE(copy_err == OK, "Copying gsplatworld source for decode corruption test should succeed.");
    if (copy_err != OK) {
        _remove_user_file(source_path);
        _remove_user_file(corrupt_path);
        _remove_user_file(imported_path);
        return;
    }

    Error corrupt_err = _corrupt_gsplatworld_for_decode_failure(corrupt_path);
    CHECK_MESSAGE(corrupt_err == OK, "Corrupting gsplatworld payload for decode validation test should succeed.");
    if (corrupt_err != OK) {
        _remove_user_file(source_path);
        _remove_user_file(corrupt_path);
        _remove_user_file(imported_path);
        return;
    }

    Ref<ResourceImporterGSplatWorld> importer;
    importer.instantiate();

    HashMap<StringName, Variant> options;
    Error import_err = importer->import(ResourceUID::INVALID_ID, corrupt_path, save_base_path, options,
            nullptr, nullptr, nullptr);
    CHECK_MESSAGE(import_err != OK,
            "ResourceImporterGSplatWorld should reject payloads that fail full decode validation.");
    CHECK_MESSAGE(!FileAccess::exists(imported_path),
            "Importer should not emit an output file when decode validation fails.");

    _remove_user_file(source_path);
    _remove_user_file(corrupt_path);
    _remove_user_file(imported_path);
}

TEST_CASE("[GaussianSplatting][Importer] gsplatworld importer accepts compressed payloads") {
    ProjectSettings *ps = ProjectSettings::get_singleton();
    CHECK(ps != nullptr);
    if (ps == nullptr) {
        return;
    }

    const StringName compression_key = StringName("rendering/gaussian_splatting/import/gsplatworld_compression_enabled");
    const bool had_setting = ps->has_setting(compression_key);
    const Variant previous_value = had_setting ? ps->get_setting(compression_key) : Variant(false);
    ps->set_setting(compression_key, true);

    Ref<GaussianData> data;
    data.instantiate();
    const int splat_count = 16; // > 1KB payload so saver's compression path activates.
    data->resize(splat_count);

    PackedVector3Array positions;
    PackedVector3Array scales;
    TypedArray<Quaternion> rotations;
    PackedFloat32Array opacities;
    PackedFloat32Array sh_dc;
    for (int i = 0; i < splat_count; i++) {
        positions.push_back(Vector3(float(i), 0.0f, 0.0f));
        scales.push_back(Vector3(1.0f, 1.0f, 1.0f));
        rotations.push_back(Quaternion(0.0f, 0.0f, 0.0f, 1.0f));
        opacities.push_back(1.0f);
        sh_dc.push_back((i % 3) == 0 ? 1.0f : 0.0f);
        sh_dc.push_back((i % 3) == 1 ? 1.0f : 0.0f);
        sh_dc.push_back((i % 3) == 2 ? 1.0f : 0.0f);
    }
    data->set_positions(positions);
    data->set_scales(scales);
    data->set_rotations(rotations);
    data->set_opacities(opacities);
    data->set_spherical_harmonics(sh_dc);

    Ref<GaussianSplatWorld> source_world;
    source_world.instantiate();
    source_world->set_gaussian_data(data);
    source_world->set_bounds(AABB(Vector3(-1.0f, -1.0f, -1.0f), Vector3(32.0f, 4.0f, 4.0f)));

    const String source_path = "user://gsplatworld_importer_compressed_source.gsplatworld";
    const String save_base_path = "user://gsplatworld_importer_compressed";
    const String imported_path = save_base_path + ".gsplatworld";

    ResourceFormatSaverGaussianSplatWorld world_saver;
    Error save_err = world_saver.save_resident_compressed(source_world, source_path);
    CHECK_MESSAGE(save_err == OK, "Saving compressed gsplatworld source should succeed.");
    if (save_err != OK) {
        ps->set_setting(compression_key, previous_value);
        return;
    }

    Ref<FileAccess> source_file = FileAccess::open(source_path, FileAccess::READ);
    CHECK(source_file.is_valid());
    if (source_file.is_valid()) {
        source_file->seek(8); // magic + version
        const uint32_t flags = source_file->get_32();
        CHECK_MESSAGE((flags & (1u << 4u)) != 0u, "Saved source gsplatworld should have compression flag set.");
    }

    Ref<ResourceImporterGSplatWorld> importer;
    importer.instantiate();
    HashMap<StringName, Variant> options;
    options[StringName(ResourceImporterGSplatWorld::OPTION_WORLD_FORMAT)] = int(ResourceImporterGSplatWorld::OUTPUT_FORMAT_STREAMABLE); // the case is about the old output
    Variant import_metadata_variant;
    Error import_err = importer->import(ResourceUID::INVALID_ID, source_path, save_base_path, options,
            nullptr, nullptr, &import_metadata_variant);
    CHECK_MESSAGE(import_err == OK, "Importer should accept valid compressed gsplatworld payloads.");

    Ref<GaussianSplatWorld> imported_world = ResourceLoader::load(imported_path, "GaussianSplatWorld");
    CHECK_MESSAGE(imported_world.is_valid(), "Imported compressed gsplatworld should be loadable.");
    CHECK(import_metadata_variant.get_type() == Variant::DICTIONARY);
    if (import_metadata_variant.get_type() == Variant::DICTIONARY) {
        Dictionary import_metadata = import_metadata_variant;
        CHECK(String(import_metadata.get(StringName("payload_mode"), String())) == String("resident_only"));
        CHECK_FALSE(bool(import_metadata.get(StringName("streamable"), true)));
        CHECK(bool(import_metadata.get(StringName("compressed"), false)));
        CHECK(String(import_metadata.get(StringName("resident_only_reason"), String())) ==
                String("compressed_world_has_no_random_access_chunks"));
    }
    if (imported_world.is_valid()) {
        CHECK(imported_world->has_resident_gaussian_data());
        CHECK_FALSE(imported_world->has_chunk_payload_source());
        CHECK(imported_world->get_payload_mode() == String("resident_only"));
    }

    _remove_user_file(source_path);
    _remove_user_file(imported_path);
    ps->set_setting(compression_key, previous_value);
}

TEST_CASE("[GaussianSplatting][Importer] gsplatworld importer reports resident-uncompressed payloads as non-streamable") {
	Ref<GaussianData> data;
	data.instantiate();
	data->resize(2);

	PackedVector3Array positions;
	positions.push_back(Vector3(0.0f, 0.0f, 0.0f));
	positions.push_back(Vector3(1.0f, 0.0f, 0.0f));
	data->set_positions(positions);

	PackedVector3Array scales;
	scales.push_back(Vector3(1.0f, 1.0f, 1.0f));
	scales.push_back(Vector3(1.0f, 1.0f, 1.0f));
	data->set_scales(scales);

	TypedArray<Quaternion> rotations;
	rotations.push_back(Quaternion(0.0f, 0.0f, 0.0f, 1.0f));
	rotations.push_back(Quaternion(0.0f, 0.0f, 0.0f, 1.0f));
	data->set_rotations(rotations);

	PackedFloat32Array opacities;
	opacities.push_back(1.0f);
	opacities.push_back(1.0f);
	data->set_opacities(opacities);

	PackedFloat32Array sh_dc;
	sh_dc.push_back(1.0f);
	sh_dc.push_back(0.0f);
	sh_dc.push_back(0.0f);
	sh_dc.push_back(0.0f);
	sh_dc.push_back(1.0f);
	sh_dc.push_back(0.0f);
	data->set_spherical_harmonics(sh_dc);

	Ref<GaussianSplatWorld> source_world;
	source_world.instantiate();
	source_world->set_gaussian_data(data);
	source_world->set_bounds(AABB(Vector3(-1.0f, -1.0f, -1.0f), Vector3(4.0f, 4.0f, 4.0f)));

	const String source_path = "user://gsplatworld_importer_resident_uncompressed_source.gsplatworld";
	const String save_base_path = "user://gsplatworld_importer_resident_uncompressed";
	const String imported_path = save_base_path + ".gsplatworld";

	ResourceFormatSaverGaussianSplatWorld world_saver;
	const Error save_err = world_saver.save_resident_uncompressed(source_world, source_path);
	CHECK_MESSAGE(save_err == OK, "Saving resident-uncompressed gsplatworld source should succeed.");
	if (save_err != OK) {
		return;
	}

	Ref<FileAccess> source_file = FileAccess::open(source_path, FileAccess::READ);
	CHECK(source_file.is_valid());
	if (source_file.is_valid()) {
		source_file->seek(8); // magic + version
		const uint32_t flags = source_file->get_32();
		CHECK_MESSAGE((flags & (1u << 4u)) == 0u, "Resident-uncompressed source must not set compression flag.");
		CHECK_MESSAGE((flags & (1u << 5u)) != 0u, "Resident-uncompressed source must set resident payload flag.");
	}

	Ref<ResourceImporterGSplatWorld> importer;
	importer.instantiate();
	HashMap<StringName, Variant> options;
	options[StringName(ResourceImporterGSplatWorld::OPTION_WORLD_FORMAT)] = int(ResourceImporterGSplatWorld::OUTPUT_FORMAT_STREAMABLE); // the case is about the old output
	Variant import_metadata_variant;
	const Error import_err = importer->import(ResourceUID::INVALID_ID, source_path, save_base_path, options,
			nullptr, nullptr, &import_metadata_variant);
	CHECK_MESSAGE(import_err == OK, "Importer should accept valid resident-uncompressed gsplatworld payloads.");

	Ref<GaussianSplatWorld> imported_world = ResourceLoader::load(imported_path, "GaussianSplatWorld");
	CHECK_MESSAGE(imported_world.is_valid(), "Imported resident-uncompressed gsplatworld should be loadable.");
	CHECK(import_metadata_variant.get_type() == Variant::DICTIONARY);
	if (import_metadata_variant.get_type() == Variant::DICTIONARY) {
		Dictionary import_metadata = import_metadata_variant;
		CHECK(String(import_metadata.get(StringName("payload_mode"), String())) == String("resident_only"));
		CHECK_FALSE(bool(import_metadata.get(StringName("streamable"), true)));
		CHECK_FALSE(bool(import_metadata.get(StringName("compressed"), true)));
		CHECK(String(import_metadata.get(StringName("resident_only_reason"), String())) ==
				String("explicit_resident_payload"));
	}
	if (imported_world.is_valid()) {
		CHECK(imported_world->has_resident_gaussian_data());
		CHECK_FALSE(imported_world->has_chunk_payload_source());
		CHECK_FALSE(imported_world->is_streamable_payload());
		CHECK(imported_world->get_payload_mode() == String("resident_only"));
	}

	_remove_user_file(source_path);
	_remove_user_file(imported_path);
}

// #714: the importer's final-output copy (`_copy_binary_file`) must be
// crash-atomic like every other final-output saver -- an interrupted copy must
// never destroy a pre-existing destination file.
//
// Deterministic discriminator (no fault injection, only the public `import()`):
// import a .gsplatworld whose import destination resolves to the source file
// itself (`p_save_path + ".gsplatworld" == p_source_file`). This is the sharpest
// form of the truncate-on-open hazard the atomic routing removes.
//   - BASE (direct `FileAccess::open(dest, WRITE)`): opening the destination for
//     write truncates it to zero BEFORE the copy reads a single byte -- and the
//     destination IS the source, so the payload is gone. The copy then produces an
//     empty output that fails to load, and `import()` removes it: the file is
//     destroyed. The survival assertions FAIL. (Red on origin/master.)
//   - FIX (routed through `gs_atomic_file_write`): the copy streams into a temp
//     sibling and only replaces the destination once the whole copy has succeeded,
//     so the source is read intact and the file survives byte-for-byte (whether or
//     not the final replace-over-an-open-handle succeeds). The assertions PASS.
//
// Not tagged [MalformedCorpus]: the input is valid; the defect is a write-path
// atomicity bug, not a parser-hardening gap.
TEST_CASE("[GaussianSplatting][Importer] gsplatworld importer copy is crash-atomic (an interrupted in-place copy preserves the file) (#714)") {
    Ref<GaussianData> data;
    data.instantiate();
    data->resize(2);

    PackedVector3Array positions;
    positions.push_back(Vector3(0.0f, 0.0f, 0.0f));
    positions.push_back(Vector3(1.0f, 0.0f, 0.0f));
    data->set_positions(positions);

    PackedVector3Array scales;
    scales.push_back(Vector3(1.0f, 1.0f, 1.0f));
    scales.push_back(Vector3(1.0f, 1.0f, 1.0f));
    data->set_scales(scales);

    TypedArray<Quaternion> rotations;
    rotations.push_back(Quaternion(0.0f, 0.0f, 0.0f, 1.0f));
    rotations.push_back(Quaternion(0.0f, 0.0f, 0.0f, 1.0f));
    data->set_rotations(rotations);

    PackedFloat32Array opacities;
    opacities.push_back(1.0f);
    opacities.push_back(1.0f);
    data->set_opacities(opacities);

    PackedFloat32Array sh_dc;
    sh_dc.push_back(1.0f);
    sh_dc.push_back(0.0f);
    sh_dc.push_back(0.0f);
    sh_dc.push_back(0.0f);
    sh_dc.push_back(1.0f);
    sh_dc.push_back(0.0f);
    data->set_spherical_harmonics(sh_dc);

    Ref<GaussianSplatWorld> source_world;
    source_world.instantiate();
    source_world->set_gaussian_data(data);
    source_world->set_bounds(AABB(Vector3(-1.0f, -1.0f, -1.0f), Vector3(4.0f, 4.0f, 4.0f)));

    // save_path = p_save_path + ".gsplatworld", so the destination equals the
    // source file when p_save_path is the source path minus its extension.
    const String save_base_path = "user://gsplatworld_importer_inplace_atomic";
    const String source_path = save_base_path + ".gsplatworld";

    Error save_err = ResourceSaver::save(source_world, source_path);
    CHECK_MESSAGE(save_err == OK, "Saving source gsplatworld should succeed.");
    if (save_err != OK) {
        _remove_user_file(source_path);
        return;
    }

    // Snapshot the good on-disk bytes before the (in-place) import.
    PackedByteArray original;
    {
        Ref<FileAccess> f = FileAccess::open(source_path, FileAccess::READ);
        if (f.is_null()) {
            FAIL("Fixture .gsplatworld must be readable before the in-place import.");
            _remove_user_file(source_path);
            return;
        }
        const uint64_t len = f->get_length();
        original.resize(len);
        if (len > 0) {
            f->get_buffer(original.ptrw(), len);
        }
    }
    REQUIRE_MESSAGE(original.size() > 0,
            "Fixture must be non-empty, or the byte-survival assertion below cannot discriminate.");

    Ref<ResourceImporterGSplatWorld> importer;
    importer.instantiate();

    HashMap<StringName, Variant> options;
    options[StringName(ResourceImporterGSplatWorld::OPTION_WORLD_FORMAT)] = int(ResourceImporterGSplatWorld::OUTPUT_FORMAT_STREAMABLE); // the case is about the old output
    // Return value intentionally ignored: the invariant is about the file, not
    // whether the (in-place) import reports success. On the atomic path the final
    // replace-over-an-open-source-handle may or may not succeed; either way the
    // pre-existing bytes must survive.
    importer->import(ResourceUID::INVALID_ID, source_path, save_base_path, options, nullptr, nullptr, nullptr);

    PackedByteArray after;
    const bool still_exists = FileAccess::exists(source_path);
    if (still_exists) {
        Ref<FileAccess> f = FileAccess::open(source_path, FileAccess::READ);
        if (!f.is_null()) {
            const uint64_t len = f->get_length();
            after.resize(len);
            if (len > 0) {
                f->get_buffer(after.ptrw(), len);
            }
        }
    }

    CHECK_MESSAGE(still_exists,
            "#714: an interrupted/failed final-output copy must not delete the destination file.");
    CHECK_MESSAGE(after == original,
            "#714: the importer copy must be crash-atomic -- the pre-existing destination must survive "
            "byte-intact; a direct truncating write destroys it.");

    // Best-effort cleanup of the fixture and any atomic temp/backup siblings.
    _remove_user_file(source_path);
    {
        Ref<DirAccess> da = DirAccess::create(DirAccess::ACCESS_USERDATA);
        if (da.is_valid()) {
            const String prefix = String(source_path).get_file();
            da->list_dir_begin();
            for (String name = da->get_next(); !name.is_empty(); name = da->get_next()) {
                if (!da->current_is_dir() &&
                        (name.begins_with(prefix + ".tmp.") || name.begins_with(prefix + ".bak."))) {
                    da->remove(name);
                }
            }
            da->list_dir_end();
        }
    }
}

TEST_CASE("[GaussianSplatting][Importer] GaussianSplatAsset save_to_file rejects empty assets") {
    Ref<GaussianSplatAsset> asset;
    asset.instantiate();

    const String output_path = "user://gaussian_asset_empty_save.ply";
    const Error save_err = asset->save_to_file(output_path);
    CHECK_MESSAGE(save_err == ERR_INVALID_DATA,
            "save_to_file should return ERR_INVALID_DATA when asset has no splat payload");
    _remove_user_file(output_path);
}

TEST_CASE("[GaussianSplatting][Importer] GaussianSplatAsset unloaded getters remain safe and empty") {
    Ref<GaussianSplatAsset> asset;
    asset.instantiate();

    CHECK_FALSE(asset->is_loaded());
    CHECK_EQ(asset->get_splat_count(), uint32_t(0));

    CHECK(asset->get_positions().is_empty());
    CHECK(asset->get_position_vectors().is_empty());
    CHECK(asset->get_colors().is_empty());
    CHECK(asset->get_scales().is_empty());
    CHECK(asset->get_scale_vectors().is_empty());
    CHECK(asset->get_rotations().is_empty());
    CHECK_EQ(asset->get_rotation_quaternions().size(), 0);
    CHECK(asset->get_sh_dc_coefficients().is_empty());
    CHECK(asset->get_sh_first_order_coefficients().is_empty());
    CHECK(asset->get_sh_high_order_coefficients().is_empty());
    CHECK(asset->get_spherical_harmonics_buffer().is_empty());
    CHECK(asset->get_opacity_logits().is_empty());
    CHECK(asset->get_opacities().is_empty());
    CHECK(asset->get_palette_ids().is_empty());
    CHECK(asset->get_palette_ids_buffer().is_empty());
    CHECK(asset->get_painterly_flags().is_empty());
    CHECK(asset->get_painterly_flags_buffer().is_empty());
    CHECK(asset->get_brush_override_ids().is_empty());
    CHECK(asset->get_brush_override_ids_buffer().is_empty());
    CHECK(asset->get_normals().is_empty());
    CHECK(asset->get_normal_vectors().is_empty());
    CHECK(asset->get_brush_axes().is_empty());
    CHECK(asset->get_brush_axes_vector2().is_empty());
    CHECK(asset->get_stroke_ages().is_empty());
    CHECK(asset->get_stroke_ages_buffer().is_empty());

    CHECK(asset->get_gaussian_data().is_null());
}

TEST_CASE("[GaussianSplatting][Importer] GaussianSplatAsset save_to_file persists loadable payloads") {
    const String source_path = "user://test_roundtrip_source.ply";
    const String output_path = "user://gaussian_asset_save_roundtrip.ply";

    {
        Error write_err = _write_minimal_ascii_ply(source_path);
        CHECK_MESSAGE(write_err == OK, "Failed to write synthetic PLY fixture for save_to_file test");
        if (write_err != OK) {
            return;
        }
    }

    Ref<GaussianSplatAsset> asset;
    asset.instantiate();
    const Error load_err = asset->load_from_file(source_path);
    CHECK_MESSAGE(load_err == OK, "Fixture PLY should load into GaussianSplatAsset before save_to_file");
    if (load_err != OK) {
        _remove_user_file(source_path);
        return;
    }

    PackedInt32Array brush_override_ids;
    brush_override_ids.resize(asset->get_splat_count());
    if (brush_override_ids.size() > 0) {
        int32_t *ptr = brush_override_ids.ptrw();
        for (int i = 0; i < brush_override_ids.size(); i++) {
            ptr[i] = (i * 37) % 65536;
        }
        asset->set_brush_override_ids(brush_override_ids);
        CHECK_EQ(asset->get_painterly_flags_buffer()[0], brush_override_ids[0]);
    }

    // #1170: painterly columns are opt-in; this case asserts they round-trip.
    const Error save_err = asset->save_to_file(output_path, true);
    CHECK_MESSAGE(save_err == OK, "save_to_file should persist GaussianData-backed assets");
    CHECK_MESSAGE(FileAccess::exists(output_path), "save_to_file should produce an output file");
    if (save_err != OK || !FileAccess::exists(output_path)) {
        _remove_user_file(output_path);
        return;
    }

    Ref<GaussianSplatAsset> reloaded;
    reloaded.instantiate();
    const Error reload_err = reloaded->load_from_file(output_path);
    CHECK_MESSAGE(reload_err == OK, "Saved output should be loadable through GaussianSplatAsset::load_from_file");
    if (reload_err == OK) {
        CHECK_MESSAGE(reloaded->get_splat_count() == asset->get_splat_count(),
                "Roundtripped asset should preserve splat_count");
        PackedInt32Array reloaded_brush_override_ids = reloaded->get_brush_override_ids_buffer();
        CHECK_EQ(reloaded_brush_override_ids.size(), brush_override_ids.size());
        if (!brush_override_ids.is_empty() && reloaded_brush_override_ids.size() == brush_override_ids.size()) {
            CHECK_EQ(reloaded_brush_override_ids[0], brush_override_ids[0]);
            CHECK_EQ(reloaded->get_painterly_flags_buffer()[0], brush_override_ids[0]);
            CHECK_EQ(reloaded_brush_override_ids[brush_override_ids.size() - 1], brush_override_ids[brush_override_ids.size() - 1]);
        }
    }

    _remove_user_file(source_path);
    _remove_user_file(output_path);
}

// ============================================================================
// Thumbnail Customization Tracking Tests
// ============================================================================

TEST_CASE("[GaussianSplatting][Editor] Thumbnail style change triggers custom_settings flag") {
    GaussianImportDialog *dialog = memnew(GaussianImportDialog);

    // Configure dialog with default "desktop" preset
    Ref<GaussianSplatAsset> asset;
    asset.instantiate();
    asset->set_import_quality_preset("desktop");
    asset->set_source_path("res://test_splats.ply");

    Dictionary metadata;
    Dictionary baseline_options;
    baseline_options[StringName("quality/preset")] = String("desktop");
    baseline_options[StringName("preview/thumbnail_style")] = 0; // THUMBNAIL_STYLE_COLOR
    baseline_options[StringName("preview/thumbnail_size")] = 128;
    metadata[StringName("options")] = baseline_options;
    asset->set_import_metadata(metadata);

    dialog->configure_for_file("res://test_splats.ply", asset, true, Dictionary());

    // Initially should not be custom
    // Note: The custom_settings flag depends on whether any setting differs from preset defaults
    // For a fresh dialog configured with matching preset, it should be false
    (void)dialog->get_configuration();

    // Now configure with a different thumbnail style
    Dictionary style_override;
    style_override[StringName("preview/thumbnail_style")] = int(GaussianThumbnailGenerator::THUMBNAIL_STYLE_HEATMAP);
    dialog->configure_for_file("res://test_splats.ply", asset, true, style_override);

    GaussianImportDialog::ImportConfiguration modified_config = dialog->get_configuration();

    // If the style differs from the preset default, custom_settings should be true
    const GaussianImportPresetDefinition &preset = gaussian_get_import_preset_by_name("desktop");
    if (int(GaussianThumbnailGenerator::THUMBNAIL_STYLE_HEATMAP) != preset.thumbnail_style) {
        CHECK_MESSAGE(modified_config.custom_settings == true,
                "Changing thumbnail_style should trigger custom_settings=true when different from preset default");
    }

    memdelete(dialog);
}

TEST_CASE("[GaussianSplatting][Editor] Thumbnail size change triggers custom_settings flag") {
    GaussianImportDialog *dialog = memnew(GaussianImportDialog);

    Ref<GaussianSplatAsset> asset;
    asset.instantiate();
    asset->set_import_quality_preset("desktop");
    asset->set_source_path("res://test_splats.ply");

    Dictionary metadata;
    Dictionary baseline_options;
    baseline_options[StringName("quality/preset")] = String("desktop");
    baseline_options[StringName("preview/thumbnail_size")] = 128;
    metadata[StringName("options")] = baseline_options;
    asset->set_import_metadata(metadata);

    dialog->configure_for_file("res://test_splats.ply", asset, true, Dictionary());

    // Apply override with different thumbnail size
    const GaussianImportPresetDefinition &preset = gaussian_get_import_preset_by_name("desktop");
    int different_size = preset.default_thumbnail_size != 256 ? 256 : 64;

    Dictionary size_override;
    size_override[StringName("preview/thumbnail_size")] = different_size;
    dialog->configure_for_file("res://test_splats.ply", asset, true, size_override);

    GaussianImportDialog::ImportConfiguration config = dialog->get_configuration();
    CHECK_MESSAGE(config.thumbnail_size == different_size,
            "Dialog should apply thumbnail_size override correctly");
    CHECK_MESSAGE(config.custom_settings == true,
            "Changing thumbnail_size should trigger custom_settings=true when different from preset default");

    memdelete(dialog);
}

TEST_CASE("[GaussianSplatting][Editor] Disabling thumbnail generation triggers custom_settings flag") {
    GaussianImportDialog *dialog = memnew(GaussianImportDialog);

    Ref<GaussianSplatAsset> asset;
    asset.instantiate();
    asset->set_import_quality_preset("desktop");
    asset->set_source_path("res://test_splats.ply");

    Dictionary metadata;
    Dictionary baseline_options;
    baseline_options[StringName("quality/preset")] = String("desktop");
    baseline_options[StringName("preview/generate_thumbnail")] = true;
    metadata[StringName("options")] = baseline_options;
    asset->set_import_metadata(metadata);

    // Configure with generate_thumbnail = false
    Dictionary thumb_override;
    thumb_override[StringName("preview/generate_thumbnail")] = false;
    dialog->configure_for_file("res://test_splats.ply", asset, true, thumb_override);

    GaussianImportDialog::ImportConfiguration config = dialog->get_configuration();
    CHECK_MESSAGE(config.generate_thumbnail == false,
            "Dialog should apply generate_thumbnail override correctly");
    // Presets default to generate_thumbnail = true, so disabling it should trigger custom
    CHECK_MESSAGE(config.custom_settings == true,
            "Setting generate_thumbnail=false should trigger custom_settings=true");

    memdelete(dialog);
}

TEST_CASE("[GaussianSplatting][Editor] Import dialog handles SPZ source paths") {
    GaussianImportDialog *dialog = memnew(GaussianImportDialog);

    Ref<GaussianSplatAsset> asset;
    asset.instantiate();
    asset->set_import_quality_preset("desktop");
    asset->set_source_path("res://test_splats.spz");

    Dictionary metadata;
    metadata[StringName("source_format")] = "spz";
    metadata[StringName("quality_preset")] = String("desktop");
    asset->set_import_metadata(metadata);

    dialog->configure_for_file("res://test_splats.spz", asset, true, Dictionary());

    CHECK(dialog->get_source_path() == "res://test_splats.spz");

    GaussianImportDialog::ImportConfiguration config = dialog->get_configuration();
    CHECK(config.preset == "desktop");

    memdelete(dialog);
}

TEST_CASE("[GaussianSplatting][Editor] Import settings dialog loads sidecar params") {
    const String source_path = "user://gaussian_import_settings_sidecar_fixture.ply";
    Dictionary options;
    options[StringName("quality/preset")] = String("ultra");
    options[StringName("quality/max_splats")] = 12345;
    options[StringName("compression/quantize_positions")] = true;

    const Error write_err = _write_import_sidecar(source_path, options);
    CHECK_MESSAGE(write_err == OK, "Failed to write synthetic .import sidecar for settings dialog test");

    Dictionary loaded = GaussianImportSettingsDialog::load_import_options_from_sidecar(source_path);
    CHECK(String(loaded.get(StringName("quality/preset"), String())) == String("ultra"));
    CHECK(int(loaded.get(StringName("quality/max_splats"), -1)) == 12345);
    CHECK(bool(loaded.get(StringName("compression/quantize_positions"), false)) == true);

    _remove_user_file(source_path + ".import");
}

TEST_CASE("[GaussianSplatting][Editor] Import settings dialog ignores missing sidecar") {
    const String source_path = "user://gaussian_import_settings_missing_sidecar_fixture.ply";
    _remove_user_file(source_path + ".import");

    Dictionary loaded = GaussianImportSettingsDialog::load_import_options_from_sidecar(source_path);
    CHECK(loaded.is_empty());
}

TEST_CASE("[GaussianSplatting][Editor] Advanced import settings reimport refreshes inspector, preview, and stats") {
    // This case used to return early whenever EditorNode was absent, so it never
    // ran in the headless --test lane (#1298). Only the EditorInspector needs
    // EditorNode, and TestGaussianImportSettingsDialog records what the dialog
    // hands it instead; everything else here runs for real.
    const String source_path = "user://gaussian_import_settings_reimport_fixture.ply";

    Dictionary initial_options;
    initial_options[StringName("quality/preset")] = String("desktop");
    initial_options[StringName("quality/max_splats")] = 12345;
    initial_options[StringName("custom/preserve")] = String("alpha");
    initial_options[StringName("metadata/include_statistics")] = true;

    // Dictionary copies share storage; duplicate so the refresh does not rewrite the initial options.
    Dictionary refreshed_options = initial_options.duplicate();
    refreshed_options[StringName("quality/preset")] = String("ultra");
    refreshed_options[StringName("quality/max_splats")] = 54321;
    refreshed_options[StringName("custom/preserve")] = String("beta");

    TestGaussianImportSettingsDialog *dialog = memnew(TestGaussianImportSettingsDialog);
    dialog->current_import_options = initial_options;
    dialog->current_asset = _make_editor_test_asset(source_path, 3, initial_options,
            GaussianSplatAsset::COMPRESSION_POSITIONS, 1048576);

    dialog->open_settings(source_path);

    CHECK(String(dialog->_test_get_setting_value(StringName("quality/preset"))) == String("desktop"));
    CHECK(int(dialog->_test_get_setting_value(StringName("quality/max_splats"))) == 12345);
    if (dialog->_test_get_loaded_asset().is_null()) {
        FAIL("Import settings dialog should load the initial asset.");
        memdelete(dialog);
        return;
    }
    CHECK(dialog->_test_get_loaded_asset()->get_splat_count() == 3);
    CHECK(dialog->_test_get_stats_text().contains("Splats: 3"));
    CHECK(dialog->_test_get_stats_text().contains("Est. Memory: 1.0 MB"));

    CHECK(dialog->inspector_show_count == 1);
    CHECK_MESSAGE(dialog->inspector_settings == dialog->_test_get_settings_object(),
            "open_settings should hand the dialog's settings object to the inspector.");
    CHECK_MESSAGE(_settings_expose_editor_property(dialog->inspector_settings, StringName("quality/max_splats")),
            "Import settings inspector should expose quality/max_splats.");
    if (dialog->inspector_settings) {
        CHECK(int(dialog->inspector_settings->get(StringName("quality/max_splats"))) == 12345);
    }
    dialog->_test_set_setting_value(StringName("quality/max_splats"), 22222);

    dialog->current_import_options = refreshed_options;
    dialog->current_asset = _make_editor_test_asset(source_path, 5, refreshed_options,
            GaussianSplatAsset::COMPRESSION_POSITIONS | GaussianSplatAsset::COMPRESSION_COLORS, 2097152);

    dialog->_test_reimport_now();

    CHECK(dialog->reimport_request_count == 1);
    CHECK_MESSAGE(dialog->inspector_show_count == 2, "Reimport should refresh the inspector.");
    CHECK(dialog->last_importer_name == "gaussian_splat_ply");
    REQUIRE_MESSAGE(dialog->last_reimport_params.has(StringName("quality/max_splats")),
            "Reimport request should preserve the edited inspector value.");
    CHECK(int(dialog->last_reimport_params[StringName("quality/max_splats")]) == 22222);
    REQUIRE_MESSAGE(dialog->last_reimport_params.has(StringName("custom/preserve")),
            "Reimport request should preserve unexposed sidecar parameters.");
    CHECK(String(dialog->last_reimport_params[StringName("custom/preserve")]) == "alpha");
    CHECK(String(dialog->_test_get_setting_value(StringName("quality/preset"))) == String("ultra"));
    CHECK(int(dialog->_test_get_setting_value(StringName("quality/max_splats"))) == 54321);
    if (dialog->_test_get_loaded_asset().is_null()) {
        FAIL("Import settings dialog should refresh the loaded asset.");
        memdelete(dialog);
        return;
    }
    CHECK(dialog->_test_get_loaded_asset()->get_splat_count() == 5);
    CHECK(dialog->_test_get_stats_text().contains("Splats: 5"));
    CHECK(dialog->_test_get_stats_text().contains("Est. Memory: 2.0 MB"));

    GaussianSplatNode3D *preview_node = Object::cast_to<GaussianSplatNode3D>(dialog->find_child("ImportPreviewSplat", true, false));
    if (!preview_node) {
        FAIL("Import settings dialog should rebuild its preview splat node.");
        memdelete(dialog);
        return;
    }
    CHECK(preview_node->get_splat_asset() == dialog->_test_get_loaded_asset());

    memdelete(dialog);
}

TEST_CASE("[GaussianSplatting][Editor] Hot reload fans one watched source path out to all registered live nodes") {
    const String source_path = "user://hot_reload_fanout_fixture.ply";

    GaussianEditorPlugin *plugin = memnew(GaussianEditorPlugin);
    GaussianSplatNode3D *node_a = memnew(GaussianSplatNode3D);
    GaussianSplatNode3D *node_b = memnew(GaussianSplatNode3D);
    GaussianSplatNode3D *node_c = memnew(GaussianSplatNode3D);

    Ref<GaussianSplatAsset> asset_a = _make_editor_test_asset(source_path, 1, Dictionary());
    Ref<GaussianSplatAsset> asset_b = _make_editor_test_asset(source_path, 1, Dictionary());
    Ref<GaussianSplatAsset> asset_c = _make_editor_test_asset(source_path, 1, Dictionary());
    Ref<GaussianSplatAsset> refreshed_asset = _make_editor_test_asset(source_path, 2, Dictionary());

    node_a->set_splat_asset(asset_a);
    node_b->set_splat_asset(asset_b);
    node_c->set_splat_asset(asset_c);

    plugin->_test_track_hot_reload_source(source_path, Dictionary(), node_a->get_instance_id());
    plugin->_test_track_hot_reload_source(source_path, Dictionary(), node_b->get_instance_id());

    CHECK(plugin->_test_process_hot_reload_path_now(source_path, refreshed_asset));

    CHECK(node_a->get_splat_asset() == refreshed_asset);
    CHECK(node_b->get_splat_asset() == refreshed_asset);
    CHECK(node_c->get_splat_asset() == asset_c);

    memdelete(node_c);
    memdelete(node_b);
	memdelete(node_a);
	memdelete(plugin);
}

TEST_CASE("[GaussianSplatting][Editor] Plugin does not handle standalone renderer selections") {
	GaussianEditorPlugin *plugin = memnew(GaussianEditorPlugin);
	GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
	Ref<GaussianSplatAsset> asset;
	asset.instantiate();
	Ref<GaussianSplatRenderer> renderer;
	renderer.instantiate();

	CHECK(plugin->handles(node));
	CHECK(plugin->handles(asset.ptr()));
	CHECK_FALSE(plugin->handles(renderer.ptr()));

	memdelete(node);
	memdelete(plugin);
}

TEST_CASE("[GaussianSplatting][Editor] Hot reload leaves watched nodes unchanged when no refreshed asset is available") {
	const String source_path = "user://hot_reload_failure_fixture.ply";

	GaussianEditorPlugin *plugin = memnew(GaussianEditorPlugin);
	GaussianSplatNode3D *node_a = memnew(GaussianSplatNode3D);
	GaussianSplatNode3D *node_b = memnew(GaussianSplatNode3D);

	Ref<GaussianSplatAsset> asset_a = _make_editor_test_asset(source_path, 1, Dictionary());
	Ref<GaussianSplatAsset> asset_b = _make_editor_test_asset(source_path, 1, Dictionary());

	node_a->set_splat_asset(asset_a);
	node_b->set_splat_asset(asset_b);

	plugin->_test_track_hot_reload_source(source_path, Dictionary(), node_a->get_instance_id());
	plugin->_test_track_hot_reload_source(source_path, Dictionary(), node_b->get_instance_id());

	CHECK(plugin->_test_process_hot_reload_path_now(source_path, Ref<GaussianSplatAsset>()));

	CHECK(node_a->get_splat_asset() == asset_a);
	CHECK(node_b->get_splat_asset() == asset_b);

	memdelete(node_b);
	memdelete(node_a);
	memdelete(plugin);
}

// #698 -- the post-reimport re-resolve contract.
//
// `_import_from_path()` used to hold the raw `GaussianSplatNode3D *` it
// resolved at the top of the call across
// `EditorFileSystem::reimport_file_with_custom_parameters()`, which emits
// `resources_reimporting` / `resources_reimported` SYNCHRONOUSLY. A handler on
// those signals can close the scene and free the node, so every dereference
// after that call was a potential use-after-free — and the `if (current_node)`
// guarding them proved nothing, because a freed pointer still tests non-null.
//
// WHAT THIS CASE CAN AND CANNOT COVER. `_import_from_path()` is not reachable
// from a test: it returns ERR_UNCONFIGURED before doing anything when there is
// no `EditorFileSystem` singleton, and standing one up would require a full
// EditorNode. So this pins the half that is testable — that the re-resolve
// actually observes a free — while
// tests/ci/check_editor_node_pointer_lifetime.py pins the other half, that no
// raw node pointer is used past the re-entrant call at all. That guard reports
// 5 violations on the pre-fix tree and 0 after; neither artifact is sufficient
// alone, which is why both exist.
TEST_CASE("[GaussianSplatting][Editor] Re-resolving a node ObjectID observes a free that a null test cannot") {
	GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
	if (node == nullptr) {
		FAIL("could not allocate a GaussianSplatNode3D; the re-resolve contract cannot be exercised");
		return;
	}
	const ObjectID node_id = node->get_instance_id();

	// Live: the id resolves back to this very object, so a null result later
	// cannot be an artefact of the lookup never having worked.
	CHECK(GaussianEditorPlugin::_internal_resolve_splat_node(node_id) == node);

	// This is what a signal handler closing the scene does to the node the
	// caller is still holding a raw pointer to.
	memdelete(node);

	CHECK_MESSAGE(GaussianEditorPlugin::_internal_resolve_splat_node(node_id) == nullptr,
			"a freed node must not resolve; this is the only check that observes the free, "
			"which is why the post-reimport path must re-resolve rather than null-test");

	// An id that was never valid must also resolve to null rather than
	// tripping the ObjectDB lookup — `_import_from_path` builds exactly this
	// when nothing is selected.
	CHECK(GaussianEditorPlugin::_internal_resolve_splat_node(ObjectID()) == nullptr);
}

// #698, container half. The scalar re-resolve above was only one instance of
// the bug. `_process_hot_reload_for_watch()` captured the watched nodes into a
// `Vector<GaussianSplatNode3D *>` BEFORE `_import_from_path()` — which reaches
// the same synchronous reimport — and then dereferenced those entries after it,
// via `_apply_hot_reload_asset_to_nodes()`. A container does not extend the
// lifetime of the `T *` it stores, so this was the identical use-after-free
// with an index in front of it, and `watched_nodes.is_empty()` read as a
// liveness check while answering a question about the state before the reimport.
//
// The fix re-collects the live set from the ObjectIDs after the barrier. This
// case pins the mechanism that re-collection depends on — that a freed node is
// actually DROPPED, not carried forward — which is the part a static guard
// cannot see. That no raw container survives the barrier at all is enforced by
// tests/ci/check_editor_node_pointer_lifetime.py, which reports 3 container
// violations on the pre-fix tree (:837, :838, :843) and 0 after.
TEST_CASE("[GaussianSplatting][Editor] Re-collecting watched hot-reload nodes drops one freed mid-flight") {
	const String source_path = "user://hot_reload_freed_node_fixture.ply";

	GaussianEditorPlugin *plugin = memnew(GaussianEditorPlugin);
	GaussianSplatNode3D *survivor = memnew(GaussianSplatNode3D);
	GaussianSplatNode3D *doomed = memnew(GaussianSplatNode3D);
	if (plugin == nullptr || survivor == nullptr || doomed == nullptr) {
		FAIL("could not allocate the plugin/node fixture; the re-collect contract cannot be exercised");
		return;
	}

	Ref<GaussianSplatAsset> survivor_asset = _make_editor_test_asset(source_path, 1, Dictionary());
	Ref<GaussianSplatAsset> doomed_asset = _make_editor_test_asset(source_path, 1, Dictionary());
	Ref<GaussianSplatAsset> refreshed_asset = _make_editor_test_asset(source_path, 2, Dictionary());

	survivor->set_splat_asset(survivor_asset);
	doomed->set_splat_asset(doomed_asset);

	plugin->_test_track_hot_reload_source(source_path, Dictionary(), survivor->get_instance_id());
	plugin->_test_track_hot_reload_source(source_path, Dictionary(), doomed->get_instance_id());

	// Both are watched, so a later count of 1 cannot be an artefact of the
	// second registration never having taken.
	CHECK_MESSAGE(plugin->_test_hot_reload_node_id_count(source_path) == 2,
			"both nodes must be watched before the free, or the drop below proves nothing");

	// This is what a `resources_reimported` handler closing the scene does to a
	// node the hot-reload path already captured into its Vector.
	memdelete(doomed);

	CHECK(plugin->_test_process_hot_reload_path_now(source_path, refreshed_asset));

	CHECK_MESSAGE(plugin->_test_hot_reload_node_id_count(source_path) == 1,
			"re-collecting must drop the freed node's id; if it survived, the Vector would still "
			"hand a dangling GaussianSplatNode3D * to _apply_hot_reload_asset_to_nodes()");
	CHECK_MESSAGE(survivor->get_splat_asset() == refreshed_asset,
			"the surviving watched node must still receive the refreshed asset — dropping the freed "
			"entry must not cost the live ones their hot reload");

	memdelete(survivor);
	memdelete(plugin);
}

TEST_CASE("[GaussianSplatting][Importer][WorldIO][WorldSH4][MalformedCorpus] authentic SH0-4 imports preserve "
          "coefficients and reject unsupported degrees atomically")
{
	ResourceFormatSaverGaussianSplatWorld saver;
	ResourceFormatLoaderGaussianSplatWorld loader;
	Ref<ResourceImporterGSplatWorld> importer;
	importer.instantiate();
	HashMap<StringName, Variant> options;
	options[StringName(ResourceImporterGSplatWorld::OPTION_WORLD_FORMAT)] = int(ResourceImporterGSplatWorld::OUTPUT_FORMAT_STREAMABLE); // the case is about the old output
	for (uint32_t degree = 0u; degree <= 4u; ++degree) {
		const uint32_t first = degree ? 3u : 0u;
		const uint32_t high = degree >= 2u ? (degree + 1u) * (degree + 1u) - 4u : 0u;
		for (bool hlod : {false, true}) {
			LocalVector<Gaussian> gaussians;
			LocalVector<Vector3> sh;
			gaussians.resize(3u);
			sh.resize(3u * high);
			for (uint32_t i = 0; i < 3u; ++i) {
				Gaussian &g = gaussians[i];
				g.position = Vector3(real_t(i), 1, 2);
				g.scale = Vector3(0.0625f, 0.125f, 0.25f);
				g.rotation = Quaternion();
				g.opacity = 0.25f * (i + 1u);
				g.sh_dc = Color(0.125f, -0.25f, 0.5f, 1);
				g.render_meta = gaussian_set_dc_encoding(0u, i == 1u ? GAUSSIAN_DC_ENCODING_LINEAR_RGB
				                                                     : GAUSSIAN_DC_ENCODING_LEGACY_BIAS);
				for (uint32_t j = 0; j < first; ++j) {
					g.sh_1[j] = Vector3(0.03125f, -0.015625f, 0.0625f) * real_t(1u + i * 3u + j);
				}
				for (uint32_t j = 0; j < high; ++j) {
					sh[i * high + j] = Vector3(0.00390625f, -0.0078125f, 0.015625f) * real_t(1u + i * high + j);
				}
			}
			Ref<GaussianData> data;
			data.instantiate();
			data->set_gaussian_payload(gaussians, sh, first, high, false, false);
			CHECK(data->get_sh_degree() == degree);
			Ref<GaussianSplatWorld> world;
			world.instantiate();
			world->set_gaussian_data(data);
			if (hlod && world->bake_hlod() != OK) {
				FAIL("authentic importer HLOD producer");
				return;
			}
			for (int mode = 0; mode < 3; ++mode) {
				INFO(degree, hlod, mode);
				const auto save_mode =
				        mode == 0   ? ResourceFormatSaverGaussianSplatWorld::SAVE_PAYLOAD_STREAMABLE_UNCOMPRESSED
				        : mode == 1 ? ResourceFormatSaverGaussianSplatWorld::SAVE_PAYLOAD_RESIDENT_UNCOMPRESSED
				                    : ResourceFormatSaverGaussianSplatWorld::SAVE_PAYLOAD_RESIDENT_COMPRESSED;
				const String base = OS::get_singleton()->get_temp_path().path_join(
				        "godotgs_sh_admission_import_" + itos(OS::get_singleton()->get_ticks_usec()));
				const String source_path = base + "_source.gsplatworld";
				const String output_base = base + "_destination";
				const String output_path = output_base + ".gsplatworld";
				if (saver.save_with_payload_mode(world, source_path, save_mode) != OK) {
					FAIL("authentic importer source save");
					return;
				}
				const PackedByteArray original = FileAccess::get_file_as_bytes(source_path);
				if (original.size() < 20) {
					FAIL("source header and payload");
					return;
				}
				Variant metadata;
				const Error imported = importer->import(ResourceUID::INVALID_ID, source_path, output_base, options,
				                                        nullptr, nullptr, &metadata);
				if (imported != OK || metadata.get_type() != Variant::DICTIONARY) {
					FAIL("valid producer sibling must import");
					return;
				}
				CHECK(FileAccess::get_file_as_bytes(source_path) == original);
				const PackedByteArray destination = FileAccess::get_file_as_bytes(output_path);
				if (destination.size() < 20) {
					FAIL("validated import destination");
					return;
				}
				if (hlod) {
					CHECK(destination == original); // current rule is copied, not re-baked
				}
				Error load_error = ERR_BUG;
				Ref<GaussianSplatWorld> loaded = loader.load_resident(output_path, &load_error);
				if (load_error != OK || loaded.is_null() || loaded->get_gaussian_data().is_null()) {
					FAIL("imported supported SH payload loads resident");
					return;
				}
				CHECK(loaded->has_hlod_tree()); // plain sources follow the existing actual bake path
				CHECK(loaded->get_sh_degree() == degree);
				const char *modes[] = {"streamable_uncompressed", "resident_only", "resident_only"};
				CHECK(String(Dictionary(metadata)["payload_mode"]) == String(modes[mode]));
				CHECK(bool(Dictionary(metadata)["compressed"]) == (mode == 2));
				CHECK(bool(Dictionary(metadata)["streamable"]) == (mode == 0));
				CHECK(bool(destination[8] & (1u << 4u)) == (mode == 2));
				CHECK(bool(destination[8] & (1u << 5u)) == (mode != 0));
				GaussianData::SaveSnapshot got;
				if (loaded->get_gaussian_data()->capture_save_snapshot(got) != OK || got.get_gaussians().size() != 3 ||
				    got.get_sh_high_order().size() != int(3u * high)) {
					FAIL("complete imported coefficient extent");
					return;
				}
				CHECK(got.get_sh_degree() == degree);
				CHECK(got.get_sh_first_order_count() == first);
				CHECK(got.get_sh_high_order_count() == high);
				bool seen[3] = {};
				for (uint32_t i = 0; i < 3u; ++i) {
					uint32_t source_index = 3u;
					for (uint32_t j = 0; j < 3u; ++j) {
						if (got.get_gaussians()[i].position == gaussians[j].position) {
							source_index = j;
						}
					}
					if (source_index >= 3u) {
						FAIL("import preserves leaf identities");
						return;
					}
					CHECK_FALSE(seen[source_index]);
					seen[source_index] = true;
					CHECK(memcmp(&got.get_gaussians()[i], &gaussians[source_index], sizeof(Gaussian)) == 0);
					for (uint32_t j = 0; j < high; ++j) {
						CHECK(got.get_sh_high_order()[i * high + j] == sh[source_index * high + j]);
					}
				}
				loaded.unref();
				if (degree == 4u) {
					// Only negative fixtures mutate headers. Positive siblings above
					// are genuine saver outputs, including all 21 high-order vectors.
					for (uint32_t unsupported : {5u, UINT32_MAX}) {
						PackedByteArray mutated = original;
						uint8_t *bytes = mutated.ptrw();
						for (uint32_t b = 0; b < 4u; ++b) {
							bytes[16u + b] = uint8_t(unsupported >> (8u * b));
						}
						const String bad_path = base + "_invalid.gsplatworld";
						if (_write_binary_file(bad_path, mutated) != OK) {
							FAIL("write degree-only importer mutation");
							return;
						}
						ERR_PRINT_OFF;
						const Error rejected = importer->import(ResourceUID::INVALID_ID, bad_path, output_base, options,
						                                        nullptr, nullptr, nullptr);
						ERR_PRINT_ON;
						CHECK(rejected == ERR_FILE_CORRUPT);
						CHECK(FileAccess::get_file_as_bytes(output_path) == destination);
						CHECK(FileAccess::get_file_as_bytes(source_path) == original);
						CHECK(FileAccess::get_file_as_bytes(bad_path) == mutated);
						DirAccess::remove_absolute(bad_path);
					}
				}
				DirAccess::remove_absolute(output_path);
				DirAccess::remove_absolute(source_path);
			}
		}
	}
}

#endif // TOOLS_ENABLED
