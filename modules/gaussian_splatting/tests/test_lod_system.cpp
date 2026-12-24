#include "test_lod_system.h"
#include "../lod/hierarchical_splat_structure.h"
#include "../core/gaussian_data.h"
#include "../nodes/gaussian_splat_node_3d.h"
#include "../renderer/gaussian_splat_renderer.h"
#include "../lod/lod_config.h"
#include "../core/gaussian_splat_manager.h"
#include "gs_test_setting_guard.h"
#include "core/os/os.h"
#include "core/math/random_number_generator.h"
#include "core/math/projection.h"
#include "core/templates/hash_set.h"
#include "scene/3d/camera_3d.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"
#include "tests/test_macros.h"

namespace GaussianSplatting {
namespace Tests {

// Test fixture
class LODSystemTest {
public:
    Vector<GaussianData> generate_test_splats(uint32_t count, float spread = 100.0f) {
        Vector<GaussianData> splats;
        splats.resize(count);

        RandomNumberGenerator rng;
        rng.set_seed(12345);  // Fixed seed for reproducibility

        for (uint32_t i = 0; i < count; i++) {
            GaussianData& splat = splats.write[i];
            splat.position = Vector3(
                rng.randf_range(-spread, spread),
                rng.randf_range(-spread, spread),
                rng.randf_range(-spread, spread)
            );
            splat.color = Color(
                rng.randf(),
                rng.randf(),
                rng.randf(),
                rng.randf_range(0.5f, 1.0f)  // Alpha
            );
            splat.rotation = Quaternion();  // Identity
            splat.scale = Vector3(
                rng.randf_range(0.5f, 2.0f),
                rng.randf_range(0.5f, 2.0f),
                rng.randf_range(0.5f, 2.0f)
            );
            splat.index = i;
        }

        return splats;
    }

    Vector<GaussianData> generate_grid_splats(uint32_t x_count, uint32_t y_count, uint32_t z_count, float spacing = 1.0f, float importance = 1.0f) {
        Vector<GaussianData> splats;
        const uint32_t total = x_count * y_count * z_count;
        splats.resize(total);

        const Vector3 half_extent(
                (x_count > 1 ? float(x_count - 1) * spacing * 0.5f : 0.0f),
                (y_count > 1 ? float(y_count - 1) * spacing * 0.5f : 0.0f),
                (z_count > 1 ? float(z_count - 1) * spacing * 0.5f : 0.0f));

        uint32_t write_index = 0;
        for (uint32_t z = 0; z < z_count; z++) {
            for (uint32_t y = 0; y < y_count; y++) {
                for (uint32_t x = 0; x < x_count; x++) {
                    GaussianData &splat = splats.write[write_index];
                    splat.position = Vector3(
                            float(x) * spacing - half_extent.x,
                            float(y) * spacing - half_extent.y,
                            float(z) * spacing - half_extent.z);
                    splat.color = Color(1.0f, 1.0f, 1.0f, 1.0f);
                    splat.rotation = Quaternion();
                    splat.scale = Vector3(1.0f, 1.0f, 1.0f);
                    splat.index = write_index;
                    splat.importance = importance;
                    write_index++;
                }
            }
        }

        return splats;
    }

    // #636: `memnew(Camera3D)` dereferences `RenderingServer::get_singleton()`
    // unconditionally in the Camera3D constructor (scene/3d/camera_3d.cpp:859,
    // `camera = RenderingServer::get_singleton()->camera_create();`), and again
    // in set_fov/set_near/set_far (camera_3d.cpp:302) and the destructor. The
    // singleton only exists for test cases whose name carries `[SceneTree]` or
    // `[Editor]` (tests/test_main.cpp:333), so EVERY TEST_CASE calling this
    // helper MUST be tagged `[SceneTree]` or it segfaults the whole process.
    //
    // #636 (second defect, found while fixing the first): tagging alone is not
    // enough. `Camera3D::get_frustum()` is `ERR_FAIL_COND_V(!is_inside_world(),
    // Vector<Plane>())` (scene/3d/camera_3d.cpp:780) and
    // `Node3D::get_global_transform()` is guarded by `is_inside_tree()`. A
    // free-standing `memnew(Camera3D)` therefore hands every caller an EMPTY
    // frustum and an IDENTITY transform, so a query against it proves nothing —
    // it just happens not to crash. The camera must be parented into the
    // SceneTree root before its transform is set, and detached before deletion.
    Camera3D* create_test_camera(const Vector3& position = Vector3(0, 0, 10)) {
        // REQUIRE, not `if`: silently handing back an unparented camera would
        // restore exactly the vacuous-pass state this fixture exists to remove -
        // an empty frustum and an identity transform that every assertion below
        // trivially satisfies, with no signal that the test proved nothing. If the
        // SceneTree is missing the case is untagged/misconfigured; fail loudly.
        // Checked BEFORE memnew so a failure cannot leak the camera.
        SceneTree* tree = SceneTree::get_singleton();
        REQUIRE_MESSAGE(tree != nullptr,
                "SceneTree singleton is null - tag this TEST_CASE [SceneTree] so "
                "tests/test_main.cpp bootstraps it; an unparented Camera3D yields an "
                "empty frustum and would make this test pass vacuously.");
        REQUIRE_MESSAGE(tree->get_root() != nullptr,
                "SceneTree root is null - an unparented Camera3D yields an empty "
                "frustum and would make this test pass vacuously.");

        Camera3D* camera = memnew(Camera3D);

        // Parent FIRST: set_global_transform() on a node outside the tree is
        // a no-op that logs `Condition "!is_inside_tree()" is true`.
        tree->get_root()->add_child(camera);

        // The frustum is only real once the camera is actually inside the tree.
        REQUIRE(camera->is_inside_tree());

        Transform3D transform;
        transform.origin = position;
        transform.basis = Basis();  // Looking down -Z
        camera->set_global_transform(transform);
        camera->set_fov(60.0f);
        camera->set_near(0.1f);
        camera->set_far(1000.0f);
        return camera;
    }

    // Paired teardown for create_test_camera(). Detaches from the SceneTree root
    // before freeing so the root does not hold a dangling child pointer.
    static void destroy_test_camera(Camera3D* camera) {
        if (camera == nullptr) {
            return;
        }
        if (Node* parent = camera->get_parent()) {
            parent->remove_child(camera);
        }
        memdelete(camera);
    }
};

// Test hierarchical splat structure
bool test_hierarchical_structure_build() {
    print_line("Testing: Hierarchical Structure Build");

    LODSystemTest test;
    auto splats = test.generate_test_splats(10000);

    HierarchicalSplatStructure structure;
    HierarchicalSplatStructure::BuildParams params;
    params.max_depth = 6;
    params.min_splats_per_node = 16;

    uint64_t start = OS::get_singleton()->get_ticks_usec();
    // #794: build_hierarchy is [[nodiscard]]. Guard-and-return, NOT CHECK/REQUIRE:
    // neither aborts in this build (tests/AGENTS.md), so continuing after a failed
    // build would run this case against a null hierarchy and crash the whole test
    // binary -- verified by mutation.
    if (!structure.build_hierarchy(splats, params)) {
        FAIL("build_hierarchy could not allocate; the rest of this case cannot run");
        return false;
    }
    uint64_t build_time = OS::get_singleton()->get_ticks_usec() - start;

    // Validate structure
    auto stats = structure.get_statistics();
    bool success = true;

    if (stats.total_nodes == 0) {
        ERR_PRINT("Failed: No nodes created");
        success = false;
    }

    if (stats.leaf_nodes == 0) {
        ERR_PRINT("Failed: No leaf nodes created");
        success = false;
    }

    if (build_time > 100000) {  // 100ms for 10K splats
        WARN_PRINT(vformat("Warning: Build time too high: %.2f ms", build_time / 1000.0f));
    }

    print_line(vformat("  Build time: %.2f ms", build_time / 1000.0f));
    print_line(vformat("  Total nodes: %d", stats.total_nodes));
    print_line(vformat("  Leaf nodes: %d", stats.leaf_nodes));
    print_line(vformat("  Max depth: %d", stats.max_depth_reached));
    print_line(vformat("  Avg splats/leaf: %.1f", stats.avg_splats_per_leaf));
    print_line(vformat("  Memory usage: %d KB", stats.memory_usage / 1024));

    return success;
}

// Test frustum culling
bool test_frustum_culling() {
    print_line("Testing: Frustum Culling");

    LODSystemTest test;
    auto splats = test.generate_test_splats(100000);
    auto camera = test.create_test_camera(Vector3(0, 0, 50));

    HierarchicalSplatStructure structure;
    // #794: build_hierarchy is [[nodiscard]]. Guard-and-return, NOT CHECK/REQUIRE:
    // neither aborts in this build (tests/AGENTS.md), so continuing after a failed
    // build would run this case against a null hierarchy and crash the whole test
    // binary -- verified by mutation.
    if (!structure.build_hierarchy(splats)) {
        FAIL("build_hierarchy could not allocate; the rest of this case cannot run");
        return false;
    }

    Frustum frustum = camera->get_frustum();

    uint64_t start = OS::get_singleton()->get_ticks_usec();
    auto result = structure.query_visible_splats(
        frustum,
        camera->get_global_transform().origin,
        1.0f,  // LOD bias
        50000  // Max splats
    );
    uint64_t cull_time = OS::get_singleton()->get_ticks_usec() - start;

    bool success = true;

    if (result.visible_indices.size() == 0) {
        ERR_PRINT("Failed: No visible splats found");
        success = false;
    }

    if (result.visible_indices.size() == splats.size()) {
        WARN_PRINT("Warning: No culling occurred");
    }

    if (cull_time > 1000) {  // 1ms target
        WARN_PRINT(vformat("Warning: Culling time too high: %.2f ms", cull_time / 1000.0f));
    }

    print_line(vformat("  Cull time: %.2f ms", cull_time / 1000.0f));
    print_line(vformat("  Visible splats: %d / %d", result.visible_indices.size(), splats.size()));
    print_line(vformat("  Culled: %.1f%%", result.culled_percentage));
    print_line(vformat("  LOD0: %d, LOD1: %d, LOD2: %d, LOD3: %d",
                      result.lod_stats.lod0_count,
                      result.lod_stats.lod1_count,
                      result.lod_stats.lod2_count,
                      result.lod_stats.lod3_count));

    GaussianSplatting::Tests::LODSystemTest::destroy_test_camera(camera);
    return success;
}

bool test_node_quality_presets() {
    print_line("Testing: Node Quality Presets");

    bool success = true;

    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
    const float test_distance = 600.0f;
    node->set_max_render_distance(test_distance);

    struct PresetExpectation {
        GaussianSplatNode3D::QualityPreset preset;
        float expected_bias;
        uint32_t expected_budget;
        float load_factor;
        int gpu_memory_mb;
        bool expect_temporal_coherence;
        bool expect_adaptive_quality;
    };

    PresetExpectation preset_expectations[] = {
        { GaussianSplatNode3D::QUALITY_PERFORMANCE, 2.0f, 200000, 0.15f, 256, false, false },
        { GaussianSplatNode3D::QUALITY_BALANCED, 1.0f, 500000, 0.25f, 512, true, true },
        { GaussianSplatNode3D::QUALITY_QUALITY, 0.75f, 1000000, 0.35f, 768, true, true }
    };

    for (const PresetExpectation &expectation : preset_expectations) {
        node->set_quality_preset(expectation.preset);

        const GaussianSplatting::GaussianSplatLODConfig &lod_config = node->get_lod_config();
        const GaussianSplatting::GaussianSplatStreamingConfig &stream_config = node->get_streaming_config();

        if (!Math::is_equal_approx(lod_config.lod_bias, expectation.expected_bias, 0.001f)) {
            ERR_PRINT(vformat("Failed: Preset %d expected bias %.2f but got %.2f", (int)expectation.preset, expectation.expected_bias, lod_config.lod_bias));
            success = false;
        }

        if (lod_config.max_splats_per_frame != expectation.expected_budget) {
            ERR_PRINT(vformat("Failed: Preset %d expected budget %d but got %d", (int)expectation.preset, expectation.expected_budget, lod_config.max_splats_per_frame));
            success = false;
        }

        if (lod_config.enable_temporal_coherence != expectation.expect_temporal_coherence) {
            ERR_PRINT(vformat("Failed: Preset %d temporal coherence mismatch", (int)expectation.preset));
            success = false;
        }

        float expected_load_ahead = test_distance * expectation.load_factor;
        if (!Math::is_equal_approx(stream_config.load_ahead_distance, expected_load_ahead, MAX(1.0f, expected_load_ahead * 0.05f))) {
            ERR_PRINT(vformat("Failed: Preset %d expected load ahead %.2f but got %.2f", (int)expectation.preset, expected_load_ahead, stream_config.load_ahead_distance));
            success = false;
        }

        uint64_t expected_gpu_bytes = (uint64_t)expectation.gpu_memory_mb * 1024 * 1024;
        if (stream_config.max_gpu_memory != expected_gpu_bytes) {
            ERR_PRINT(vformat("Failed: Preset %d expected GPU budget %d MB but got %d MB", (int)expectation.preset, expectation.gpu_memory_mb, (int)(stream_config.max_gpu_memory / (1024 * 1024))));
            success = false;
        }

        if (stream_config.enable_adaptive_quality != expectation.expect_adaptive_quality) {
            ERR_PRINT(vformat("Failed: Preset %d adaptive quality mismatch", (int)expectation.preset));
            success = false;
        }
    }

    // Custom preset should honor manual overrides while keeping balanced defaults for derived parameters.
    node->set_quality_preset(GaussianSplatNode3D::QUALITY_CUSTOM);
    node->set_lod_bias(1.3f);
    node->set_max_splat_count(750000);

    const GaussianSplatting::GaussianSplatLODConfig &custom_lod = node->get_lod_config();
    const GaussianSplatting::GaussianSplatStreamingConfig &custom_stream = node->get_streaming_config();

    if (!Math::is_equal_approx(custom_lod.lod_bias, 1.3f, 0.001f)) {
        ERR_PRINT("Failed: Custom preset did not preserve manual LOD bias override.");
        success = false;
    }

    if (custom_lod.max_splats_per_frame != 750000) {
        ERR_PRINT("Failed: Custom preset did not preserve max splat override.");
        success = false;
    }

    float expected_custom_load = test_distance * 0.25f; // Custom inherits balanced defaults.
    if (!Math::is_equal_approx(custom_stream.load_ahead_distance, expected_custom_load, MAX(1.0f, expected_custom_load * 0.05f))) {
        ERR_PRINT("Failed: Custom preset load ahead distance did not match balanced default.");
        success = false;
    }

    if (custom_stream.max_gpu_memory != (uint64_t)512 * 1024 * 1024) {
        ERR_PRINT("Failed: Custom preset GPU budget did not fall back to balanced default (512 MB).");
        success = false;
    }

    memdelete(node);
    return success;
}

// Test scalability with increasing splat counts
bool test_scalability() {
    print_line("Testing: Scalability");

    LODSystemTest test;
    const uint32_t splat_counts[] = {1000, 10000, 100000, 1000000};
    const float targets[] = {0.1f, 0.5f, 5.0f, 50.0f};  // Target times in ms

    bool success = true;

    for (int i = 0; i < 4; i++) {
        uint32_t count = splat_counts[i];
        float target = targets[i];

        auto splats = test.generate_test_splats(count);

        HierarchicalSplatStructure structure;
        HierarchicalSplatStructure::BuildParams params;
        params.max_depth = 8;

        uint64_t start = OS::get_singleton()->get_ticks_usec();
        // #794: build_hierarchy is [[nodiscard]]. Guard-and-return, NOT CHECK/REQUIRE:
        // neither aborts in this build (tests/AGENTS.md), so continuing after a failed
        // build would run this case against a null hierarchy and crash the whole test
        // binary -- verified by mutation.
        if (!structure.build_hierarchy(splats, params)) {
            FAIL("build_hierarchy could not allocate; the rest of this case cannot run");
            return false;
        }
        float build_time = (OS::get_singleton()->get_ticks_usec() - start) / 1000.0f;

        // Test query performance
        auto camera = test.create_test_camera();
        Frustum frustum = camera->get_frustum();

        start = OS::get_singleton()->get_ticks_usec();
        auto result = structure.query_visible_splats(
            frustum,
            camera->get_global_transform().origin,
            1.0f,
            count / 2
        );
        float query_time = (OS::get_singleton()->get_ticks_usec() - start) / 1000.0f;

        print_line(vformat("  %d splats:", count));
        print_line(vformat("    Build: %.2f ms (target: < %.1f ms)", build_time, target * 100));
        print_line(vformat("    Query: %.2f ms (target: < %.1f ms)", query_time, target));

        if (query_time > target) {
            WARN_PRINT(vformat("    Performance target missed: %.2f ms > %.1f ms",
                             query_time, target));
        }

        GaussianSplatting::Tests::LODSystemTest::destroy_test_camera(camera);
    }

    return success;
}

// Main test runner
void run_lod_system_tests() {
    print_line("\n========== LOD System Tests ==========");

    struct TestCase {
        const char* name;
        bool (*test_func)();
    };

    TestCase tests[] = {
        {"Hierarchical Structure Build", test_hierarchical_structure_build},
        {"Frustum Culling", test_frustum_culling},
        {"Node Quality Presets", test_node_quality_presets},
        {"Scalability", test_scalability}
    };

    int passed = 0;
    int failed = 0;

    for (const auto& test : tests) {
        print_line(vformat("\n[TEST] %s", test.name));
        bool result = test.test_func();

        if (result) {
            print_line(vformat("[PASS] %s\n", test.name));
            passed++;
        } else {
            ERR_PRINT(vformat("[FAIL] %s\n", test.name));
            failed++;
        }
    }

    print_line("\n========== Test Summary ==========");
    print_line(vformat("Passed: %d", passed));
    print_line(vformat("Failed: %d", failed));
    print_line(vformat("Total:  %d", passed + failed));

    if (failed == 0) {
        print_line("\nAll LOD system tests passed!");
    } else {
        ERR_PRINT(vformat("\n%d tests failed!", failed));
    }
}

} // namespace Tests
} // namespace GaussianSplatting

TEST_CASE("[GaussianSplatting] Renderer LOD bias and distance affect culling") {
    GaussianSplatManager *manager = memnew(GaussianSplatManager);
    CHECK(manager != nullptr);
    if (manager == nullptr) {
        return;
    }

    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate(manager->get_primary_rendering_device());

    Vector<Vector3> positions;
    positions.push_back(Vector3(0.0f, 0.0f, -10.0f));
    positions.push_back(Vector3(0.0f, 0.0f, -100.0f));
    positions.push_back(Vector3(1000.0f, 0.0f, -10.0f));

    Vector<Vector3> scales;
    scales.push_back(Vector3(1.0f, 1.0f, 1.0f));
    scales.push_back(Vector3(1.0f, 1.0f, 1.0f));
    scales.push_back(Vector3(1.0f, 1.0f, 1.0f));

    renderer->test_set_test_splats(positions, scales);
    renderer->set_lod_enabled(true);
    renderer->set_lod_min_screen_size(0.0f);
    renderer->set_lod_max_distance(200.0f);
    renderer->set_lod_bias(1.0f);
    renderer->set_frustum_culling(true);

    Transform3D cam_transform;
    cam_transform.origin = Vector3(0.0f, 0.0f, 0.0f);

    Projection projection;
    projection.set_perspective(60.0f, 1.0f, 0.1f, 500.0f);

    Size2i viewport(1280, 720);

    int visible = renderer->test_cull_visible_count(cam_transform, projection, viewport);
    Dictionary stats = renderer->get_render_stats();
    CHECK(visible == 2);
    CHECK(int(stats["culled_by_frustum"]) >= 1);
    CHECK(int(stats["visible_after_culling"]) == visible);

    renderer->set_lod_max_distance(50.0f);
    visible = renderer->test_cull_visible_count(cam_transform, projection, viewport);
    stats = renderer->get_render_stats();
    CHECK(visible == 1);
    CHECK(int(stats["culled_by_distance"]) >= 1);

    renderer->set_lod_max_distance(200.0f);
    renderer->set_lod_bias(1.0f);
    visible = renderer->test_cull_visible_count(cam_transform, projection, viewport);
    stats = renderer->get_render_stats();
    CHECK(visible == 2);
    CHECK(int(stats["culled_by_frustum"]) >= 1);

    renderer->set_lod_bias(4.0f);
    visible = renderer->test_cull_visible_count(cam_transform, projection, viewport);
    CHECK_MESSAGE(visible == 1, "Increased LOD bias should tighten max distance culling");
    CHECK(Math::is_equal_approx(renderer->get_lod_bias(), 4.0f));

    // Frustum culling and distance culling are independent filters (see
    // GPUCuller::_cull_cpu: the frustum test is gated on culling_config.frustum_culling,
    // the distance test on lod_cached_max_distance_sq). Disabling frustum culling must
    // therefore stop splats being rejected *by the frustum* without disabling the LOD
    // distance limit. The third splat sits at (1000, 0, -10), i.e. ~1000 units from the
    // camera at the origin, so with lod_max_distance = 200 it is legitimately distance-
    // culled -- exactly the behaviour asserted above at lod_max_distance = 50.
    renderer->set_frustum_culling(false);
    renderer->set_lod_bias(1.0f);
    renderer->set_lod_max_distance(200.0f);
    visible = renderer->test_cull_visible_count(cam_transform, projection, viewport);
    stats = renderer->get_render_stats();
    CHECK(int(stats["culled_by_frustum"]) == 0);
    CHECK(int(stats["culling_candidate_count"]) == 3);
    CHECK_MESSAGE(visible == 2, "Disabling frustum culling must not disable LOD distance culling");
    CHECK_MESSAGE(int(stats["culled_by_distance"]) == 1,
            "The splat ~1000 units away must still be rejected by the 200-unit LOD distance limit");

    // With both filters admitting every splat -- frustum culling off and the LOD
    // distance limit raised past the farthest splat -- all three must survive. This
    // pins the "nothing else silently excludes a splat" half of the contract that the
    // frustum-disabled step is reaching for.
    renderer->set_lod_max_distance(2000.0f);
    visible = renderer->test_cull_visible_count(cam_transform, projection, viewport);
    stats = renderer->get_render_stats();
    CHECK(visible == 3);
    CHECK(int(stats["culled_by_frustum"]) == 0);
    CHECK(int(stats["culled_by_distance"]) == 0);
    CHECK(int(stats["culling_candidate_count"]) == 3);
    CHECK(int(stats["visible_after_culling"]) == visible);

    renderer->set_lod_max_distance(200.0f);
    CHECK(Math::is_equal_approx(renderer->get_lod_bias(), 1.0f));
    CHECK(Math::is_equal_approx(renderer->get_lod_max_distance(), 200.0f));

    renderer.unref();
    memdelete(manager);
}

TEST_CASE("[GaussianSplatting] Streaming load distance limit is the renderer's draw distance (#1087)") {
    // The renderer hands streaming the distance past which it draws nothing, so a
    // streamed chunk is demanded exactly when it could be drawn. Check the limit
    // against what culling actually keeps, not against the formula.
    GaussianSplatManager *manager = memnew(GaussianSplatManager);
    CHECK(manager != nullptr);
    if (manager == nullptr) {
        return;
    }
    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate(manager->get_primary_rendering_device());

    // The corridor lane's world settings: lod_max_distance 500, lod_bias 1.15.
    renderer->set_lod_enabled(true);
    renderer->set_lod_min_screen_size(0.0f);
    renderer->set_lod_max_distance(500.0f);
    renderer->set_lod_bias(1.15f);
    renderer->set_frustum_culling(true);
    const float limit = renderer->get_streaming_load_distance_limit();
    CHECK(limit == doctest::Approx(500.0f / 1.15f));

    // One splat 2 m inside the limit, one 2 m beyond it, both on the view axis.
    Vector<Vector3> positions;
    positions.push_back(Vector3(0.0f, 0.0f, -(limit - 2.0f)));
    positions.push_back(Vector3(0.0f, 0.0f, -(limit + 2.0f)));
    Vector<Vector3> scales;
    // Large enough that ~435 m away they stay well above the tiny-splat cull.
    scales.push_back(Vector3(10.0f, 10.0f, 10.0f));
    scales.push_back(Vector3(10.0f, 10.0f, 10.0f));
    renderer->test_set_test_splats(positions, scales);
    const Transform3D cam_transform;
    Projection projection;
    projection.set_perspective(60.0f, 1.0f, 0.1f, 4000.0f);
    const Size2i viewport(1280, 720);
    int visible = renderer->test_cull_visible_count(cam_transform, projection, viewport);
    CHECK_MESSAGE(visible == 1, "Only the splat inside the streaming load distance limit may be drawn");
    CHECK(int(renderer->get_render_stats()["culled_by_distance"]) == 1);

    // LOD off: nothing is distance-culled, so streaming must not be bounded either.
    renderer->set_lod_enabled(false);
    CHECK(renderer->get_streaming_load_distance_limit() == 0.0f);
    visible = renderer->test_cull_visible_count(cam_transform, projection, viewport);
    CHECK(visible == 2);

    // lod_max_distance 0 means "no maximum": unbounded as well.
    renderer->set_lod_enabled(true);
    renderer->set_lod_max_distance(0.0f);
    CHECK(renderer->get_streaming_load_distance_limit() == 0.0f);
    visible = renderer->test_cull_visible_count(cam_transform, projection, viewport);
    CHECK(visible == 2);

    // #1815: the HLOD cut takes the distance as set (lod_bias acts through tau there); the chunk route's load distance
    // keeps 1,000 m for 0, so an untouched old world does not load without a bound.
    CHECK(renderer->get_hlod_view_distance_limit() == 0.0f);
    CHECK(renderer->refresh_streaming_load_distance_limit() == doctest::Approx(1000.0f / 1.15f));
    renderer->set_lod_max_distance(500.0f);
    CHECK(renderer->get_hlod_view_distance_limit() == 500.0f);
    CHECK(renderer->refresh_streaming_load_distance_limit() == doctest::Approx(500.0f / 1.15f));
    renderer->set_lod_enabled(false);
    CHECK(renderer->get_hlod_view_distance_limit() == 0.0f);
    CHECK(renderer->refresh_streaming_load_distance_limit() == 0.0f);

    renderer.unref();
    memdelete(manager);
}

TEST_CASE("[GaussianSplatting] LOD max-distance setting changes refresh the draw cut that streaming follows (#1087)") {
    // A renderer without a lod_max_distance override follows the project/tier value
    // (g_lod_config). Streaming reads the effective distance from the config every
    // frame; the depth pass reads lod_cached_*. A runtime change of the setting must
    // move both, or streaming and drawing disagree.
    Ref<GPUCuller> culler;
    culler.instantiate();
    GPUCuller::CullingConfig &config = culler->get_config();
    config.lod_enabled = true;
    config.lod_bias = 1.0f;
    config.lod_max_distance_override = false;
    lod_config_reload_if_settings_changed(); // drain any change left by earlier cases
    const float saved_max_distance = g_lod_config.max_distance;

    g_lod_config.max_distance = 123.0f;
    culler->update_culling_settings();
    culler->update_lod_cache();
    CHECK(config.lod_cached_max_distance == doctest::Approx(123.0f));

    g_lod_config.max_distance = 77.0f;
    culler->update_culling_settings();
    culler->update_lod_cache();
    CHECK(config.lod_cached_max_distance == doctest::Approx(77.0f));
    CHECK(config.lod_cached_max_distance == doctest::Approx(GPUCuller::compute_effective_max_distance(config)));

    g_lod_config.max_distance = saved_max_distance;
}

TEST_CASE("[GaussianSplatting][Config] A runtime lod/max_distance change reaches the culler without any streaming system") {
    // Only GaussianStreamingSystem used to reload g_lod_config, so a renderer without one (resident
    // and HLOD routes) kept culling at the distance read at startup.
    ProjectSettings *ps = ProjectSettings::get_singleton();
    if (!ps) {
        FAIL("ProjectSettings unavailable for the runtime LOD reload premise");
        return;
    }
    const String max_distance_path = LODConfig::MAX_DISTANCE_PATH;
    ProjectSettingGuard max_distance(ps, max_distance_path);
    ProjectSettingGuard base_threshold(ps, LODConfig::BASE_THRESHOLD_PATH);
    ProjectSettingGuard tier(ps, "rendering/gaussian_splatting/quality/tier_preset");
    struct RestoreLOD {
        LODConfig value = g_lod_config;
        ~RestoreLOD() { g_lod_config = value; }
    } restore;

    Ref<GPUCuller> culler;
    culler.instantiate();
    GPUCuller::CullingConfig &config = culler->get_config();
    config.lod_enabled = true;
    config.lod_bias = 1.0f;
    config.lod_max_distance_override = false;
    ps->set_setting("rendering/gaussian_splatting/quality/tier_preset", "custom");
    ps->set_setting(LODConfig::BASE_THRESHOLD_PATH, 10.0);

    for (const float distance : { 321.0f, 55.0f }) {
        ps->set_setting(max_distance_path, distance);
        ps->emit_signal("settings_changed");
        culler->update_culling_settings();
        culler->update_lod_cache();
        CHECK(config.lod_max_distance == doctest::Approx(distance));
        CHECK(config.lod_cached_max_distance == doctest::Approx(distance));
    }

    // One reload per change: a value set directly in code survives until the next change.
    g_lod_config.max_distance = 73.0f;
    culler->update_culling_settings();
    CHECK(config.lod_max_distance == doctest::Approx(73.0f));

    // A per-renderer override still wins over the project setting.
    config.lod_max_distance = 12.0f;
    config.lod_max_distance_override = true;
    ps->set_setting(max_distance_path, 444.0);
    ps->emit_signal("settings_changed");
    culler->update_culling_settings();
    CHECK(config.lod_max_distance == doctest::Approx(12.0f));
}

TEST_CASE("[GaussianSplatting][SceneTree] Hierarchical LOD query keeps index and weight cardinality") {
    GaussianSplatting::Tests::LODSystemTest fixture;
    Vector<GaussianSplatting::GaussianData> splats = fixture.generate_test_splats(4096, 40.0f);

    GaussianSplatting::HierarchicalSplatStructure structure;
    GaussianSplatting::HierarchicalSplatStructure::BuildParams params;
    params.max_depth = 7;
    params.min_splats_per_node = 8;
    // #794: build_hierarchy is [[nodiscard]]. Guard-and-return, NOT CHECK/REQUIRE:
    // neither aborts in this build (tests/AGENTS.md), so continuing after a failed
    // build would run this case against a null hierarchy and crash the whole test
    // binary -- verified by mutation.
    if (!structure.build_hierarchy(splats, params)) {
        FAIL("build_hierarchy could not allocate; the rest of this case cannot run");
        return;
    }

    Camera3D *camera = fixture.create_test_camera(Vector3(0.0f, 0.0f, 280.0f));
    CHECK(camera != nullptr);
    if (camera == nullptr) {
        return;
    }

    const GaussianSplatting::Frustum frustum = camera->get_frustum();
    const Vector3 camera_pos = camera->get_global_transform().origin;

    auto uncapped = structure.query_visible_splats(
        frustum,
        camera_pos,
        1.0f,
        splats.size()
    );
    CHECK(uncapped.visible_indices.size() > 0);
    CHECK(uncapped.visible_indices.size() == uncapped.lod_weights.size());

    auto capped = structure.query_visible_splats(
        frustum,
        camera_pos,
        1.0f,
        256
    );
    CHECK(capped.visible_indices.size() <= 256);
    CHECK(capped.visible_indices.size() == capped.lod_weights.size());

    GaussianSplatting::Tests::LODSystemTest::destroy_test_camera(camera);
}

TEST_CASE("[GaussianSplatting] Hierarchical large build subdivides the tree") {
    GaussianSplatting::Tests::LODSystemTest fixture;
    Vector<GaussianSplatting::GaussianData> splats = fixture.generate_test_splats(20000, 75.0f);

    GaussianSplatting::HierarchicalSplatStructure structure;
    GaussianSplatting::HierarchicalSplatStructure::BuildParams params;
    params.max_depth = 7;
    params.min_splats_per_node = 16;
    // #794: build_hierarchy is [[nodiscard]]. Guard-and-return, NOT CHECK/REQUIRE:
    // neither aborts in this build (tests/AGENTS.md), so continuing after a failed
    // build would run this case against a null hierarchy and crash the whole test
    // binary -- verified by mutation.
    if (!structure.build_hierarchy(splats, params)) {
        FAIL("build_hierarchy could not allocate; the rest of this case cannot run");
        return;
    }

    const GaussianSplatting::HierarchicalSplatStructure::TreeStats stats = structure.get_statistics();
    const GaussianSplatting::HierarchicalSplatStructure::OctreeNode *root = structure.get_root();

    REQUIRE(root != nullptr);
    CHECK(stats.total_nodes > 1);
    CHECK(stats.leaf_nodes > 1);
    CHECK(stats.max_depth_reached > 0);
    CHECK_FALSE(root->is_leaf());
}

TEST_CASE("[GaussianSplatting][SceneTree] Hierarchical empty rebuild clears hierarchy state") {
    GaussianSplatting::Tests::LODSystemTest fixture;
    Vector<GaussianSplatting::GaussianData> splats = fixture.generate_grid_splats(4, 4, 4, 2.0f);

    GaussianSplatting::HierarchicalSplatStructure structure;
    GaussianSplatting::HierarchicalSplatStructure::BuildParams params;
    params.max_depth = 6;
    params.min_splats_per_node = 4;
    // #794: build_hierarchy is [[nodiscard]]. Guard-and-return, NOT CHECK/REQUIRE:
    // neither aborts in this build (tests/AGENTS.md), so continuing after a failed
    // build would run this case against a null hierarchy and crash the whole test
    // binary -- verified by mutation.
    if (!structure.build_hierarchy(splats, params)) {
        FAIL("build_hierarchy could not allocate; the rest of this case cannot run");
        return;
    }

    REQUIRE(structure.get_root() != nullptr);
    CHECK(structure.get_total_splats() == splats.size());

    Vector<GaussianSplatting::GaussianData> empty_splats;
    // #794: build_hierarchy is [[nodiscard]]. Guard-and-return, NOT CHECK/REQUIRE:
    // neither aborts in this build (tests/AGENTS.md), so continuing after a failed
    // build would run this case against a null hierarchy and crash the whole test
    // binary -- verified by mutation.
    if (!structure.build_hierarchy(empty_splats, params)) {
        FAIL("build_hierarchy could not allocate; the rest of this case cannot run");
        return;
    }

    const GaussianSplatting::HierarchicalSplatStructure::TreeStats stats = structure.get_statistics();
    CHECK(structure.get_root() == nullptr);
    CHECK(structure.get_total_splats() == 0);
    CHECK(stats.total_nodes == 0);
    CHECK(stats.leaf_nodes == 0);
    CHECK(stats.max_depth_reached == 0);

    Camera3D *camera = fixture.create_test_camera(Vector3(0.0f, 0.0f, 25.0f));
    REQUIRE(camera != nullptr);

    const GaussianSplatting::Frustum frustum = camera->get_frustum();
    const Vector3 camera_pos = camera->get_global_transform().origin;
    const GaussianSplatting::HierarchicalSplatStructure::QueryResult query =
            structure.query_visible_splats(frustum, camera_pos, 1.0f, 128);

    CHECK(query.total_splats == 0);
    CHECK(query.visible_indices.size() == 0);
    CHECK(query.lod_weights.size() == 0);
    CHECK(query.culled_percentage == doctest::Approx(0.0f));

    GaussianSplatting::Tests::LODSystemTest::destroy_test_camera(camera);
}

TEST_CASE("[GaussianSplatting] Hierarchical build preserves source importance weights") {
    GaussianSplatting::Tests::LODSystemTest fixture;
    Vector<GaussianSplatting::GaussianData> splats = fixture.generate_grid_splats(2, 2, 1, 2.0f);
    splats.write[0].importance = 0.1f;
    splats.write[1].importance = 0.2f;
    splats.write[2].importance = 0.3f;
    splats.write[3].importance = 0.4f;

    GaussianSplatting::HierarchicalSplatStructure structure;
    GaussianSplatting::HierarchicalSplatStructure::BuildParams params;
    params.compute_importance = true;
    // #794: build_hierarchy is [[nodiscard]]. Guard-and-return, NOT CHECK/REQUIRE:
    // neither aborts in this build (tests/AGENTS.md), so continuing after a failed
    // build would run this case against a null hierarchy and crash the whole test
    // binary -- verified by mutation.
    if (!structure.build_hierarchy(splats, params)) {
        FAIL("build_hierarchy could not allocate; the rest of this case cannot run");
        return;
    }

    const GaussianSplatting::HierarchicalSplatStructure::OctreeNode *root = structure.get_root();
    REQUIRE(root != nullptr);
    CHECK(root->importance_sum == doctest::Approx(1.0f));

    GaussianSplatting::HierarchicalSplatStructure uniform_structure;
    params.compute_importance = false;
    // #794: build_hierarchy is [[nodiscard]]. Guard-and-return, NOT CHECK/REQUIRE:
    // neither aborts in this build (tests/AGENTS.md), so continuing after a failed
    // build would run this case against a null hierarchy and crash the whole test
    // binary -- verified by mutation.
    if (!uniform_structure.build_hierarchy(splats, params)) {
        FAIL("build_hierarchy could not allocate; the rest of this case cannot run");
        return;
    }

    const GaussianSplatting::HierarchicalSplatStructure::OctreeNode *uniform_root = uniform_structure.get_root();
    REQUIRE(uniform_root != nullptr);
    CHECK(uniform_root->importance_sum == doctest::Approx(4.0f));
}

TEST_CASE("[GaussianSplatting][SceneTree] Hierarchical small leaf query stays aligned and full-detail") {
    GaussianSplatting::Tests::LODSystemTest fixture;
    Vector<GaussianSplatting::GaussianData> splats = fixture.generate_grid_splats(2, 2, 2, 1.5f);

    GaussianSplatting::HierarchicalSplatStructure structure;
    GaussianSplatting::HierarchicalSplatStructure::BuildParams params;
    params.max_depth = 6;
    params.min_splats_per_node = 32;
    // #794: build_hierarchy is [[nodiscard]]. Guard-and-return, NOT CHECK/REQUIRE:
    // neither aborts in this build (tests/AGENTS.md), so continuing after a failed
    // build would run this case against a null hierarchy and crash the whole test
    // binary -- verified by mutation.
    if (!structure.build_hierarchy(splats, params)) {
        FAIL("build_hierarchy could not allocate; the rest of this case cannot run");
        return;
    }

    const GaussianSplatting::HierarchicalSplatStructure::TreeStats stats = structure.get_statistics();
    const GaussianSplatting::HierarchicalSplatStructure::OctreeNode *root = structure.get_root();
    REQUIRE(root != nullptr);
    CHECK(stats.total_nodes == 1);
    CHECK(root->is_leaf());

    Camera3D *camera = fixture.create_test_camera(Vector3(0.0f, 0.0f, 20.0f));
    REQUIRE(camera != nullptr);

    const GaussianSplatting::HierarchicalSplatStructure::QueryResult query = structure.query_visible_splats(
            camera->get_frustum(),
            camera->get_global_transform().origin,
            1.0f,
            splats.size());

    CHECK(query.visible_indices.size() == splats.size());
    CHECK(query.visible_indices.size() == query.lod_weights.size());
    for (uint32_t i = 0; i < query.lod_weights.size(); i++) {
        CHECK(query.lod_weights[i] == doctest::Approx(1.0f));
    }

    GaussianSplatting::Tests::LODSystemTest::destroy_test_camera(camera);
}

TEST_CASE("[GaussianSplatting][SceneTree] Hierarchical query returns empty for a non-intersecting frustum") {
    GaussianSplatting::Tests::LODSystemTest fixture;
    Vector<GaussianSplatting::GaussianData> splats = fixture.generate_grid_splats(3, 3, 3, 2.0f);

    GaussianSplatting::HierarchicalSplatStructure structure;
    // #794: build_hierarchy is [[nodiscard]]. Guard-and-return, NOT CHECK/REQUIRE:
    // neither aborts in this build (tests/AGENTS.md), so continuing after a failed
    // build would run this case against a null hierarchy and crash the whole test
    // binary -- verified by mutation.
    if (!structure.build_hierarchy(splats)) {
        FAIL("build_hierarchy could not allocate; the rest of this case cannot run");
        return;
    }

    Camera3D *camera = fixture.create_test_camera(Vector3(0.0f, 0.0f, -30.0f));
    REQUIRE(camera != nullptr);

    const GaussianSplatting::HierarchicalSplatStructure::QueryResult query = structure.query_visible_splats(
            camera->get_frustum(),
            camera->get_global_transform().origin,
            1.0f,
            128);

    CHECK(query.visible_indices.size() == 0);
    CHECK(query.lod_weights.size() == 0);
    CHECK(query.nodes_visited > 0);
    CHECK(query.nodes_frustum_culled > 0);
    CHECK(query.splats_frustum_culled == splats.size());

    GaussianSplatting::Tests::LODSystemTest::destroy_test_camera(camera);
}

TEST_CASE("[GaussianSplatting][SceneTree] Hierarchical capped query is deterministic across repeated calls") {
    GaussianSplatting::Tests::LODSystemTest fixture;
    Vector<GaussianSplatting::GaussianData> splats = fixture.generate_test_splats(4096, 40.0f);

    GaussianSplatting::HierarchicalSplatStructure structure;
    GaussianSplatting::HierarchicalSplatStructure::BuildParams params;
    params.max_depth = 7;
    params.min_splats_per_node = 8;
    // #794: build_hierarchy is [[nodiscard]]. Guard-and-return, NOT CHECK/REQUIRE:
    // neither aborts in this build (tests/AGENTS.md), so continuing after a failed
    // build would run this case against a null hierarchy and crash the whole test
    // binary -- verified by mutation.
    if (!structure.build_hierarchy(splats, params)) {
        FAIL("build_hierarchy could not allocate; the rest of this case cannot run");
        return;
    }

    const GaussianSplatting::HierarchicalSplatStructure::TreeStats stats = structure.get_statistics();
    const GaussianSplatting::HierarchicalSplatStructure::OctreeNode *root = structure.get_root();
    REQUIRE(root != nullptr);
    CHECK(stats.total_nodes > 1);
    CHECK_FALSE(root->is_leaf());

    Camera3D *camera = fixture.create_test_camera(Vector3(0.0f, 0.0f, 280.0f));
    REQUIRE(camera != nullptr);

    const GaussianSplatting::Frustum frustum = camera->get_frustum();
    const Vector3 camera_pos = camera->get_global_transform().origin;

    const GaussianSplatting::HierarchicalSplatStructure::QueryResult first =
            structure.query_visible_splats(frustum, camera_pos, 1.0f, 256);
    const GaussianSplatting::HierarchicalSplatStructure::QueryResult second =
            structure.query_visible_splats(frustum, camera_pos, 1.0f, 256);

    CHECK(first.visible_indices.size() > 0);
    CHECK(first.visible_indices.size() <= 256);
    CHECK(first.visible_indices.size() == first.lod_weights.size());
    CHECK(second.visible_indices.size() == second.lod_weights.size());
    CHECK(first.visible_indices.size() == second.visible_indices.size());
    CHECK(first.lod_weights.size() == second.lod_weights.size());
    for (uint32_t i = 0; i < first.visible_indices.size(); i++) {
        CHECK(first.visible_indices[i] == second.visible_indices[i]);
        CHECK(first.lod_weights[i] == doctest::Approx(second.lod_weights[i]));
    }

    GaussianSplatting::Tests::LODSystemTest::destroy_test_camera(camera);
}

TEST_CASE("[GaussianSplatting][SceneTree] Hierarchical capped query returns the geometrically nearest splats") {
    // #645: the capped path is supposed to keep the `max_splats` candidates
    // NEAREST the camera. On origin/master it sorts by distance but subscripts the
    // REORDERED `splat_data` array with SOURCE indices, so it measures the wrong
    // splats' positions and returns a wrong subset carrying wrong LOD weights. The
    // sibling cases assert only cardinality and repeatability -- properties this
    // bug preserves -- which is why it slipped. This case pins the geometric
    // contract via the K-nearest-neighbour optimality invariant: the farthest
    // RETURNED splat must be no farther than the nearest candidate that was NOT
    // returned.
    GaussianSplatting::Tests::LODSystemTest fixture;
    Vector<GaussianSplatting::GaussianData> splats = fixture.generate_test_splats(4096, 40.0f);

    GaussianSplatting::HierarchicalSplatStructure structure;
    GaussianSplatting::HierarchicalSplatStructure::BuildParams params;
    params.max_depth = 7;
    params.min_splats_per_node = 8;
    // #794: build_hierarchy is [[nodiscard]]. Guard-and-return, NOT CHECK/REQUIRE:
    // neither aborts in this build (tests/AGENTS.md), so continuing after a failed
    // build would run this case against a null hierarchy and crash the whole test
    // binary -- verified by mutation.
    if (!structure.build_hierarchy(splats, params)) {
        FAIL("build_hierarchy could not allocate; the rest of this case cannot run");
        return;
    }

    // The bug only manifests when splat_data is actually reordered, i.e. when the
    // octree subdivides. A single-leaf tree leaves source index == slot, which
    // would make the wrong subscript coincidentally correct and the test vacuous.
    // Require a subdivided tree so the source and slot index spaces truly differ.
    const GaussianSplatting::HierarchicalSplatStructure::OctreeNode *root = structure.get_root();
    if (root == nullptr || root->is_leaf()) {
        FAIL("Octree did not subdivide; the reorder the bug depends on never happened.");
        return;
    }

    Camera3D *camera = fixture.create_test_camera(Vector3(0.0f, 0.0f, 280.0f));
    if (camera == nullptr) {
        FAIL("create_test_camera returned null; cannot build a real frustum.");
        return;
    }

    const GaussianSplatting::Frustum frustum = camera->get_frustum();
    const Vector3 camera_pos = camera->get_global_transform().origin;

    // A large LOD bias forces full detail, so every in-frustum splat becomes a
    // candidate exactly once and the candidate set is large and stable. Both
    // queries use the same bias, so they collect the identical candidate set
    // (cull_hierarchical ignores max_splats); only the cap differs.
    const float lod_bias = 1000.0f;
    const uint32_t cap = 256;

    const GaussianSplatting::HierarchicalSplatStructure::QueryResult uncapped =
            structure.query_visible_splats(frustum, camera_pos, lod_bias, splats.size());

    // The distance-sort path only runs when the candidate set exceeds the cap;
    // if it does not, the test would prove nothing about the sort.
    CHECK(uncapped.visible_indices.size() > cap);
    if (uncapped.visible_indices.size() <= cap) {
        FAIL("Candidate set did not exceed the cap; the distance-sort path never ran.");
        GaussianSplatting::Tests::LODSystemTest::destroy_test_camera(camera);
        return;
    }

    const GaussianSplatting::HierarchicalSplatStructure::QueryResult capped =
            structure.query_visible_splats(frustum, camera_pos, lod_bias, cap);

    CHECK(capped.visible_indices.size() == cap);
    CHECK(capped.visible_indices.size() == capped.lod_weights.size());

    // Source indices the capped query chose to keep.
    HashSet<uint32_t> selected;
    for (uint32_t i = 0; i < capped.visible_indices.size(); i++) {
        selected.insert(capped.visible_indices[i]);
    }

    // K-NN optimality, measured against the SOURCE positions (the ground truth the
    // query is meant to honour). Walk the full candidate set once and split it into
    // the returned and not-returned partitions.
    bool have_selected = false;
    bool have_unselected = false;
    float max_selected_dist = 0.0f;
    float min_unselected_dist = 0.0f;
    uint32_t unselected_count = 0;
    for (uint32_t i = 0; i < uncapped.visible_indices.size(); i++) {
        const uint32_t idx = uncapped.visible_indices[i];
        CHECK(idx < (uint32_t)splats.size());
        const float dist = (splats[idx].position - camera_pos).length();
        if (selected.has(idx)) {
            if (!have_selected || dist > max_selected_dist) {
                max_selected_dist = dist;
            }
            have_selected = true;
        } else {
            if (!have_unselected || dist < min_unselected_dist) {
                min_unselected_dist = dist;
            }
            have_unselected = true;
            unselected_count++;
        }
    }

    CHECK(have_selected);
    CHECK(have_unselected);
    CHECK(unselected_count > 0);

    // The load-bearing assertion. On origin/master the kept set is chosen by
    // sorting wrong-splat distances, so it holds far splats while nearer
    // candidates are dropped: max_selected_dist > min_unselected_dist -> RED. With
    // the index space fixed the kept set is exactly the nearest `cap` candidates,
    // so max_selected_dist <= min_unselected_dist -> GREEN. Positions used by the
    // fixed query and by this oracle are the same copied Vector3, so the boundary
    // comparison is exact and tie-safe (<=).
    if (have_selected && have_unselected) {
        CHECK(max_selected_dist <= min_unselected_dist);
    }

    GaussianSplatting::Tests::LODSystemTest::destroy_test_camera(camera);
}

// Force-link anchor (#178): a doctest TEST_CASE registers via a file-scope static
// initializer; MSVC drops this whole object from the module static library when
// nothing references it, silently discarding the cases. test_gaussian_splatting.h
// calls this symbol so the linker keeps the object and the cases actually run.
extern "C" int test_lod_system_cpp_force_link() {
    return 0;
}
