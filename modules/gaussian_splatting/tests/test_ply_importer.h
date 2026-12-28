#pragma once

#include "test_macros.h"
#include "../io/ply_loader.h"
#include "../io/resource_importer_ply.h"
#include "../io/streaming_chunk_bake.h"
#include "../io/gaussian_splat_world_io.h"
#include "../core/gaussian_splat_world.h"
#include "../core/gaussian_splat_asset.h"
#include "synthetic_ply_writer.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_uid.h"
#include "core/os/os.h"
#include "core/templates/hash_map.h"
#include "core/templates/local_vector.h"

namespace {

// Minimal PLY file content for testing
const char *MINIMAL_PLY_CONTENT = R"(ply
format binary_little_endian 1.0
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
)";

String _make_ply_fixture_path(const String &p_prefix) {
    const uint64_t ticks = OS::get_singleton() ? OS::get_singleton()->get_ticks_usec() : 0;
    const String base_temp = OS::get_singleton() ? OS::get_singleton()->get_temp_path() : ".";
    return base_temp.path_join("godotgs_ply_fixture_" + p_prefix + "_" + itos(ticks) + ".ply");
}

void _remove_ply_fixture(const String &p_path) {
    DirAccess::remove_absolute(p_path);
}

} // namespace

struct PLYLoaderMemoryTestAccess {
    static void set_budget(uint64_t p_bytes) { PLYLoader::load_budget_override = p_bytes; }
    static uint64_t budget() { return PLYLoader::get_load_budget_bytes(); }
    static uint64_t peak_for_count(PLYLoader &p_loader, int p_count, uint64_t p_buffer_bytes) {
        p_loader.header.vertex_count = p_count;
        p_loader.header.sh_rest_per_channel = 24;
        return p_loader.get_decode_peak_bytes(p_buffer_bytes, 0);
    }
};

TEST_CASE("[GaussianSplatting][PLY] #762 compact PLY is refused before expanding past the load budget") {
    constexpr int vertex_count = 64;
    for (const bool binary : { true, false }) {
        CAPTURE(binary);
        const String path = _make_ply_fixture_path(binary ? "budget_binary" : "budget_ascii");
        Ref<FileAccess> file = FileAccess::open(path, FileAccess::WRITE);
        if (file.is_null()) {
            FAIL("Could not create compact PLY fixture");
            return;
        }
        file->store_string(vformat("ply\nformat %s 1.0\nelement vertex %d\n"
                                   "property uchar x\nproperty uchar y\nproperty uchar z\nend_header\n",
                binary ? "binary_little_endian" : "ascii", vertex_count));
        for (int i = 0; i < vertex_count; ++i) {
            if (binary) {
                file->store_8(i);
                file->store_8(0);
                file->store_8(0);
            } else {
                file->store_line(vformat("%d 0 0", i));
            }
        }
        file.unref();

        constexpr uint64_t small_budget = 1024;
        constexpr uint64_t splat_bytes = uint64_t(vertex_count) * sizeof(Gaussian);
        CHECK(FileAccess::get_size(path) < int64_t(small_budget));
        CHECK(splat_bytes > small_budget);
        // Even a budget that fits every expanded splat must pay for decoding.
        for (const uint64_t budget : { small_budget, splat_bytes }) {
            CAPTURE(budget);
            PLYLoader refused;
            PLYLoaderMemoryTestAccess::set_budget(budget);
            const Error error = refused.load_file(path);
            PLYLoaderMemoryTestAccess::set_budget(0);
            CHECK(error == ERR_OUT_OF_MEMORY);
            CHECK(refused.get_splat_count() == 0);
        }

        PLYLoader control;
        CHECK(control.load_file(path) == OK);
        CHECK(control.get_splat_count() == vertex_count);
        _remove_ply_fixture(path);
        DirAccess::remove_absolute(path.get_basename() + ".gsplatcache");
    }
}

TEST_CASE("[GaussianSplatting][PLY] #762 peak memory estimate holds at the PLY count limit") {
    constexpr int count = 1 << 30; // Largest vertex count parse_header accepts.
    constexpr uint64_t decode_bytes = 16ull * 1024 * 1024;
    constexpr uint64_t expected = uint64_t(count) * (sizeof(Gaussian) + 2 * 21 * sizeof(Vector3)) + decode_bytes;
    PLYLoader loader;
    CHECK(PLYLoaderMemoryTestAccess::peak_for_count(loader, count, decode_bytes) == expected);
    CHECK(PLYLoaderMemoryTestAccess::peak_for_count(loader, count, UINT64_MAX) == UINT64_MAX);
    // A machine may use at least half of its memory for a load, however full it is right now.
    const int64_t physical = OS::get_singleton()->get_memory_info().get("physical", -1);
    CHECK(PLYLoaderMemoryTestAccess::budget() >= (physical > 0 ? uint64_t(physical) / 2 : UINT64_MAX));
}

TEST_CASE("[GaussianSplatting][PLY] parse minimal binary PLY") {
    // Write test PLY to temp file
    const String path = _make_ply_fixture_path("minimal");

    // Create minimal PLY with header + binary data
    Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
    CHECK_MESSAGE(f.is_valid(), "Should create test PLY file");
    if (!f.is_valid()) return;

    f->store_string(MINIMAL_PLY_CONTENT);

    // Write 2 vertices of binary data (14 floats each = 56 bytes per vertex)
    // Vertex 0: position (0,0,0), scale (1,1,1), rotation identity (w,x,y,z), opacity 1, dc (1,0,0)
    float v0[14] = {0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f};
    f->store_buffer((const uint8_t *)v0, sizeof(v0));

    // Vertex 1: position (1,0,0), scale (1,1,1), rotation identity (w,x,y,z), opacity 1, dc (0,1,0)
    float v1[14] = {1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f};
    f->store_buffer((const uint8_t *)v1, sizeof(v1));
    f.unref();

    // Load using PLYLoader
    PLYLoader loader;
    Error err = loader.load_file(path);

    CHECK_MESSAGE(err == OK, "PLY load should succeed");

    Ref<GaussianData> data = loader.get_gaussian_data();
    CHECK_MESSAGE(data.is_valid(), "Data should be valid");
    if (data.is_valid()) {
        CHECK_EQ(data->get_count(), 2);

        if (data->get_count() >= 2) {
            // Check first gaussian
            CHECK(data->get_gaussian(0).position.is_equal_approx(Vector3(0, 0, 0)));

            // Check second gaussian
            CHECK(data->get_gaussian(1).position.is_equal_approx(Vector3(1, 0, 0)));
        }
    }

    // Cleanup
    _remove_ply_fixture(path);
}

TEST_CASE("[GaussianSplatting][PLY] parse ASCII PLY") {
    const String path = _make_ply_fixture_path("ascii");

    const char *ascii_ply = R"(ply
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
0.5 0.5 0.5 1.0 1.0 1.0 1.0 0.0 0.0 0.0 0.8 0.5 0.5 0.5
)";

    Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
    CHECK_MESSAGE(f.is_valid(), "Should create ASCII PLY file");
    if (!f.is_valid()) return;

    f->store_string(ascii_ply);
    f.unref();

    PLYLoader loader;
    Error err = loader.load_file(path);

    CHECK_MESSAGE(err == OK, "ASCII PLY load should succeed");

    Ref<GaussianData> data = loader.get_gaussian_data();
    CHECK_MESSAGE(data.is_valid(), "Data should be valid");
    if (data.is_valid()) {
        CHECK_EQ(data->get_count(), 1);

        if (data->get_count() >= 1) {
            CHECK(data->get_gaussian(0).position.is_equal_approx(Vector3(0.5f, 0.5f, 0.5f)));
        }
    }

    // Cleanup
    _remove_ply_fixture(path);
}

// #1185: the loader set (metadata-only) 2D mode whenever nx/ny/nz columns existed. Stock
// INRIA/3DGS PLYs carry those columns as zeros, so most imported scans were silently
// flagged 2D. The mode is now set only when the header declares it.
namespace {

String _ply_2d_mode_ascii(bool p_declare_2d_mode) {
    String text = "ply\nformat ascii 1.0\n";
    if (p_declare_2d_mode) {
        text += "comment gs_2d_mode\n";
    }
    text += "element vertex 1\n"
            "property float x\nproperty float y\nproperty float z\n"
            "property float nx\nproperty float ny\nproperty float nz\n"
            "property float scale_0\nproperty float scale_1\nproperty float scale_2\n"
            "property float rot_0\nproperty float rot_1\nproperty float rot_2\nproperty float rot_3\n"
            "property float opacity\n"
            "property float f_dc_0\nproperty float f_dc_1\nproperty float f_dc_2\n"
            "end_header\n"
            "0.5 0.5 0.5 0 0 0 1.0 1.0 1.0 1.0 0.0 0.0 0.0 0.8 0.5 0.5 0.5\n";
    return text;
}

bool _load_ply_text(const String &p_path, const String &p_text, Ref<GaussianData> &r_data) {
    Ref<FileAccess> f = FileAccess::open(p_path, FileAccess::WRITE);
    if (f.is_null()) {
        return false;
    }
    f->store_string(p_text);
    f.unref();
    PLYLoader loader;
    if (loader.load_file(p_path) != OK) {
        return false;
    }
    r_data = loader.get_gaussian_data();
    return r_data.is_valid() && r_data->get_count() == 1;
}

} // namespace

TEST_CASE("[GaussianSplatting][PLY] normal columns alone do not set 2D mode; a gs_2d_mode header comment does (#1185)") {
    SUBCASE("ASCII PLY with zero nx/ny/nz and no declaration stays 3D") {
        const String path = _make_ply_fixture_path("normals_undeclared");
        Ref<GaussianData> data;
        if (!_load_ply_text(path, _ply_2d_mode_ascii(false), data)) {
            _remove_ply_fixture(path);
            FAIL("ASCII PLY with undeclared normals must load one splat");
            return;
        }
        CHECK_FALSE(data->get_2d_mode());
        _remove_ply_fixture(path);
    }
    SUBCASE("ASCII PLY declaring gs_2d_mode is flagged 2D") {
        const String path = _make_ply_fixture_path("normals_declared");
        Ref<GaussianData> data;
        if (!_load_ply_text(path, _ply_2d_mode_ascii(true), data)) {
            _remove_ply_fixture(path);
            FAIL("ASCII PLY declaring gs_2d_mode must load one splat");
            return;
        }
        CHECK(data->get_2d_mode());
        _remove_ply_fixture(path);
    }
    SUBCASE("binary PLY with nx/ny/nz and no declaration stays 3D") {
        const String path = _make_ply_fixture_path("normals_binary");
        Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
        if (f.is_null()) {
            FAIL("cannot create the binary PLY fixture");
            return;
        }
        f->store_string("ply\nformat binary_little_endian 1.0\nelement vertex 1\n"
                        "property float x\nproperty float y\nproperty float z\n"
                        "property float nx\nproperty float ny\nproperty float nz\n"
                        "property float scale_0\nproperty float scale_1\nproperty float scale_2\n"
                        "property float rot_0\nproperty float rot_1\nproperty float rot_2\nproperty float rot_3\n"
                        "property float opacity\n"
                        "property float f_dc_0\nproperty float f_dc_1\nproperty float f_dc_2\n"
                        "end_header\n");
        const float v[17] = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f,
            1.0f, 1.0f, 0.0f, 0.0f };
        f->store_buffer((const uint8_t *)v, sizeof(v));
        f.unref();
        PLYLoader loader;
        REQUIRE(loader.load_file(path) == OK);
        Ref<GaussianData> data = loader.get_gaussian_data();
        if (data.is_null()) {
            _remove_ply_fixture(path);
            FAIL("binary PLY with undeclared normals must load");
            return;
        }
        CHECK_FALSE(data->get_2d_mode());
        _remove_ply_fixture(path);
    }
    SUBCASE("save_to_file declares the mode, so a 2D-flagged export round-trips") {
        Ref<GaussianData> source;
        source.instantiate();
        LocalVector<Gaussian> gaussians;
        gaussians.resize(1);
        gaussians[0].position = Vector3(1.0f, 2.0f, 3.0f);
        gaussians[0].scale = Vector3(0.1f, 0.1f, 0.1f);
        gaussians[0].rotation = Quaternion();
        gaussians[0].opacity = 0.5f;
        gaussians[0].normal = Vector3(0.0f, 0.0f, 1.0f);
        source->set_gaussians(gaussians);
        for (const bool flagged : { true, false }) {
            {
                ERR_PRINT_OFF; // set_2d_mode(true) warns once that the flag is metadata-only.
                source->set_2d_mode(flagged);
                ERR_PRINT_ON;
            }
            const String path = _make_ply_fixture_path(flagged ? "export_2d" : "export_3d");
            REQUIRE(source->save_to_file(path) == OK);
            PLYLoader loader;
            REQUIRE(loader.load_file(path) == OK);
            Ref<GaussianData> loaded = loader.get_gaussian_data();
            if (loaded.is_null()) {
                _remove_ply_fixture(path);
                FAIL("save_to_file() output must load back");
                return;
            }
            CHECK(loaded->get_2d_mode() == flagged);
            _remove_ply_fixture(path);
        }
    }
}

TEST_CASE("[GaussianSplatting][PLYLoader] Cache version mismatch forces re-parse") {
    // Write a minimal binary PLY fixture using the same pattern as other tests.
    const String ply_path = _make_ply_fixture_path("cache_version");

    {
        Ref<FileAccess> f = FileAccess::open(ply_path, FileAccess::WRITE);
        REQUIRE_MESSAGE(f.is_valid(), "Should create test PLY file");
        f->store_string(MINIMAL_PLY_CONTENT);
        float v0[14] = { 0, 0, 0, 1, 1, 1, 1, 0, 0, 0, 1, 1, 0, 0 };
        f->store_buffer((const uint8_t *)v0, sizeof(v0));
        float v1[14] = { 1, 0, 0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 1, 0 };
        f->store_buffer((const uint8_t *)v1, sizeof(v1));
    }

    // First load: parses PLY, writes .gsplatcache.
    {
        PLYLoader loader;
        Error err = loader.load_file(ply_path);
        CHECK_MESSAGE(err == OK, "Initial PLY load should succeed");
        CHECK(loader.get_splat_count() == 2);
    }

    // Tamper with the cache version: load the .gsplatcache, change version, re-save.
    // Use the format loader/saver directly because .gsplatcache is not a globally
    // recognised extension (by design — it's internal to PLYLoader).
    const String cache_path = ply_path.get_basename() + ".gsplatcache";
    if (FileAccess::exists(cache_path)) {
        ResourceFormatLoaderGaussianSplatWorld format_loader;
        Error load_err = OK;
        Ref<GaussianSplatWorld> world = format_loader.load_resident(cache_path, &load_err);
        REQUIRE_MESSAGE(world.is_valid(), "Cache should be a valid GaussianSplatWorld");

        Dictionary metadata = world->get_metadata();
        metadata[StringName("cache_version")] = 9999; // Wrong version
        world->set_metadata(metadata);
        ResourceFormatSaverGaussianSplatWorld format_saver;
        format_saver.save(world, cache_path);

        // Second load: cache should be rejected because of version mismatch.
        PLYLoader loader;
        Error err = loader.load_file(ply_path);
        CHECK_MESSAGE(err == OK, "PLY load should still succeed (re-parse fallback)");
        CHECK(loader.get_splat_count() == 2);

        Dictionary stats = loader.get_load_statistics();
        if (stats.has("cache_hit")) {
            CHECK_MESSAGE(!(bool)stats["cache_hit"], "Version-mismatched cache should not be a cache hit");
        }
    } else {
        MESSAGE("Cache file not created (caching may be disabled); skipping version guard test");
    }

    // Cleanup.
    _remove_ply_fixture(ply_path);
    DirAccess::remove_absolute(cache_path);
}

TEST_CASE("[GaussianSplatting][PLYLoader] Cache source path mismatch forces re-parse") {
    const String ply_path = _make_ply_fixture_path("cache_source_path");

    {
        Ref<FileAccess> f = FileAccess::open(ply_path, FileAccess::WRITE);
        REQUIRE_MESSAGE(f.is_valid(), "Should create test PLY file");
        f->store_string(MINIMAL_PLY_CONTENT);
        float v0[14] = { 0, 0, 0, 1, 1, 1, 1, 0, 0, 0, 1, 1, 0, 0 };
        f->store_buffer((const uint8_t *)v0, sizeof(v0));
        float v1[14] = { 1, 0, 0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 1, 0 };
        f->store_buffer((const uint8_t *)v1, sizeof(v1));
    }

    {
        PLYLoader loader;
        Error err = loader.load_file(ply_path);
        CHECK_MESSAGE(err == OK, "Initial PLY load should succeed");
        CHECK(loader.get_splat_count() == 2);
    }

    const String cache_path = ply_path.get_basename() + ".gsplatcache";
    if (FileAccess::exists(cache_path)) {
        ResourceFormatLoaderGaussianSplatWorld format_loader;
        Error load_err = OK;
        Ref<GaussianSplatWorld> world = format_loader.load_resident(cache_path, &load_err);
        REQUIRE_MESSAGE(world.is_valid(), "Cache should be a valid GaussianSplatWorld");

        Dictionary metadata = world->get_metadata();
        metadata[StringName("cache_source_path")] = ply_path + ".other";
        world->set_metadata(metadata);
        ResourceFormatSaverGaussianSplatWorld format_saver;
        format_saver.save_resident_uncompressed(world, cache_path);

        PLYLoader loader;
        Error err = loader.load_file(ply_path);
        CHECK_MESSAGE(err == OK, "PLY load should still succeed (re-parse fallback)");
        CHECK(loader.get_splat_count() == 2);

        Dictionary stats = loader.get_load_statistics();
        if (stats.has("cache_hit")) {
            CHECK_MESSAGE(!(bool)stats["cache_hit"], "Source-path-mismatched cache should not be a cache hit");
        }
    } else {
        MESSAGE("Cache file not created (caching may be disabled); skipping source path guard test");
    }

    _remove_ply_fixture(ply_path);
    DirAccess::remove_absolute(cache_path);
}

TEST_CASE("[GaussianSplatting][PLYLoader] Legacy sibling gsplatworld caches are ignored") {
    const String ply_path = _make_ply_fixture_path("legacy_cache_migration");

    {
        Ref<FileAccess> f = FileAccess::open(ply_path, FileAccess::WRITE);
        REQUIRE_MESSAGE(f.is_valid(), "Should create test PLY file");
        f->store_string(MINIMAL_PLY_CONTENT);
        float v0[14] = { 0, 0, 0, 1, 1, 1, 1, 0, 0, 0, 1, 1, 0, 0 };
        f->store_buffer((const uint8_t *)v0, sizeof(v0));
        float v1[14] = { 1, 0, 0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 1, 0 };
        f->store_buffer((const uint8_t *)v1, sizeof(v1));
    }

    {
        PLYLoader loader;
        Error err = loader.load_file(ply_path);
        CHECK_MESSAGE(err == OK, "Initial PLY load should succeed");
        CHECK(loader.get_splat_count() == 2);
    }

    const String cache_path = ply_path.get_basename() + ".gsplatcache";
    const String legacy_cache_path = ply_path.get_basename() + ".gsplatworld";

    if (FileAccess::exists(cache_path)) {
        DirAccess::remove_absolute(legacy_cache_path);
        REQUIRE_MESSAGE(DirAccess::rename_absolute(cache_path, legacy_cache_path) == OK,
                "Renaming the cache to the legacy .gsplatworld path should succeed");
        CHECK_FALSE(FileAccess::exists(cache_path));
        CHECK(FileAccess::exists(legacy_cache_path));

        PLYLoader loader;
        Error err = loader.load_file(ply_path);
        CHECK_MESSAGE(err == OK, "PLY load should re-parse raw data instead of accepting the legacy cache path");
        CHECK(loader.get_splat_count() == 2);

        Dictionary stats = loader.get_load_statistics();
        if (stats.has("cache_hit")) {
            CHECK_MESSAGE(!(bool)stats["cache_hit"], "Legacy sibling .gsplatworld files must not count as a cache hit");
        }

        CHECK_MESSAGE(FileAccess::exists(cache_path),
                "Raw re-parse should recreate the canonical .gsplatcache");
        CHECK_MESSAGE(FileAccess::exists(legacy_cache_path),
                "Ignoring the legacy sibling cache must not silently delete user-authored .gsplatworld files");
    } else {
        MESSAGE("Cache file not created (caching may be disabled); skipping legacy sibling-cache rejection test");
    }

    _remove_ply_fixture(ply_path);
    DirAccess::remove_absolute(cache_path);
    DirAccess::remove_absolute(legacy_cache_path);
}

TEST_CASE("[GaussianSplatting][PLY][MalformedCorpus] reject vertex_count out of int range") {
    const String path = _make_ply_fixture_path("oversized_count");

    const char *oversized_ply = R"(ply
format binary_little_endian 1.0
element vertex 9999999999
property float x
property float y
property float z
end_header
)";

    Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
    REQUIRE_MESSAGE(f.is_valid(), "Should create oversized PLY fixture");
    f->store_string(oversized_ply);
    f.unref();

    PLYLoader loader;
    Error err = loader.load_file(path);
    CHECK_MESSAGE(err == ERR_FILE_CORRUPT,
            "PLY with vertex_count beyond int range should be rejected");

    _remove_ply_fixture(path);
}

TEST_CASE("[GaussianSplatting][PLY][MalformedCorpus] reject under-cap vertex_count with truncated payload before allocating (binary, issue #583)") {
    // A hostile or truncated BINARY PLY can declare a vertex_count that is legal
    // under the 2^30 header cap (so parse_header accepts it) but whose payload
    // does not exist in the file. The pre-fix loader called
    // gaussian_data->resize(vertex_count) as its FIRST action in
    // parse_binary_data — allocating AND per-record initializing every declared
    // vertex — and only noticed the file was short on the SUBSEQUENT read. That
    // is an OOM/DoS: a tiny file forces a multi-GB allocation plus a ~100M-
    // iteration init loop before any error is returned.
    //
    // Discriminator (why this is RED on unmodified origin/master): the declared
    // count (100000) is far larger than the supplied payload (2 vertices). On the
    // pre-fix code the resize runs first, so even after the short read is
    // correctly detected and ERR_FILE_CORRUPT returned, get_splat_count() == 100000
    // — direct proof the allocation happened. The fix proves payload extent
    // BEFORE resize, so it rejects with the allocation never performed:
    // get_splat_count() == 0. A test that only asserted the error code would be
    // vacuous (base already returns ERR_FILE_CORRUPT here); the count assertion is
    // what discriminates over-allocate-then-fail from reject-before-allocate.
    const String path = _make_ply_fixture_path("undercap_truncated_binary");

    const char *truncated_header = R"(ply
format binary_little_endian 1.0
element vertex 100000
property float x
property float y
property float z
end_header
)";

    Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
    if (f.is_null()) {
        FAIL("Should create truncated-payload PLY fixture");
        return;
    }
    f->store_string(truncated_header);
    f->set_big_endian(false);
    // Only 2 real vertices (24 bytes) behind a header that claims 100000 (1.2 MB).
    for (int v = 0; v < 2; v++) {
        f->store_float(float(v));
        f->store_float(0.0f);
        f->store_float(0.0f);
    }
    f.unref();

    PLYLoader loader;
    Error err = loader.load_file(path);
    CHECK_MESSAGE(err == ERR_FILE_CORRUPT,
            "Binary PLY declaring more vertices than the payload can hold must be rejected");
    // Load-bearing regression assertion: the loader must NOT have resized
    // GaussianData to the declared count before proving the payload exists.
    CHECK_MESSAGE(loader.get_splat_count() == 0,
            "Loader must not allocate/initialize vertex_count records before proving payload extent (issue #583)");

    _remove_ply_fixture(path);
    DirAccess::remove_absolute(path.get_basename() + ".gsplatcache");
}

TEST_CASE("[GaussianSplatting][PLY][MalformedCorpus] reject under-cap vertex_count with truncated body before allocating (ASCII, issue #583)") {
    // ASCII companion to the binary extent test. parse_ascii_data also called
    // gaussian_data->resize(vertex_count) before reading any row, so a header
    // that declares a legal-under-cap count with only a couple of body rows
    // forced the same over-allocation. Rows are variable length, but each of the
    // vertex_count rows needs at least properties.size() bytes (one digit per
    // property is the smallest possible token), so a tiny body cannot satisfy a
    // huge declared count — reject before resize.
    //
    // Same discriminator as the binary case: base resizes to 100000 first, hits
    // EOF at row 2, returns ERR_FILE_CORRUPT with get_splat_count() == 100000; the
    // fix rejects before resize so get_splat_count() == 0.
    const String path = _make_ply_fixture_path("undercap_truncated_ascii");

    const char *truncated_ascii = R"(ply
format ascii 1.0
element vertex 100000
property float x
property float y
property float z
end_header
0.0 0.0 0.0
1.0 0.0 0.0
)";

    Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
    if (f.is_null()) {
        FAIL("Should create truncated ASCII PLY fixture");
        return;
    }
    f->store_string(truncated_ascii);
    f.unref();

    PLYLoader loader;
    Error err = loader.load_file(path);
    CHECK_MESSAGE(err == ERR_FILE_CORRUPT,
            "ASCII PLY declaring more vertices than the body can hold must be rejected");
    CHECK_MESSAGE(loader.get_splat_count() == 0,
            "ASCII loader must not allocate/initialize vertex_count records before proving payload extent (issue #583)");

    _remove_ply_fixture(path);
    DirAccess::remove_absolute(path.get_basename() + ".gsplatcache");
}

TEST_CASE("[GaussianSplatting][PLY][MalformedCorpus] reject under-cap vertex_count padded by a preceding element (ASCII, issue #583)") {
    // Follow-up to the ASCII extent test above. The pre-fix payload-extent check
    // measured `file_length - header_size`, counting EVERY byte after the header
    // toward the vertex requirement — including the data rows of a fixed-size
    // element declared BEFORE `vertex` (the issue #512 support tracked via
    // pre_vertex_row_count). So a hostile file could satisfy
    // properties.size() * vertex_count using a large PRECEDING element while
    // supplying almost no real vertex rows: the check passed, resize(vertex_count)
    // ran, and the multi-GB over-allocation #583 was meant to prevent happened
    // anyway (the short read was only noticed afterwards).
    //
    // Fixture: `element blob 6` whose six rows are heavily padded (their bytes
    // alone far exceed the 600-byte lower bound the 200 declared vertices need),
    // then `element vertex 200` with only ONE actual vertex row.
    //
    // Discriminator (why this is RED on the pre-fix code): the preceding bytes
    // push `file_length - header_size` past the requirement, so the pre-fix check
    // passes, resizes to 200, then hits EOF in the vertex loop and returns
    // ERR_FILE_CORRUPT with get_splat_count() == 200 — direct proof the allocation
    // happened. The fix consumes the six preceding rows FIRST and measures only
    // the bytes left for the vertex block (one short row), so it rejects before
    // resize: get_splat_count() == 0. Both paths return ERR_FILE_CORRUPT, so the
    // error code alone is vacuous here; the count assertion is what discriminates
    // preceding-element-padding-then-fail from reject-before-allocate.
    const String path = _make_ply_fixture_path("undercap_padded_preceding_ascii");

    const char *padded_header = R"(ply
format ascii 1.0
element blob 6
property float a
element vertex 200
property float x
property float y
property float z
end_header
)";

    Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
    if (f.is_null()) {
        FAIL("Should create preceding-element-padded ASCII PLY fixture");
        return;
    }
    f->store_string(padded_header);
    // Six data rows for `blob`, each padded to 120 chars. Together (>= 720 bytes,
    // ignoring newlines) they far exceed the 600-byte lower bound the 200 declared
    // vertices require — so the pre-fix check, which counted every post-header
    // byte, wrongly passed. These rows are consumed as preceding-element rows and
    // contribute NOTHING to the vertex block.
    const String padding = String("9").repeat(120);
    for (int r = 0; r < 6; r++) {
        f->store_line(padding);
    }
    // Exactly ONE real vertex row behind a header that claims 200.
    f->store_line("0.0 0.0 0.0");
    f.unref();

    PLYLoader loader;
    Error err = loader.load_file(path);
    CHECK_MESSAGE(err == ERR_FILE_CORRUPT,
            "ASCII PLY whose declared vertex count is only satisfiable via a preceding element's bytes must be rejected");
    // Load-bearing discriminator: the preceding element's rows must NOT count
    // toward the vertex-payload requirement, so the loader must reject before
    // resizing GaussianData to the declared count.
    CHECK_MESSAGE(loader.get_splat_count() == 0,
            "Preceding-element bytes must not satisfy the vertex-count payload check (issue #583)");

    _remove_ply_fixture(path);
    DirAccess::remove_absolute(path.get_basename() + ".gsplatcache");
}

TEST_CASE("[GaussianSplatting][PLY][MalformedCorpus] reject byte-sufficient but row-deficient ASCII payload before allocating (issue #767)") {
    // Residual left open by #583/#755: the ASCII payload-extent guard is a BYTE
    // proportionality lower bound (available_bytes >= properties.size() *
    // vertex_count), not a row/field-count proof. #583/#755 closed the
    // pre-vertex-element accounting hole; they did NOT prove the declared rows
    // exist. A hostile file can supply ENOUGH bytes but far fewer newline-
    // delimited rows — e.g. one long line of space-separated digits with NO line
    // breaks — so the byte check passes while only one row exists.
    //
    // Fixture: one property `x`, `element vertex 100000`, and a single line whose
    // length (100002 bytes) exceeds the 100000-byte lower bound the 100000
    // declared vertices need, but which contains ZERO newlines (one row).
    //
    // Discriminator (why this is RED on the pre-#767 code): the byte check passes
    // (100002 >= 100000), so parse_ascii_data runs gaussian_data->resize(100000)
    // as before, per-record-initializing 100000 phantom records; the row loop then
    // hits EOF after row 0 and returns ERR_FILE_CORRUPT with get_splat_count() ==
    // 100000 — direct proof of the bounded over-allocation. The #767 fix counts
    // the newlines in the vertex block first (0 < vertex_count-1) and rejects
    // BEFORE resize, so get_splat_count() == 0. Both paths return ERR_FILE_CORRUPT,
    // so the error code alone is vacuous here; the count assertion is what flips
    // over-allocate-then-fail vs reject-before-allocate.
    const String path = _make_ply_fixture_path("row_deficient_ascii_767");

    const char *header_text = R"(ply
format ascii 1.0
element vertex 100000
property float x
end_header
)";

    Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
    if (f.is_null()) {
        FAIL("Should create row-deficient ASCII PLY fixture");
        return;
    }
    f->store_string(header_text);
    // Single vertex-block line: "0 " repeated 50001 times == 100002 bytes, zero
    // newlines. store_string (not store_line) so NO trailing newline is added —
    // the whole vertex body is one row while the header claims 100000.
    f->store_string(String("0 ").repeat(50001));
    f.unref();

    PLYLoader loader;
    Error err = loader.load_file(path);
    CHECK_MESSAGE(err == ERR_FILE_CORRUPT,
            "ASCII PLY with enough bytes but too few newline-delimited rows must be rejected (issue #767)");
    // Load-bearing discriminator: bytes are not rows. The loader must prove the
    // rows exist (newline count) before resizing GaussianData to the declared
    // count, so a byte-padded single-line payload allocates nothing.
    CHECK_MESSAGE(loader.get_splat_count() == 0,
            "Byte-sufficient row-deficient ASCII payload must not allocate vertex_count records (issue #767)");

    _remove_ply_fixture(path);
    DirAccess::remove_absolute(path.get_basename() + ".gsplatcache");
}

TEST_CASE("[GaussianSplatting][PLY][MalformedCorpus] reject blank-line-padded ASCII payload that satisfies the newline count (issue #767)") {
    // Residual Codex flagged on #767's first revision: proving NEWLINES is not
    // proving FIELDS. The row-deficient case above defeats a byte-only guard with
    // a zero-newline single line; this case defeats a NEWLINE-only guard. A hostile
    // file puts every required byte on row 0, then appends vertex_count-1 BLANK
    // lines. Each blank line is one '\n' byte, so the payload satisfies BOTH the
    // byte lower bound AND newline_count >= vertex_count-1, yet only ONE row bears
    // fields. A newline-counting guard passes it, runs resize(vertex_count), and the
    // row parser rejects the first blank row AFTER the over-allocation.
    //
    // Fixture: one property `x`, `element vertex 100000`, body = one field-bearing
    // row "0" followed by 99999 blank lines == 100000 '\n' bytes (>= the 100000-byte
    // floor for P=1) and 100000 newlines (>= vertex_count-1 == 99999). It therefore
    // PASSES both the byte and the newline gates.
    //
    // Discriminator (RED on a newline-counting guard): newline_count 100000 >= 99999
    // so parse_ascii_data runs resize(100000) and the row loop hits the blank row 1
    // and returns ERR_FILE_CORRUPT with get_splat_count() == 100000 -- the bounded
    // over-allocation. The field-bearing guard proves only 1 field-bearing row
    // (< 100000) and rejects BEFORE resize, so get_splat_count() == 0. Both paths
    // return ERR_FILE_CORRUPT, so the count assertion is what flips
    // over-allocate-then-fail vs reject-before-allocate.
    const String path = _make_ply_fixture_path("blank_padded_ascii_767");

    const char *header_text = R"(ply
format ascii 1.0
element vertex 100000
property float x
end_header
)";

    Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
    if (f.is_null()) {
        FAIL("Should create blank-line-padded ASCII PLY fixture");
        return;
    }
    f->store_string(header_text);
    // One field-bearing row, then 99999 blank lines. store_line appends '\n' to
    // each, giving 100000 total newlines -- enough to satisfy a newline-count gate,
    // but only the first line carries a token.
    f->store_line("0");
    for (int r = 0; r < 99999; r++) {
        f->store_line("");
    }
    f.unref();

    PLYLoader loader;
    Error err = loader.load_file(path);
    CHECK_MESSAGE(err == ERR_FILE_CORRUPT,
            "ASCII PLY padded with blank lines to satisfy the newline count must still be rejected (issue #767)");
    // Load-bearing discriminator: newlines are not fields. The loader must prove
    // field-bearing rows (>= properties.size() tokens each) before resizing, so a
    // blank-padded payload allocates nothing.
    CHECK_MESSAGE(loader.get_splat_count() == 0,
            "Blank-line-padded ASCII payload must be rejected BEFORE resize; field-bearing rows, not newlines, gate the allocation (issue #767)");

    _remove_ply_fixture(path);
    DirAccess::remove_absolute(path.get_basename() + ".gsplatcache");
}

TEST_CASE("[GaussianSplatting][PLY][MalformedCorpus] reject a leading blank row followed by enough field-bearing rows (issue #768 in-order)") {
    // Codex #768 residual on the field-bearing guard: a field-bearing-row COUNT is not enough,
    // because the parser consumes rows IN ORDER and rejects the first deficient one. A body of one
    // BLANK row followed by vertex_count field-bearing rows contains vertex_count field-bearing
    // rows in total -- so a count-ANYWHERE guard reaches required_rows and allocates -- yet the
    // ordered parser fails on row 0 AFTER resize(vertex_count). The in-order guard must reject at
    // the leading blank row.
    //
    // Fixture: one property `x`, `element vertex 100000`, body = one blank line then 100000 lines
    // of "0". Bytes = 1 + 100000*2 = 200001 >= 100000 (byte gate passes); newlines = 100001 >=
    // 99999 (newline gate passes); 100000 field-bearing rows total (count-anywhere gate passes).
    // Only the IN-ORDER guard rejects it.
    //
    // Discriminator: a count-anywhere guard reaches field_bearing_rows == 100000, allocates, and
    // the parser then fails on row 0 -> get_splat_count() == 100000. The in-order guard trips on
    // the leading blank row and rejects BEFORE resize -> get_splat_count() == 0. Both return
    // ERR_FILE_CORRUPT, so the count assertion is the load-bearing discriminator.
    const String path = _make_ply_fixture_path("leading_blank_row_768");

    const char *header_text = R"(ply
format ascii 1.0
element vertex 100000
property float x
end_header
)";

    Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
    if (f.is_null()) {
        FAIL("Should create leading-blank-row ASCII PLY fixture");
        return;
    }
    f->store_string(header_text);
    // One leading blank line, then 100000 field-bearing rows. store_line appends '\n' to each, so
    // the ordered parser hits the blank row 0 first while the total field-bearing count is 100000.
    f->store_line("");
    for (int r = 0; r < 100000; r++) {
        f->store_line("0");
    }
    f.unref();

    PLYLoader loader;
    Error err = loader.load_file(path);
    CHECK_MESSAGE(err == ERR_FILE_CORRUPT,
            "ASCII PLY whose first row is blank must be rejected even when enough later rows bear fields (issue #768)");
    // Load-bearing discriminator: rows are validated IN ORDER, so a leading blank row is rejected
    // before resize regardless of how many field-bearing rows follow.
    CHECK_MESSAGE(loader.get_splat_count() == 0,
            "Leading-blank-row ASCII payload must be rejected BEFORE resize; ordered field-bearing rows gate the allocation (issue #768)");

    _remove_ply_fixture(path);
    DirAccess::remove_absolute(path.get_basename() + ".gsplatcache");
}

TEST_CASE("[GaussianSplatting][PLY][MalformedCorpus] reject rows with enough tokens that are not valid floats (issue #768 numeric)") {
    // Codex #768 (round 3): the vertex parser rejects non-float tokens (is_valid_float) only AFTER
    // resize(vertex_count). A body of vertex_count rows that each have >= properties.size() tokens
    // but whose tokens are NOT numeric (e.g. the letter "x") clears a token-COUNT gate yet fails the
    // parser on row 0 -- preserving the allocation amplification. The faithful pre-scan validates
    // is_valid_float per property token like the parser, so it rejects such a file before resize.
    //
    // Fixture: one property `x`, `element vertex 100000`, body = 100000 rows of "x" (one non-float
    // token each). Bytes = 100000*2 = 200000 >= 100000 (byte gate passes); 100000 newlines and
    // 100000 single-token rows (count / in-order token gates pass). Only is_valid_float rejects it.
    //
    // Discriminator: a token-counting pre-scan reaches vertex_count rows, allocates, and the parser
    // fails row 0 on is_valid_float -> get_splat_count() == 100000. The numeric pre-scan rejects the
    // non-float row 0 BEFORE resize -> get_splat_count() == 0.
    const String path = _make_ply_fixture_path("non_numeric_rows_768");

    const char *header_text = R"(ply
format ascii 1.0
element vertex 100000
property float x
end_header
)";

    Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
    if (f.is_null()) {
        FAIL("Should create non-numeric-rows ASCII PLY fixture");
        return;
    }
    f->store_string(header_text);
    // 100000 rows each with one NON-numeric token. Enough tokens, but is_valid_float("x") == false.
    for (int r = 0; r < 100000; r++) {
        f->store_line("x");
    }
    f.unref();

    PLYLoader loader;
    Error err = loader.load_file(path);
    CHECK_MESSAGE(err == ERR_FILE_CORRUPT,
            "ASCII PLY whose property tokens are not valid floats must be rejected (issue #768)");
    // Load-bearing discriminator: the pre-scan validates is_valid_float per property token like the
    // parser, so a non-numeric row is rejected BEFORE resize.
    CHECK_MESSAGE(loader.get_splat_count() == 0,
            "Non-numeric-token ASCII payload must be rejected BEFORE resize; is_valid_float gates the allocation (issue #768)");

    _remove_ply_fixture(path);
    DirAccess::remove_absolute(path.get_basename() + ".gsplatcache");
}

TEST_CASE("[GaussianSplatting][PLY][MalformedCorpus] valid ASCII PLY whose last row lacks a trailing newline still loads (issue #768 EOF)") {
    // Codex #768: the row pre-scan reads the final row to EOF, and some FileAccess backends
    // (Android's FileChannelDataAccess) do not clear EOF on seek(), so the parser's eof_reached()
    // guard would reject a VALID file whose last row has no trailing newline. The loader now reopens
    // the source for the parse to get an EOF-clear cursor on every platform. This positive control
    // proves that reopen path loads such a file end-to-end (on desktop it also guards against the
    // reopen regressing valid loading; on Android it additionally guards the EOF path).
    const String path = _make_ply_fixture_path("no_trailing_newline_768");

    const char *header_text = R"(ply
format ascii 1.0
element vertex 3
property float x
property float y
property float z
end_header
)";

    Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
    if (f.is_null()) {
        FAIL("Should create no-trailing-newline ASCII PLY fixture");
        return;
    }
    f->store_string(header_text);
    // Three valid rows; the LAST has no trailing newline (store_string, not store_line), so the
    // pre-scan reads it to EOF.
    f->store_string("1 2 3\n4 5 6\n7 8 9");
    f.unref();

    PLYLoader loader;
    Error err = loader.load_file(path);
    CHECK_MESSAGE(err == OK,
            "A valid ASCII PLY whose final row lacks a trailing newline must load (issue #768 EOF/reopen)");
    CHECK_MESSAGE(loader.get_splat_count() == 3,
            "All 3 rows of a newline-terminated-less valid ASCII PLY must load (issue #768)");

    _remove_ply_fixture(path);
    DirAccess::remove_absolute(path.get_basename() + ".gsplatcache");
}

TEST_CASE("[GaussianSplatting][PLY][MalformedCorpus] valid minimal-row ASCII payload still loads under the #767 row-count guard") {
    // Positive control proving the #767 newline lower bound never over-rejects a
    // real file. Structural twin of the row-deficient fixture above (same shape,
    // minimal tokens) but with GENUINE newline-delimited rows: the guard requires
    // only vertex_count-1 line terminators, which every real N-row body satisfies
    // even when each row is as small as "0 0 0". If the guard were tightened past
    // a strict lower bound (e.g. requiring a trailing newline on the last row, or
    // a per-property byte floor above 1) this minimal file would wrongly fail — so
    // it discriminates against over-rejection.
    const String path = _make_ply_fixture_path("minimal_rows_ascii_767");

    const char *header_text = R"(ply
format ascii 1.0
element vertex 5
property float x
property float y
property float z
end_header
)";

    Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
    if (f.is_null()) {
        FAIL("Should create minimal-row ASCII PLY fixture");
        return;
    }
    f->store_string(header_text);
    // Five minimal but real vertex rows. store_line appends '\n' to each, giving
    // 5 newlines (>= vertex_count-1 == 4). Each "0 0 0" is the smallest plausible
    // row, proving the guard does not demand more than one digit + one separator
    // per property.
    for (int r = 0; r < 5; r++) {
        f->store_line("0 0 0");
    }
    f.unref();

    PLYLoader loader;
    Error err = loader.load_file(path);
    CHECK_MESSAGE(err == OK,
            "A valid ASCII PLY with minimal but real newline-delimited rows must still load (issue #767 no over-rejection)");
    CHECK_MESSAGE(loader.get_splat_count() == 5,
            "All five real vertex rows must load under the #767 row-count guard");

    _remove_ply_fixture(path);
    DirAccess::remove_absolute(path.get_basename() + ".gsplatcache");
}

TEST_CASE("[GaussianSplatting][PLY][MalformedCorpus] reject header missing end_header sentinel") {
    const String path = _make_ply_fixture_path("missing_end_header");

    // Smoke test for F4 — exercise the load path end-to-end with a header
    // that lacks the `end_header` sentinel. Old code without the new
    // `found_end_header` guard would consume input until EOF in the header
    // loop and then fail later on a short binary read, ending in
    // ERR_FILE_CORRUPT at a different stage; the new guard catches the
    // problem at parse_header() before binary read begins. Through the
    // public load_file() API the two stages are not separately
    // distinguishable, so this case asserts the outcome (corrupt file
    // refused) rather than pinning the specific stage. A precise
    // stage-level pin would need a parse_header() seam.
    const char *truncated_ply = R"(ply
format binary_little_endian 1.0
element vertex 4
property float x
property float y
property float z
)";

    Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
    REQUIRE_MESSAGE(f.is_valid(), "Should create truncated PLY fixture");
    f->store_string(truncated_ply);
    f.unref();

    PLYLoader loader;
    Error err = loader.load_file(path);
    CHECK_MESSAGE(err == ERR_FILE_CORRUPT,
            "PLY without end_header sentinel should be rejected");

    _remove_ply_fixture(path);
}

TEST_CASE("[GaussianSplatting][PLY][MalformedCorpus] reject unknown property type token") {
    const String path = _make_ply_fixture_path("unknown_property_type");

    // Payload bytes follow so old code (which would set unknown
    // type's size=0 and then read garbage at the wrong offsets) could
    // otherwise complete parsing without ERR_FILE_CORRUPT. The new
    // guard must reject at the header stage.
    const char *unknown_type_ply = R"(ply
format binary_little_endian 1.0
element vertex 4
property float x
property custom_type y
property float z
end_header
)";

    Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
    REQUIRE_MESSAGE(f.is_valid(), "Should create unknown-type PLY fixture");
    f->store_string(unknown_type_ply);
    for (int i = 0; i < 4 * 3; i++) {
        f->store_float(0.0f);
    }
    f.unref();

    PLYLoader loader;
    Error err = loader.load_file(path);
    CHECK_MESSAGE(err == ERR_FILE_CORRUPT,
            "PLY with unknown property type should be rejected");

    _remove_ply_fixture(path);
}

TEST_CASE("[GaussianSplatting][PLY][MalformedCorpus] reject vertex-element property list (binary, issue #511)") {
    // A `property list` inside the vertex element makes each vertex row a
    // variable length (count + N entries), so the per-vertex stride is not
    // fixed. The pre-fix loader `continue`d past the list line: it dropped the
    // property from BOTH header.properties and the stride sum, computed
    // vertex_size from the surviving fixed properties only, and then read every
    // vertex after the first at the wrong offset -> load "succeeded" with
    // garbage. The fix rejects at parse_header instead.
    const String path = _make_ply_fixture_path("vertex_list_binary");

    const char *list_ply = R"(ply
format binary_little_endian 1.0
element vertex 2
property float x
property float y
property float z
property list uchar int extra_indices
property float opacity
end_header
)";

    Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
    REQUIRE_MESSAGE(f.is_valid(), "Should create vertex-list PLY fixture");
    f->store_string(list_ply);
    // Plausible payload bytes so the OLD code (which would size the vertex from
    // x/y/z/opacity only) could read to completion without a short-read error.
    f->set_big_endian(false);
    for (int i = 0; i < 32; i++) {
        f->store_8((uint8_t)i);
    }
    f.unref();

    PLYLoader loader;
    Error err = loader.load_file(path);
    CHECK_MESSAGE(err == ERR_FILE_CORRUPT,
            "PLY whose vertex element declares a 'property list' must be rejected, not loaded as garbage");

    _remove_ply_fixture(path);
    DirAccess::remove_absolute(path.get_basename() + ".gsplatcache");
}

TEST_CASE("[GaussianSplatting][PLY][MalformedCorpus] reject vertex-element property list (ASCII, issue #511)") {
    // Same defect on the ASCII path: parse_header is shared, so a vertex-element
    // list property must be rejected before any row is parsed.
    const String path = _make_ply_fixture_path("vertex_list_ascii");

    const char *list_ply = R"(ply
format ascii 1.0
element vertex 1
property float x
property float y
property float z
property list uchar int extra_indices
end_header
0.5 0.5 0.5 2 10 20
)";

    Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
    REQUIRE_MESSAGE(f.is_valid(), "Should create ASCII vertex-list PLY fixture");
    f->store_string(list_ply);
    f.unref();

    PLYLoader loader;
    Error err = loader.load_file(path);
    CHECK_MESSAGE(err == ERR_FILE_CORRUPT,
            "ASCII PLY whose vertex element declares a 'property list' must be rejected");

    _remove_ply_fixture(path);
    DirAccess::remove_absolute(path.get_basename() + ".gsplatcache");
}

TEST_CASE("[GaussianSplatting][PLY][MalformedCorpus] fixed-size element before vertex parses correctly (binary, issue #512)") {
    // A legal PLY may declare another element (here a 1-row `camera`) BEFORE
    // `vertex`. In a binary PLY the camera's data is stored first, so the
    // pre-fix loader (which assumed vertex data starts at header_size) read the
    // camera bytes as vertex 0 -> silent misparse. The fix skips the fixed-size
    // preceding element's data and parses the vertex block correctly.
    const String path = _make_ply_fixture_path("preceding_fixed_binary");

    const char *preceding_ply = R"(ply
format binary_little_endian 1.0
element camera 1
property float view_px
property float view_py
property float view_pz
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
)";

    Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
    REQUIRE_MESSAGE(f.is_valid(), "Should create preceding-element PLY fixture");
    f->store_string(preceding_ply);
    f->set_big_endian(false);
    // Camera row: distinct non-zero values. If the skip were missing, vertex 0
    // would read these as its position.
    f->store_float(7.0f);
    f->store_float(8.0f);
    f->store_float(9.0f);
    // Vertex 0: position (0,0,0); Vertex 1: position (1,0,0). Same field order
    // as MINIMAL_PLY_CONTENT.
    float v0[14] = { 0, 0, 0, 1, 1, 1, 1, 0, 0, 0, 1, 1, 0, 0 };
    float v1[14] = { 1, 0, 0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 1, 0 };
    for (int i = 0; i < 14; i++) {
        f->store_float(v0[i]);
    }
    for (int i = 0; i < 14; i++) {
        f->store_float(v1[i]);
    }
    f.unref();

    PLYLoader loader;
    Error err = loader.load_file(path);
    CHECK_MESSAGE(err == OK, "PLY with a fixed-size element before 'vertex' should load correctly");

    Ref<GaussianData> data = loader.get_gaussian_data();
    REQUIRE_MESSAGE(data.is_valid(), "Loaded GaussianData should be valid");
    REQUIRE(data->get_count() == 2);
    CHECK(data->get_gaussian(0).position.is_equal_approx(Vector3(0, 0, 0)));
    CHECK(data->get_gaussian(1).position.is_equal_approx(Vector3(1, 0, 0)));
    // Regression assertion: vertex 0 must NOT be the camera row (7,8,9), which
    // is what the pre-fix loader would have read.
    CHECK_MESSAGE(!data->get_gaussian(0).position.is_equal_approx(Vector3(7, 8, 9)),
            "Vertex 0 must not be the preceding element's data (offset-skip regression)");

    _remove_ply_fixture(path);
    DirAccess::remove_absolute(path.get_basename() + ".gsplatcache");
}

TEST_CASE("[GaussianSplatting][PLY][MalformedCorpus] fixed-size element before vertex parses correctly (ASCII, issue #512)") {
    // ASCII companion to the binary preceding-element case: the loader must
    // skip the preceding element's data rows (one line each) before reading
    // vertex rows.
    const String path = _make_ply_fixture_path("preceding_fixed_ascii");

    const char *preceding_ply = R"(ply
format ascii 1.0
element camera 1
property float view_px
property float view_py
property float view_pz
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
7.0 8.0 9.0
0.5 0.5 0.5 1.0 1.0 1.0 1.0 0.0 0.0 0.0 0.8 0.5 0.5 0.5
)";

    Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
    REQUIRE_MESSAGE(f.is_valid(), "Should create ASCII preceding-element PLY fixture");
    f->store_string(preceding_ply);
    f.unref();

    PLYLoader loader;
    Error err = loader.load_file(path);
    CHECK_MESSAGE(err == OK, "ASCII PLY with a preceding element should load correctly");

    Ref<GaussianData> data = loader.get_gaussian_data();
    REQUIRE_MESSAGE(data.is_valid(), "Loaded GaussianData should be valid");
    REQUIRE(data->get_count() == 1);
    CHECK(data->get_gaussian(0).position.is_equal_approx(Vector3(0.5f, 0.5f, 0.5f)));
    CHECK_MESSAGE(!data->get_gaussian(0).position.is_equal_approx(Vector3(7, 8, 9)),
            "Vertex 0 must not be the preceding camera row (ASCII row-skip regression)");

    _remove_ply_fixture(path);
    DirAccess::remove_absolute(path.get_basename() + ".gsplatcache");
}

TEST_CASE("[GaussianSplatting][PLY][MalformedCorpus] reject variable-length element before vertex (issue #512)") {
    // A preceding element with a `property list` has variable-length rows, so
    // the byte offset to the vertex block cannot be computed without parsing
    // every row. The loader rejects rather than guessing (fail closed).
    const String path = _make_ply_fixture_path("preceding_list");

    const char *preceding_list_ply = R"(ply
format binary_little_endian 1.0
element face 1
property list uchar int vertex_indices
element vertex 1
property float x
property float y
property float z
end_header
)";

    Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
    REQUIRE_MESSAGE(f.is_valid(), "Should create preceding-list PLY fixture");
    f->store_string(preceding_list_ply);
    f->set_big_endian(false);
    // face row (count=3 + 3 int indices) followed by one vertex of floats.
    f->store_8((uint8_t)3);
    f->store_32((uint32_t)0);
    f->store_32((uint32_t)1);
    f->store_32((uint32_t)2);
    f->store_float(0.0f);
    f->store_float(0.0f);
    f->store_float(0.0f);
    f.unref();

    PLYLoader loader;
    Error err = loader.load_file(path);
    CHECK_MESSAGE(err == ERR_FILE_CORRUPT,
            "PLY with a variable-length element before 'vertex' must be rejected, not misparsed");

    _remove_ply_fixture(path);
    DirAccess::remove_absolute(path.get_basename() + ".gsplatcache");
}

TEST_CASE("[GaussianSplatting][PLY][MalformedCorpus] happy-path control: vertex-first with trailing element loads (issue #511/#512)") {
    // Positive control proving the hardened parser does NOT over-reject: a
    // normal vertex-first PLY that also declares a TRAILING element (with a
    // list property) after `vertex` must still load. Trailing elements are
    // stored after the vertex block and are never read, so their presence — and
    // even a `property list` among them — must be ignored, not rejected.
    const String path = _make_ply_fixture_path("trailing_element_control");

    const char *trailing_ply = R"(ply
format binary_little_endian 1.0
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
element face 1
property list uchar int vertex_indices
end_header
)";

    Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
    REQUIRE_MESSAGE(f.is_valid(), "Should create trailing-element PLY fixture");
    f->store_string(trailing_ply);
    f->set_big_endian(false);
    float v0[14] = { 0, 0, 0, 1, 1, 1, 1, 0, 0, 0, 1, 1, 0, 0 };
    float v1[14] = { 1, 0, 0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 1, 0 };
    for (int i = 0; i < 14; i++) {
        f->store_float(v0[i]);
    }
    for (int i = 0; i < 14; i++) {
        f->store_float(v1[i]);
    }
    // Trailing face payload (never read by the loader).
    f->store_8((uint8_t)3);
    f->store_32((uint32_t)0);
    f->store_32((uint32_t)1);
    f->store_32((uint32_t)2);
    f.unref();

    PLYLoader loader;
    Error err = loader.load_file(path);
    CHECK_MESSAGE(err == OK, "Vertex-first PLY with a trailing element must still load");

    Ref<GaussianData> data = loader.get_gaussian_data();
    REQUIRE_MESSAGE(data.is_valid(), "Loaded GaussianData should be valid");
    REQUIRE(data->get_count() == 2);
    CHECK(data->get_gaussian(0).position.is_equal_approx(Vector3(0, 0, 0)));
    CHECK(data->get_gaussian(1).position.is_equal_approx(Vector3(1, 0, 0)));

    _remove_ply_fixture(path);
    DirAccess::remove_absolute(path.get_basename() + ".gsplatcache");
}

TEST_CASE("[GaussianSplatting][PLY] big-endian binary round-trip") {
    const String path = _make_ply_fixture_path("big_endian");

    const char *big_endian_header = R"(ply
format binary_big_endian 1.0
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
)";

    Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
    REQUIRE_MESSAGE(f.is_valid(), "Should create big-endian PLY fixture");
    f->store_string(big_endian_header);

    // Native little-endian floats; we manually byte-swap each one to produce
    // a canonical big-endian payload that the loader must un-swap.
    const float native_values[14] = {
        2.5f, -3.25f, 7.75f, // position
        1.0f, 1.0f, 1.0f, // scales
        1.0f, 0.0f, 0.0f, 0.0f, // rotation (w,x,y,z)
        0.5f, // opacity
        0.25f, 0.5f, 0.75f // dc
    };
    for (float native : native_values) {
        uint32_t bits;
        memcpy(&bits, &native, sizeof(uint32_t));
        bits = BSWAP32(bits);
        uint8_t bytes[4];
        memcpy(bytes, &bits, sizeof(bytes));
        f->store_buffer(bytes, sizeof(bytes));
    }
    f.unref();

    PLYLoader loader;
    Error err = loader.load_file(path);
    CHECK_MESSAGE(err == OK, "Big-endian PLY load should succeed");

    Ref<GaussianData> data = loader.get_gaussian_data();
    REQUIRE(data.is_valid());
    REQUIRE(data->get_count() == 1);
    const Gaussian g = data->get_gaussian(0);
    CHECK(g.position.is_equal_approx(Vector3(2.5f, -3.25f, 7.75f)));

    _remove_ply_fixture(path);
    DirAccess::remove_absolute(path.get_basename() + ".gsplatcache");
}

TEST_CASE("[GaussianSplatting][PLY][MalformedCorpus] integer-typed properties convert to float (regression: silent-zero bug)") {
    // Regression guard for the pre-2026-07-07 loader bug where
    // PLYLoader::read_float_property returned 0.0 for every non-float property
    // type. Integer property types (char/uchar/short/ushort/int/uint) are legal
    // PLY, so a binary PLY that stored positions/axes/ages as integers decoded
    // them all as zeros — a silent corruption that still "loaded successfully".
    //
    // This little-endian fixture maps all six integer type families onto
    // PLYLoader pass-through fields (position x/y/z, brush_axis_u/v, stroke_age)
    // so the loaded values can be compared directly with no activation transform:
    //   x            = int    (int32)  = -5      (signed, negative)
    //   y            = short  (int16)  = 1000    (wider than uint8, positive)
    //   z            = uchar  (uint8)  = 250     (unsigned byte)
    //   brush_axis_u = char   (int8)   = -7      (signed byte, negative)
    //   brush_axis_v = uint   (uint32) = 100000  (wider than int16, positive)
    //   stroke_age   = ushort (uint16) = 40000   (wider than int16, positive)
    const String path = _make_ply_fixture_path("integer_props_le");

    const char *int_props_header = R"(ply
format binary_little_endian 1.0
element vertex 1
property int x
property short y
property uchar z
property char brush_axis_u
property uint brush_axis_v
property ushort stroke_age
end_header
)";

    Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
    REQUIRE_MESSAGE(f.is_valid(), "Should create integer-typed PLY fixture");
    f->store_string(int_props_header);
    f->set_big_endian(false);
    f->store_32((uint32_t)(int32_t)-5);        // x   : int32
    f->store_16((uint16_t)(int16_t)1000);      // y   : int16
    f->store_8((uint8_t)250);                  // z   : uint8
    f->store_8((uint8_t)(int8_t)-7);           // u   : int8
    f->store_32((uint32_t)100000);             // v   : uint32
    f->store_16((uint16_t)40000);              // age : uint16
    f.unref();

    PLYLoader loader;
    Error err = loader.load_file(path);
    CHECK_MESSAGE(err == OK, "Integer-typed PLY load should succeed");

    Ref<GaussianData> data = loader.get_gaussian_data();
    REQUIRE_MESSAGE(data.is_valid(), "Loaded GaussianData should be valid");
    REQUIRE(data->get_count() == 1);

    const Gaussian g = data->get_gaussian(0);

    // Core assertion: integer properties decode to their true numeric value,
    // preserving sign and width — NOT the silent-zero the old code produced.
    CHECK(g.position.is_equal_approx(Vector3(-5.0f, 1000.0f, 250.0f)));
    CHECK(g.brush_axes.is_equal_approx(Vector2(-7.0f, 100000.0f)));
    CHECK(Math::is_equal_approx(g.stroke_age, 40000.0f));

    // Explicit regression assertion: the old read_float_property returned 0.0
    // for these integer types, so every field above would have been zero.
    CHECK_MESSAGE(!g.position.is_equal_approx(Vector3(0, 0, 0)),
            "Integer positions must not collapse to zero (silent-zero regression)");

    _remove_ply_fixture(path);
    DirAccess::remove_absolute(path.get_basename() + ".gsplatcache");
}

TEST_CASE("[GaussianSplatting][PLY][MalformedCorpus] big-endian integer-typed properties byte-swap correctly") {
    // Companion to the little-endian integer test: exercises the endianness
    // (byte-swap) branch of read_float_property for multi-byte integer types.
    //   x = int    (int32)  = -1000000 (signed, negative, needs 32-bit swap)
    //   y = short  (int16)  = -300     (signed, negative, needs 16-bit swap)
    //   z = ushort (uint16) = 40000    (unsigned, > int16 max, needs 16-bit swap)
    const String path = _make_ply_fixture_path("integer_props_be");

    const char *int_props_header = R"(ply
format binary_big_endian 1.0
element vertex 1
property int x
property short y
property ushort z
end_header
)";

    Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
    REQUIRE_MESSAGE(f.is_valid(), "Should create big-endian integer PLY fixture");
    f->store_string(int_props_header);
    f->set_big_endian(true);
    f->store_32((uint32_t)(int32_t)-1000000); // x : int32 (big-endian bytes)
    f->store_16((uint16_t)(int16_t)-300);     // y : int16 (big-endian bytes)
    f->store_16((uint16_t)40000);             // z : uint16 (big-endian bytes)
    f.unref();

    PLYLoader loader;
    Error err = loader.load_file(path);
    CHECK_MESSAGE(err == OK, "Big-endian integer-typed PLY load should succeed");

    Ref<GaussianData> data = loader.get_gaussian_data();
    REQUIRE_MESSAGE(data.is_valid(), "Loaded GaussianData should be valid");
    REQUIRE(data->get_count() == 1);

    const Gaussian g = data->get_gaussian(0);
    CHECK(g.position.is_equal_approx(Vector3(-1000000.0f, -300.0f, 40000.0f)));

    _remove_ply_fixture(path);
    DirAccess::remove_absolute(path.get_basename() + ".gsplatcache");
}

TEST_CASE("[GaussianSplatting][PLYLoader] Stale v1 cache is rejected after integer-decode fix (regression)") {
    // A .gsplatcache written by the pre-2026-07-07 loader (PLY_CACHE_VERSION 1)
    // may hold GaussianData decoded with the integer-as-zero bug. After bumping
    // PLY_CACHE_VERSION to 2, load_file() must REJECT such a stale v1 cache and
    // re-parse the raw PLY, so already-imported integer-property PLYs get
    // corrected data WITHOUT the user manually deleting caches.
    const String ply_path = _make_ply_fixture_path("stale_v1_cache");

    {
        Ref<FileAccess> f = FileAccess::open(ply_path, FileAccess::WRITE);
        REQUIRE_MESSAGE(f.is_valid(), "Should create test PLY file");
        f->store_string(MINIMAL_PLY_CONTENT);
        float v0[14] = { 0, 0, 0, 1, 1, 1, 1, 0, 0, 0, 1, 1, 0, 0 };
        f->store_buffer((const uint8_t *)v0, sizeof(v0));
        float v1[14] = { 1, 0, 0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 1, 0 };
        f->store_buffer((const uint8_t *)v1, sizeof(v1));
    }

    // First load: parses the PLY and writes a current-version (.gsplatcache v2).
    {
        PLYLoader loader;
        Error err = loader.load_file(ply_path);
        CHECK_MESSAGE(err == OK, "Initial PLY load should succeed");
        CHECK(loader.get_splat_count() == 2);
    }

    const String cache_path = ply_path.get_basename() + ".gsplatcache";
    if (FileAccess::exists(cache_path)) {
        // Rewrite the cache metadata tagged as the OLD pre-fix version (1),
        // simulating a cache left behind by the buggy loader.
        ResourceFormatLoaderGaussianSplatWorld format_loader;
        Error load_err = OK;
        Ref<GaussianSplatWorld> world = format_loader.load_resident(cache_path, &load_err);
        REQUIRE_MESSAGE(world.is_valid(), "Cache should be a valid GaussianSplatWorld");

        Dictionary metadata = world->get_metadata();
        metadata[StringName("cache_version")] = 1; // pre-fix loader's cache version
        world->set_metadata(metadata);
        ResourceFormatSaverGaussianSplatWorld format_saver;
        format_saver.save(world, cache_path);

        // Second load: the stale v1 cache must be rejected (re-parse fallback),
        // so the fixed integer decode runs instead of reusing zeroed data.
        PLYLoader loader;
        Error err = loader.load_file(ply_path);
        CHECK_MESSAGE(err == OK, "PLY load should still succeed (re-parse fallback)");
        CHECK(loader.get_splat_count() == 2);

        Dictionary stats = loader.get_load_statistics();
        if (stats.has("cache_hit")) {
            CHECK_MESSAGE(!(bool)stats["cache_hit"],
                    "Stale v1 cache must not count as a cache hit after the integer-decode fix");
        }
    } else {
        MESSAGE("Cache file not created (caching may be disabled); skipping stale v1 cache rejection test");
    }

    _remove_ply_fixture(ply_path);
    DirAccess::remove_absolute(cache_path);
}

// ---------------------------------------------------------------------------
// DC colour contract (#1056, colour ADR adr-splat-colour-encoding.md section 3).
// PLYLoader stores sh_dc = SH_C0 * f_dc. Before #1056 it left render_meta at 0
// (LEGACY_BIAS), so every raw-loaded PLY was decoded with 1.5 * sigmoid(sh_dc)
// - 0.25 while the same file imported through ResourceImporterPLY was decoded
// as sh_dc + 0.5 (runtime probe on the issue: 0.600 against 0.779 for f_dc = +1).
// ---------------------------------------------------------------------------
TEST_CASE("[GaussianSplatting][PLY] raw load tags DC as linear RGB and matches the importer (#1056)") {
    static constexpr float kShC0 = 0.28209479177387814f;
    // f_dc = +1 and -1 on every channel. write_gaussian_ply stores sh_dc / SH_C0
    // as f_dc_*, so sh_dc = +-SH_C0 writes exactly +-1.0.
    const float expected_sh_dc[2] = { kShC0, -kShC0 };

    LocalVector<Gaussian> splats;
    splats.resize(2);
    for (int i = 0; i < 2; i++) {
        Gaussian g;
        g.position = Vector3(float(i), 0.0f, 0.0f);
        g.scale = Vector3(1.0f, 1.0f, 1.0f);
        g.rotation = Quaternion();
        const float dc = expected_sh_dc[i];
        g.sh_dc = Color(dc, dc, dc, 1.0f);
        g.normal = Vector3(0.0f, 0.0f, 1.0f);
        g.area = 1.0f;
        g.opacity = 0.9f;
        splats[i] = g;
    }

    const uint64_t ticks = OS::get_singleton() ? OS::get_singleton()->get_ticks_usec() : 0;
    const String source_path = "user://godotgs_dc_contract_" + itos(ticks) + ".ply";
    const String save_base_path = "user://godotgs_dc_contract_" + itos(ticks) + "_asset";
    REQUIRE(TestGaussianSplatting::write_gaussian_ply(source_path, splats, false, false));

    auto cleanup = [&]() {
        DirAccess::remove_absolute(source_path);
        DirAccess::remove_absolute(source_path.get_basename() + ".gsplatcache");
        DirAccess::remove_absolute(save_base_path + ".res");
    };

    // Every splat must be tagged LINEAR_RGB and hold SH_C0 * f_dc.
    auto check_dc = [&](const Ref<GaussianData> &p_data, const char *p_route) {
        for (int i = 0; i < 2; i++) {
            const Gaussian g = p_data->get_gaussian(i);
            CHECK_MESSAGE(gaussian_get_dc_encoding(g.render_meta) == GAUSSIAN_DC_ENCODING_LINEAR_RGB,
                    vformat("%s: splat %d is not tagged LINEAR_RGB (render_meta = %d)", p_route, i, int(g.render_meta)));
            CHECK_MESSAGE(Math::abs(g.sh_dc.r - expected_sh_dc[i]) < 1e-5f,
                    vformat("%s: splat %d sh_dc.r = %f, expected %f", p_route, i, g.sh_dc.r, expected_sh_dc[i]));
            CHECK(Math::abs(g.sh_dc.g - expected_sh_dc[i]) < 1e-5f);
            CHECK(Math::abs(g.sh_dc.b - expected_sh_dc[i]) < 1e-5f);
        }
    };

    // Route 1: PLYLoader directly (GaussianData.load_from_file and the
    // .gsplatcache writer consume exactly this output).
    {
        PLYLoader loader;
        REQUIRE(loader.load_file(source_path) == OK);
        Ref<GaussianData> data = loader.get_gaussian_data();
        if (data.is_null() || data->get_count() != 2) {
            FAIL("PLYLoader must produce the two fixture splats");
            cleanup();
            return;
        }
        check_dc(data, "PLYLoader");
    }

    // Route 2: GaussianSplatAsset.load_from_file, the raw route nodes take for a
    // non-imported .ply. It derives import_metadata.dc_encoding from the splats'
    // tags; before #1056 that came out "legacy_bias".
    {
        Ref<GaussianSplatAsset> raw_asset;
        raw_asset.instantiate();
        REQUIRE(raw_asset->load_from_file(source_path) == OK);
        CHECK(String(raw_asset->get_import_metadata().get(StringName("dc_encoding"), String())) == String("linear_rgb"));
        Ref<GaussianData> data = raw_asset->get_gaussian_data();
        if (data.is_null() || data->get_count() != 2) {
            FAIL("GaussianSplatAsset.load_from_file must materialize the two fixture splats");
            cleanup();
            return;
        }
        check_dc(data, "GaussianSplatAsset.load_from_file");
    }

#ifdef TOOLS_ENABLED
    // Route 3: the editor importer. Same expectations, so the raw and imported
    // routes agree on both the stored value and the tag.
    {
        Ref<ResourceImporterPLY> importer;
        importer.instantiate();
        HashMap<StringName, Variant> options;
        options.insert(StringName("quality/preset"), String("ultra"));
        options.insert(StringName("quality/max_splats"), 0);
        options.insert(StringName("quality/density_multiplier"), 1.0);
        options.insert(StringName("processing/sort_by_opacity"), false);
        options.insert(StringName("preview/generate_thumbnail"), false);
        REQUIRE(importer->import(ResourceUID::INVALID_ID, source_path, save_base_path, options,
                        nullptr, nullptr, nullptr) == OK);
        Ref<GaussianSplatAsset> asset = ResourceLoader::load(save_base_path + String(".res"));
        if (asset.is_null()) {
            FAIL("ResourceImporterPLY must write a loadable GaussianSplatAsset");
            cleanup();
            return;
        }
        Ref<GaussianData> data;
        data.instantiate();
        REQUIRE(data->populate_from_asset(asset) == OK);
        if (data->get_count() != 2) {
            FAIL("the imported asset must materialize the two fixture splats");
            cleanup();
            return;
        }
        check_dc(data, "ResourceImporterPLY");
    }
#else
    MESSAGE("Importer route not compiled (needs TOOLS_ENABLED); the raw routes above still ran.");
#endif // TOOLS_ENABLED

    cleanup();
}

TEST_CASE("[GaussianSplatting][PLY] stale v3 cache of untagged splats is rejected (#1056)") {
    // PLY_CACHE_VERSION 3 -> 4: a .gsplatcache stores render_meta verbatim, so a
    // cache written before PLYLoader tagged its splats would keep serving
    // LEGACY_BIAS splats. Build exactly such a cache (current loader output with
    // the tag cleared, stamped version 3) and require a re-parse.
    const String ply_path = _make_ply_fixture_path("stale_v3_dc_cache");
    const String cache_path = ply_path.get_basename() + ".gsplatcache";
    {
        Ref<FileAccess> f = FileAccess::open(ply_path, FileAccess::WRITE);
        if (f.is_null()) {
            FAIL("could not create the test PLY file");
            return;
        }
        f->store_string(MINIMAL_PLY_CONTENT);
        float v0[14] = { 0, 0, 0, 1, 1, 1, 1, 0, 0, 0, 1, 1, 0, 0 };
        f->store_buffer((const uint8_t *)v0, sizeof(v0));
        float v1[14] = { 1, 0, 0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 1, 0 };
        f->store_buffer((const uint8_t *)v1, sizeof(v1));
    }

    {
        PLYLoader loader;
        REQUIRE(loader.load_file(ply_path) == OK);
    }
    if (!FileAccess::exists(cache_path)) {
        // Absence is not a pass: without a cache this test cannot see the path it guards.
        FAIL("the first load must write a .gsplatcache (rendering/gaussian_splatting/import/use_gsplatworld_cache defaults to on)");
        _remove_ply_fixture(ply_path);
        return;
    }

    {
        ResourceFormatLoaderGaussianSplatWorld format_loader;
        Error load_err = OK;
        Ref<GaussianSplatWorld> world = format_loader.load_resident(cache_path, &load_err);
        Ref<GaussianData> cached = world.is_valid() ? world->get_gaussian_data() : Ref<GaussianData>();
        if (cached.is_null() || cached->get_count() != 2) {
            FAIL("the .gsplatcache must hold the two fixture splats");
            _remove_ply_fixture(ply_path);
            DirAccess::remove_absolute(cache_path);
            return;
        }
        for (int i = 0; i < 2; i++) {
            Gaussian g = cached->get_gaussian(i);
            g.render_meta = gaussian_set_dc_encoding(g.render_meta, GAUSSIAN_DC_ENCODING_LEGACY_BIAS);
            cached->set_gaussian(i, g);
        }
        Dictionary metadata = world->get_metadata();
        metadata[StringName("cache_version")] = 3; // the last version before splats were tagged
        world->set_metadata(metadata);
        ResourceFormatSaverGaussianSplatWorld format_saver;
        REQUIRE(format_saver.save(world, cache_path) == OK);
    }

    PLYLoader loader;
    REQUIRE(loader.load_file(ply_path) == OK);
    const Variant cache_hit = loader.get_load_statistics().get("cache_hit", Variant());
    CHECK_MESSAGE((cache_hit.get_type() == Variant::BOOL && !bool(cache_hit)),
            "a v3 cache must be rejected, not served");
    Ref<GaussianData> data = loader.get_gaussian_data();
    if (data.is_null() || data->get_count() != 2) {
        FAIL("the re-parsed PLY must hold the two fixture splats");
    } else {
        for (int i = 0; i < 2; i++) {
            CHECK_MESSAGE(gaussian_get_dc_encoding(data->get_gaussian(i).render_meta) == GAUSSIAN_DC_ENCODING_LINEAR_RGB,
                    vformat("splat %d was served untagged from the stale cache", i));
        }
    }

    _remove_ply_fixture(ply_path);
    DirAccess::remove_absolute(cache_path);
}

TEST_CASE("[GaussianSplatting][PLY] a PLY without normals loads a zero normal, a stored one is kept (#1862)") {
    // Zero means "no normal": the renderer then lights a splat by its thinnest axis. The loader used to store (0, 0, 1),
    // which lit all splats as if they faced one way.
    LocalVector<Gaussian> splats;
    splats.resize(2);
    for (int i = 0; i < 2; i++) {
        Gaussian g;
        g.position = Vector3(float(i), 0.0f, 0.0f);
        g.scale = Vector3(1.0f, 1.0f, 0.1f);
        g.rotation = Quaternion();
        g.opacity = 0.9f;
        g.normal = i == 0 ? Vector3(0.0f, 0.0f, 1.0f) : Vector3(1.0f, 0.0f, 0.0f);
        splats[i] = g;
    }
    auto expect = [&](const PLYLoader &p_loader, bool p_normals, const String &p_when) {
        const Ref<GaussianData> data = p_loader.get_gaussian_data();
        if (data.is_null() || data->get_count() != 2) {
            FAIL("the loader must produce the two fixture splats: ", p_when);
            return;
        }
        for (int i = 0; i < 2; i++) {
            const Vector3 want = p_normals ? splats[i].normal : Vector3();
            CHECK_MESSAGE(data->get_gaussian(i).normal == want,
                    vformat("%s: splat %d has the normal %s, expected %s", p_when, i, data->get_gaussian(i).normal, want));
        }
    };

    for (const bool with_normals : { false, true }) {
        const String path = _make_ply_fixture_path(with_normals ? "with_normals" : "without_normals");
        const String cache_path = path.get_basename() + ".gsplatcache";
        REQUIRE(TestGaussianSplatting::write_gaussian_ply(path, splats, false, with_normals));
        {
            PLYLoader loader;
            CHECK(loader.load_file(path) == OK);
            expect(loader, with_normals, "binary");
        }
        if (!FileAccess::exists(cache_path)) {
            FAIL("the first load must write a .gsplatcache");
            _remove_ply_fixture(path);
            return;
        }
        {
            PLYLoader loader;
            CHECK(loader.load_file(path) == OK);
            CHECK(bool(loader.get_load_statistics().get("cache_hit", false)));
            expect(loader, with_normals, "cache");
        }
        {
            // A cache of the previous version holds the constant for a file without normals.
            ResourceFormatLoaderGaussianSplatWorld format_loader;
            Error load_err = OK;
            Ref<GaussianSplatWorld> world = format_loader.load_resident(cache_path, &load_err);
            Ref<GaussianData> cached = world.is_valid() ? world->get_gaussian_data() : Ref<GaussianData>();
            if (cached.is_null()) {
                FAIL("the .gsplatcache must be a readable world");
                _remove_ply_fixture(path);
                DirAccess::remove_absolute(cache_path);
                return;
            }
            PackedVector3Array constant;
            constant.push_back(Vector3(0, 0, 1));
            constant.push_back(Vector3(0, 0, 1));
            cached->set_normals(constant);
            Dictionary metadata = world->get_metadata();
            metadata[StringName("cache_version")] = 6;
            world->set_metadata(metadata);
            ResourceFormatSaverGaussianSplatWorld format_saver;
            CHECK(format_saver.save(world, cache_path) == OK);
            PLYLoader loader;
            CHECK(loader.load_file(path) == OK);
            CHECK_FALSE(bool(loader.get_load_statistics().get("cache_hit", true)));
            expect(loader, with_normals, "stale cache");
        }
        _remove_ply_fixture(path);
        DirAccess::remove_absolute(cache_path);
    }

    // The text parser: no column, one of three columns (that is no normal), and all three.
    struct TextCase {
        const char *columns;
        const char *values;
        Vector3 want;
    };
    const TextCase text_cases[] = {
        { "", "", Vector3() },
        { "property float nx\n", "0.6 ", Vector3() },
        { "property float nx\nproperty float ny\nproperty float nz\n", "0 0 2 ", Vector3(0, 0, 1) },
    };
    for (const TextCase &text_case : text_cases) {
        const String path = _make_ply_fixture_path("text_normals");
        const String text = String("ply\nformat ascii 1.0\nelement vertex 1\nproperty float x\nproperty float y\nproperty float z\n") +
                text_case.columns +
                "property float scale_0\nproperty float scale_1\nproperty float scale_2\n"
                "property float rot_0\nproperty float rot_1\nproperty float rot_2\nproperty float rot_3\n"
                "property float opacity\nproperty float f_dc_0\nproperty float f_dc_1\nproperty float f_dc_2\nend_header\n"
                "0.5 0.5 0.5 " +
                text_case.values + "1 1 1 1 0 0 0 0.8 0.5 0.5 0.5\n";
        Ref<GaussianData> data;
        if (_load_ply_text(path, text, data)) {
            CHECK_MESSAGE(data->get_gaussian(0).normal == text_case.want,
                    vformat("text '%s': the normal is %s, expected %s", text_case.values, data->get_gaussian(0).normal, text_case.want));
        } else {
            FAIL("the text PLY must load one splat");
        }
        _remove_ply_fixture(path);
        DirAccess::remove_absolute(path.get_basename() + ".gsplatcache");
    }
}

TEST_CASE("[GaussianSplatting][PLY] opacity survives import - logit round-trip (regression: all-0.5 bug)") {
    // Regression guard for the pre-2026-05-03 importer bug where PLY imports
    // never wrote opacity_logits, so every splat read back as sigmoid(0)=0.5.
    // The synthetic writer logit-encodes Gaussian::opacity (an ACTIVATED [0,1]
    // value) exactly like a real 3DGS PLY, and PLYLoader re-applies sigmoid on
    // load. A correct round-trip must recover the distinct input opacities;
    // the bug would collapse them all to ~0.5.
    const String path = _make_ply_fixture_path("opacity_roundtrip");

    // Four splats with distinct, known activated opacities spanning the range.
    // Avoid 0 and 1 because logit() diverges there (the writer clamps to
    // [1e-6, 1-1e-6], which would otherwise inflate round-trip error).
    const float expected_opacities[4] = { 0.1f, 0.35f, 0.65f, 0.9f };

    LocalVector<Gaussian> splats;
    splats.resize(4);
    for (int i = 0; i < 4; i++) {
        Gaussian g;
        g.position = Vector3((float)i, 0.0f, 0.0f);
        g.scale = Vector3(1.0f, 1.0f, 1.0f);       // unit scale -> log(1) = 0
        g.rotation = Quaternion();                  // identity (w,x,y,z) = (1,0,0,0)
        g.sh_dc = Color(0.5f, 0.5f, 0.5f, 1.0f);    // some valid DC color
        g.normal = Vector3(0.0f, 0.0f, 1.0f);
        g.area = 1.0f;
        g.opacity = expected_opacities[i];          // ACTIVATED [0,1] opacity
        splats[i] = g;
    }

    // Write the synthetic PLY (logit-encodes opacity internally). No SH band-1,
    // no normals are needed for this opacity-focused round-trip.
    REQUIRE_MESSAGE(TestGaussianSplatting::write_gaussian_ply(path, splats, false, false),
            "Should write synthetic opacity PLY fixture");

    // Load it back through the real importer path.
    PLYLoader loader;
    Error err = loader.load_file(path);
    CHECK_MESSAGE(err == OK, "PLY load should succeed");

    Ref<GaussianData> data = loader.get_gaussian_data();
    REQUIRE_MESSAGE(data.is_valid(), "Loaded GaussianData should be valid");
    REQUIRE(data->get_count() == 4);

    // Opacity flows: input activated -> writer logit -> loader sigmoid -> here.
    // It is stored as a float32 through this path (no 8-bit quantization), so a
    // tight tolerance would pass; we use a generous epsilon of 0.02 to absorb
    // the writer's [1e-6, 1-1e-6] logit clamp and float round-trip error.
    const float epsilon = 0.02f;
    float min_opacity = 1.0f;
    float max_opacity = 0.0f;
    for (int i = 0; i < 4; i++) {
        const float recovered = data->get_gaussian(i).opacity;
        CHECK_MESSAGE(Math::abs(recovered - expected_opacities[i]) <= epsilon,
                vformat("Splat %d opacity should round-trip: expected %f, got %f",
                        i, expected_opacities[i], recovered));
        min_opacity = MIN(min_opacity, recovered);
        max_opacity = MAX(max_opacity, recovered);
    }

    // Explicit regression assertion: the recovered opacities must NOT all be
    // approximately equal. The all-0.5 bug would produce a spread near zero;
    // the true inputs span 0.1..0.9 (spread 0.8).
    CHECK_MESSAGE(max_opacity - min_opacity > 0.3f,
            "Recovered opacities must not collapse to a single value (all-0.5 regression)");

    _remove_ply_fixture(path);
    DirAccess::remove_absolute(path.get_basename() + ".gsplatcache");
}

TEST_CASE("[GaussianSplatting][PLY] opacity survives ResourceImporterPLY -> asset get_opacities (regression: zero-filled logits)") {
    // Companion to the PLYLoader round-trip test above. The PLYLoader-only test
    // exercises parse_binary_data() -> GaussianData::opacity, which already
    // populates opacity from the PLY logit, so it does NOT cover the shipped-once
    // bug: ResourceImporterPLY built a GaussianSplatAsset and (before the fix at
    // resource_importer_ply.cpp:383-388) left opacity_logits at their zero-filled
    // resize() defaults. GaussianSplatAsset::get_opacities() prefers logits over
    // color.a, so zero logits sigmoid to 0.5 for EVERY splat regardless of the
    // real stored opacity. This test drives the real importer -> save -> load ->
    // get_opacities() path so it FAILS if that population is removed.
#ifndef TOOLS_ENABLED
    MESSAGE("Skipping - ResourceImporterPLY (and thus the import->asset path) requires TOOLS_ENABLED");
    return;
#else
    // Same distinct, known activated opacities as the loader test so the two
    // assertions share one mental model. Endpoints avoid 0/1 where logit diverges.
    const float expected_opacities[4] = { 0.1f, 0.35f, 0.65f, 0.9f };

    LocalVector<Gaussian> splats;
    splats.resize(4);
    for (int i = 0; i < 4; i++) {
        Gaussian g;
        g.position = Vector3((float)i, 0.0f, 0.0f);
        g.scale = Vector3(1.0f, 1.0f, 1.0f);
        g.rotation = Quaternion(); // identity (w,x,y,z) = (1,0,0,0)
        g.sh_dc = Color(0.5f, 0.5f, 0.5f, 1.0f);
        g.normal = Vector3(0.0f, 0.0f, 1.0f);
        g.area = 1.0f;
        g.opacity = expected_opacities[i]; // ACTIVATED [0,1] opacity
        splats[i] = g;
    }

    // The importer reads via ResourceFormat/ResourceSaver, so anchor the source
    // and the imported .res under user:// (the proven path for headless importer
    // tests) rather than the OS temp dir used for the loader-only fixtures.
    const uint64_t ticks = OS::get_singleton() ? OS::get_singleton()->get_ticks_usec() : 0;
    const String source_path = "user://godotgs_opacity_importer_" + itos(ticks) + ".ply";
    const String save_base_path = "user://godotgs_opacity_importer_" + itos(ticks) + "_asset";

    REQUIRE_MESSAGE(TestGaussianSplatting::write_gaussian_ply(source_path, splats, false, false),
            "Should write synthetic opacity PLY fixture for the importer");

    Ref<ResourceImporterPLY> importer;
    importer.instantiate();

    // Keep all four splats, in order, with no thumbnail: ultra preset +
    // max_splats=0 + density=1.0 means final_count == original_count and no
    // density merge or opacity sort, so get_opacities()[i] lines up with
    // expected_opacities[i]. normalize_opacity is the importer default (true).
    HashMap<StringName, Variant> options;
    options.insert(StringName("quality/preset"), String("ultra"));
    options.insert(StringName("quality/max_splats"), 0);
    options.insert(StringName("quality/density_multiplier"), 1.0);
    options.insert(StringName("processing/sort_by_opacity"), false);
    options.insert(StringName("preview/generate_thumbnail"), false);

    Variant metadata_variant;
    Error import_err = importer->import(ResourceUID::INVALID_ID, source_path, save_base_path, options,
            nullptr, nullptr, &metadata_variant);
    CHECK_MESSAGE(import_err == OK, "ResourceImporterPLY::import should succeed for the synthetic opacity PLY");

    if (import_err == OK) {
        Ref<GaussianSplatAsset> asset = ResourceLoader::load(save_base_path + String(".res"));
        REQUIRE_MESSAGE(asset.is_valid(), "Imported GaussianSplatAsset should load from disk");
        REQUIRE(int(asset->get_splat_count()) == 4);

        // This is the regression-critical call: it sigmoids opacity_logits and
        // only falls back to color.a when logits are absent. The importer always
        // sizes opacity_logits to splat_count, so all-zero logits (the bug) would
        // yield sigmoid(0)=0.5 for every splat here and shadow color.a entirely.
        PackedFloat32Array opacities = asset->get_opacities();
        REQUIRE(opacities.size() == 4);

        const float epsilon = 0.02f;
        float min_opacity = 1.0f;
        float max_opacity = 0.0f;
        for (int i = 0; i < 4; i++) {
            const float recovered = opacities[i];
            CHECK_MESSAGE(Math::abs(recovered - expected_opacities[i]) <= epsilon,
                    vformat("Splat %d opacity should survive import->asset: expected %f, got %f",
                            i, expected_opacities[i], recovered));
            min_opacity = MIN(min_opacity, recovered);
            max_opacity = MAX(max_opacity, recovered);
        }

        // The all-0.5 bug collapses the spread to ~0; the true inputs span
        // 0.1..0.9. This is the assertion that fails if opacity_logits are left
        // at their zero-filled defaults (resource_importer_ply.cpp:383-388 removed).
        CHECK_MESSAGE(max_opacity - min_opacity > 0.3f,
                "Imported opacities must not collapse to a single value (zero-filled logit regression)");
    }

    DirAccess::remove_absolute(source_path);
    DirAccess::remove_absolute(source_path.get_basename() + ".gsplatcache");
    DirAccess::remove_absolute(save_base_path + ".res");
#endif // TOOLS_ENABLED
}

// ---------------------------------------------------------------------------
// #1155: a max_splats cap at density 1.0 must thin the whole file, not keep a
// file-order prefix. 3DGS PLYs are not spatially shuffled, so a prefix is a
// spatial region. The fixture's second half lies in a distinct region; a prefix
// cut keeps none of it.
// ---------------------------------------------------------------------------
// Compiled only with TOOLS_ENABLED (the importer is editor-only): in other builds the case
// does not exist rather than passing as an environment skip.
#ifdef TOOLS_ENABLED
TEST_CASE("[GaussianSplatting][PLY] importer max_splats at density 1.0 spans the whole file, not a prefix (#1155)") {
    const int kCount = 16;
    const int kCap = kCount / 2;
    LocalVector<Gaussian> splats;
    splats.resize(kCount);
    for (int i = 0; i < kCount; i++) {
        Gaussian g;
        // Region A: x in [0, 8). Region B: x in [1000, 1008).
        g.position = Vector3(i < kCap ? float(i) : 1000.0f + float(i - kCap), 0.0f, 0.0f);
        g.scale = Vector3(0.1f, 0.1f, 0.1f);
        g.rotation = Quaternion();
        g.sh_dc = Color(0.0f, 0.0f, 0.0f, 1.0f);
        g.normal = Vector3(0.0f, 0.0f, 1.0f);
        g.area = 1.0f;
        g.opacity = 0.9f;
        splats[i] = g;
    }

    const uint64_t ticks = OS::get_singleton() ? OS::get_singleton()->get_ticks_usec() : 0;
    const String source_path = "user://godotgs_cap_stride_" + itos(ticks) + ".ply";
    const String save_base_path = "user://godotgs_cap_stride_" + itos(ticks) + "_asset";
    REQUIRE(TestGaussianSplatting::write_gaussian_ply(source_path, splats, false, false));

    Ref<ResourceImporterPLY> importer;
    importer.instantiate();
    HashMap<StringName, Variant> options;
    options.insert(StringName("quality/preset"), String("ultra"));
    options.insert(StringName("quality/max_splats"), kCap);
    options.insert(StringName("quality/density_multiplier"), 1.0);
    options.insert(StringName("processing/sort_by_opacity"), false);
    options.insert(StringName("preview/generate_thumbnail"), false);

    Variant metadata_variant;
    const Error import_err = importer->import(ResourceUID::INVALID_ID, source_path, save_base_path, options,
            nullptr, nullptr, &metadata_variant);
    CHECK_MESSAGE(import_err == OK, "PLY import with max_splats = half should succeed");

    if (import_err == OK) {
        Ref<GaussianSplatAsset> asset = ResourceLoader::load(save_base_path + String(".res"));
        if (asset.is_null()) {
            FAIL("ResourceImporterPLY must write a loadable GaussianSplatAsset");
        } else {
            CHECK_EQ(int(asset->get_splat_count()), kCap);
            const PackedFloat32Array positions = asset->get_positions();
            int in_a = 0;
            int in_b = 0;
            for (int i = 0; i + 2 < positions.size(); i += 3) {
                if (positions[i] < 500.0f) {
                    in_a++;
                } else {
                    in_b++;
                }
            }
            // Stride 2 over 16 source splats keeps one representative per pair,
            // four from each half. The pre-#1155 prefix kept 8 / 0.
            CHECK_MESSAGE(in_a == kCap / 2, vformat("region A kept %d splats, expected %d", in_a, kCap / 2));
            CHECK_MESSAGE(in_b == kCap / 2, vformat("region B (second half of the file) kept %d splats, expected %d", in_b, kCap / 2));

            // The saved bounds describe the kept splats, so they must reach region B.
            const Dictionary md = metadata_variant;
            const AABB bounds = md.get(StringName("bounds"), AABB());
            CHECK_MESSAGE(bounds.position.x + bounds.size.x >= 1000.0f,
                    vformat("asset bounds end at x = %f; region B starts at 1000", bounds.position.x + bounds.size.x));
        }
    }

    DirAccess::remove_absolute(source_path);
    DirAccess::remove_absolute(source_path.get_basename() + ".gsplatcache");
    DirAccess::remove_absolute(save_base_path + ".res");
}
#endif // TOOLS_ENABLED

// ---------------------------------------------------------------------------
// GS-PERF-PRUNE slice 2b (issue #456): import-time importance pruning wiring.
// ---------------------------------------------------------------------------

namespace {

// Build N splats whose importance (opacity * max|scale|) strictly increases with
// the source index (opacity fixed at 1.0, scale increasing), so a ratio prune
// keeps a known suffix, and each splat is identifiable by its distinct integer
// position.x. PLY scales are stored as full-precision log(scale), so importance
// ordering is exact (no quantization).
LocalVector<Gaussian> _make_prune_splats(uint32_t p_count) {
    LocalVector<Gaussian> splats;
    splats.resize(p_count);
    for (uint32_t i = 0; i < p_count; i++) {
        Gaussian g;
        g.position = Vector3(float(i), 0.0f, 0.0f);
        const float s = 0.1f * float(i + 1); // strictly increasing, distinct
        g.scale = Vector3(s, s, s);
        g.rotation = Quaternion();
        g.sh_dc = Color(0.5f, 0.5f, 0.5f, 1.0f);
        g.normal = Vector3(0.0f, 0.0f, 1.0f);
        g.area = 1.0f;
        g.opacity = 1.0f;
        splats[i] = g;
    }
    return splats;
}

} // namespace

TEST_CASE("[GaussianSplatting][PLY] importer default prune options are a no-op (Ultra byte-identity)") {
#ifndef TOOLS_ENABLED
    MESSAGE("Skipping - ResourceImporterPLY requires TOOLS_ENABLED");
    return;
#else
    const uint32_t kCount = 16;
    LocalVector<Gaussian> splats = _make_prune_splats(kCount);

    const uint64_t ticks = OS::get_singleton() ? OS::get_singleton()->get_ticks_usec() : 0;
    const String source_path = "user://godotgs_ply_prune_noop_" + itos(ticks) + ".ply";
    const String save_base_path = "user://godotgs_ply_prune_noop_" + itos(ticks) + "_asset";

    REQUIRE_MESSAGE(TestGaussianSplatting::write_gaussian_ply(source_path, splats, false, false),
            "Should write synthetic PLY fixture");

    Ref<ResourceImporterPLY> importer;
    importer.instantiate();

    // Ultra + no prune options -> default (1.0 / 0.0) no-op. No density merge, no
    // sort, no max cap, so the output is the source in order.
    HashMap<StringName, Variant> options;
    options.insert(StringName("quality/preset"), String("ultra"));
    options.insert(StringName("quality/max_splats"), 0);
    options.insert(StringName("quality/density_multiplier"), 1.0);
    options.insert(StringName("processing/sort_by_opacity"), false);
    options.insert(StringName("preview/generate_thumbnail"), false);

    Variant metadata_variant;
    Error import_err = importer->import(ResourceUID::INVALID_ID, source_path, save_base_path, options,
            nullptr, nullptr, &metadata_variant);
    CHECK_MESSAGE(import_err == OK, "PLY import at default (no-op) prune options should succeed");

    if (import_err == OK) {
        Ref<GaussianSplatAsset> asset = ResourceLoader::load(save_base_path + String(".res"));
        REQUIRE_MESSAGE(asset.is_valid(), "Imported GaussianSplatAsset should load from disk");
        CHECK_EQ(int(asset->get_splat_count()), int(kCount));

        // No-op path must not drop or reorder: every source splat survives in
        // order (position.x == source index).
        PackedFloat32Array positions = asset->get_positions();
        REQUIRE(positions.size() == int(kCount) * 3);
        for (uint32_t i = 0; i < kCount; i++) {
            CHECK(Math::is_equal_approx(positions[int(i) * 3 + 0], float(i)));
        }

        Dictionary md = metadata_variant;
        CHECK_EQ(int(md.get(StringName("original_splat_count"), -1)), int(kCount));
        CHECK_EQ(int(md.get(StringName("pre_prune_splat_count"), -1)), int(kCount));
        CHECK_EQ(int(md.get(StringName("splat_count"), -1)), int(kCount));
    }

    DirAccess::remove_absolute(source_path);
    DirAccess::remove_absolute(source_path.get_basename() + ".gsplatcache");
    DirAccess::remove_absolute(save_base_path + ".res");
#endif // TOOLS_ENABLED
}

TEST_CASE("[GaussianSplatting][PLY] importer prune_ratio 0.5 keeps the highest-importance half") {
#ifndef TOOLS_ENABLED
    MESSAGE("Skipping - ResourceImporterPLY requires TOOLS_ENABLED");
    return;
#else
    const uint32_t kCount = 16;
    const int kExpectedKept = 8; // round(16 * 0.5)
    LocalVector<Gaussian> splats = _make_prune_splats(kCount);

    const uint64_t ticks = OS::get_singleton() ? OS::get_singleton()->get_ticks_usec() : 0;
    const String source_path = "user://godotgs_ply_prune_half_" + itos(ticks) + ".ply";
    const String save_base_path = "user://godotgs_ply_prune_half_" + itos(ticks) + "_asset";

    REQUIRE_MESSAGE(TestGaussianSplatting::write_gaussian_ply(source_path, splats, false, false),
            "Should write synthetic PLY fixture for the prune test");

    Ref<ResourceImporterPLY> importer;
    importer.instantiate();

    HashMap<StringName, Variant> options;
    options.insert(StringName("quality/preset"), String("ultra"));
    options.insert(StringName("quality/max_splats"), 0);
    options.insert(StringName("quality/density_multiplier"), 1.0);
    options.insert(StringName("processing/sort_by_opacity"), false);
    options.insert(StringName("processing/prune_ratio"), 0.5);
    options.insert(StringName("preview/generate_thumbnail"), false);

    Variant metadata_variant;
    Error import_err = importer->import(ResourceUID::INVALID_ID, source_path, save_base_path, options,
            nullptr, nullptr, &metadata_variant);
    CHECK_MESSAGE(import_err == OK, "PLY import with prune_ratio 0.5 should succeed");

    if (import_err == OK) {
        Ref<GaussianSplatAsset> asset = ResourceLoader::load(save_base_path + String(".res"));
        REQUIRE_MESSAGE(asset.is_valid(), "Pruned GaussianSplatAsset should load from disk");
        CHECK_EQ(int(asset->get_splat_count()), kExpectedKept);

        // Dual counts: original == 16, pre-prune == 16, final splat_count == 8.
        Dictionary md = metadata_variant;
        CHECK_EQ(int(md.get(StringName("original_splat_count"), -1)), int(kCount));
        CHECK_EQ(int(md.get(StringName("pre_prune_splat_count"), -1)), int(kCount));
        CHECK_EQ(int(md.get(StringName("splat_count"), -1)), kExpectedKept);

        // The kept splats are the highest-importance suffix (source indices 8..15),
        // identifiable by their distinct integer position.x.
        PackedFloat32Array positions = asset->get_positions();
        REQUIRE(positions.size() == kExpectedKept * 3);
        for (int j = 0; j < kExpectedKept; j++) {
            const float x = positions[j * 3 + 0];
            CHECK_MESSAGE(x >= 7.5f,
                    vformat("Kept splat %d has position.x=%f; expected a high-importance splat (x >= 8)", j, x));
        }

        // Chunk-bake consistency: the baked streaming-chunk records must describe
        // the PRUNED arrays (sum of chunk counts == pruned splat_count == 8), not
        // the stale pre-prune 16. A stale bake here is a data-corruption bug.
        Vector<StreamingChunkBakeRecord> records;
        REQUIRE(StreamingChunkBakeIO::deserialize_records(asset->get_streaming_chunk_records(), records));
        REQUIRE(records.size() > 0);
        uint32_t total_in_chunks = 0;
        uint32_t expected_start = 0;
        for (int r = 0; r < records.size(); r++) {
            CHECK_EQ(records[r].start_idx, expected_start);
            total_in_chunks += records[r].count;
            expected_start += records[r].count;
        }
        CHECK_EQ(int(total_in_chunks), kExpectedKept);
    }

    DirAccess::remove_absolute(source_path);
    DirAccess::remove_absolute(source_path.get_basename() + ".gsplatcache");
    DirAccess::remove_absolute(save_base_path + ".res");
#endif // TOOLS_ENABLED
}
