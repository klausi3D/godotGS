#pragma once

#include "test_macros.h"

#include "../core/streaming_chunk_payload_source.h"
#include "../core/gaussian_splat_world.h"
#include "../io/gaussian_splat_world_io.h"

#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/io/config_file.h"
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_saver.h"
#include "core/os/os.h"
#include "core/object/callable_method_pointer.h"

#include <cstring>


namespace {

class WorldClearNotificationProbe : public Object {
public:
    Ref<GaussianSplatWorld> world;
    int changes = 0;

    void changed() {
        changes++;
        // Inspect state in the callback: a pre-reset signal is also incorrect.
        CHECK(world->get_gaussian_data().is_null());
        CHECK(world->get_chunk_payload_source().is_null());
        CHECK(world->get_static_chunks().is_empty());
        CHECK(world->get_bounds() == AABB());
        CHECK(world->get_metadata().is_empty());
        CHECK(world->get_splat_count() == 0);
        CHECK(world->get_sh_degree() == 0);
        CHECK(world->get_sh_first_order_count() == 0);
        CHECK(world->get_sh_high_order_count() == 0);
        CHECK_FALSE(world->get_2d_mode());
        CHECK_FALSE(world->has_renderable_payload());
    }
};

Gaussian make_gaussian(const Vector3 &p_position, const Color &p_dc) {
    Gaussian g;
    g.position = p_position;
    // Derive scale/rotation/opacity/sh_1 deterministically from position.x so the
    // round-trip can catch a payload path that drops/zeroes these attributes.
    // The signature is unchanged and position + byte-size assertions are unaffected.
    const float k = p_position.x;
    g.scale = Vector3(1.0f + k, 2.0f + 0.5f * k, 3.0f);
    // Non-axis-aligned rotation so x/y/z/w are all non-zero — a zero lane would
    // be hidden by a zero expectation in the component-wise round-trip check.
    g.rotation = Quaternion(Vector3(1.0f, 2.0f, 3.0f).normalized(), 0.1f * (k + 1.0f)).normalized();
    g.opacity = CLAMP(0.05f + 0.03f * k, 0.0f, 1.0f);
    g.sh_dc = p_dc;
    g.sh_1[0] = Vector3(0.1f + 0.05f * k, 0.1f, 0.1f);
    g.sh_1[1] = Vector3();
    g.sh_1[2] = Vector3();
    g.normal = Vector3(0.0f, 1.0f, 0.0f);
    g.area = 1.0f;
    g.brush_axes = Vector2(1.0f, 1.0f);
    g.stroke_age = 0.0f;
    g.painterly_meta = gaussian_pack_painterly_meta(17, 300);
    return g;
}

// Verifies that a round-tripped snapshot gaussian preserves the per-splat
// attributes make_gaussian derives from position.x (scale/rotation/opacity/
// sh_dc/sh_1[0]). Quaternions are compared sign-insensitively (q and -q are the
// same rotation). High-order SH (sh_high) is NOT checked here because these
// fixtures configure sh_high_order = 0 — the snapshot path returns it empty.
void _check_attributes_round_trip(const Gaussian &p_got, const Gaussian &p_expected) {
    CHECK(p_got.scale.is_equal_approx(p_expected.scale));
    // Quaternion equality is sign-insensitive (q and -q encode the same
    // rotation). Compare the RAW stored quaternions COMPONENT-WISE against
    // p_expected.rotation or its negation. (No pre-normalize, which would hide
    // scale corruption; no dot product, which is blind to corruption in
    // components where the expected quaternion is zero.)
    CHECK((p_got.rotation.is_equal_approx(p_expected.rotation) ||
            p_got.rotation.is_equal_approx(-p_expected.rotation)));
    CHECK(Math::abs(p_got.opacity - p_expected.opacity) < 0.02f);
    CHECK(Math::abs(p_got.sh_dc.r - p_expected.sh_dc.r) < 0.02f);
    CHECK(Math::abs(p_got.sh_dc.g - p_expected.sh_dc.g) < 0.02f);
    CHECK(Math::abs(p_got.sh_dc.b - p_expected.sh_dc.b) < 0.02f);
    CHECK(Math::abs(p_got.sh_dc.a - p_expected.sh_dc.a) < 0.02f);
    CHECK(p_got.sh_1[0].is_equal_approx(p_expected.sh_1[0]));
}

Vector<Gaussian> build_gaussians() {
    Vector<Gaussian> gaussians;
    gaussians.resize(4);
    gaussians.write[0] = make_gaussian(Vector3(0.0f, 0.0f, 0.0f), Color(1.0f, 0.0f, 0.0f, 1.0f));
    gaussians.write[1] = make_gaussian(Vector3(1.0f, 0.0f, 0.0f), Color(0.0f, 1.0f, 0.0f, 1.0f));
    gaussians.write[2] = make_gaussian(Vector3(0.0f, 1.0f, 0.0f), Color(0.0f, 0.0f, 1.0f, 1.0f));
    gaussians.write[3] = make_gaussian(Vector3(1.0f, 1.0f, 0.0f), Color(1.0f, 1.0f, 1.0f, 1.0f));
    return gaussians;
}

Vector<StaticChunk> build_chunks() {
    Vector<StaticChunk> chunks;
    chunks.resize(2);

    StaticChunk first;
    first.bounds = AABB(Vector3(-0.5f, -0.5f, -0.5f), Vector3(1.5f, 1.5f, 1.0f));
    first.center = first.bounds.get_center();
    first.radius = 1.5f;
    first.indices.resize(2);
    first.indices.write[0] = 0;
    first.indices.write[1] = 1;
    chunks.write[0] = first;

    StaticChunk second;
    second.bounds = AABB(Vector3(-0.5f, 0.5f, -0.5f), Vector3(1.5f, 1.5f, 1.0f));
    second.center = second.bounds.get_center();
    second.radius = 1.5f;
    second.indices.resize(2);
    second.indices.write[0] = 2;
    second.indices.write[1] = 3;
    chunks.write[1] = second;

    return chunks;
}

struct GsplatWorldSaverGuard {
    Ref<ResourceFormatSaverGaussianSplatWorld> saver;

    GsplatWorldSaverGuard() {
        saver.instantiate();
        ResourceSaver::add_resource_format_saver(saver, true); // true = at_front for priority
    }

    ~GsplatWorldSaverGuard() {
        if (saver.is_valid()) {
            ResourceSaver::remove_resource_format_saver(saver);
        }
	}
};

struct GsplatWorldCompressionSettingGuard {
    StringName key = StringName("rendering/gaussian_splatting/import/gsplatworld_compression_enabled");
    Variant previous_value;

    explicit GsplatWorldCompressionSettingGuard(bool p_enabled) {
        ProjectSettings *ps = ProjectSettings::get_singleton();
        if (!ps) {
            return;
        }
        previous_value = ps->has_setting(key) ? ps->get_setting(key) : Variant(false);
        ps->set_setting(key, p_enabled);
    }

    ~GsplatWorldCompressionSettingGuard() {
        ProjectSettings *ps = ProjectSettings::get_singleton();
        if (ps) {
            ps->set_setting(key, previous_value);
        }
    }
};

String _make_world_io_fixture_path(const String &p_prefix) {
    const uint64_t ticks = OS::get_singleton() ? OS::get_singleton()->get_ticks_usec() : 0;
    const String base_temp = OS::get_singleton() ? OS::get_singleton()->get_temp_path() : ".";
    return base_temp.path_join("godotgs_world_io_" + p_prefix + "_" + itos(ticks) + ".gsplatworld");
}

void _remove_world_io_fixture(const String &p_path) {
    DirAccess::remove_absolute(p_path);
}

bool _world_io_file_has_compression_flag(const String &p_path) {
    Ref<FileAccess> f = FileAccess::open(p_path, FileAccess::READ);
    if (!f.is_valid() || f->get_length() < 12) {
        return false;
    }
    f->seek(8); // magic + version
    return (f->get_32() & (1u << 4u)) != 0u;
}

Vector<Gaussian> build_staged_payload_gaussians(uint32_t p_count) {
    Vector<Gaussian> gaussians;
    gaussians.resize(p_count);
    for (uint32_t i = 0; i < p_count; i++) {
        // Distinct, asymmetric, all-NON-ZERO per-splat sh_dc and position so the
        // round-trip asserts catch a DC channel swap/zero AND a dropped position
        // lane (an all-white or zero-lane fixture would hide those, since a zero
        // expectation matches a zeroed result).
        const Color dc(0.1f + float(i % 5) * 0.15f, 0.2f + float(i % 3) * 0.2f,
                0.3f + float(i % 7) * 0.1f, 0.4f + float(i % 2) * 0.25f);
        gaussians.write[i] = make_gaussian(Vector3(float(i) + 1.0f, float(i % 7) + 2.0f, float(i % 3) + 3.0f), dc);
    }
    return gaussians;
}

bool write_staged_payload_fixture(const String &p_path, const Vector<Gaussian> &p_gaussians) {
    Ref<FileAccess> f = FileAccess::open(p_path, FileAccess::WRITE);
    if (!f.is_valid()) {
        return false;
    }
    f->store_buffer(reinterpret_cast<const uint8_t *>(p_gaussians.ptr()), uint64_t(p_gaussians.size()) * sizeof(Gaussian));
    f.unref();
    return true;
}

} // namespace

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] source sidecars defer dispatch but never remap direct validation") {
    const String path = _make_world_io_fixture_path("import_dispatch");
    Ref<GaussianData> data;
    data.instantiate();
    data->set_gaussians(build_staged_payload_gaussians(4));
    Ref<GaussianSplatWorld> world;
    world.instantiate();
    world->set_gaussian_data(data);
    ResourceFormatSaverGaussianSplatWorld saver;
    const Error saved = saver.save(world, path);
    CHECK(saved == OK);
    if (saved != OK) {
        return;
    }
    ResourceFormatLoaderGaussianSplatWorld loader;
    ResourceFormatLoaderImportedGaussianSplatWorld dispatch;
    CHECK(loader.recognize_path(path, "GaussianSplatWorld"));
    CHECK_FALSE(loader.recognize_path(path, "Texture2D"));
    CHECK_FALSE(dispatch.recognize_path(path, "GaussianSplatWorld"));
    Ref<FileAccess> sidecar = FileAccess::open(path + ".import", FileAccess::WRITE);
    CHECK(sidecar.is_valid());
    if (sidecar.is_null()) {
        _remove_world_io_fixture(path);
        return;
    }
    // Deliberately malformed metadata must fail closed, not select the raw
    // source as a fallback. Actual editor-generated remaps have a runtime test.
    sidecar->store_string("invalid import metadata\n");
    sidecar.unref();
    ERR_PRINT_OFF;
    const bool malformed_recognized = loader.recognize_path(path);
    const bool malformed_typed_recognized = loader.recognize_path(path, "GaussianSplatWorld");
    const bool malformed_dispatch_recognized = dispatch.recognize_path(path, "GaussianSplatWorld");
    ERR_PRINT_ON;
    CHECK_FALSE(malformed_recognized);
    CHECK_FALSE(malformed_typed_recognized);
    CHECK(malformed_dispatch_recognized);
    CHECK(dispatch.is_imported(path));
    CHECK(dispatch.has_custom_uid_support());
    // A self-remap is a constructed dispatch control, not an editor fixture.
    // It must select the raw loader rather than recursively reselect importer.
    Ref<ConfigFile> self_remap;
    self_remap.instantiate();
    self_remap->set_value("remap", "type", "GaussianSplatWorld");
    self_remap->set_value("remap", "path", path);
    self_remap->set_value("remap", "valid", false);
    CHECK(self_remap->save(path + ".import") == OK);
    CHECK_FALSE(dispatch.is_import_valid(path));
    CHECK(loader.recognize_path(path, "GaussianSplatWorld"));
    CHECK_FALSE(dispatch.recognize_path(path, "GaussianSplatWorld"));
    Error err = FAILED;
    Ref<Resource> raw = loader.load(path, "", &err);
    CHECK(raw.is_valid());
    CHECK(err == OK);
    Ref<GaussianSplatWorld> resident = loader.load_resident(path, &err);
    CHECK(resident.is_valid());
    CHECK(err == OK);
    raw.unref();
    resident.unref();
    Ref<FileAccess> corrupt = FileAccess::open(path, FileAccess::READ_WRITE);
    CHECK(corrupt.is_valid());
    if (corrupt.is_valid()) {
        corrupt->store_32(0); // Neither direct route may hide a corrupt source.
        corrupt.unref();
        ERR_PRINT_OFF;
        raw = loader.load(path, "", &err);
        ERR_PRINT_ON;
        CHECK(raw.is_null());
        CHECK(err != OK);
        ERR_PRINT_OFF;
        resident = loader.load_resident(path, &err);
        ERR_PRINT_ON;
        CHECK(resident.is_null());
        CHECK(err != OK);
    }
    _remove_world_io_fixture(path + ".import");
    _remove_world_io_fixture(path);
}

TEST_CASE("[GaussianSplatting][WorldIO] StagedFileChunkPayloadSource contiguous snapshot reads requested bytes") {
    const String path = _make_world_io_fixture_path("staged_contiguous");
    const Vector<Gaussian> gaussians = build_staged_payload_gaussians(16);
    REQUIRE(write_staged_payload_fixture(path, gaussians));

    Ref<StagedFileChunkPayloadSource> source;
    source.instantiate();
    source->configure(path, 0, 0, gaussians.size(), 0, 0, 0, AABB());

    LocalVector<Gaussian> snapshot;
    LocalVector<Vector3> sh_high;
    uint32_t sh_first = 0;
    uint32_t sh_high_count = 0;
    source->reset_io_counters();
    const bool ok = source->capture_chunk_snapshot(4, 5, snapshot, sh_high, sh_first, sh_high_count);

    CHECK(ok);
    CHECK_EQ(snapshot.size(), 5);
    if (snapshot.size() == 5) {
        CHECK(snapshot[0].position.is_equal_approx(gaussians[4].position));
        CHECK(snapshot[4].position.is_equal_approx(gaussians[8].position));
        // The full Gaussian struct is persisted/read verbatim, so scale/rotation/
        // opacity/sh_dc/sh_1 (all derived deterministically in make_gaussian) must
        // round-trip exactly. sh_high is empty in this fixture so it is not asserted.
        _check_attributes_round_trip(snapshot[0], gaussians[4]);
        _check_attributes_round_trip(snapshot[4], gaussians[8]);
    }
    CHECK_EQ(source->get_bytes_requested(), uint64_t(5) * sizeof(Gaussian));
    CHECK_EQ(source->get_bytes_read(), uint64_t(5) * sizeof(Gaussian));
    CHECK_EQ(source->get_file_open_count(), 1);

    LocalVector<Gaussian> second_snapshot;
    const bool second_ok = source->capture_chunk_snapshot(8, 1, second_snapshot, sh_high, sh_first, sh_high_count);
    CHECK(second_ok);
    CHECK_EQ(second_snapshot.size(), 1);
    if (second_snapshot.size() == 1) {
        CHECK(second_snapshot[0].position.is_equal_approx(gaussians[8].position));
        _check_attributes_round_trip(second_snapshot[0], gaussians[8]);
    }
    CHECK_EQ(source->get_bytes_requested(), uint64_t(6) * sizeof(Gaussian));
    CHECK_EQ(source->get_bytes_read(), uint64_t(6) * sizeof(Gaussian));
    CHECK_EQ(source->get_file_open_count(), 1);

    _remove_world_io_fixture(path);
}

TEST_CASE("[GaussianSplatting][WorldIO] StagedFileChunkPayloadSource sparse indexed snapshot avoids full span read") {
    const String path = _make_world_io_fixture_path("staged_sparse_indexed");
    const Vector<Gaussian> gaussians = build_staged_payload_gaussians(128);
    REQUIRE(write_staged_payload_fixture(path, gaussians));

    Ref<StagedFileChunkPayloadSource> source;
    source.instantiate();
    source->configure(path, 0, 0, gaussians.size(), 0, 0, 0, AABB());

    const uint32_t indices[] = { 2, 80, 127, 3 };
    LocalVector<Gaussian> snapshot;
    LocalVector<Vector3> sh_high;
    uint32_t sh_first = 0;
    uint32_t sh_high_count = 0;
    source->reset_io_counters();
    const bool ok = source->capture_indexed_chunk_snapshot(indices, 4, snapshot, sh_high, sh_first, sh_high_count);

    CHECK(ok);
    CHECK_EQ(snapshot.size(), 4);
    if (snapshot.size() == 4) {
        CHECK(snapshot[0].position.is_equal_approx(gaussians[2].position));
        CHECK(snapshot[1].position.is_equal_approx(gaussians[80].position));
        CHECK(snapshot[2].position.is_equal_approx(gaussians[127].position));
        CHECK(snapshot[3].position.is_equal_approx(gaussians[3].position));
        // The sparse-indexed path must also preserve every per-splat attribute,
        // each output slot mapping back to its requested source index. sh_high is
        // empty in this fixture so it is not asserted.
        _check_attributes_round_trip(snapshot[0], gaussians[2]);
        _check_attributes_round_trip(snapshot[1], gaussians[80]);
        _check_attributes_round_trip(snapshot[2], gaussians[127]);
        _check_attributes_round_trip(snapshot[3], gaussians[3]);
    }
    CHECK_EQ(source->get_bytes_requested(), uint64_t(4) * sizeof(Gaussian));
    CHECK_EQ(source->get_bytes_read(), uint64_t(4) * sizeof(Gaussian));
    CHECK_LT(source->get_bytes_read(), uint64_t(126) * sizeof(Gaussian));
    CHECK_EQ(source->get_file_open_count(), 1);

    _remove_world_io_fixture(path);
}

TEST_CASE("[GaussianSplatting][WorldIO] gsplatworld direct format saver/loader") {
    GsplatWorldCompressionSettingGuard compression_guard(false);
    // This test bypasses ResourceLoader/ResourceSaver to test our format directly
    Ref<GaussianData> gaussian_data;
    gaussian_data.instantiate();
    Vector<Gaussian> gaussians = build_gaussians();
    gaussian_data->set_gaussians(gaussians);

    // Verify set_gaussians worked
    CHECK_MESSAGE(gaussian_data->get_count() == 4, "GaussianData should have 4 splats after set_gaussians");

    Ref<GaussianSplatWorld> world;
    world.instantiate();
    world->set_gaussian_data(gaussian_data);
    world->set_bounds(gaussian_data->get_aabb());
    world->set_static_chunks(build_chunks());

    Dictionary metadata;
    metadata[StringName("lod_levels")] = 2;
    world->set_metadata(metadata);

    // Verify world has data before save
    CHECK_MESSAGE(world->get_gaussian_data()->get_count() == 4, "World should have 4 splats before save");
    CHECK_MESSAGE(world->get_static_chunks().size() == 2, "World should have 2 chunks before save");

    const String path = _make_world_io_fixture_path("direct_test");

    // Use our format saver directly
    ResourceFormatSaverGaussianSplatWorld saver;
    const Error save_err = saver.save(world, path);
    CHECK_MESSAGE(save_err == OK, "Direct saver should succeed");
    if (save_err != OK) {
        return;
    }

    // Verify file was written
    CHECK_MESSAGE(FileAccess::exists(path), "File should exist after save");
    Ref<FileAccess> f = FileAccess::open(path, FileAccess::READ);
    CHECK_MESSAGE(f.is_valid(), "Should be able to open saved file");
    if (f.is_valid()) {
        const uint64_t file_size = f->get_length();
        // Expected: 104 header + 4*144 gaussian + 2*56 chunk_table + 4*4 indices + metadata
        MESSAGE("File size: ", file_size, " bytes");
        CHECK_MESSAGE(file_size > 104, "File should be larger than just header");
        f.unref();
    }

    // Use our format loader directly
    ResourceFormatLoaderGaussianSplatWorld loader;
    Error load_err = OK;
    Ref<Resource> loaded_res = loader.load(path, "", &load_err);
    CHECK_MESSAGE(load_err == OK, "Direct loader should succeed");
    CHECK_MESSAGE(loaded_res.is_valid(), "Loaded resource should be valid");

    Ref<GaussianSplatWorld> loaded = loaded_res;
    CHECK_MESSAGE(loaded.is_valid(), "Loaded resource should be GaussianSplatWorld");
    if (!loaded.is_valid()) {
        return;
    }

    Ref<GaussianData> loaded_data = loaded->get_gaussian_data();
    CHECK_MESSAGE(loaded_data.is_null(), "Default uncompressed load should not materialize GaussianData");
    CHECK_FALSE(loaded->has_resident_gaussian_data());
    CHECK(loaded->has_chunk_payload_source());
    CHECK(loaded->is_payload_source_backed());
    CHECK(loaded->has_renderable_payload());
    CHECK_EQ(loaded->get_splat_count(), 4);

    const Vector<StaticChunk> &chunks = loaded->get_static_chunks();
    MESSAGE("Loaded chunk count: ", chunks.size());
    CHECK_EQ(chunks.size(), 2);
    CHECK_EQ(loaded->get_sh_first_order_count(), 1);
    CHECK_EQ(loaded->get_sh_high_order_count(), 0);

    Ref<ChunkPayloadSource> payload_source = loaded->get_chunk_payload_source();
    CHECK(payload_source.is_valid());
    CHECK(payload_source->is_valid());
    CHECK_EQ(payload_source->get_count(), 4);
    if (payload_source.is_valid()) {
        LocalVector<Gaussian> snapshot;
        LocalVector<Vector3> sh_high;
        uint32_t sh_first = 0;
        uint32_t sh_high_count = 0;
        const bool snapshot_ok = payload_source->capture_chunk_snapshot(0, 2,
                snapshot, sh_high, sh_first, sh_high_count);
        CHECK(snapshot_ok);
        CHECK_EQ(snapshot.size(), 2);
        if (snapshot.size() >= 1) {
            CHECK(snapshot[0].position.is_equal_approx(gaussians[0].position));
            CHECK_EQ(gaussian_get_palette_id(snapshot[0].painterly_meta), 17);
            CHECK_EQ(gaussian_get_brush_override_id(snapshot[0].painterly_meta), 300);
        }

        LocalVector<Gaussian> indexed_snapshot;
        const bool indexed_ok = chunks.size() >= 2 &&
                payload_source->capture_indexed_chunk_snapshot(chunks[1].indices.ptr(), chunks[1].indices.size(),
                        indexed_snapshot, sh_high, sh_first, sh_high_count);
        CHECK(indexed_ok);
        CHECK_EQ(indexed_snapshot.size(), 2);
        if (indexed_snapshot.size() >= 2) {
            CHECK(indexed_snapshot[0].position.is_equal_approx(gaussians[2].position));
            CHECK(indexed_snapshot[1].position.is_equal_approx(gaussians[3].position));
        }
    }

    const String resave_path = _make_world_io_fixture_path("direct_resave");
    const Error resave_err = saver.save(loaded, resave_path);
    CHECK_MESSAGE(resave_err == OK, "Saving a source-backed gsplatworld should write a preserved streamable payload.");
    CHECK_FALSE_MESSAGE(loaded->has_resident_gaussian_data(),
            "Generic save must not mutate a source-backed world into resident GaussianData.");
    CHECK(loaded->has_chunk_payload_source());
    CHECK(loaded->get_payload_mode() == String("streamable_uncompressed"));
    CHECK_MESSAGE(FileAccess::exists(resave_path), "Resaved source-backed gsplatworld should exist.");
    CHECK_FALSE_MESSAGE(_world_io_file_has_compression_flag(resave_path),
            "Generic save of a streamable source-backed world must stay uncompressed.");
    Error resaved_load_err = OK;
    Ref<Resource> resaved_res = loader.load(resave_path, "", &resaved_load_err);
    CHECK(resaved_load_err == OK);
    Ref<GaussianSplatWorld> resaved_world = resaved_res;
    CHECK(resaved_world.is_valid());
    if (resaved_world.is_valid()) {
        CHECK_FALSE(resaved_world->has_resident_gaussian_data());
        CHECK(resaved_world->has_chunk_payload_source());
        CHECK(resaved_world->is_streamable_payload());
    }
    _remove_world_io_fixture(resave_path);

    Ref<GaussianSplatWorld> resident_loaded = loader.load_resident(path, &load_err);
    CHECK_MESSAGE(load_err == OK, "Explicit resident loader should succeed");
    CHECK(resident_loaded.is_valid());
    if (resident_loaded.is_valid()) {
        Ref<GaussianData> resident_data = resident_loaded->get_gaussian_data();
        CHECK(resident_data.is_valid());
        CHECK(resident_loaded->has_resident_gaussian_data());
        CHECK_FALSE(resident_loaded->has_chunk_payload_source());
        CHECK_EQ(resident_loaded->get_splat_count(), 4);
        if (resident_data.is_valid()) {
            const Gaussian g0 = resident_data->get_gaussian(0);
            CHECK_EQ(gaussian_get_palette_id(g0.painterly_meta), 17);
            CHECK_EQ(gaussian_get_brush_override_id(g0.painterly_meta), 300);
        }
    }

    // Cleanup
    _remove_world_io_fixture(path);
}

TEST_CASE("[GaussianSplatting][WorldIO] gsplatworld save/load round-trip") {
    GsplatWorldCompressionSettingGuard compression_guard(false);
    // Check what resource type the loader returns for our extension
    String detected_type = ResourceLoader::get_resource_type("test.gsplatworld");
    MESSAGE("ResourceLoader detected type for .gsplatworld: '", detected_type, "'");

    // Register saver for test scope (workaround for test init order).
    GsplatWorldSaverGuard saver_guard;
    MESSAGE("Explicitly registered gsplatworld saver for test (at_front=true)");

    Ref<GaussianData> gaussian_data;
    gaussian_data.instantiate();
    Vector<Gaussian> gaussians = build_gaussians();
    gaussian_data->set_gaussians(gaussians);

    // Verify set_gaussians worked
    CHECK_MESSAGE(gaussian_data->get_count() == 4, "GaussianData should have 4 splats after set_gaussians");
    if (gaussian_data->get_count() != 4) {
        MESSAGE("CRITICAL: set_gaussians failed! Expected 4, got ", gaussian_data->get_count());
        return;
    }

    Ref<GaussianSplatWorld> world;
    world.instantiate();
    world->set_gaussian_data(gaussian_data);
    world->set_bounds(gaussian_data->get_aabb());
    world->set_static_chunks(build_chunks());

    Dictionary metadata;
    metadata[StringName("lod_levels")] = 2;
    metadata[StringName("author")] = String("test");
    world->set_metadata(metadata);

    const String path = _make_world_io_fixture_path("roundtrip");
    const Error save_err = ResourceSaver::save(world, path);
    CHECK_MESSAGE(save_err == OK, "Saving gsplatworld should succeed.");
    if (save_err != OK) {
        return;
    }

    // Check what ResourceSaver actually wrote
    {
        Ref<FileAccess> f = FileAccess::open(path, FileAccess::READ);
        if (f.is_valid()) {
            uint64_t fsize = f->get_length();
            MESSAGE("File saved via ResourceSaver, size: ", fsize, " bytes");
            if (fsize >= 4) {
                uint32_t magic = f->get_32();
                MESSAGE("File magic: 0x", String::num_int64(magic, 16), " (expected 0x57505347 for GSPW)");
                if (magic == 0x57505347) {
                    MESSAGE("File has correct GSPW magic - our saver was used!");
                    f->seek(12);
                    uint32_t splat_count = f->get_32();
                    MESSAGE("splat_count in file: ", splat_count);
                } else {
                    MESSAGE("File has WRONG magic - ResourceSaver used different saver!");
                    // Read first 50 bytes as text to see format
                    f->seek(0);
                    PackedByteArray first_bytes = f->get_buffer(MIN(fsize, (uint64_t)50));
                    String preview = String::utf8((const char*)first_bytes.ptr(), first_bytes.size());
                    MESSAGE("File preview: '", preview.substr(0, 50), "'");
                }
            }
            f.unref();
        }
    }

    Ref<GaussianSplatWorld> loaded = ResourceLoader::load(path);
    CHECK_MESSAGE(loaded.is_valid(), "Loading gsplatworld should succeed.");
    if (!loaded.is_valid()) {
        return;
    }

    Ref<GaussianData> loaded_data = loaded->get_gaussian_data();
    CHECK(loaded_data.is_null());
    CHECK_FALSE(loaded->has_resident_gaussian_data());
    CHECK(loaded->has_chunk_payload_source());
    CHECK_EQ(loaded->get_splat_count(), uint32_t(gaussians.size()));

    const Error materialize_err = loaded->materialize_resident_gaussian_data();
    CHECK(materialize_err == OK);
    loaded_data = loaded->get_gaussian_data();
    CHECK(loaded_data.is_valid());
    if (loaded_data.is_valid() && loaded_data->get_count() > 0) {
        MESSAGE("Materialized gaussian count via ResourceLoader: ", loaded_data->get_count());
        CHECK_EQ(loaded_data->get_count(), gaussians.size());
        const Gaussian g0 = loaded_data->get_gaussian(0);
        CHECK(g0.position.is_equal_approx(gaussians[0].position));
        CHECK(g0.sh_dc.is_equal_approx(gaussians[0].sh_dc));
        CHECK_EQ(gaussian_get_palette_id(g0.painterly_meta), 17);
        CHECK_EQ(gaussian_get_brush_override_id(g0.painterly_meta), 300);
    }

    const Vector<StaticChunk> &chunks = loaded->get_static_chunks();
    MESSAGE("Loaded chunk count via ResourceLoader: ", chunks.size());
    CHECK_EQ(chunks.size(), 2);
    if (chunks.size() >= 2) {
        CHECK_EQ(chunks[0].indices.size(), 2);
        CHECK_EQ(chunks[0].indices[0], 0);
        CHECK_EQ(chunks[1].indices[1], 3);
    }

    Dictionary loaded_metadata = loaded->get_metadata();
    CHECK(loaded_metadata.has(StringName("lod_levels")));
    CHECK(int(loaded_metadata[StringName("lod_levels")]) == 2);

    // Cleanup
    _remove_world_io_fixture(path);
}

namespace {

// #1048: component-exact Vector3 comparison. Every component is checked on its own
// so a failure names the axis; exact equality is correct because every value used
// below is exactly representable as a float32 and passes through store_float /
// get_float unchanged.
void _check_vec3_exact(const char *p_label, const Vector3 &p_got, const Vector3 &p_expected) {
    CHECK_MESSAGE(p_got.x == p_expected.x, String(p_label), ".x: got ", p_got, " expected ", p_expected);
    CHECK_MESSAGE(p_got.y == p_expected.y, String(p_label), ".y: got ", p_got, " expected ", p_expected);
    CHECK_MESSAGE(p_got.z == p_expected.z, String(p_label), ".z: got ", p_got, " expected ", p_expected);
}

// Every component differs from the other two in each vector, and the world is long
// in Z like a corridor. A symmetric or near-cubic vector round-trips "correctly"
// under an X/Z swap and would prove nothing.
Vector<StaticChunk> build_asymmetric_chunks() {
    Vector<StaticChunk> chunks;
    chunks.resize(2);

    StaticChunk first;
    first.bounds = AABB(Vector3(-3.25f, 0.5f, 11.75f), Vector3(2.5f, 0.75f, 17.0f));
    first.center = Vector3(-2.0f, 0.875f, 20.25f);
    first.radius = 9.5f;
    first.indices.resize(2);
    first.indices.write[0] = 0;
    first.indices.write[1] = 1;
    chunks.write[0] = first;

    StaticChunk second;
    second.bounds = AABB(Vector3(1.0f, -0.25f, 30.5f), Vector3(0.5f, 1.75f, 21.25f));
    second.center = Vector3(1.25f, 0.625f, 41.125f);
    second.radius = 10.75f;
    second.indices.resize(2);
    second.indices.write[0] = 2;
    second.indices.write[1] = 3;
    chunks.write[1] = second;

    return chunks;
}

void _check_world_vectors_exact(const char *p_route, const Ref<GaussianSplatWorld> &p_loaded,
        const AABB &p_expected_bounds, const Vector<StaticChunk> &p_expected_chunks) {
    MESSAGE("route: ", p_route);
    _check_vec3_exact("world bounds.position", p_loaded->get_bounds().position, p_expected_bounds.position);
    _check_vec3_exact("world bounds.size", p_loaded->get_bounds().size, p_expected_bounds.size);

    const Vector<StaticChunk> &chunks = p_loaded->get_static_chunks();
    if (chunks.size() != p_expected_chunks.size()) {
        FAIL("expected ", p_expected_chunks.size(), " chunks, got ", chunks.size());
        return;
    }
    for (int i = 0; i < chunks.size(); i++) {
        MESSAGE("chunk ", i);
        _check_vec3_exact("chunk bounds.position", chunks[i].bounds.position, p_expected_chunks[i].bounds.position);
        _check_vec3_exact("chunk bounds.size", chunks[i].bounds.size, p_expected_chunks[i].bounds.size);
        _check_vec3_exact("chunk center", chunks[i].center, p_expected_chunks[i].center);
        CHECK_EQ(chunks[i].radius, p_expected_chunks[i].radius);
    }
}

} // namespace

TEST_CASE("[GaussianSplatting][WorldIO] gsplatworld round-trip preserves Vector3 component order (#1048)") {
    GsplatWorldCompressionSettingGuard compression_guard(false);

    Ref<GaussianData> gaussian_data;
    gaussian_data.instantiate();
    gaussian_data->set_gaussians(build_gaussians());

    const AABB expected_bounds(Vector3(-3.25f, -0.25f, 11.75f), Vector3(4.75f, 2.25f, 40.0f));
    const Vector<StaticChunk> expected_chunks = build_asymmetric_chunks();

    Ref<GaussianSplatWorld> world;
    world.instantiate();
    world->set_gaussian_data(gaussian_data);
    world->set_bounds(expected_bounds);
    world->set_static_chunks(expected_chunks);

    const String path = _make_world_io_fixture_path("vec3_order");
    ResourceFormatSaverGaussianSplatWorld saver;
    const Error save_err = saver.save(world, path);
    if (save_err != OK) {
        FAIL("saving the asymmetric world failed with error ", int(save_err));
        _remove_world_io_fixture(path);
        return;
    }

    // Write side: the on-disk layout is x, y, z. Header bounds start after the seven
    // uint32 header fields; the chunk-table offset is the third uint64 after
    // chunk_count. Each float is read in its own statement so the read order is fixed.
    {
        Ref<FileAccess> f = FileAccess::open(path, FileAccess::READ);
        if (f.is_null()) {
            FAIL("cannot reopen the saved world at ", path);
            _remove_world_io_fixture(path);
            return;
        }
        f->seek(7u * sizeof(uint32_t));
        float raw[6];
        for (float &value : raw) {
            value = f->get_float();
        }
        _check_vec3_exact("on-disk bounds.position", Vector3(raw[0], raw[1], raw[2]), expected_bounds.position);
        _check_vec3_exact("on-disk bounds.size", Vector3(raw[3], raw[4], raw[5]), expected_bounds.size);

        f->seek(7u * sizeof(uint32_t) + 6u * sizeof(float) + sizeof(uint32_t) + 2u * sizeof(uint64_t));
        const uint64_t chunk_table_offset = f->get_64();
        f->seek(chunk_table_offset);
        float record[9];
        for (float &value : record) {
            value = f->get_float();
        }
        _check_vec3_exact("on-disk chunk[0] bounds.position", Vector3(record[0], record[1], record[2]),
                expected_chunks[0].bounds.position);
        _check_vec3_exact("on-disk chunk[0] bounds.size", Vector3(record[3], record[4], record[5]),
                expected_chunks[0].bounds.size);
        _check_vec3_exact("on-disk chunk[0] center", Vector3(record[6], record[7], record[8]),
                expected_chunks[0].center);
    }

    // Read side, both load routes.
    ResourceFormatLoaderGaussianSplatWorld loader;
    Error load_err = OK;
    Ref<GaussianSplatWorld> streamed = loader.load(path, "", &load_err);
    if (load_err != OK || streamed.is_null()) {
        FAIL("streamable load failed with error ", int(load_err));
    } else {
        _check_world_vectors_exact("streamable load", streamed, expected_bounds, expected_chunks);
        Ref<ChunkPayloadSource> source = streamed->get_chunk_payload_source();
        if (source.is_null()) {
            FAIL("streamable load attached no chunk payload source");
        } else {
            _check_vec3_exact("payload source bounds.position", source->get_bounds().position, expected_bounds.position);
            _check_vec3_exact("payload source bounds.size", source->get_bounds().size, expected_bounds.size);
        }
    }

    load_err = OK;
    Ref<GaussianSplatWorld> resident = loader.load_resident(path, &load_err);
    if (load_err != OK || resident.is_null()) {
        FAIL("resident load failed with error ", int(load_err));
    } else {
        _check_world_vectors_exact("resident load", resident, expected_bounds, expected_chunks);
    }

    _remove_world_io_fixture(path);
}

TEST_CASE("[GaussianSplatting][WorldIO] compressed gsplatworld remains resident-only") {
    GsplatWorldCompressionSettingGuard compression_guard(true);

    Ref<GaussianData> gaussian_data;
    gaussian_data.instantiate();
    Vector<Gaussian> gaussians;
    gaussians.resize(16); // > 1KB so the saver attempts compression.
    for (int i = 0; i < gaussians.size(); i++) {
        gaussians.write[i] = make_gaussian(Vector3(float(i), 0.0f, 0.0f), Color(1.0f, 0.0f, 0.0f, 1.0f));
    }
    gaussian_data->set_gaussians(gaussians);

    Ref<GaussianSplatWorld> world;
    world.instantiate();
    world->set_gaussian_data(gaussian_data);
    world->set_bounds(gaussian_data->get_aabb());

    const String path = _make_world_io_fixture_path("compressed_resident");
    ResourceFormatSaverGaussianSplatWorld saver;
    const Error save_err = saver.save_resident_compressed(world, path);
    CHECK(save_err == OK);
    if (save_err != OK) {
        return;
    }

    Ref<FileAccess> f = FileAccess::open(path, FileAccess::READ);
    REQUIRE(f.is_valid());
    f->seek(8); // magic + version
    const uint32_t flags = f->get_32();
    CHECK_MESSAGE((flags & (1u << 4u)) != 0u, "Fixture should exercise the compressed load path");

    ResourceFormatLoaderGaussianSplatWorld loader;
    Error load_err = OK;
    Ref<Resource> loaded_res = loader.load(path, "", &load_err);
    CHECK(load_err == OK);
    Ref<GaussianSplatWorld> loaded = loaded_res;
    CHECK(loaded.is_valid());
    if (loaded.is_valid()) {
        CHECK(loaded->has_resident_gaussian_data());
        CHECK_FALSE(loaded->has_chunk_payload_source());
        CHECK_EQ(loaded->get_splat_count(), uint32_t(gaussians.size()));
        CHECK(loaded->get_gaussian_data().is_valid());
    }

    _remove_world_io_fixture(path);
}

TEST_CASE("[GaussianSplatting][WorldIO] high-ratio compressed world loads (no ratio-cap false-reject)") {
    // #460 regression: an earlier revision of the compressed-path guard rejected
    // any world whose decompressed:compressed ratio exceeded 256:1. But
    // save_resident_compressed gzips raw bytes with no ratio limit, so a highly
    // regular payload (here many IDENTICAL splats) legitimately blows past 256:1.
    // Such a valid, saver-produced file must still round-trip.
    GsplatWorldCompressionSettingGuard compression_guard(true);

    Ref<GaussianData> gaussian_data;
    gaussian_data.instantiate();
    Vector<Gaussian> gaussians;
    const int count = 16384; // ~2.3 MB of identical splats.
    gaussians.resize(count);
    // Zero-initialized (identical) splats gzip to a few hundred bytes, giving a
    // ratio in the thousands:1 — unambiguously past the old 256:1 cap. (The test
    // only checks load success + count, so degenerate gaussian values are fine.)
    Gaussian g;
    memset(&g, 0, sizeof(Gaussian));
    for (int i = 0; i < count; i++) {
        gaussians.write[i] = g;
    }
    gaussian_data->set_gaussians(gaussians);

    Ref<GaussianSplatWorld> world;
    world.instantiate();
    world->set_gaussian_data(gaussian_data);
    world->set_bounds(gaussian_data->get_aabb());

    const String path = _make_world_io_fixture_path("high_ratio_compressed");
    ResourceFormatSaverGaussianSplatWorld saver;
    REQUIRE(saver.save_resident_compressed(world, path) == OK);

    // Confirm the fixture actually exceeds the old 256:1 cap, so it genuinely
    // exercises the regression (read gaussian_offset @56, then the compressed_size
    // prefix at that offset).
    Ref<FileAccess> f = FileAccess::open(path, FileAccess::READ);
    REQUIRE(f.is_valid());
    f->seek(8);
    const uint32_t flags = f->get_32();
    REQUIRE_MESSAGE((flags & (1u << 4u)) != 0u, "fixture must be compressed");
    f->seek(56);
    const uint64_t gaussian_offset = f->get_64();
    f->seek(gaussian_offset);
    const uint64_t compressed_size = f->get_64();
    f.unref();
    const uint64_t decompressed_bytes = uint64_t(count) * sizeof(Gaussian);
    REQUIRE(compressed_size > 0);
    CHECK_MESSAGE(decompressed_bytes > compressed_size * 256ull,
            "fixture ratio must exceed the old 256:1 cap to exercise the #460 regression");

    ResourceFormatLoaderGaussianSplatWorld loader;
    Error load_err = OK;
    Ref<Resource> loaded_res = loader.load(path, "", &load_err);
    CHECK_EQ(load_err, OK);
    Ref<GaussianSplatWorld> loaded = loaded_res;
    REQUIRE(loaded.is_valid());
    CHECK_EQ(loaded->get_splat_count(), uint32_t(count));

    _remove_world_io_fixture(path);
}

TEST_CASE("[GaussianSplatting][WorldIO] explicit resident-uncompressed save loads resident by default") {
    Ref<GaussianData> gaussian_data;
    gaussian_data.instantiate();
    Vector<Gaussian> gaussians = build_gaussians();
    gaussian_data->set_gaussians(gaussians);

    Ref<GaussianSplatWorld> source_world;
    source_world.instantiate();
    source_world->set_gaussian_data(gaussian_data);
    source_world->set_bounds(gaussian_data->get_aabb());
    source_world->set_static_chunks(build_chunks());

    const String streamable_path = _make_world_io_fixture_path("resident_uncompressed_source");
    const String resident_path = _make_world_io_fixture_path("resident_uncompressed_export");
    ResourceFormatSaverGaussianSplatWorld saver;
    REQUIRE(saver.save(source_world, streamable_path) == OK);

    ResourceFormatLoaderGaussianSplatWorld loader;
    Error load_err = OK;
    Ref<GaussianSplatWorld> source_backed = loader.load(streamable_path, "", &load_err);
    REQUIRE(load_err == OK);
    REQUIRE(source_backed.is_valid());
    CHECK(source_backed->has_chunk_payload_source());
    CHECK_FALSE(source_backed->has_resident_gaussian_data());

    REQUIRE(saver.save_resident_uncompressed(source_backed, resident_path) == OK);
    CHECK_FALSE_MESSAGE(_world_io_file_has_compression_flag(resident_path),
            "Explicit resident-uncompressed save must remain uncompressed.");

    Ref<GaussianSplatWorld> resident_loaded = loader.load(resident_path, "", &load_err);
    REQUIRE(load_err == OK);
    REQUIRE(resident_loaded.is_valid());
    CHECK(resident_loaded->has_resident_gaussian_data());
    CHECK_FALSE(resident_loaded->has_chunk_payload_source());
    CHECK_FALSE(resident_loaded->is_streamable_payload());
    REQUIRE(resident_loaded->get_gaussian_data().is_valid());
    CHECK_EQ(resident_loaded->get_gaussian_data()->get_count(), gaussians.size());

    _remove_world_io_fixture(streamable_path);
    _remove_world_io_fixture(resident_path);
}

TEST_CASE("[GaussianSplatting][WorldIO] explicit compressed save compresses small resident payloads") {
    Ref<GaussianData> gaussian_data;
    gaussian_data.instantiate();
    Vector<Gaussian> gaussians;
    gaussians.resize(1);
    gaussians.write[0] = make_gaussian(Vector3(0.25f, 0.5f, 0.75f), Color(0.25f, 0.5f, 0.75f, 1.0f));
    gaussian_data->set_gaussians(gaussians);

    Ref<GaussianSplatWorld> world;
    world.instantiate();
    world->set_gaussian_data(gaussian_data);
    world->set_bounds(gaussian_data->get_aabb());

    const String path = _make_world_io_fixture_path("small_explicit_compressed");
    ResourceFormatSaverGaussianSplatWorld saver;
    const Error save_err = saver.save_resident_compressed(world, path);
    CHECK_MESSAGE(save_err == OK, "Explicit resident-compressed save must compress even <=1024-byte payloads.");
    if (save_err != OK) {
        _remove_world_io_fixture(path);
        return;
    }
    CHECK_MESSAGE(_world_io_file_has_compression_flag(path),
            "Explicit resident-compressed small payload save must not silently fall back to uncompressed output.");

    ResourceFormatLoaderGaussianSplatWorld loader;
    Error load_err = OK;
    Ref<Resource> loaded_res = loader.load(path, "", &load_err);
    CHECK(load_err == OK);
    Ref<GaussianSplatWorld> loaded = loaded_res;
    CHECK(loaded.is_valid());
    if (loaded.is_valid()) {
        CHECK(loaded->has_resident_gaussian_data());
        CHECK_FALSE(loaded->has_chunk_payload_source());
        CHECK_EQ(loaded->get_payload_mode(), String("resident_only"));
        REQUIRE(loaded->get_gaussian_data().is_valid());
        CHECK_EQ(loaded->get_gaussian_data()->get_count(), 1);
    }

    _remove_world_io_fixture(path);
}

TEST_CASE("[GaussianSplatting][WorldIO] explicit compressed save fails when no compressed payload can be produced") {
    Ref<GaussianData> gaussian_data;
    gaussian_data.instantiate();
    gaussian_data->resize(0);

    Ref<GaussianSplatWorld> world;
    world.instantiate();
    world->set_gaussian_data(gaussian_data);

    const String path = _make_world_io_fixture_path("empty_explicit_compressed");
    ResourceFormatSaverGaussianSplatWorld saver;
    const Error save_err = saver.save_resident_compressed(world, path);
    CHECK_MESSAGE(save_err != OK,
            "Explicit resident-compressed save must fail loudly when there is no gaussian payload to compress.");
    CHECK_FALSE_MESSAGE(FileAccess::exists(path),
            "Failed explicit resident-compressed save must not leave an uncompressed world file behind.");

    _remove_world_io_fixture(path);
}

TEST_CASE("[GaussianSplatting][WorldIO] ResourceSaver preserves streamable payload when compression setting is enabled") {
    GsplatWorldSaverGuard saver_guard;
    GsplatWorldCompressionSettingGuard compression_guard(true);

    Ref<GaussianData> gaussian_data;
    gaussian_data.instantiate();
    Vector<Gaussian> gaussians;
    gaussians.resize(16);
    for (int i = 0; i < gaussians.size(); i++) {
        gaussians.write[i] = make_gaussian(Vector3(float(i), float(i % 4), 0.0f), Color(1.0f, 1.0f, 1.0f, 1.0f));
    }
    gaussian_data->set_gaussians(gaussians);

    Ref<GaussianSplatWorld> world;
    world.instantiate();
    world->set_gaussian_data(gaussian_data);
    world->set_bounds(gaussian_data->get_aabb());
    world->set_static_chunks(build_chunks());

    const String source_path = _make_world_io_fixture_path("resource_saver_source");
    const String resave_path = _make_world_io_fixture_path("resource_saver_resave");
    const Error save_err = ResourceSaver::save(world, source_path);
    CHECK(save_err == OK);
    CHECK_FALSE_MESSAGE(_world_io_file_has_compression_flag(source_path),
            "Generic ResourceSaver::save() must not use ambient compression for world files.");
    if (save_err != OK) {
        _remove_world_io_fixture(source_path);
        _remove_world_io_fixture(resave_path);
        return;
    }

    Ref<GaussianSplatWorld> loaded = ResourceLoader::load(source_path, "GaussianSplatWorld",
            ResourceFormatLoader::CACHE_MODE_IGNORE);
    CHECK(loaded.is_valid());
    if (!loaded.is_valid()) {
        _remove_world_io_fixture(source_path);
        _remove_world_io_fixture(resave_path);
        return;
    }
    CHECK(loaded->is_streamable_payload());
    CHECK_FALSE(loaded->has_resident_gaussian_data());

    const Error resave_err = ResourceSaver::save(loaded, resave_path);
    CHECK(resave_err == OK);
    CHECK_FALSE(loaded->has_resident_gaussian_data());
    CHECK(loaded->is_streamable_payload());
    CHECK_FALSE_MESSAGE(_world_io_file_has_compression_flag(resave_path),
            "Save/load/save of a streamable world must remain uncompressed even when compression is enabled globally.");

    Ref<GaussianSplatWorld> reloaded = ResourceLoader::load(resave_path, "GaussianSplatWorld",
            ResourceFormatLoader::CACHE_MODE_IGNORE);
    CHECK(reloaded.is_valid());
    if (reloaded.is_valid()) {
        CHECK_FALSE(reloaded->has_resident_gaussian_data());
        CHECK(reloaded->has_chunk_payload_source());
        CHECK(reloaded->is_streamable_payload());
        CHECK(reloaded->get_payload_mode() == String("streamable_uncompressed"));
    }

    ResourceFormatSaverGaussianSplatWorld explicit_saver;
    const String compressed_path = _make_world_io_fixture_path("resource_saver_explicit_compressed");
    CHECK(explicit_saver.save_resident_compressed(world, compressed_path) == OK);
    CHECK_MESSAGE(_world_io_file_has_compression_flag(compressed_path),
            "Compressed world export must be explicit resident-only output.");
    _remove_world_io_fixture(compressed_path);
    _remove_world_io_fixture(source_path);
    _remove_world_io_fixture(resave_path);
}

namespace {

struct MalformedWorldHeader {
    uint32_t magic = 0x57505347u; // 'GSPW'
    uint32_t version = 1u;
    uint32_t flags = 0u;
    uint32_t splat_count = 0u;
    uint32_t sh_degree = 0u;
    uint32_t sh_first_order = 0u;
    uint32_t sh_high_order = 0u;
    Vector3 bounds_pos;
    Vector3 bounds_size;
    uint32_t chunk_count = 0u;
    uint64_t gaussian_offset = 104u;
    uint64_t sh_offset = 0u;
    uint64_t chunk_table_offset = 0u;
    uint64_t indices_offset = 0u;
    uint64_t metadata_offset = 0u;
    uint64_t metadata_size = 0u;
};

bool _write_malformed_world(const String &p_path, const MalformedWorldHeader &p_header, uint64_t p_pad_bytes = 0) {
    Ref<FileAccess> f = FileAccess::open(p_path, FileAccess::WRITE);
    if (f.is_null()) {
        return false;
    }
    f->store_32(p_header.magic);
    f->store_32(p_header.version);
    f->store_32(p_header.flags);
    f->store_32(p_header.splat_count);
    f->store_32(p_header.sh_degree);
    f->store_32(p_header.sh_first_order);
    f->store_32(p_header.sh_high_order);
    f->store_float(p_header.bounds_pos.x);
    f->store_float(p_header.bounds_pos.y);
    f->store_float(p_header.bounds_pos.z);
    f->store_float(p_header.bounds_size.x);
    f->store_float(p_header.bounds_size.y);
    f->store_float(p_header.bounds_size.z);
    f->store_32(p_header.chunk_count);
    f->store_64(p_header.gaussian_offset);
    f->store_64(p_header.sh_offset);
    f->store_64(p_header.chunk_table_offset);
    f->store_64(p_header.indices_offset);
    f->store_64(p_header.metadata_offset);
    f->store_64(p_header.metadata_size);
    for (uint64_t i = 0; i < p_pad_bytes; i++) {
        f->store_8(0);
    }
    f.unref();
    return true;
}

// Returns a header describing a structurally VALID single-splat world: a fully
// populated 104-byte header (correct magic+version) with no metadata/chunk/
// high-SH sections. When written with exactly sizeof(Gaussian) padding bytes the
// gaussian payload range [gaussian_offset, gaussian_offset + 1*sizeof(Gaussian))
// fits within the 248-byte file, so every offset/length guard in the loader
// passes. The ONLY way such a file fails to load is if the caller corrupts a
// single field (magic or version) before writing it -- which is what isolates
// the magic/version rejection under test.
MalformedWorldHeader _valid_single_splat_header() {
    MalformedWorldHeader hdr;
    hdr.magic = 0x57505347u; // 'GSPW'
    hdr.version = 1u; // kWorldVersion
    hdr.flags = 0u; // no metadata, chunks, or high-SH sections
    hdr.splat_count = 1u; // one gaussian of payload follows the header
    hdr.sh_degree = 0u;
    hdr.sh_first_order = 0u;
    hdr.sh_high_order = 0u;
    hdr.chunk_count = 0u;
    hdr.gaussian_offset = 104u; // == kHeaderSizeBytes; payload begins right after header
    return hdr;
}

} // namespace

TEST_CASE("[GaussianSplatting][WorldIO][MalformedCorpus] gsplatworld rejects metadata range overflow via fits_within") {
    // Exercises the F5 fits_within helper on the metadata range. The OLD code
    // computed `metadata_offset + metadata_size > file_len`, which wraps when
    // metadata_size is near UINT64_MAX, producing a small sum that slips past
    // the comparison. The new helper rejects via the offset/size split.
    const String path = _make_world_io_fixture_path("malformed_fits_within");

    const uint64_t pad = 256u;
    const uint64_t file_len = 104u + pad;

    MalformedWorldHeader hdr;
    hdr.flags = 1u << 0u; // kFlagHasMetadata
    hdr.splat_count = 0u;
    hdr.gaussian_offset = 104u;
    hdr.metadata_offset = file_len - 4u;
    hdr.metadata_size = UINT64_MAX - 8u;
    REQUIRE(_write_malformed_world(path, hdr, pad));

    ResourceFormatLoaderGaussianSplatWorld loader;
    Error err = OK;
    Ref<Resource> result = loader.load(path, "", &err);
    CHECK_EQ(err, ERR_FILE_CORRUPT);
    CHECK_FALSE(result.is_valid());

    _remove_world_io_fixture(path);
}

TEST_CASE("[GaussianSplatting][WorldIO][MalformedCorpus] gsplatworld rejects bad magic") {
    // A plausible-but-wrong first uint32 must be rejected as an unrecognized
    // format (magic != kWorldMagic -> ERR_FILE_UNRECOGNIZED) without crashing.
    //
    // The fixture is an OTHERWISE-VALID single-splat world (104-byte header +
    // sizeof(Gaussian) padding, splat_count=1, gaussian_offset=104, file_len=248)
    // with ONLY the magic corrupted. Because the file is structurally loadable,
    // the gaussian_offset/length guards (gaussian_offset >= file_len, fits_within)
    // would NOT pre-empt: with a correct magic this exact file loads OK (asserted
    // below). So the magic check at io/gaussian_splat_world_io.cpp:486 is the sole
    // reason this load fails, and a regression that stopped validating the magic
    // would surface as err == OK rather than ERR_FILE_UNRECOGNIZED.
    const String path = _make_world_io_fixture_path("malformed_bad_magic");

    MalformedWorldHeader hdr = _valid_single_splat_header();
    hdr.magic = 0xDEADBEEFu; // wrong magic; correct is 0x57505347 ('GSPW')
    REQUIRE(_write_malformed_world(path, hdr, sizeof(Gaussian)));

    ResourceFormatLoaderGaussianSplatWorld loader;
    Error err = OK;
    Ref<Resource> result = loader.load(path, "", &err);
    CHECK_EQ(err, ERR_FILE_UNRECOGNIZED);
    CHECK_FALSE(result.is_valid());

    // Sanity: the SAME fixture with the correct magic loads successfully, proving
    // the corrupted field is the only defect (no offset/length guard pre-empts it).
    const String valid_path = _make_world_io_fixture_path("bad_magic_sanity_valid");
    REQUIRE(_write_malformed_world(valid_path, _valid_single_splat_header(), sizeof(Gaussian)));
    Error sanity_err = ERR_BUG;
    Ref<Resource> sanity_result = loader.load(valid_path, "", &sanity_err);
    CHECK_EQ(sanity_err, OK);
    CHECK(sanity_result.is_valid());

    _remove_world_io_fixture(valid_path);
    _remove_world_io_fixture(path);
}

TEST_CASE("[GaussianSplatting][WorldIO][MalformedCorpus] gsplatworld rejects wrong version") {
    // Correct GSPW magic but a version != kWorldVersion must be rejected as
    // corrupt (ERR_FILE_CORRUPT) without crashing.
    //
    // The fixture is an OTHERWISE-VALID single-splat world (104-byte header +
    // sizeof(Gaussian) padding, splat_count=1, gaussian_offset=104, file_len=248)
    // with ONLY the version corrupted. This matters because the version check
    // (io/gaussian_splat_world_io.cpp:494) and several later offset/length guards
    // all return the SAME ERR_FILE_CORRUPT. The previous zero-splat fixture
    // (gaussian_offset == file_len == 104) tripped the gaussian_offset >= file_len
    // guard, so a regression that stopped validating the version would STILL have
    // returned ERR_FILE_CORRUPT and passed. With file_len=248 and a self-consistent
    // payload range, no offset/length guard fires (the same file with a correct
    // version loads OK, asserted below), so the version check is the sole defect.
    const String path = _make_world_io_fixture_path("malformed_wrong_version");

    MalformedWorldHeader hdr = _valid_single_splat_header();
    hdr.version = 1u + 1000u; // kWorldVersion is 1; anything else is rejected
    REQUIRE(_write_malformed_world(path, hdr, sizeof(Gaussian)));

    ResourceFormatLoaderGaussianSplatWorld loader;
    Error err = OK;
    Ref<Resource> result = loader.load(path, "", &err);
    CHECK_EQ(err, ERR_FILE_CORRUPT);
    CHECK_FALSE(result.is_valid());

    // Sanity: the SAME fixture with the correct version loads successfully, proving
    // the corrupted field is the only defect (no offset/length guard pre-empts it).
    const String valid_path = _make_world_io_fixture_path("wrong_version_sanity_valid");
    REQUIRE(_write_malformed_world(valid_path, _valid_single_splat_header(), sizeof(Gaussian)));
    Error sanity_err = ERR_BUG;
    Ref<Resource> sanity_result = loader.load(valid_path, "", &sanity_err);
    CHECK_EQ(sanity_err, OK);
    CHECK(sanity_result.is_valid());

    _remove_world_io_fixture(valid_path);
    _remove_world_io_fixture(path);
}

TEST_CASE("[GaussianSplatting][WorldIO][MalformedCorpus] gsplatworld rejects truncated file") {
    // Valid magic + version but the file ends mid-header (far shorter than the
    // 104-byte header the loader requires). The loader's file-length guard
    // (file_len < kHeaderSizeBytes) must reject this as corrupt with no OOB read
    // and no crash. We write only 16 bytes: magic, version, flags, splat_count.
    const String path = _make_world_io_fixture_path("malformed_truncated");

    {
        Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
        REQUIRE(f.is_valid());
        f->store_32(0x57505347u); // valid magic
        f->store_32(1u); // valid version (kWorldVersion)
        f->store_32(0u); // flags
        f->store_32(0u); // splat_count -- file ends here at 16 bytes, well under 104
        f.unref();
    }

    REQUIRE(FileAccess::exists(path));
    REQUIRE(FileAccess::get_size(path) < 104u);

    ResourceFormatLoaderGaussianSplatWorld loader;
    Error err = OK;
    Ref<Resource> result = loader.load(path, "", &err);
    CHECK_EQ(err, ERR_FILE_CORRUPT);
    CHECK_FALSE(result.is_valid());

    _remove_world_io_fixture(path);
}

TEST_CASE("[GaussianSplatting][WorldIO][MalformedCorpus] gsplatworld rejects high SH count without high SH flag") {
    const String path = _make_world_io_fixture_path("malformed_sh_flag_mismatch");

    MalformedWorldHeader hdr;
    hdr.flags = 0u;
    hdr.splat_count = 1u;
    hdr.sh_high_order = 1u;
    hdr.gaussian_offset = 104u;
    REQUIRE(_write_malformed_world(path, hdr, sizeof(Gaussian)));

    ResourceFormatLoaderGaussianSplatWorld loader;
    Error err = OK;
    Ref<Resource> result = loader.load(path, "", &err);
    CHECK_EQ(err, ERR_FILE_CORRUPT);
    CHECK_FALSE(result.is_valid());

    _remove_world_io_fixture(path);
}

namespace {

// Writes a compressed-flag world whose header claims `p_splat_count` splats but
// whose on-disk compressed blob is only `p_blob_bytes` long. The gaussian section
// is laid out as the loader expects for a compressed world: an 8-byte
// little-endian `compressed_size` prefix at `gaussian_offset` (== 104) followed by
// `compressed_size` blob bytes, sized so the loader's pre-existing
// `compressed_size <= compressed_capacity` guard passes and control reaches the
// splat_count bound under test. The blob is zero-filled: a valid gzip stream is
// not needed because the splat_count guard fires before any decompression.
bool _write_compressed_world_oversized_count(const String &p_path, uint32_t p_splat_count, uint64_t p_blob_bytes) {
    Ref<FileAccess> f = FileAccess::open(p_path, FileAccess::WRITE);
    if (f.is_null()) {
        return false;
    }
    const uint32_t kFlagCompressedBit = 1u << 4u;
    f->store_32(0x57505347u); // magic 'GSPW'
    f->store_32(1u); // version (kWorldVersion)
    f->store_32(kFlagCompressedBit); // flags: compressed
    f->store_32(p_splat_count);
    f->store_32(0u); // sh_degree
    f->store_32(0u); // sh_first_order
    f->store_32(0u); // sh_high_order
    for (int i = 0; i < 6; i++) {
        f->store_float(0.0f); // bounds pos + size
    }
    f->store_32(0u); // chunk_count
    f->store_64(104u); // gaussian_offset (== kHeaderSizeBytes)
    f->store_64(0u); // sh_offset
    f->store_64(0u); // chunk_table_offset
    f->store_64(0u); // indices_offset
    f->store_64(0u); // metadata_offset
    f->store_64(0u); // metadata_size
    // Gaussian section for a compressed world: [8-byte compressed_size][blob].
    f->store_64(p_blob_bytes);
    for (uint64_t i = 0; i < p_blob_bytes; i++) {
        f->store_8(0);
    }
    f.unref();
    return true;
}

} // namespace

TEST_CASE("[GaussianSplatting][WorldIO][MalformedCorpus] gsplatworld rejects compressed splat_count that overflows the resident payload cap") {
    // A1 regression: the compressed path decouples splat_count from file length,
    // so a crafted ~140-byte file can claim a huge splat_count. splat_count =
    // 20,000,000 => gaussian_bytes ~2.88 GiB, which sits between INT32_MAX (~2 GiB,
    // the gzip decompression limit) and UINT32_MAX. Such a payload can NEVER gzip-
    // decompress, so the compressed cap must reject it up front (ERR_FILE_CORRUPT,
    // no ~2.88 GiB allocation, no abort) rather than letting the loader resize and
    // then fail in _decompress_data. (A larger count like 200M is also rejected;
    // this value specifically guards the 2-4 GiB band the old UINT32_MAX cap missed.)
    const String path = _make_world_io_fixture_path("compressed_oversized_count");

    REQUIRE(_write_compressed_world_oversized_count(path, 20000000u, 32u));

    ResourceFormatLoaderGaussianSplatWorld loader;
    Error err = OK;
    Ref<Resource> result = loader.load(path, "", &err);
    CHECK_EQ(err, ERR_FILE_CORRUPT);
    CHECK_FALSE(result.is_valid());

    _remove_world_io_fixture(path);
}

TEST_CASE("[GaussianSplatting][WorldIO][MalformedCorpus] gsplatworld rejects a compressed file whose blob does not decompress to the declared size") {
    // A1 regression: a small crafted compressed file whose splat_count stays under
    // the absolute cap (here 1,000 splats = 144 KB) is NOT rejected by the pre-alloc
    // guard (by design — no ratio cap, so valid high-ratio worlds are never
    // false-rejected). It must still be rejected cleanly (ERR_FILE_CORRUPT, no
    // abort) when the 16-byte blob fails to decompress to the declared payload
    // size. This proves removing the ratio cap did not reopen a crash path.
    const String path = _make_world_io_fixture_path("compressed_bad_blob");

    REQUIRE(_write_compressed_world_oversized_count(path, 1000u, 16u));

    ResourceFormatLoaderGaussianSplatWorld loader;
    Error err = OK;
    Ref<Resource> result = loader.load(path, "", &err);
    CHECK_EQ(err, ERR_FILE_CORRUPT);
    CHECK_FALSE(result.is_valid());

    _remove_world_io_fixture(path);
}

// The SH extent guards form a ladder over splat_count * sh_high_order (both are
// uncapped uint32 header fields — the loader deliberately does NOT clamp
// sh_high_order, see io/gaussian_splat_world_io.cpp): (1) checked_mul_u64 rejects
// products whose *byte* size overflows uint64; (2) the UINT32_MAX count cap (#582)
// rejects products that fit uint64 but exceed the uint32-indexed LocalVector that
// both the resident payload and the file-backed staged capture use; (3) fits_within
// rejects byte extents that do not fit the file. Guard (2) is exercised end-to-end
// by the two #582 regressions at the end of this file.

TEST_CASE("[GaussianSplatting][WorldIO][MalformedCorpus] gsplatworld rejects chunk-index byte-count overflow") {
    // Crafts a chunk record whose indices_offset+index_count produces a
    // total_indices near UINT64_MAX/4, so total_indices * sizeof(uint32_t)
    // wraps. The new checked_mul_u64 + fits_within guards the read.
    const String path = _make_world_io_fixture_path("malformed_chunk_indices_overflow");

    Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
    REQUIRE(f.is_valid());

    const uint32_t flags = 1u << 2u; // kFlagHasChunks
    const uint32_t chunk_count = 1u;
    const uint64_t header_size = 104u;
    const uint64_t chunk_table_offset = header_size;
    const uint64_t chunk_table_bytes = uint64_t(chunk_count) * 56u;
    const uint64_t indices_offset_field = chunk_table_offset + chunk_table_bytes;
    const uint64_t pad_after_chunk_table = 64u;
    const uint64_t file_len = chunk_table_offset + chunk_table_bytes + pad_after_chunk_table;

    f->store_32(0x57505347u); // magic
    f->store_32(1u); // version
    f->store_32(flags);
    f->store_32(0u); // splat_count
    f->store_32(0u); // sh_degree
    f->store_32(0u); // sh_first_order
    f->store_32(0u); // sh_high_order
    for (int i = 0; i < 6; i++) {
        f->store_float(0.0f); // bounds pos+size
    }
    f->store_32(chunk_count);
    f->store_64(header_size); // gaussian_offset
    f->store_64(0u); // sh_offset
    f->store_64(chunk_table_offset);
    f->store_64(indices_offset_field);
    f->store_64(0u); // metadata_offset
    f->store_64(0u); // metadata_size

    // Chunk record: indices_offset + index_count = UINT64_MAX/4 + 5, so
    // total_indices * 4 wraps past UINT64_MAX.
    const uint64_t bogus_indices_offset = (UINT64_MAX / 4u) - 5u;
    const uint32_t bogus_index_count = 10u;
    for (int i = 0; i < 9; i++) {
        f->store_float(0.0f); // bounds_pos, bounds_size, center
    }
    f->store_float(0.0f); // radius
    f->store_64(bogus_indices_offset);
    f->store_32(bogus_index_count);
    f->store_32(0u); // reserved

    for (uint64_t i = 0; i < pad_after_chunk_table; i++) {
        f->store_8(0);
    }
    f.unref();

    REQUIRE(FileAccess::exists(path));
    REQUIRE(FileAccess::get_size(path) == file_len);

    ResourceFormatLoaderGaussianSplatWorld loader;
    Error err = OK;
    Ref<Resource> result = loader.load(path, "", &err);
    CHECK_EQ(err, ERR_FILE_CORRUPT);
    CHECK_FALSE(result.is_valid());

    _remove_world_io_fixture(path);
}

namespace {

// Overwrites the index range (offset and count, in indices) of one plain chunk record.
bool _patch_chunk_index_range(const String &p_path, uint32_t p_chunk, uint64_t p_offset, uint32_t p_count) {
    Ref<FileAccess> f = FileAccess::open(p_path, FileAccess::READ_WRITE);
    if (f.is_null()) {
        return false;
    }
    // The chunk-table offset is the third uint64 after chunk_count in the header.
    f->seek(7u * sizeof(uint32_t) + 6u * sizeof(float) + sizeof(uint32_t) + 2u * sizeof(uint64_t));
    const uint64_t chunk_table_offset = f->get_64();
    f->seek(chunk_table_offset + uint64_t(p_chunk) * 56u + 40u);
    f->store_64(p_offset);
    f->store_32(p_count);
    return f->get_error() == OK;
}

} // namespace

TEST_CASE("[GaussianSplatting][WorldIO][MalformedCorpus] gsplatworld rejects chunks that share indices") {
    Ref<GaussianData> gaussian_data;
    gaussian_data.instantiate();
    gaussian_data->set_gaussians(build_gaussians());
    Ref<GaussianSplatWorld> world;
    world.instantiate();
    world->set_gaussian_data(gaussian_data);
    world->set_bounds(AABB(Vector3(-1.0f, -1.0f, -1.0f), Vector3(3.0f, 3.0f, 3.0f)));
    world->set_static_chunks(build_chunks()); // Two chunks with the index lists [0, 2) and [2, 4).

    // The second list always ends at index 4, so the index section stays the same size and
    // every single range fits. Only the sum of the counts decides.
    struct Case {
        const char *name;
        uint64_t offset[2];
        uint32_t count[2];
        bool loads;
    };
    const Case cases[] = {
        { "as written, exactly the index section", { 0u, 2u }, { 2u, 2u }, true },
        { "one index below the index section", { 0u, 2u }, { 1u, 2u }, true },
        { "one index above the index section", { 0u, 2u }, { 3u, 2u }, false },
        { "both chunks claim every index", { 0u, 0u }, { 4u, 4u }, false },
    };
    for (const Case &c : cases) {
        const String path = _make_world_io_fixture_path("shared_chunk_indices");
        ResourceFormatSaverGaussianSplatWorld saver;
        if (saver.save(world, path) != OK ||
                !_patch_chunk_index_range(path, 0u, c.offset[0], c.count[0]) ||
                !_patch_chunk_index_range(path, 1u, c.offset[1], c.count[1])) {
            _remove_world_io_fixture(path);
            FAIL("Fixture unavailable: ", c.name);
            continue;
        }
        ResourceFormatLoaderGaussianSplatWorld loader;
        for (const bool resident : { false, true }) {
            Error err = FAILED;
            Ref<GaussianSplatWorld> loaded;
            if (resident) {
                loaded = loader.load_resident(path, &err);
            } else {
                loaded = loader.load(path, "", &err);
            }
            CHECK_MESSAGE(err == (c.loads ? OK : ERR_FILE_CORRUPT), c.name);
            CHECK_MESSAGE(loaded.is_valid() == c.loads, c.name);
            if (loaded.is_null() || !c.loads) {
                continue;
            }
            const Vector<StaticChunk> &chunks = loaded->get_static_chunks();
            if (chunks.size() != 2) {
                FAIL("expected 2 chunks, got ", chunks.size());
                continue;
            }
            CHECK_MESSAGE(uint32_t(chunks[0].indices.size()) == c.count[0], c.name);
            CHECK_MESSAGE((chunks[1].indices == Vector<uint32_t>({ 2u, 3u })), c.name);
        }
        _remove_world_io_fixture(path);
    }
}

TEST_CASE("[GaussianSplatting][WorldIO][MalformedCorpus] gsplatworld rejects an SH extent whose element count overflows the 32-bit container") {
    // #582 regression (publication side). sh_high_order is an uncapped uint32 header
    // field, so a crafted world can declare splat_count * sh_high_order > UINT32_MAX.
    // The SH coefficient array is held in a uint32_t-indexed LocalVector<Vector3> by
    // both the resident payload and the file-backed staged capture; a count above
    // UINT32_MAX cannot be represented, and the staged capture used to resize with a
    // truncated 32-bit count while copying the full 64-bit width (heap overrun). The
    // loader must refuse such an asset up front (ERR_FILE_CORRUPT), never publish a
    // staged source over it.
    //
    // Minimal fixture: splat_count=2, sh_high_order=0x80000001, so the product is
    // 2^32 + 2 (just over UINT32_MAX) yet gaussian_bytes stays 288 so the gaussian
    // range guard passes and control reaches the SH count cap. (A true sparse ~51 GiB
    // fixture that would also slip past the byte-extent `fits_within` check is
    // impractical on NTFS in the test harness; the count cap is what refuses the
    // sparse variant, and the direct-capture regression below drives the truncation
    // path end-to-end.)
    const String path = _make_world_io_fixture_path("malformed_sh_count_overflow");

    MalformedWorldHeader hdr;
    hdr.flags = 1u << 3u; // kFlagHasHighSh
    hdr.splat_count = 2u;
    hdr.sh_high_order = 0x80000001u; // 2147483649; 2 * 2147483649 == 2^32 + 2 > UINT32_MAX
    hdr.gaussian_offset = 104u;
    hdr.sh_offset = 104u + 2u * uint64_t(sizeof(Gaussian));
    REQUIRE(_write_malformed_world(path, hdr, 2u * uint64_t(sizeof(Gaussian))));

    ResourceFormatLoaderGaussianSplatWorld loader;
    Error err = OK;
    Ref<Resource> result = loader.load(path, "", &err);
    CHECK_EQ(err, ERR_FILE_CORRUPT);
    CHECK_FALSE(result.is_valid());

    _remove_world_io_fixture(path);
}

TEST_CASE("[GaussianSplatting][WorldIO][MalformedCorpus] StagedFileChunkPayloadSource refuses an indexed SH capture whose element count overflows the 32-bit destination") {
    // #582 regression (isolating). The staged SH capture resized its destination with
    // a uint32_t-truncated element count (`resize(uint32_t(p_count * sh_per_splat))`)
    // but copied the full 64-bit width, so when p_count * sh_high_order > UINT32_MAX
    // the destination was undersized and the copy overran the heap. The indexed path
    // reaches the boundary through DUPLICATE indices: p_count (the number of requested
    // slots) can exceed splat_count while every index stays in-bounds, so the
    // load-time cap on splat_count * sh_high_order does not bound it — the capture
    // itself must fail closed.
    //
    // Values chosen so p_count * sh_high_order == 2^32 exactly: the OLD resize
    // truncated to 0 and the following copy loop indexed a zero-length LocalVector
    // through operator[] (CRASH_BAD_UNSIGNED_INDEX in dev builds) — the heap overrun.
    // WITHOUT the fix this test aborts/overruns; WITH the fix the capture returns
    // false before any resize. Allocations stay small: the fixture holds only
    // splat_count(2) gaussians + range_count(2) * sh_high_order SH coefficients
    // (~1.5 MiB), and only that 2-splat range is ever read.
    const uint32_t sh_high_order = 1u << 16; // 65536
    const uint32_t splat_count = 2u;
    const uint32_t requested_count = 1u << 16; // 65536; 65536 * 65536 == 2^32 > UINT32_MAX

    const String path = _make_world_io_fixture_path("staged_sh_overflow_indexed");
    const uint64_t gaussian_bytes = uint64_t(splat_count) * sizeof(Gaussian);
    const uint64_t sh_offset = gaussian_bytes;
    const uint64_t sh_range_bytes = uint64_t(splat_count) * uint64_t(sh_high_order) * sizeof(Vector3);
    {
        Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
        REQUIRE(f.is_valid());
        const Vector<Gaussian> g = build_staged_payload_gaussians(splat_count);
        f->store_buffer(reinterpret_cast<const uint8_t *>(g.ptr()), gaussian_bytes);
        PackedByteArray zeros;
        zeros.resize(1 << 16);
        uint64_t remaining = sh_range_bytes;
        while (remaining > 0) {
            const uint64_t n = MIN(remaining, uint64_t(zeros.size()));
            f->store_buffer(zeros.ptr(), n);
            remaining -= n;
        }
        f.unref();
    }

    Ref<StagedFileChunkPayloadSource> source;
    source.instantiate();
    source->configure(path, 0, sh_offset, splat_count, /*sh_degree=*/3u, /*sh_first_order=*/0u, sh_high_order, AABB());

    // 65536 duplicate slots alternating {0,1}: max_idx = 1 < splat_count, yet
    // requested_count * sh_high_order == 2^32.
    LocalVector<uint32_t> indices;
    indices.resize(requested_count);
    for (uint32_t i = 0; i < requested_count; i++) {
        indices[i] = i & 1u;
    }

    LocalVector<Gaussian> snapshot;
    LocalVector<Vector3> sh_high;
    uint32_t sh_first = 0;
    uint32_t sh_high_count = 0;
    const bool ok = source->capture_indexed_chunk_snapshot(indices.ptr(), requested_count,
            snapshot, sh_high, sh_first, sh_high_count);

    // Fail-closed: refuse rather than truncate-and-overrun. The destination is left
    // untouched (no partial/truncated allocation).
    CHECK_FALSE(ok);
    CHECK(sh_high.is_empty());

    _remove_world_io_fixture(path);
}

TEST_CASE("[GaussianSplatting][WorldIO] clear notifies consumers after resetting every payload field") {
    Ref<GaussianData> data;
    data.instantiate();
    LocalVector<Gaussian> gaussians;
    gaussians.resize(1);
    data->set_gaussians(gaussians);
    Ref<GaussianSplatWorld> world;
    world.instantiate();
    world->set_gaussian_data(data);
    Ref<InMemoryChunkPayloadSource> source;
    source.instantiate();
    source->set_data(data);
    world->set_chunk_payload_source(source);
    Vector<StaticChunk> chunks;
    chunks.resize(1);
    world->set_static_chunks(chunks);
    world->set_bounds(AABB(Vector3(1, 2, 3), Vector3(4, 5, 6)));
    Dictionary metadata;
    metadata["clear_probe"] = true;
    world->set_metadata(metadata);
    world->set_payload_metadata(1, 3, 3, 12, true);
    CHECK(world->has_renderable_payload());

    WorldClearNotificationProbe *probe = memnew(WorldClearNotificationProbe);
    probe->world = world;
    const Callable callback = callable_mp(probe, &WorldClearNotificationProbe::changed);
    CHECK(world->connect(SNAME("changed"), callback) == OK);
    world->clear();
    CHECK(probe->changes == 1);
    // Repeated clears retain the Resource mutation notification contract.
    world->clear();
    CHECK(probe->changes == 2);
    world->disconnect(SNAME("changed"), callback);
    memdelete(probe);
}

namespace WorldSHAdmissionTest {
Ref<GaussianSplatWorld> make_world(uint32_t degree)
{
	LocalVector<Gaussian> gaussians;
	LocalVector<Vector3> sh;
	const uint32_t first = degree ? 3u : 0u;
	const uint32_t high = degree >= 2u ? (degree + 1u) * (degree + 1u) - 4u : 0u;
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
	Ref<GaussianSplatWorld> world;
	world.instantiate();
	world->set_gaussian_data(data);
	return world;
}

void check_capture(const LocalVector<Gaussian> &gaussians, const LocalVector<Vector3> &sh, uint32_t first,
                   uint32_t high, const uint32_t *indices, uint32_t count, const GaussianData::SaveSnapshot &expected)
{
	CHECK(first == expected.get_sh_first_order_count());
	CHECK(high == expected.get_sh_high_order_count());
	if (high != expected.get_sh_high_order_count() || gaussians.size() != count ||
	    sh.size() != count * expected.get_sh_high_order_count()) {
		FAIL("complete SH capture lengths");
		return;
	}
	for (uint32_t i = 0; i < count; ++i) {
		if (indices[i] >= uint64_t(expected.get_gaussians().size())) {
			FAIL("capture oracle index");
			return;
		}
		CHECK(memcmp(&gaussians[i], &expected.get_gaussians()[indices[i]], sizeof(Gaussian)) == 0);
		for (uint32_t j = 0; j < high; ++j) {
			CHECK(sh[i * high + j] == expected.get_sh_high_order()[indices[i] * high + j]);
		}
	}
}
} // namespace WorldSHAdmissionTest

TEST_CASE("[GaussianSplatting][WorldIO][WorldSH4] authentic SH0-4 saver roundtrips plain and HLOD in all payload modes")
{
	using namespace WorldSHAdmissionTest;
	ResourceFormatSaverGaussianSplatWorld saver;
	ResourceFormatLoaderGaussianSplatWorld loader;
	for (uint32_t degree = 0u; degree <= 4u; ++degree) {
		for (bool hlod : {false, true}) {
			Ref<GaussianSplatWorld> world = make_world(degree);
			if (hlod && world->bake_hlod() != OK) {
				FAIL("authentic public HLOD producer");
				return;
			}
			const Ref<GaussianData> data = world->get_gaussian_data();
			GaussianData::SaveSnapshot expected;
			if (data.is_null() || data->capture_save_snapshot(expected) != OK) {
				FAIL("producer snapshot");
				return;
			}
			CHECK(expected.get_sh_degree() == degree);
			CHECK(world->has_hlod_tree() == hlod);
			if (expected.get_gaussians().size() != 3 ||
			    expected.get_sh_high_order().size() != 3 * int(expected.get_sh_high_order_count())) {
				FAIL("authentic SH producer lengths");
				return;
			}
			if (degree == 4u) {
				if (expected.get_sh_high_order_count() != 21u || expected.get_sh_high_order().size() != 63) {
					FAIL("full SH4 sidecar");
					return;
				}
				CHECK(expected.get_sh_high_order()[62] != Vector3());
			}
			for (int mode = 0; mode < 3; ++mode) {
				INFO(degree, hlod, mode);
				const auto save_mode =
				        mode == 0   ? ResourceFormatSaverGaussianSplatWorld::SAVE_PAYLOAD_STREAMABLE_UNCOMPRESSED
				        : mode == 1 ? ResourceFormatSaverGaussianSplatWorld::SAVE_PAYLOAD_RESIDENT_UNCOMPRESSED
				                    : ResourceFormatSaverGaussianSplatWorld::SAVE_PAYLOAD_RESIDENT_COMPRESSED;
				const String path = _make_world_io_fixture_path("authentic_sh");
				if (saver.save_with_payload_mode(world, path, save_mode) != OK) {
					FAIL("authentic SH saver output");
					return;
				}
				for (bool resident : {false, true}) {
					Error error = ERR_BUG;
					Ref<GaussianSplatWorld> loaded = resident ? loader.load_resident(path, &error)
					                                          : Ref<GaussianSplatWorld>(loader.load(path, "", &error));
					if (error != OK || loaded.is_null()) {
						FAIL("supported SH world must load");
						return;
					}
					CHECK(loaded->get_sh_degree() == degree);
					CHECK(loaded->has_hlod_tree() == hlod);
					CHECK(loaded->get_sh_first_order_count() == expected.get_sh_first_order_count());
					CHECK(loaded->get_sh_high_order_count() == expected.get_sh_high_order_count());
					CHECK(loaded->has_resident_gaussian_data() == (resident || mode != 0));
					LocalVector<Gaussian> got;
					LocalVector<Vector3> got_sh;
					uint32_t first = 0u, high = 0u;
					const uint32_t range[] = {1u, 2u};
					const uint32_t indexed[] = {2u, 0u, 2u}; // duplication and reordering are observable
					const Ref<ChunkPayloadSource> source = loaded->get_chunk_payload_source();
					const Ref<GaussianData> loaded_data = loaded->get_gaussian_data();
					if (mode == 0 && !resident && (source.is_null() || !source->is_valid())) {
						FAIL("actual staged source required");
						return;
					}
					if (source.is_null() && loaded_data.is_null()) {
						FAIL("loaded payload owner");
						return;
					}
					const bool range_ok =
					        source.is_valid() ? source->capture_chunk_snapshot(1u, 2u, got, got_sh, first, high)
					                          : loaded_data->capture_chunk_snapshot(1u, 2u, got, got_sh, first, high);
					if (!range_ok) {
						FAIL("actual contiguous SH capture");
						return;
					}
					check_capture(got, got_sh, first, high, range, 2u, expected);
					const bool indexed_ok =
					        source.is_valid()
					                ? source->capture_indexed_chunk_snapshot(indexed, 3u, got, got_sh, first, high)
					                : loaded_data->capture_indexed_chunk_snapshot(indexed, 3u, got, got_sh, first,
					                                                              high);
					if (!indexed_ok) {
						FAIL("actual indexed SH capture");
						return;
					}
					check_capture(got, got_sh, first, high, indexed, 3u, expected);
				}
				_remove_world_io_fixture(path);
			}
		}
	}
}

TEST_CASE(
        "[GaussianSplatting][WorldIO][WorldSH4][MalformedCorpus] degree5 and UINT32_MAX reject authentic SH4 siblings")
{
	using namespace WorldSHAdmissionTest;
	ResourceFormatSaverGaussianSplatWorld saver;
	ResourceFormatLoaderGaussianSplatWorld loader;
	for (bool hlod : {false, true}) {
		Ref<GaussianSplatWorld> world = make_world(4u);
		if (hlod && world->bake_hlod() != OK) {
			FAIL("negative-control HLOD producer");
			return;
		}
		for (int mode = 0; mode < 3; ++mode) {
			const auto save_mode =
			        mode == 0   ? ResourceFormatSaverGaussianSplatWorld::SAVE_PAYLOAD_STREAMABLE_UNCOMPRESSED
			        : mode == 1 ? ResourceFormatSaverGaussianSplatWorld::SAVE_PAYLOAD_RESIDENT_UNCOMPRESSED
			                    : ResourceFormatSaverGaussianSplatWorld::SAVE_PAYLOAD_RESIDENT_COMPRESSED;
			const String path = _make_world_io_fixture_path("degree_bound");
			if (saver.save_with_payload_mode(world, path, save_mode) != OK) {
				FAIL("negative-control authentic save");
				return;
			}
			const PackedByteArray original = FileAccess::get_file_as_bytes(path);
			if (original.size() < 20) {
				FAIL("degree header present");
				return;
			}
			Error error = ERR_BUG;
			Ref<GaussianSplatWorld> positive = loader.load_resident(path, &error);
			if (error != OK || positive.is_null()) {
				FAIL("positive sibling must load before mutation");
				return;
			}
			positive.unref();
			for (uint32_t degree : {5u, UINT32_MAX}) {
				PackedByteArray mutated = original;
				uint8_t *bytes = mutated.ptrw();
				for (uint32_t b = 0; b < 4u; ++b) {
					bytes[16u + b] = uint8_t(degree >> (8u * b));
				}
				const String bad_path = _make_world_io_fixture_path("degree_invalid");
				Ref<FileAccess> file = FileAccess::open(bad_path, FileAccess::WRITE);
				if (file.is_null()) {
					FAIL("write degree-only mutation");
					return;
				}
				file->store_buffer(mutated.ptr(), mutated.size());
				file.unref();
				for (bool resident : {false, true}) {
					error = OK;
					ERR_PRINT_OFF;
					Ref<GaussianSplatWorld> rejected =
					        resident ? loader.load_resident(bad_path, &error)
					                 : Ref<GaussianSplatWorld>(loader.load(bad_path, "", &error));
					ERR_PRINT_ON;
					CHECK(rejected.is_null());
					CHECK(error == ERR_FILE_CORRUPT);
				}
				CHECK(FileAccess::get_file_as_bytes(bad_path) == mutated);
				CHECK(FileAccess::get_file_as_bytes(path) == original);
				_remove_world_io_fixture(bad_path);
			}
			_remove_world_io_fixture(path);
		}
	}
}
