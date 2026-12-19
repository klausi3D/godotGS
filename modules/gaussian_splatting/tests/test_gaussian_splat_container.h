#pragma once

#include "test_macros.h"
#include "../nodes/gaussian_splat_container.h"
#include "../nodes/gaussian_splat_node_3d.h"
#include "../core/gaussian_splat_asset.h"
#include "../core/gaussian_splat_world.h"
#include "../io/gaussian_splat_world_io.h"
#include "core/crypto/crypto_core.h"
#include "core/io/dir_access.h"
#include "core/os/os.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"

#if defined(TESTS_ENABLED) || defined(TOOLS_ENABLED)

namespace {
Ref<GaussianSplatAsset> create_single_splat_asset(const Vector3 &p_position, const String &p_dc_encoding = String()) {
    Ref<GaussianSplatAsset> asset;
    asset.instantiate();

    asset->set_splat_count(1);

    PackedFloat32Array positions;
    positions.resize(3);
    {
        float *ptr = positions.ptrw();
        ptr[0] = p_position.x;
        ptr[1] = p_position.y;
        ptr[2] = p_position.z;
    }
    asset->set_positions(positions);

    PackedFloat32Array scales;
    scales.resize(3);
    {
        float *ptr = scales.ptrw();
        ptr[0] = 1.0f;
        ptr[1] = 1.0f;
        ptr[2] = 1.0f;
    }
    asset->set_scales(scales);

    PackedFloat32Array rotations;
    rotations.resize(4);
    {
        float *ptr = rotations.ptrw();
        ptr[0] = 1.0f; // w
        ptr[1] = 0.0f;
        ptr[2] = 0.0f;
        ptr[3] = 0.0f;
    }
    asset->set_rotations(rotations);

    PackedFloat32Array sh_dc;
    sh_dc.resize(3);
    {
        float *ptr = sh_dc.ptrw();
        ptr[0] = 1.0f;
        ptr[1] = 1.0f;
        ptr[2] = 1.0f;
    }
    asset->set_sh_dc_coefficients(sh_dc);

    // Use opacity logits (sigmoid: opacity = 1/(1+exp(-logit)))
    // Large positive logit (~10) corresponds to opacity ~1.0
    PackedFloat32Array opacity_logits;
    opacity_logits.resize(1);
    opacity_logits.set(0, 10.0f);
    asset->set_opacity_logits(opacity_logits);

    if (!p_dc_encoding.is_empty()) {
        Dictionary metadata = asset->get_import_metadata();
        metadata[StringName("dc_encoding")] = p_dc_encoding;
        asset->set_import_metadata(metadata);
    }

    return asset;
}

// #1692: a degree-2 SH grid, so the exported world carries first- and high-order SH and several chunks.
Ref<GaussianSplatAsset> create_sh_grid_asset(int p_side, const Vector3 &p_origin) {
    const int count = p_side * p_side * p_side;
    const int first_terms = 3;
    const int high_terms = 5;
    Ref<GaussianSplatAsset> asset;
    asset.instantiate();
    asset->set_splat_count(count);

    PackedFloat32Array positions, scales, rotations, sh_dc, sh_first, sh_high, opacity_logits;
    positions.resize(count * 3);
    scales.resize(count * 3);
    rotations.resize(count * 4);
    sh_dc.resize(count * 3);
    sh_first.resize(count * first_terms * 3);
    sh_high.resize(count * high_terms * 3);
    opacity_logits.resize(count);
    for (int i = 0; i < count; i++) {
        const int x = i % p_side, y = (i / p_side) % p_side, z = i / (p_side * p_side);
        positions.set(i * 3 + 0, p_origin.x + x * 1.5f);
        positions.set(i * 3 + 1, p_origin.y + y * 1.5f);
        positions.set(i * 3 + 2, p_origin.z + z * 1.5f);
        for (int k = 0; k < 3; k++) {
            scales.set(i * 3 + k, 0.1f + 0.01f * k);
            sh_dc.set(i * 3 + k, 0.1f + 0.001f * i + 0.1f * k);
        }
        rotations.set(i * 4 + 0, 1.0f);
        rotations.set(i * 4 + 1, 0.0f);
        rotations.set(i * 4 + 2, 0.0f);
        rotations.set(i * 4 + 3, 0.0f);
        for (int k = 0; k < first_terms * 3; k++) {
            sh_first.set(i * first_terms * 3 + k, 0.01f * (k + 1) - 0.0001f * i);
        }
        for (int k = 0; k < high_terms * 3; k++) {
            sh_high.set(i * high_terms * 3 + k, -0.005f * (k + 1) + 0.0002f * i);
        }
        opacity_logits.set(i, 2.0f + 0.01f * i);
    }
    asset->set_positions(positions);
    asset->set_scales(scales);
    asset->set_rotations(rotations);
    asset->set_sh_dc_coefficients(sh_dc);
    asset->set_sh_first_order_coefficients(sh_first);
    asset->set_sh_high_order_coefficients(sh_high);
    asset->set_opacity_logits(opacity_logits);
    return asset;
}

String container_payload_digest(const Ref<GaussianData> &p_data) {
    if (p_data.is_null()) {
        return String("<null>");
    }
    CryptoCore::SHA256Context hash;
    hash.start();
    const LocalVector<Gaussian> &gaussians = p_data->get_gaussian_storage();
    if (gaussians.size() > 0) {
        hash.update(reinterpret_cast<const uint8_t *>(gaussians.ptr()), size_t(gaussians.size()) * sizeof(Gaussian));
    }
    const Vector3 *high = p_data->get_sh_high_order_coefficients_ptr();
    const size_t high_count = size_t(p_data->get_count()) * size_t(p_data->get_sh_high_order_count());
    if (high != nullptr && high_count > 0) {
        hash.update(reinterpret_cast<const uint8_t *>(high), high_count * sizeof(Vector3));
    }
    uint8_t digest[32];
    hash.finish(digest);
    return String::hex_encode_buffer(digest, 32);
}

String container_fixture_path(const String &p_name) {
    const String dir = OS::get_singleton()->get_temp_path().path_join("godotgs_container_export_fixtures");
    DirAccess::make_dir_recursive_absolute(dir);
    return dir.path_join(p_name + "_" + itos(OS::get_singleton()->get_ticks_usec()) + ".gsplatworld");
}

// What a world must still carry once its exporting container has moved on.
struct ExportedWorldSnapshot {
    uint32_t count = 0;
    String digest;
    uint32_t sh_degree = 0;
    uint32_t sh_first = 0;
    uint32_t sh_high = 0;
    AABB bounds;
    Vector<StaticChunk> chunks;

    static ExportedWorldSnapshot of(const Ref<GaussianSplatWorld> &p_world) {
        ExportedWorldSnapshot s;
        s.count = p_world->get_splat_count();
        s.digest = container_payload_digest(p_world->get_gaussian_data());
        s.sh_degree = p_world->get_sh_degree();
        s.sh_first = p_world->get_sh_first_order_count();
        s.sh_high = p_world->get_sh_high_order_count();
        s.bounds = p_world->get_bounds();
        s.chunks = p_world->get_static_chunks();
        return s;
    }
};

void check_exported_world_matches(const Ref<GaussianSplatWorld> &p_world, const ExportedWorldSnapshot &p_expected, const String &p_step) {
    if (p_world.is_null()) {
        FAIL("world is null after ", p_step);
        return;
    }
    const ExportedWorldSnapshot got = ExportedWorldSnapshot::of(p_world);
    CHECK_MESSAGE(got.count == p_expected.count, p_step, ": splat count ", got.count, " != ", p_expected.count);
    CHECK_MESSAGE(got.digest == p_expected.digest, p_step, ": payload digest changed");
    CHECK_MESSAGE(got.sh_degree == p_expected.sh_degree, p_step, ": SH degree changed");
    CHECK_MESSAGE(got.sh_first == p_expected.sh_first, p_step, ": first-order SH count changed");
    CHECK_MESSAGE(got.sh_high == p_expected.sh_high, p_step, ": high-order SH count changed");
    CHECK_MESSAGE(got.bounds.is_equal_approx(p_expected.bounds), p_step, ": bounds changed");
    if (got.chunks.size() != p_expected.chunks.size()) {
        FAIL(p_step, ": chunk count ", got.chunks.size(), " != ", p_expected.chunks.size());
        return;
    }
    for (int i = 0; i < got.chunks.size(); i++) {
        CHECK_MESSAGE(got.chunks[i].indices == p_expected.chunks[i].indices, p_step, ": chunk ", i, " indices changed");
        CHECK_MESSAGE(got.chunks[i].bounds.is_equal_approx(p_expected.chunks[i].bounds), p_step, ": chunk ", i, " bounds changed");
    }
}
} // namespace

TEST_CASE("[GaussianSplatting][Container][SceneTree] Merges child splat nodes into chunked GaussianData") {
    SceneTree *tree = SceneTree::get_singleton();
    REQUIRE_MESSAGE(tree != nullptr, "SceneTree singleton required");

    Window *root = tree->get_root();
    REQUIRE_MESSAGE(root != nullptr, "SceneTree root window required");

    GaussianSplatContainer *container = memnew(GaussianSplatContainer);
    container->set_chunk_size(5.0f);
    root->add_child(container);

    const int splat_node_count = 100;
    const int grid_width = 10;
    const float spacing = 1.5f;

    for (int i = 0; i < splat_node_count; i++) {
        GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
        Vector3 local_position(0, 0, 0);
        Ref<GaussianSplatAsset> asset = create_single_splat_asset(local_position);
        node->set_splat_asset(asset);

        container->add_child(node);
        int x = i % grid_width;
        int z = i / grid_width;
        node->set_position(Vector3(x * spacing, 0.0f, z * spacing));
    }

    container->merge_children();

    Ref<GaussianData> merged = container->get_merged_data();
    CHECK(merged.is_valid());
    if (!merged.is_valid()) {
        root->remove_child(container);
        memdelete(container);
        return;
    }
    CHECK_EQ((int)merged->get_count(), splat_node_count);

    CHECK_LT(container->get_chunk_count(), 10);

    PackedInt32Array chunk_sizes = container->get_chunk_sizes();
    int total_indices = 0;
    for (int i = 0; i < chunk_sizes.size(); i++) {
        total_indices += chunk_sizes[i];
        CHECK_GT(chunk_sizes[i], 0);
    }
    CHECK_EQ(total_indices, splat_node_count);

    // Estimated workload: chunk count should meaningfully reduce frustum checks.
    int naive_checks = splat_node_count;
    int chunk_checks = container->get_chunk_count();
    CHECK_LT(chunk_checks, naive_checks);

    root->remove_child(container);
    memdelete(container);
}

TEST_CASE("[GaussianSplatting][Container][SceneTree] Merged child splats preserve per-source DC encoding metadata") {
    SceneTree *tree = SceneTree::get_singleton();
    REQUIRE_MESSAGE(tree != nullptr, "SceneTree singleton required");

    Window *root = tree->get_root();
    REQUIRE_MESSAGE(root != nullptr, "SceneTree root window required");

    GaussianSplatContainer *container = memnew(GaussianSplatContainer);
    container->set_chunk_size(5.0f);
    root->add_child(container);

    GaussianSplatNode3D *linear_node = memnew(GaussianSplatNode3D);
    GaussianSplatNode3D *legacy_node = memnew(GaussianSplatNode3D);
    linear_node->set_splat_asset(create_single_splat_asset(Vector3(0, 0, 0), "linear_rgb"));
    legacy_node->set_splat_asset(create_single_splat_asset(Vector3(1, 0, 0), "legacy_bias"));

    container->add_child(linear_node);
    container->add_child(legacy_node);
    tree->process(0.0);

    container->merge_children();

    Ref<GaussianData> merged = container->get_merged_data();
    CHECK(merged.is_valid());
    if (merged.is_valid()) {
        CHECK_EQ((int)merged->get_count(), 2);
        bool saw_linear = false;
        bool saw_legacy = false;
        for (int i = 0; i < merged->get_count(); i++) {
            const Gaussian g = merged->get_gaussian(i);
            if (g.position.x == 0.0f) {
                saw_linear = true;
                CHECK_EQ(gaussian_get_dc_encoding(g.render_meta), GAUSSIAN_DC_ENCODING_LINEAR_RGB);
            } else if (g.position.x == 1.0f) {
                saw_legacy = true;
                CHECK_EQ(gaussian_get_dc_encoding(g.render_meta), GAUSSIAN_DC_ENCODING_LEGACY_BIAS);
            } else {
                CHECK_MESSAGE(false, "Merged data contained an unexpected splat position");
            }
        }
        CHECK(saw_linear);
        CHECK(saw_legacy);
    }

    root->remove_child(container);
    memdelete(container);
}

TEST_CASE("[GaussianSplatting][Container][SceneTree] apply_to_node pushes merged asset into a GaussianSplatNode3D target") {
    // Regression guard for the apply_to_renderer() deletion: apply_to_node() must
    // continue to be the canonical tooling handoff into the scene surface.
    SceneTree *tree = SceneTree::get_singleton();
    REQUIRE_MESSAGE(tree != nullptr, "SceneTree singleton required");

    Window *root = tree->get_root();
    REQUIRE_MESSAGE(root != nullptr, "SceneTree root window required");

    GaussianSplatContainer *container = memnew(GaussianSplatContainer);
    container->set_chunk_size(5.0f);
    root->add_child(container);

    GaussianSplatNode3D *source = memnew(GaussianSplatNode3D);
    source->set_splat_asset(create_single_splat_asset(Vector3(0, 0, 0)));
    container->add_child(source);

    GaussianSplatNode3D *target = memnew(GaussianSplatNode3D);
    root->add_child(target);

    tree->process(0.0);
    container->merge_children();

    const Error apply_err = container->apply_to_node(target);
    CHECK_MESSAGE(apply_err == OK, "apply_to_node should succeed with a GaussianSplatNode3D target.");
    CHECK_MESSAGE(target->get_splat_asset().is_valid(),
            "apply_to_node must populate the target node's splat_asset.");

    root->remove_child(target);
    memdelete(target);
    root->remove_child(container);
    memdelete(container);
}

TEST_CASE("[GaussianSplatting][Container][SceneTree] An exported world keeps its splats through the container's clear, re-merge, empty merge and disposal (#1692)") {
    // Drives the bound API, as the #1692 reproduction does: before the fix, clear_merged_data() resized the
    // object the exported world still held, so the world dropped to zero splats under its own chunks and a
    // later save_to_file() published an empty world with OK.
    GaussianSplatContainer *container = memnew(GaussianSplatContainer);
    container->set_chunk_size(2.0f);
    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
    node->set_splat_asset(create_sh_grid_asset(4, Vector3()));
    container->add_child(node);

    container->call(SNAME("merge_children"));
    Ref<GaussianSplatWorld> world = container->call(SNAME("export_world_resource"));
    if (world.is_null()) {
        FAIL("export_world_resource() returned null after a successful merge");
        memdelete(container);
        return;
    }
    const ExportedWorldSnapshot expected = ExportedWorldSnapshot::of(world);
    // Preconditions that give each later comparison something to lose.
    CHECK(expected.count == 64u);
    CHECK(expected.sh_first == 3u);
    CHECK(expected.sh_high == 5u);
    CHECK(expected.chunks.size() > 1);

    const String last_good = container_fixture_path("last_good");
    CHECK(int(world->call(SNAME("save_to_file"), last_good)) == OK);

    container->call(SNAME("clear_merged_data"));
    Ref<GaussianData> after_clear = container->call(SNAME("get_merged_data"));
    CHECK_MESSAGE((after_clear.is_valid() && after_clear->get_count() == 0), "the container itself must read as cleared");
    check_exported_world_matches(world, expected, "after clear_merged_data");

    node->set_splat_asset(create_sh_grid_asset(2, Vector3(10.0f, 0.0f, 0.0f)));
    container->call(SNAME("merge_children"));
    Ref<GaussianData> second = container->call(SNAME("get_merged_data"));
    CHECK_MESSAGE((second.is_valid() && second->get_count() == 8), "the second merge must have produced its own 8 splats");
    check_exported_world_matches(world, expected, "after a second merge");

    container->remove_child(node);
    memdelete(node);
    container->call(SNAME("merge_children")); // No sources: the empty-merge branch clears the container.
    Ref<GaussianData> empty = container->call(SNAME("get_merged_data"));
    CHECK_MESSAGE((empty.is_valid() && empty->get_count() == 0), "the empty merge must have cleared the container");
    CHECK(int(container->call(SNAME("get_chunk_count"))) == 0);
    check_exported_world_matches(world, expected, "after an empty merge");

    memdelete(container);
    container = nullptr;
    check_exported_world_matches(world, expected, "after the container was freed");

    // A fresh load of what the surviving world saves now.
    const String later = container_fixture_path("later");
    CHECK(int(world->call(SNAME("save_to_file"), later)) == OK);
    ResourceFormatLoaderGaussianSplatWorld loader;
    Error load_error = FAILED;
    Ref<GaussianSplatWorld> reloaded = loader.load_resident(later, &load_error);
    CHECK(load_error == OK);
    check_exported_world_matches(reloaded, expected, "fresh load of the later save");

    // A payload that no longer matches its chunks must not be saved over the last good file.
    Ref<GaussianData> live = world->get_gaussian_data();
    if (live.is_valid()) {
        live->call(SNAME("resize"), int(expected.count / 2));
        CHECK(world->get_splat_count() == expected.count / 2);
        const int mismatched_save = int(world->call(SNAME("save_to_file"), last_good));
        CHECK_MESSAGE(mismatched_save != OK, "a save whose chunks index past the payload must be refused");
    } else {
        FAIL("the surviving world has no GaussianData to truncate");
    }
    Error last_good_error = FAILED;
    Ref<GaussianSplatWorld> last_good_reloaded = loader.load_resident(last_good, &last_good_error);
    CHECK(last_good_error == OK);
    check_exported_world_matches(last_good_reloaded, expected, "fresh load of the last good file after the refused save");

    DirAccess::remove_absolute(later);
    DirAccess::remove_absolute(last_good);
}

#endif // TESTS_ENABLED || TOOLS_ENABLED
