#include "../renderer/splat_ref_encoding.h"
#include "core/config/project_settings.h"
#include "core/error/error_macros.h"
#include "core/io/dir_access.h"
#include "core/math/vector2i.h"
#include "core/math/vector3.h"
#include "core/object/ref_counted.h"
#include "core/templates/vector.h"
#include "core/os/os.h"
#include "servers/rendering/rendering_device.h"

#include <cmath>
#include <cstddef>
#include <cstring>
#include <functional>
#include <utility>

#include "../renderer/gaussian_splat_renderer.h"
#include "../renderer/tile_renderer.h"
#include "../renderer/gpu_sorting_config.h"
#include "../renderer/gpu_sorting_constants.h"
#include "../renderer/overlap_bootstrap_policy.h"
#include "../renderer/sort_fallback_policy.h"
#include "../renderer/gaussian_gpu_layout.h"
#include "../renderer/pipeline_io_contracts.h"
#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_manager.h"
#include "../core/gs_low_pass_compensation.h"
#include "gs_test_setting_guard.h"

namespace {

// Match the GPU-sorter tests' borrowed-device scope. The HLOD scratch ledger
// and sorter teardown must recognize this local RD as live. Restore the
// manager slot after every renderer/sorter dies and before ScopedLocalRD frees
// the device; the manager must never acquire ownership of the borrowed RD.
class ScopedTileCaptureManagerDevice {
    GaussianSplatManager *manager = nullptr;
    RenderingDevice *previous_primary = nullptr;
    bool owns_manager = false;

public:
    explicit ScopedTileCaptureManagerDevice(RenderingDevice *p_device) {
        manager = GaussianSplatManager::get_singleton();
        if (!manager) {
            manager = memnew(GaussianSplatManager);
            owns_manager = true;
        }
        if (manager) {
            previous_primary = manager->set_primary_rendering_device_for_testing(p_device);
        }
    }
    ~ScopedTileCaptureManagerDevice() {
        if (manager) {
            manager->set_primary_rendering_device_for_testing(previous_primary);
            if (owns_manager) {
                memdelete(manager);
            }
        }
    }
    bool is_valid() const { return manager != nullptr; }
};

// #1137: records the text of every warning/error emitted while it is in scope, through
// Godot's ErrorHandlerList (WARN_PRINT and WARN_PRINT_ONCE both reach it).
struct ScopedTileWarningCapture : public ErrorHandlerList {
    Vector<String> messages;

    static void _handler(void *p_userdata, const char *, const char *, int, const char *p_error,
            const char *p_message, bool, ErrorHandlerType) {
        ScopedTileWarningCapture *self = static_cast<ScopedTileWarningCapture *>(p_userdata);
        const String message = (p_message && p_message[0]) ? String::utf8(p_message) : String::utf8(p_error ? p_error : "");
        if (!message.is_empty()) {
            self->messages.push_back(message);
        }
    }
    ScopedTileWarningCapture() {
        errfunc = _handler;
        userdata = this;
        add_error_handler(this);
    }
    ~ScopedTileWarningCapture() {
        remove_error_handler(this);
    }
    bool captured_containing(const String &p_text) const {
        for (int i = 0; i < messages.size(); i++) {
            if (messages[i].find(p_text) != -1) {
                return true;
            }
        }
        return false;
    }
};

static TileRenderer::RenderParams make_render_params(RID p_gaussian_buffer, RID p_sorted_indices, uint32_t p_splat_count,
        int p_viewport_width, int p_viewport_height, int p_tile_size) {
    TileRenderer::RenderParams params;
    params.gaussian_buffer = p_gaussian_buffer;
    params.sorted_indices = p_sorted_indices;
    params.splat_count = p_splat_count;
    params.total_gaussians = p_splat_count;
    params.viewport_size = Vector2i(p_viewport_width, p_viewport_height);
    params.world_to_camera_transform = Transform3D();
    const int safe_height = (p_viewport_height > 0) ? p_viewport_height : 1;
    params.projection.set_perspective(60.0f, float(p_viewport_width) / float(safe_height), 0.1f, 100.0f);
    params.render_projection = params.projection;
    params.tile_size = p_tile_size;
    params.debug_show_performance_hud = true; // Enables async tile stats collection in test mode.
    return params;
}

// Instance-pipeline input buffers that the post-instance-routing TileRenderer::render()
// requires. On current master, render() routes unconditionally through the instance
// pipeline: _validate_and_configure_settings() runs first_tile_runtime_violation(), which
// hard-fails (reason=tile_instance_buffer_missing / _grading_ / _splat_ref_ / _indirect_*)
// unless instance_buffer / instance_grading_buffer / splat_ref_buffer /
// instance_indirect_count_buffer / instance_indirect_dispatch_buffer are all valid. The
// tile_binning shader then binds splat_ref/instance/grading at set=0 bindings 12/13/20 and
// derives the visible count from the indirect buffers' element_count, so the pre-instance
// direct path (gaussian_buffer + sorted_indices only) can no longer drive real binning. A
// GPU test that provokes a genuine binning overlap-record drop must therefore build these.
//
// Layout: a single identity instance (no rotation, unit uniform scale, no translation, full
// opacity) so each splat's world position equals its gaussian's local position; splat_refs
// map visible splat i -> atlas gaussian i on that instance; both indirect buffers carry the
// shared IndirectDispatchLayout with element_count == p_splat_count and dispatch_xyz sized to
// cover all p_splat_count threads in BINNING_GROUP_SIZE-wide workgroups.
struct InstancePipelineTestInputs {
    RID splat_ref_buffer;
    RID instance_buffer;
    RID instance_grading_buffer;
    RID indirect_count_buffer;
    RID indirect_dispatch_buffer;

    bool is_valid() const {
        return splat_ref_buffer.is_valid() && instance_buffer.is_valid() &&
                instance_grading_buffer.is_valid() && indirect_count_buffer.is_valid() &&
                indirect_dispatch_buffer.is_valid();
    }

    void free(RenderingDevice *p_rd) {
        if (p_rd == nullptr) {
            return;
        }
        RID *rids[] = { &splat_ref_buffer, &instance_buffer, &instance_grading_buffer,
                &indirect_count_buffer, &indirect_dispatch_buffer };
        for (RID *rid : rids) {
            if (rid->is_valid()) {
                p_rd->free(*rid);
                *rid = RID();
            }
        }
    }
};

static InstancePipelineTestInputs create_instance_pipeline_test_inputs(RenderingDevice *p_rd, uint32_t p_splat_count) {
    InstancePipelineTestInputs inputs;
    if (p_rd == nullptr || p_splat_count == 0) {
        return inputs;
    }

    // splat_ref_buffer (binding 12): one row per visible splat -> atlas gaussian i, instance 0.
    Vector<uint8_t> splat_ref_data;
    splat_ref_data.resize(int64_t(p_splat_count) * int64_t(sizeof(SplatRefGPU)));
    {
        SplatRefGPU *refs = reinterpret_cast<SplatRefGPU *>(splat_ref_data.ptrw());
        for (uint32_t i = 0; i < p_splat_count; i++) {
            refs[i].instance_id = 0u;
            refs[i].atlas_index = gs_splat_ref::gs_pack_splat_ref_atlas_index(i, 4u);
        }
    }
    inputs.splat_ref_buffer = p_rd->storage_buffer_create(splat_ref_data.size(), splat_ref_data);

    // instance_buffer (binding 13): a single identity instance.
    InstanceDataGPU instance = {};
    instance.rotation[3] = 1.0f;           // identity quaternion (0,0,0,1)
    instance.inv_rotation[3] = 1.0f;
    instance.translation_scale[3] = 1.0f;  // w = uniform_scale = 1
    instance.params[0] = 1.0f;             // x = opacity
    Vector<uint8_t> instance_data;
    instance_data.resize(sizeof(InstanceDataGPU));
    memcpy(instance_data.ptrw(), &instance, sizeof(InstanceDataGPU));
    inputs.instance_buffer = p_rd->storage_buffer_create(instance_data.size(), instance_data);

    // instance_grading_buffer (binding 20): neutral grading (primary.x == 0 -> disabled).
    InstanceGradingGPU grading = {};
    Vector<uint8_t> grading_data;
    grading_data.resize(sizeof(InstanceGradingGPU));
    memcpy(grading_data.ptrw(), &grading, sizeof(InstanceGradingGPU));
    inputs.instance_grading_buffer = p_rd->storage_buffer_create(grading_data.size(), grading_data);

    // Indirect buffers: element_count feeds gs_get_visible_gaussian_count() (binding 15, from
    // indirect_count_buffer) and dispatch_xyz feeds compute_list_dispatch_indirect (from
    // indirect_dispatch_buffer). Both carry the full IndirectDispatchLayout so either read is
    // satisfied; the dispatch buffer additionally needs the DISPATCH_INDIRECT usage bit.
    GaussianSplatting::IndirectDispatchLayout dispatch = {};
    dispatch.dispatch_x = (p_splat_count + TileRenderer::BINNING_GROUP_SIZE - 1u) / TileRenderer::BINNING_GROUP_SIZE;
    dispatch.dispatch_y = 1u;
    dispatch.dispatch_z = 1u;
    dispatch.element_count = p_splat_count;
    Vector<uint8_t> dispatch_data;
    dispatch_data.resize(sizeof(GaussianSplatting::IndirectDispatchLayout));
    memcpy(dispatch_data.ptrw(), &dispatch, sizeof(GaussianSplatting::IndirectDispatchLayout));
    inputs.indirect_count_buffer = p_rd->storage_buffer_create(dispatch_data.size(), dispatch_data,
            RenderingDevice::STORAGE_BUFFER_USAGE_DISPATCH_INDIRECT);
    inputs.indirect_dispatch_buffer = p_rd->storage_buffer_create(dispatch_data.size(), dispatch_data,
            RenderingDevice::STORAGE_BUFFER_USAGE_DISPATCH_INDIRECT);

    return inputs;
}

static void bind_instance_pipeline_inputs(TileRenderer::RenderParams &p_params,
        const InstancePipelineTestInputs &p_inputs, uint32_t p_splat_count) {
    p_params.instance_buffer = p_inputs.instance_buffer;
    p_params.instance_grading_buffer = p_inputs.instance_grading_buffer;
    p_params.splat_ref_buffer = p_inputs.splat_ref_buffer;
    p_params.instance_indirect_count_buffer = p_inputs.indirect_count_buffer;
    p_params.instance_indirect_dispatch_buffer = p_inputs.indirect_dispatch_buffer;
    // GPU-indirect visible count can exceed the (stale) CPU splat_count; size the per-splat
    // projection/visibility buffers for the full instance-pipeline count.
    p_params.max_visible_splats = p_splat_count;
}

static bool read_texture_pixels(RenderingDevice *p_rd, RID p_texture, Vector<uint8_t> &r_pixels) {
    r_pixels.clear();
    if (p_rd == nullptr || !p_texture.is_valid()) {
        return false;
    }
    r_pixels = p_rd->texture_get_data(p_texture, 0);
    return !r_pixels.is_empty() && (r_pixels.size() % 4) == 0;
}

struct TextureMetrics {
    float average_luma = 0.0f;
    float average_alpha = 0.0f;
    uint32_t non_zero_pixels = 0;
};

static TextureMetrics compute_texture_metrics(const Vector<uint8_t> &p_pixels) {
    TextureMetrics metrics;
    if (p_pixels.is_empty() || (p_pixels.size() % 4) != 0) {
        return metrics;
    }

    const uint8_t *read = p_pixels.ptr();
    const int pixel_count = p_pixels.size() / 4;
    double luma_sum = 0.0;
    double alpha_sum = 0.0;

    for (int i = 0; i < pixel_count; i++) {
        const uint8_t r = read[i * 4 + 0];
        const uint8_t g = read[i * 4 + 1];
        const uint8_t b = read[i * 4 + 2];
        const uint8_t a = read[i * 4 + 3];
        const uint8_t intensity = (r > g) ? ((r > b) ? r : b) : ((g > b) ? g : b);
        if (intensity > 0 || a > 0) {
            metrics.non_zero_pixels++;
        }

        luma_sum += (0.2126 * double(r) + 0.7152 * double(g) + 0.0722 * double(b)) / 255.0;
        alpha_sum += double(a) / 255.0;
    }

    metrics.average_luma = float(luma_sum / double(pixel_count));
    metrics.average_alpha = float(alpha_sum / double(pixel_count));
    return metrics;
}

} // namespace

#ifndef TILE_RENDERER_REGRESSION_TEST_H
#define TILE_RENDERER_REGRESSION_TEST_H

/**
 * Tile Renderer Regression Test Suite
 *
 * Tests for Issue #127 - Tile Rasterization Fortification
 * Validates overflow protection, error detection, and dense scene rendering
 */
class TileRendererRegressionTest : public RefCounted {
    GDCLASS(TileRendererRegressionTest, RefCounted);

public:
    struct TestResult {
        bool passed = false;
        String error_message;
        float execution_time_ms = 0.0f;
        TileRenderer::RenderStats stats;
    };

    TileRendererRegressionTest();
    ~TileRendererRegressionTest();

    // Main test suite entry point
    bool run_all_tests(RenderingDevice *p_rd);

    // Individual test cases
    TestResult test_overflow_protection(RenderingDevice *p_rd);
    TestResult test_dense_scene_rendering(RenderingDevice *p_rd);
    TestResult test_validation_and_error_detection(RenderingDevice *p_rd);
    TestResult test_compute_fragment_clamp_parity(RenderingDevice *p_rd);
    TestResult test_distance_cull_sort_order_stability(RenderingDevice *p_rd);
    TestResult test_compute_format_fallback(RenderingDevice *p_rd);
    TestResult test_alpha_compositing_accuracy(RenderingDevice *p_rd);
    TestResult test_performance_regression(RenderingDevice *p_rd);
    TestResult test_renderer_lifecycle_leak_detection(RenderingDevice *p_rd);
    TestResult test_zero_work_frame_resets_raster_timing(RenderingDevice *p_rd);
    // C4b (G4), Channel A: provoke a binning overlap-record drop and assert the always-on
    // resident-signal telemetry (overflow_drop_events) goes non-zero. Self-initializes the
    // tile renderer, so it can be driven standalone from a dedicated [RequiresGPU] TEST_CASE.
    TestResult test_overflow_drop_telemetry(RenderingDevice *p_rd);
    TestResult test_overlap_bootstrap_same_frame_grow(RenderingDevice *p_rd);
    // #1393: the splat data changes between COUNT and EMIT; EMIT must still bin into exactly the
    // tiles COUNT reserved (no tile-range drop).
    TestResult test_emit_bins_from_count_footprint(RenderingDevice *p_rd);
    // #2011: splats over many tiles go through the block pass. Whether they do, and also with a list too small for them, the
    // tiles hold the same records and the picture is the same.
    TestResult test_large_splat_list(RenderingDevice *p_rd);
    TestResult test_large_splat_list_follows_grid(RenderingDevice *p_rd);
    TestResult test_hlod_content_capture(RenderingDevice *p_rd, bool p_capture, bool p_compute);
    // #1137: one 16 px tile holding p_splat_count depth-spread records, rendered through the
    // real instance pipeline under the shipped default gpu_preset with an explicit
    // max_raster_splats_per_tile. p_expect_drop selects the assertion: the production
    // raster-cap telemetry fires (and warns), or it stays silent (control). Either way the
    // tile must hold more than p_min_tile_records records, so the case is not vacuous.
    TestResult test_raster_tile_cap_dense_tile(RenderingDevice *p_rd, uint32_t p_splat_count,
            int64_t p_cap_setting, bool p_expect_drop, uint32_t p_min_tile_records);
    // #1137 review (P2): on the fragment rasterizer every fragment of a tile runs the drop
    // accounting; the production per-frame counters must still count each tile once.
    TestResult test_fragment_drop_counters_count_tiles_once(RenderingDevice *p_rd);
    // #586: with the global-composite sorter unavailable and translucent work present, the
    // frame must be REJECTED (nothing published) instead of rasterized in the wrong alpha
    // order -- and a healthy sorter must still publish. Self-initializes the tile renderer.
    TestResult test_sorter_unavailable_rejects_frame(RenderingDevice *p_rd);
    // #586 PR 2: after a real creation failure the tile sorter must be rebuilt by the
    // production code on the shared GPU-003 backoff -- not before the window, not never.
    TestResult test_sorter_unavailable_retries_and_recovers(RenderingDevice *p_rd);
    // #586 PR 3: a grow that cannot build its replacement must keep the working sorter (and
    // its capacity and buffers), keep publishing sorted frames, and retry the grow on the
    // shared backoff.
    TestResult test_failed_grow_keeps_working_sorter(RenderingDevice *p_rd);
    // #586 PR 3, #982 review (P1): a KEY-LAYOUT change is not a grow. When its replacement
    // cannot be built the old sorter must NOT be kept -- the shaders already follow the new
    // layout -- it must leave no sorter (rejected frames), re-size the buffers for the new
    // layout, and let the no-sorter retry rebuild at the new layout.
    TestResult test_failed_relayout_leaves_no_mismatched_sorter(RenderingDevice *p_rd);

    // Test utilities
    Vector<Gaussian> generate_test_gaussians(uint32_t count, bool valid = true);
    RID create_test_gaussian_buffer(RenderingDevice *p_rd, const Vector<Gaussian> &gaussians);
    RID create_test_sorted_indices(RenderingDevice *p_rd, uint32_t count);
    bool compare_render_output(RID texture1, RID texture2, float tolerance = 0.01f);

    // Reference data generation
    bool generate_reference_captures(RenderingDevice *p_rd);
    bool validate_against_reference(RID output_texture, const String &reference_name);

private:
    Ref<TileRenderer> tile_renderer;
    Vector<TestResult> test_results;

    // Test configuration
    static constexpr int TEST_VIEWPORT_WIDTH = 512;
    static constexpr int TEST_VIEWPORT_HEIGHT = 512;
    static constexpr int TEST_TILE_SIZE = 16;
    static constexpr uint32_t DENSE_SCENE_SPLAT_COUNT = 50000;
    static constexpr uint32_t OVERFLOW_TEST_SPLAT_COUNT = 100000;

    void _log_test_result(const String &test_name, const TestResult &result);
    Gaussian _create_test_gaussian(const Vector3 &position, const Vector3 &scale = Vector3(1, 1, 1), float opacity = 1.0f);
    bool _validate_tile_overflow_handling(const TileRenderer::RenderStats &stats);
};

#endif // TILE_RENDERER_REGRESSION_TEST_H

// Implementation

TileRendererRegressionTest::TileRendererRegressionTest() {
    tile_renderer.instantiate();
}

TileRendererRegressionTest::~TileRendererRegressionTest() {
    if (tile_renderer.is_valid()) {
        tile_renderer->cleanup();
    }
}

bool TileRendererRegressionTest::run_all_tests(RenderingDevice *p_rd) {
    ERR_FAIL_NULL_V(p_rd, false);

    print_line("[TileRendererRegressionTest] Starting tile rasterization regression tests...");

    test_results.clear();
    bool all_passed = true;

    // Initialize tile renderer
    Error err = tile_renderer->initialize(p_rd, Vector2i(TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT), TEST_TILE_SIZE);
    if (err != OK) {
        ERR_PRINT("[TileRendererRegressionTest] Failed to initialize tile renderer");
        return false;
    }

    // Run individual test cases
    Vector<std::pair<String, std::function<TestResult()>>> tests = {
        {"overflow_protection", [this, p_rd]() { return test_overflow_protection(p_rd); }},
        {"dense_scene_rendering", [this, p_rd]() { return test_dense_scene_rendering(p_rd); }},
        {"validation_and_error_detection", [this, p_rd]() { return test_validation_and_error_detection(p_rd); }},
        {"compute_fragment_clamp_parity", [this, p_rd]() { return test_compute_fragment_clamp_parity(p_rd); }},
        {"distance_cull_sort_order_stability", [this, p_rd]() { return test_distance_cull_sort_order_stability(p_rd); }},
        {"compute_format_fallback", [this, p_rd]() { return test_compute_format_fallback(p_rd); }},
        {"alpha_compositing_accuracy", [this, p_rd]() { return test_alpha_compositing_accuracy(p_rd); }},
        {"performance_regression", [this, p_rd]() { return test_performance_regression(p_rd); }},
        {"renderer_lifecycle_leak_detection", [this, p_rd]() { return test_renderer_lifecycle_leak_detection(p_rd); }},
        {"zero_work_frame_resets_raster_timing", [this, p_rd]() { return test_zero_work_frame_resets_raster_timing(p_rd); }}
    };

    for (const auto &test : tests) {
        uint64_t start_time = OS::get_singleton()->get_ticks_usec();
        TestResult result = test.second();
        result.execution_time_ms = (OS::get_singleton()->get_ticks_usec() - start_time) / 1000.0f;

        test_results.push_back(result);
        _log_test_result(test.first, result);

        if (!result.passed) {
            all_passed = false;
        }
    }

    print_line(vformat("[TileRendererRegressionTest] Test suite completed. %s",
               all_passed ? "ALL TESTS PASSED" : "SOME TESTS FAILED"));

    return all_passed;
}

TileRendererRegressionTest::TestResult TileRendererRegressionTest::test_overflow_protection(RenderingDevice *p_rd) {
    TestResult result;

    tile_renderer->set_debug_binning_counters_enabled(true);

    Vector<Gaussian> gaussians = generate_test_gaussians(OVERFLOW_TEST_SPLAT_COUNT);
    RID gaussian_buffer = create_test_gaussian_buffer(p_rd, gaussians);
    RID sorted_indices = create_test_sorted_indices(p_rd, OVERFLOW_TEST_SPLAT_COUNT);
    auto cleanup = [&]() {
        if (gaussian_buffer.is_valid()) {
            p_rd->free(gaussian_buffer);
            gaussian_buffer = RID();
        }
        if (sorted_indices.is_valid()) {
            p_rd->free(sorted_indices);
            sorted_indices = RID();
        }
    };

    if (!gaussian_buffer.is_valid() || !sorted_indices.is_valid()) {
        cleanup();
        result.error_message = "Failed to create overflow test buffers";
        return result;
    }

    TileRenderer::RenderParams params = make_render_params(gaussian_buffer, sorted_indices, OVERFLOW_TEST_SPLAT_COUNT,
            TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT, TEST_TILE_SIZE);

    TileRenderer::RenderParams baseline_params = params;
    baseline_params.splat_count = MIN<uint32_t>(2048u, OVERFLOW_TEST_SPLAT_COUNT);
    uint32_t baseline_overlap_records = 0;
    for (int frame = 0; frame < 6; frame++) {
        RID baseline_output = tile_renderer->render(p_rd, baseline_params);
        if (!baseline_output.is_valid()) {
            cleanup();
            result.error_message = "Baseline render failed before overflow workload spike";
            return result;
        }
        baseline_overlap_records = MAX<uint32_t>(baseline_overlap_records, tile_renderer->get_last_render_stats().overlap_records);
    }

    TileRenderer::OverflowStatsSnapshot overflow_stats;
    bool counters_ready = false;
    uint32_t peak_overlap_records = 0;
    for (int frame = 0; frame < 10; frame++) {
        RID output = tile_renderer->render(p_rd, params);
        if (!output.is_valid()) {
            cleanup();
            result.error_message = "Render failed under overflow workload";
            return result;
        }

        peak_overlap_records = MAX<uint32_t>(peak_overlap_records, tile_renderer->get_last_render_stats().overlap_records);
        overflow_stats = tile_renderer->get_overflow_stats();
        if (overflow_stats.raster_splats_iterated > 0) {
            counters_ready = true;
        }
    }

    result.stats = tile_renderer->get_last_render_stats();

    if (!counters_ready) {
        cleanup();
        result.error_message = "Overflow counters did not become available";
        return result;
    }

    const bool overflow_detected = overflow_stats.overflow_tile_count > 0 ||
            overflow_stats.overflow_splats_clamped > 0 ||
            overflow_stats.overflow_splats_aggregated > 0;
    if (!overflow_detected) {
        cleanup();
        result.error_message = "Expected overflow workload to trigger overflow counters";
        return result;
    }
    if (peak_overlap_records == 0) {
        cleanup();
        result.error_message = "Expected non-zero overlap records after overflow workload spike";
        return result;
    }
    if (peak_overlap_records < baseline_overlap_records) {
        cleanup();
        result.error_message = vformat("Overlap records did not increase after workload spike (baseline=%u peak=%u)",
                baseline_overlap_records, peak_overlap_records);
        return result;
    }

    if (overflow_stats.raster_reject_gaussian_idx_oob != 0 || overflow_stats.raster_reject_sorted_idx_oob != 0) {
        cleanup();
        result.error_message = vformat("Valid overflow workload should not hit OOB indices (gaussian=%d sorted=%d)",
                overflow_stats.raster_reject_gaussian_idx_oob, overflow_stats.raster_reject_sorted_idx_oob);
        return result;
    }

    cleanup();
    result.passed = true;

    return result;
}

TileRendererRegressionTest::TestResult TileRendererRegressionTest::test_dense_scene_rendering(RenderingDevice *p_rd) {
    TestResult result;

    tile_renderer->set_debug_binning_counters_enabled(true);

    Vector<Gaussian> gaussians = generate_test_gaussians(DENSE_SCENE_SPLAT_COUNT);
    RID gaussian_buffer = create_test_gaussian_buffer(p_rd, gaussians);
    RID sorted_indices = create_test_sorted_indices(p_rd, DENSE_SCENE_SPLAT_COUNT);
    auto cleanup = [&]() {
        if (gaussian_buffer.is_valid()) {
            p_rd->free(gaussian_buffer);
            gaussian_buffer = RID();
        }
        if (sorted_indices.is_valid()) {
            p_rd->free(sorted_indices);
            sorted_indices = RID();
        }
    };

    if (!gaussian_buffer.is_valid() || !sorted_indices.is_valid()) {
        cleanup();
        result.error_message = "Failed to create dense-scene test buffers";
        return result;
    }

    TileRenderer::RenderParams params = make_render_params(gaussian_buffer, sorted_indices, DENSE_SCENE_SPLAT_COUNT,
            TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT, TEST_TILE_SIZE);

    bool counters_ready = false;
    float worst_total_ms = 0.0f;
    for (int frame = 0; frame < 6; frame++) {
        RID output = tile_renderer->render(p_rd, params);
        if (!output.is_valid()) {
            cleanup();
            result.error_message = "Failed to render dense scene workload";
            return result;
        }

        const TileRenderer::DebugCounterSnapshot counters = tile_renderer->get_debug_counters();
        if (counters.success_count > 0) {
            counters_ready = true;
        }

        const float total_ms = tile_renderer->get_tile_assignment_time() + tile_renderer->get_rasterization_time();
        if (!std::isfinite(total_ms) || total_ms < 0.0f) {
            cleanup();
            result.error_message = vformat("Invalid timing metric for dense scene: %.3f ms", total_ms);
            return result;
        }
        if (total_ms > worst_total_ms) {
            worst_total_ms = total_ms;
        }
    }

    const TileRenderer::OverflowStatsSnapshot overflow_stats = tile_renderer->get_overflow_stats();
    if (overflow_stats.raster_reject_gaussian_idx_oob != 0 || overflow_stats.raster_reject_sorted_idx_oob != 0) {
        cleanup();
        result.error_message = vformat("Dense scene hit OOB rejects (gaussian=%d sorted=%d)",
                overflow_stats.raster_reject_gaussian_idx_oob, overflow_stats.raster_reject_sorted_idx_oob);
        return result;
    }
    if (!counters_ready) {
        cleanup();
        result.error_message = "Dense scene did not report any visible splats";
        return result;
    }
    if (worst_total_ms > 5000.0f) {
        cleanup();
        result.error_message = vformat("Dense scene render exceeded sanity budget: %.3f ms", worst_total_ms);
        return result;
    }

    result.stats = tile_renderer->get_last_render_stats();
    cleanup();
    result.passed = true;

    return result;
}

Vector<Gaussian> TileRendererRegressionTest::generate_test_gaussians(uint32_t count, bool valid) {
    Vector<Gaussian> gaussians;
    gaussians.resize(count);

    for (uint32_t i = 0; i < count; i++) {
        Vector3 position(0.0f, 0.0f, -5.0f);
        Vector3 scale(1.0f, 1.0f, 1.0f);
        float opacity = 0.8f;

        if (valid) {
            // Generate valid Gaussians distributed across the viewport
            position = Vector3(
                (float(i % 32) / 32.0f - 0.5f) * 10.0f,
                (float((i / 32) % 32) / 32.0f - 0.5f) * 10.0f,
                -5.0f - float(i / 1024) * 0.1f // Depth variation
            );
            scale = Vector3(0.1f, 0.1f, 0.1f);
            opacity = 0.8f;
        } else {
            // Generate invalid Gaussians for error testing
            if (i % 4 == 0) {
                position = Vector3(NAN, 0, 0); // NaN position
            } else if (i % 4 == 1) {
                position = Vector3(0, 0, 1000000); // Extreme position
            } else if (i % 4 == 2) {
                scale = Vector3(-1, 1, 1); // Invalid scale
            } else {
                opacity = -1.0f; // Invalid opacity
            }
        }

        gaussians.write[i] = _create_test_gaussian(position, scale, opacity);
    }

    return gaussians;
}

Gaussian TileRendererRegressionTest::_create_test_gaussian(const Vector3 &position, const Vector3 &scale, float opacity) {
    Gaussian gaussian = {};  // Zero-initialize all fields

    gaussian.position = position;
    gaussian.scale = scale;
    gaussian.opacity = opacity;

    // Identity rotation (quaternion)
    gaussian.rotation = Quaternion(0, 0, 0, 1);

    // Simple color (red for testing)
    gaussian.sh_dc = Color(1.0f, 0.5f, 0.2f, 1.0f);

    // First-order SH coefficients (zeroed by default initialization above)
    // gaussian.sh_1[0..2] are already zero

    // Initialize other fields
    gaussian.normal = Vector3(0, 0, 1);
    gaussian.area = scale.x * scale.y;
    gaussian.brush_axes = Vector2(1, 1);
    gaussian.stroke_age = 0.0f;
    gaussian.painterly_meta = 0;

    return gaussian;
}

bool TileRendererRegressionTest::_validate_tile_overflow_handling(const TileRenderer::RenderStats &stats) {
    // Check that overflow was detected and handled
    if (stats.tiles_with_overflow == 0) {
        return false; // Should have detected overflow with this many splats
    }

    // Check that max splats per tile doesn't exceed the hard limit by too much
    const float tile_capacity = tile_renderer->get_tile_splat_capacity();
    if (stats.max_splats_in_tile > tile_capacity * 1.1f) {
        return false; // Overflow protection failed
    }

    // Check that error flag is set appropriately
    if (stats.tiles_with_overflow > 0 && !stats.has_rendering_errors) {
        return false; // Should have flagged errors
    }

    return true;
}

void TileRendererRegressionTest::_log_test_result(const String &test_name, const TestResult &result) {
    String status = result.passed ? "PASS" : "FAIL";
    String message = result.passed ? "" : vformat(" - %s", result.error_message);

    print_line(vformat("[%s] %s (%.2f ms)%s", status, test_name, result.execution_time_ms, message));

    if (result.passed && result.stats.total_tiles > 0) {
        print_verbose(vformat("  Stats: %d tiles, %d overflow, %.1f avg splats/tile",
                              result.stats.total_tiles, result.stats.tiles_with_overflow, result.stats.average_splats_per_tile));
    }
}

TileRendererRegressionTest::TestResult TileRendererRegressionTest::test_validation_and_error_detection(RenderingDevice *p_rd) {
    TestResult result;

    tile_renderer->set_debug_binning_counters_enabled(true);

    const uint32_t splat_count = 512;
    Vector<Gaussian> gaussians = generate_test_gaussians(splat_count);
    RID gaussian_buffer = create_test_gaussian_buffer(p_rd, gaussians);
    RID sorted_indices = create_test_sorted_indices(p_rd, splat_count);
    RID invalid_sorted_indices;
    auto cleanup = [&]() {
        if (gaussian_buffer.is_valid()) {
            p_rd->free(gaussian_buffer);
            gaussian_buffer = RID();
        }
        if (sorted_indices.is_valid()) {
            p_rd->free(sorted_indices);
            sorted_indices = RID();
        }
        if (invalid_sorted_indices.is_valid()) {
            p_rd->free(invalid_sorted_indices);
            invalid_sorted_indices = RID();
        }
    };

    if (!gaussian_buffer.is_valid() || !sorted_indices.is_valid()) {
        cleanup();
        result.error_message = "Failed to create validation buffers";
        return result;
    }

    TileRenderer::RenderParams params = make_render_params(gaussian_buffer, sorted_indices, splat_count,
            TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT, TEST_TILE_SIZE);

    RID valid_output = tile_renderer->render(p_rd, params);
    if (!valid_output.is_valid()) {
        cleanup();
        result.error_message = "Control render failed before validation checks";
        return result;
    }

    TileRenderer::RenderParams missing_sorted = params;
    missing_sorted.sorted_indices = RID();
    RID missing_sorted_output = tile_renderer->render(p_rd, missing_sorted);
    if (missing_sorted_output.is_valid()) {
        cleanup();
        result.error_message = "Render should fail with missing sorted index buffer";
        return result;
    }

    TileRenderer::RenderParams missing_gaussian = params;
    missing_gaussian.gaussian_buffer = RID();
    RID missing_gaussian_output = tile_renderer->render(p_rd, missing_gaussian);
    if (missing_gaussian_output.is_valid()) {
        cleanup();
        result.error_message = "Render should fail with missing gaussian buffer";
        return result;
    }

    Vector<uint32_t> bad_indices;
    bad_indices.resize(splat_count);
    for (uint32_t i = 0; i < splat_count; i++) {
        bad_indices.write[i] = (i % 3 == 0) ? (splat_count + i + 17) : i;
    }
    Vector<uint8_t> bad_index_bytes;
    bad_index_bytes.resize(bad_indices.size() * sizeof(uint32_t));
    memcpy(bad_index_bytes.ptrw(), bad_indices.ptr(), bad_index_bytes.size());
    invalid_sorted_indices = p_rd->storage_buffer_create(bad_index_bytes.size(), bad_index_bytes);
    if (!invalid_sorted_indices.is_valid()) {
        cleanup();
        result.error_message = "Failed to create invalid sorted index buffer";
        return result;
    }
    p_rd->set_resource_name(invalid_sorted_indices, "GS_Test_Regression_InvalidSortedIndices");

    TileRenderer::RenderParams bad_index_params = params;
    bad_index_params.sorted_indices = invalid_sorted_indices;

    bool saw_oob_reject = false;
    for (int frame = 0; frame < 10; frame++) {
        RID output = tile_renderer->render(p_rd, bad_index_params);
        if (!output.is_valid()) {
            cleanup();
            result.error_message = "Render failed unexpectedly with invalid sorted indices workload";
            return result;
        }

        const TileRenderer::OverflowStatsSnapshot overflow_stats = tile_renderer->get_overflow_stats();
        if (overflow_stats.raster_reject_gaussian_idx_oob > 0 || overflow_stats.raster_reject_sorted_idx_oob > 0) {
            saw_oob_reject = true;
            break;
        }
    }
    if (!saw_oob_reject) {
        cleanup();
        result.error_message = "Expected OOB rejection counters for invalid sorted indices";
        return result;
    }

    result.stats = tile_renderer->get_last_render_stats();
    cleanup();
    result.passed = true;
    return result;
}

TileRendererRegressionTest::TestResult TileRendererRegressionTest::test_compute_fragment_clamp_parity(RenderingDevice *p_rd) {
    TestResult result;

    tile_renderer->set_debug_binning_counters_enabled(true);

    const uint32_t splat_count = 4096;
    Vector<Gaussian> gaussians;
    gaussians.resize(splat_count);
    for (uint32_t i = 0; i < splat_count; i++) {
        gaussians.write[i] = _create_test_gaussian(Vector3(0.0f, 0.0f, -3.0f), Vector3(2.5f, 2.5f, 2.5f), 0.9f);
    }

    RID gaussian_buffer = create_test_gaussian_buffer(p_rd, gaussians);
    RID sorted_indices = create_test_sorted_indices(p_rd, splat_count);
    auto cleanup = [&]() {
        if (gaussian_buffer.is_valid()) {
            p_rd->free(gaussian_buffer);
            gaussian_buffer = RID();
        }
        if (sorted_indices.is_valid()) {
            p_rd->free(sorted_indices);
            sorted_indices = RID();
        }
    };

    if (!gaussian_buffer.is_valid() || !sorted_indices.is_valid()) {
        cleanup();
        result.error_message = "Failed to create clamp parity buffers";
        return result;
    }

    TileRenderer::RenderParams params = make_render_params(gaussian_buffer, sorted_indices, splat_count,
            TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT, TEST_TILE_SIZE);

    TileRenderer::OverflowStatsSnapshot fragment_overflow;
    TileRenderer::OverflowStatsSnapshot compute_overflow;
    TextureMetrics fragment_metrics;
    TextureMetrics compute_metrics;
    bool fragment_ready = false;
    bool compute_ready = false;
    bool compute_path_observed = false;
    bool fragment_metrics_ready = false;
    bool compute_metrics_ready = false;

    params.compute_raster_policy = GaussianSplatting::ComputeRasterPolicy::ForceOff;
    for (int frame = 0; frame < 12; frame++) {
        RID output = tile_renderer->render(p_rd, params);
        if (!output.is_valid()) {
            cleanup();
            result.error_message = "Fragment reference render failed in clamp parity test";
            return result;
        }
        const TileRenderer::RenderStats stats = tile_renderer->get_last_render_stats();
        if (stats.last_raster_used_compute) {
            cleanup();
            result.error_message = "ForceOff compute policy unexpectedly used compute raster";
            return result;
        }
        fragment_overflow = tile_renderer->get_overflow_stats();
        if (fragment_overflow.raster_sample_count > 0) {
            fragment_ready = true;
        }
    }

    if (!fragment_ready) {
        cleanup();
        result.error_message = "Fragment clamp parity phase did not produce readable overflow stats";
        return result;
    }
    if (fragment_overflow.overflow_splats_clamped == 0) {
        cleanup();
        result.error_message = "Clamp parity workload did not trigger any clamped splats in fragment mode";
        return result;
    }
    {
        RID fragment_output = tile_renderer->render(p_rd, params);
        Vector<uint8_t> fragment_pixels;
        if (fragment_output.is_valid() && read_texture_pixels(p_rd, fragment_output, fragment_pixels)) {
            fragment_metrics = compute_texture_metrics(fragment_pixels);
            fragment_metrics_ready = fragment_metrics.non_zero_pixels > 0;
        }
    }

    params.compute_raster_policy = GaussianSplatting::ComputeRasterPolicy::ForceOn;
    for (int frame = 0; frame < 12; frame++) {
        RID output = tile_renderer->render(p_rd, params);
        if (!output.is_valid()) {
            cleanup();
            result.error_message = "Compute phase render failed in clamp parity test";
            return result;
        }
        const TileRenderer::RenderStats stats = tile_renderer->get_last_render_stats();
        compute_path_observed = compute_path_observed || stats.last_raster_used_compute;
        compute_overflow = tile_renderer->get_overflow_stats();
        if (compute_overflow.raster_sample_count > 0) {
            compute_ready = true;
        }
    }

    if (!compute_ready) {
        cleanup();
        result.error_message = "Compute clamp parity phase did not produce readable overflow stats";
        return result;
    }
    {
        RID compute_output = tile_renderer->render(p_rd, params);
        Vector<uint8_t> compute_pixels;
        if (compute_output.is_valid() && read_texture_pixels(p_rd, compute_output, compute_pixels)) {
            compute_metrics = compute_texture_metrics(compute_pixels);
            compute_metrics_ready = compute_metrics.non_zero_pixels > 0;
        }
    }

    if (compute_path_observed) {
        if (compute_overflow.overflow_splats_clamped != fragment_overflow.overflow_splats_clamped) {
            cleanup();
            result.error_message = vformat("Clamp parity mismatch between fragment (%u) and compute (%u)",
                    fragment_overflow.overflow_splats_clamped, compute_overflow.overflow_splats_clamped);
            return result;
        }
        if (!fragment_metrics_ready || !compute_metrics_ready) {
            cleanup();
            result.error_message = "Failed to collect render metrics for compute/fragment parity comparison";
            return result;
        }
        const float luma_delta = std::abs(fragment_metrics.average_luma - compute_metrics.average_luma);
        const float alpha_delta = std::abs(fragment_metrics.average_alpha - compute_metrics.average_alpha);
        if (luma_delta > 0.03f || alpha_delta > 0.03f) {
            cleanup();
            result.error_message = vformat("Compute/fragment visual parity drift exceeds tolerance (luma=%.4f alpha=%.4f)",
                    luma_delta, alpha_delta);
            return result;
        }
    }

    result.stats = tile_renderer->get_last_render_stats();
    cleanup();
    result.passed = true;
    return result;
}

TileRendererRegressionTest::TestResult TileRendererRegressionTest::test_distance_cull_sort_order_stability(RenderingDevice *p_rd) {
    TestResult result;

    tile_renderer->set_debug_binning_counters_enabled(true);

    const uint32_t grid_x = 48;
    const uint32_t grid_y = 32;
    const uint32_t splat_count = grid_x * grid_y;
    Vector<Gaussian> gaussians;
    gaussians.resize(splat_count);
    for (uint32_t y = 0; y < grid_y; y++) {
        for (uint32_t x = 0; x < grid_x; x++) {
            const uint32_t idx = y * grid_x + x;
            const float fx = (float(x) + 0.5f) / float(grid_x);
            const float fy = (float(y) + 0.5f) / float(grid_y);
            const float wx = (fx - 0.5f) * 8.5f;
            const float wy = (fy - 0.5f) * 5.5f;
            const float wz = -8.0f - 0.002f * float(idx % 31);

            Gaussian gaussian = _create_test_gaussian(Vector3(wx, wy, wz), Vector3(0.09f, 0.09f, 0.09f), 0.92f);
            const float color_a = float((idx * 17u) % 251u) / 250.0f;
            const float color_b = float((idx * 29u) % 241u) / 240.0f;
            const float color_c = float((idx * 43u) % 239u) / 238.0f;
            gaussian.sh_dc = Color(0.15f + 0.85f * color_a, 0.10f + 0.90f * color_b, 0.12f + 0.88f * color_c, 1.0f);
            gaussians.write[idx] = gaussian;
        }
    }

    RID gaussian_buffer = create_test_gaussian_buffer(p_rd, gaussians);
    RID sorted_indices_identity = create_test_sorted_indices(p_rd, splat_count);
    RID sorted_indices_reversed;
    auto cleanup = [&]() {
        if (gaussian_buffer.is_valid()) {
            p_rd->free(gaussian_buffer);
            gaussian_buffer = RID();
        }
        if (sorted_indices_identity.is_valid()) {
            p_rd->free(sorted_indices_identity);
            sorted_indices_identity = RID();
        }
        if (sorted_indices_reversed.is_valid()) {
            p_rd->free(sorted_indices_reversed);
            sorted_indices_reversed = RID();
        }
    };

    if (!gaussian_buffer.is_valid() || !sorted_indices_identity.is_valid()) {
        cleanup();
        result.error_message = "Failed to create distance-cull sort-order stability buffers";
        return result;
    }

    Vector<uint32_t> reversed_indices;
    reversed_indices.resize(splat_count);
    for (uint32_t i = 0; i < splat_count; i++) {
        reversed_indices.write[i] = splat_count - 1u - i;
    }
    Vector<uint8_t> reversed_bytes;
    reversed_bytes.resize(reversed_indices.size() * sizeof(uint32_t));
    memcpy(reversed_bytes.ptrw(), reversed_indices.ptr(), reversed_bytes.size());
    sorted_indices_reversed = p_rd->storage_buffer_create(reversed_bytes.size(), reversed_bytes);
    if (!sorted_indices_reversed.is_valid()) {
        cleanup();
        result.error_message = "Failed to create reversed sorted index buffer";
        return result;
    }
    p_rd->set_resource_name(sorted_indices_reversed, "GS_Test_Regression_SortedIndicesReversed");

    TileRenderer::RenderParams params = make_render_params(gaussian_buffer, sorted_indices_identity, splat_count,
            TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT, TEST_TILE_SIZE);
    params.compute_raster_policy = GaussianSplatting::ComputeRasterPolicy::ForceOff;
    params.distance_cull_enabled = true;
    params.distance_cull_start = 1.0f;
    params.distance_cull_max_rate = 0.8f;
    params.opacity_aware_culling = false;
    params.tiny_splat_screen_radius = 0.0f;
    params.lod_blend_enabled = false;
    params.enable_direct_lighting = false;

    RID identity_output;
    RID reversed_output;
    Vector<uint8_t> identity_pixels;
    Vector<uint8_t> reversed_pixels;
    bool saw_identity_cull = false;
    bool saw_reversed_cull = false;
    for (int frame = 0; frame < 6; frame++) {
        params.sorted_indices = sorted_indices_identity;
        identity_output = tile_renderer->render(p_rd, params);
        if (!identity_output.is_valid()) {
            cleanup();
            result.error_message = "Identity-order render failed in distance-cull stability test";
            return result;
        }
        const TileRenderer::DebugCounterSnapshot counters = tile_renderer->get_debug_counters();
        saw_identity_cull = saw_identity_cull || counters.distance_cull_reject > 0;
    }
    if (!read_texture_pixels(p_rd, identity_output, identity_pixels)) {
        cleanup();
        result.error_message = "Failed to read identity-order output in distance-cull stability test";
        return result;
    }

    for (int frame = 0; frame < 6; frame++) {
        params.sorted_indices = sorted_indices_reversed;
        reversed_output = tile_renderer->render(p_rd, params);
        if (!reversed_output.is_valid()) {
            cleanup();
            result.error_message = "Reversed-order render failed in distance-cull stability test";
            return result;
        }
        const TileRenderer::DebugCounterSnapshot counters = tile_renderer->get_debug_counters();
        saw_reversed_cull = saw_reversed_cull || counters.distance_cull_reject > 0;
    }
    if (!read_texture_pixels(p_rd, reversed_output, reversed_pixels)) {
        cleanup();
        result.error_message = "Failed to read reversed-order output in distance-cull stability test";
        return result;
    }

    if (!saw_identity_cull || !saw_reversed_cull) {
        cleanup();
        result.error_message = "Distance-cull stability workload did not trigger distance_cull_reject counters";
        return result;
    }
    if (identity_pixels.size() != reversed_pixels.size() || identity_pixels.is_empty()) {
        cleanup();
        result.error_message = "Distance-cull stability output size mismatch";
        return result;
    }

    const TextureMetrics identity_metrics = compute_texture_metrics(identity_pixels);
    const TextureMetrics reversed_metrics = compute_texture_metrics(reversed_pixels);
    if (identity_metrics.non_zero_pixels == 0 || reversed_metrics.non_zero_pixels == 0) {
        cleanup();
        result.error_message = "Distance-cull stability outputs are unexpectedly empty";
        return result;
    }

    double normalized_error = 0.0;
    const uint8_t *identity_read = identity_pixels.ptr();
    const uint8_t *reversed_read = reversed_pixels.ptr();
    for (int i = 0; i < identity_pixels.size(); i++) {
        int diff = int(identity_read[i]) - int(reversed_read[i]);
        if (diff < 0) {
            diff = -diff;
        }
        normalized_error += double(diff) / 255.0;
    }
    normalized_error /= double(identity_pixels.size());

    const float luma_delta = std::abs(identity_metrics.average_luma - reversed_metrics.average_luma);
    const float alpha_delta = std::abs(identity_metrics.average_alpha - reversed_metrics.average_alpha);
    if (normalized_error > 0.015 || luma_delta > 0.015f || alpha_delta > 0.015f) {
        cleanup();
        result.error_message = vformat(
                "Distance-cull output drift under sorted-order churn exceeds tolerance (error=%.4f luma=%.4f alpha=%.4f)",
                normalized_error, luma_delta, alpha_delta);
        return result;
    }

    result.stats = tile_renderer->get_last_render_stats();
    cleanup();
    result.passed = true;
    return result;
}

TileRendererRegressionTest::TestResult TileRendererRegressionTest::test_compute_format_fallback(RenderingDevice *p_rd) {
    TestResult result;

    const uint32_t splat_count = 2048;
    Vector<Gaussian> gaussians;
    gaussians.resize(splat_count);
    for (uint32_t i = 0; i < splat_count; i++) {
        const float x = (float(i % 64) / 63.0f - 0.5f) * 0.6f;
        const float y = (float((i / 64) % 32) / 31.0f - 0.5f) * 0.6f;
        gaussians.write[i] = _create_test_gaussian(Vector3(x, y, -3.0f), Vector3(0.6f, 0.6f, 0.6f), 0.85f);
    }

    RID gaussian_buffer = create_test_gaussian_buffer(p_rd, gaussians);
    RID sorted_indices = create_test_sorted_indices(p_rd, splat_count);
    auto cleanup = [&]() {
        tile_renderer->set_output_format(RD::DATA_FORMAT_R8G8B8A8_UNORM);
        if (gaussian_buffer.is_valid()) {
            p_rd->free(gaussian_buffer);
            gaussian_buffer = RID();
        }
        if (sorted_indices.is_valid()) {
            p_rd->free(sorted_indices);
            sorted_indices = RID();
        }
    };

    if (!gaussian_buffer.is_valid() || !sorted_indices.is_valid()) {
        cleanup();
        result.error_message = "Failed to create compute format fallback buffers";
        return result;
    }

    TileRenderer::RenderParams params = make_render_params(gaussian_buffer, sorted_indices, splat_count,
            TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT, TEST_TILE_SIZE);
    params.compute_raster_policy = GaussianSplatting::ComputeRasterPolicy::ForceOn;

    tile_renderer->set_output_format(RD::DATA_FORMAT_R8G8B8A8_UNORM);
    bool baseline_compute_supported = false;
    for (int frame = 0; frame < 4; frame++) {
        RID output = tile_renderer->render(p_rd, params);
        if (!output.is_valid()) {
            cleanup();
            result.error_message = "Baseline render failed in compute format fallback test";
            return result;
        }
        baseline_compute_supported = baseline_compute_supported || tile_renderer->get_last_render_stats().last_raster_used_compute;
    }

    tile_renderer->set_output_format(RD::DATA_FORMAT_R16G16B16A16_SFLOAT);
    if (tile_renderer->get_output_format() != RD::DATA_FORMAT_R16G16B16A16_SFLOAT) {
        cleanup();
        result.stats = tile_renderer->get_last_render_stats();
        result.passed = true;
        return result;
    }

    bool saw_fragment_fallback = false;
    bool saw_compute = false;
    bool saw_valid_output = false;
    for (int frame = 0; frame < 8; frame++) {
        RID output = tile_renderer->render(p_rd, params);
        if (!output.is_valid()) {
            cleanup();
            result.error_message = "Render failed in compute format fallback test";
            return result;
        }
        saw_valid_output = true;
        const TileRenderer::RenderStats stats = tile_renderer->get_last_render_stats();
        saw_compute = saw_compute || stats.last_raster_used_compute;
        saw_fragment_fallback = saw_fragment_fallback || !stats.last_raster_used_compute;
    }

    if (!saw_valid_output) {
        cleanup();
        result.error_message = "Compute format fallback test did not produce output";
        return result;
    }
    if (baseline_compute_supported && (saw_compute || !saw_fragment_fallback)) {
        cleanup();
        result.error_message = "Expected non-RGBA8 output format to force compute->fragment fallback";
        return result;
    }

    result.stats = tile_renderer->get_last_render_stats();
    cleanup();
    result.passed = true;
    return result;
}

TileRendererRegressionTest::TestResult TileRendererRegressionTest::test_alpha_compositing_accuracy(RenderingDevice *p_rd) {
    TestResult result;

    Vector<Gaussian> low_opacity_gaussians;
    Vector<Gaussian> high_opacity_gaussians;
    low_opacity_gaussians.resize(4);
    high_opacity_gaussians.resize(4);

    const Vector3 positions[4] = {
        Vector3(-0.15f, 0.0f, -3.0f),
        Vector3(0.15f, 0.0f, -3.0f),
        Vector3(0.0f, -0.15f, -3.0f),
        Vector3(0.0f, 0.15f, -3.0f),
    };
    for (int i = 0; i < 4; i++) {
        low_opacity_gaussians.write[i] = _create_test_gaussian(positions[i], Vector3(0.45f, 0.45f, 0.45f), 0.2f);
        high_opacity_gaussians.write[i] = _create_test_gaussian(positions[i], Vector3(0.45f, 0.45f, 0.45f), 0.9f);
    }

    RID low_gaussian_buffer = create_test_gaussian_buffer(p_rd, low_opacity_gaussians);
    RID high_gaussian_buffer = create_test_gaussian_buffer(p_rd, high_opacity_gaussians);
    RID sorted_indices = create_test_sorted_indices(p_rd, 4);
    auto cleanup = [&]() {
        if (low_gaussian_buffer.is_valid()) {
            p_rd->free(low_gaussian_buffer);
            low_gaussian_buffer = RID();
        }
        if (high_gaussian_buffer.is_valid()) {
            p_rd->free(high_gaussian_buffer);
            high_gaussian_buffer = RID();
        }
        if (sorted_indices.is_valid()) {
            p_rd->free(sorted_indices);
            sorted_indices = RID();
        }
    };

    if (!low_gaussian_buffer.is_valid() || !high_gaussian_buffer.is_valid() || !sorted_indices.is_valid()) {
        cleanup();
        result.error_message = "Failed to create alpha compositing test buffers";
        return result;
    }

    TileRenderer::RenderParams low_params = make_render_params(low_gaussian_buffer, sorted_indices, 4,
            TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT, TEST_TILE_SIZE);
    TileRenderer::RenderParams high_params = make_render_params(high_gaussian_buffer, sorted_indices, 4,
            TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT, TEST_TILE_SIZE);

    RID low_output = tile_renderer->render(p_rd, low_params);
    low_output = tile_renderer->render(p_rd, low_params); // Use second frame after pipeline warmup.
    RID high_output = tile_renderer->render(p_rd, high_params);
    high_output = tile_renderer->render(p_rd, high_params);

    if (!low_output.is_valid() || !high_output.is_valid()) {
        cleanup();
        result.error_message = "Render failed during alpha compositing comparison";
        return result;
    }

    Vector<uint8_t> low_pixels;
    Vector<uint8_t> high_pixels;
    if (!read_texture_pixels(p_rd, low_output, low_pixels) || !read_texture_pixels(p_rd, high_output, high_pixels)) {
        cleanup();
        result.error_message = "Failed to read back output textures for alpha comparison";
        return result;
    }

    if (low_pixels.size() != high_pixels.size()) {
        cleanup();
        result.error_message = "Alpha comparison texture size mismatch";
        return result;
    }

    const TextureMetrics low_metrics = compute_texture_metrics(low_pixels);
    const TextureMetrics high_metrics = compute_texture_metrics(high_pixels);
    if (low_metrics.non_zero_pixels == 0 || high_metrics.non_zero_pixels == 0) {
        cleanup();
        result.error_message = "Expected non-zero rendered pixels for alpha compositing validation";
        return result;
    }

    const int center_x = TEST_VIEWPORT_WIDTH / 2;
    const int center_y = TEST_VIEWPORT_HEIGHT / 2;
    const int center_idx = (center_y * TEST_VIEWPORT_WIDTH + center_x) * 4;
    const int low_center_rgb = int(low_pixels[center_idx + 0]) + int(low_pixels[center_idx + 1]) + int(low_pixels[center_idx + 2]);
    const int high_center_rgb = int(high_pixels[center_idx + 0]) + int(high_pixels[center_idx + 1]) + int(high_pixels[center_idx + 2]);

    if (high_center_rgb <= low_center_rgb) {
        cleanup();
        result.error_message = vformat("Expected higher opacity to increase center intensity (low=%d high=%d)",
                low_center_rgb, high_center_rgb);
        return result;
    }
    if (high_metrics.average_luma <= low_metrics.average_luma + 0.001f) {
        cleanup();
        result.error_message = vformat("Expected higher opacity luma (low=%.4f high=%.4f)",
                low_metrics.average_luma, high_metrics.average_luma);
        return result;
    }

    result.stats = tile_renderer->get_last_render_stats();
    cleanup();
    result.passed = true;
    return result;
}

TileRendererRegressionTest::TestResult TileRendererRegressionTest::test_performance_regression(RenderingDevice *p_rd) {
    TestResult result;

    const uint32_t splat_count = 8192;
    Vector<Gaussian> gaussians = generate_test_gaussians(splat_count);
    RID gaussian_buffer = create_test_gaussian_buffer(p_rd, gaussians);
    RID sorted_indices = create_test_sorted_indices(p_rd, splat_count);
    auto cleanup = [&]() {
        if (gaussian_buffer.is_valid()) {
            p_rd->free(gaussian_buffer);
            gaussian_buffer = RID();
        }
        if (sorted_indices.is_valid()) {
            p_rd->free(sorted_indices);
            sorted_indices = RID();
        }
    };

    if (!gaussian_buffer.is_valid() || !sorted_indices.is_valid()) {
        cleanup();
        result.error_message = "Failed to create performance regression buffers";
        return result;
    }

    TileRenderer::RenderParams params = make_render_params(gaussian_buffer, sorted_indices, splat_count,
            TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT, TEST_TILE_SIZE);

    float worst_ms = 0.0f;
    bool saw_non_zero_timing = false;
    for (int frame = 0; frame < 6; frame++) {
        RID output = tile_renderer->render(p_rd, params);
        if (!output.is_valid()) {
            cleanup();
            result.error_message = "Performance regression workload render failed";
            return result;
        }

        const float total_ms = tile_renderer->get_tile_assignment_time() + tile_renderer->get_rasterization_time();
        if (!std::isfinite(total_ms) || total_ms < 0.0f) {
            cleanup();
            result.error_message = vformat("Invalid performance timing value: %.4f ms", total_ms);
            return result;
        }
        saw_non_zero_timing = saw_non_zero_timing || (total_ms > 0.0f);
        if (total_ms > worst_ms) {
            worst_ms = total_ms;
        }
    }

    if (!saw_non_zero_timing) {
        cleanup();
        result.error_message = "Performance timing metrics stayed at zero for all frames";
        return result;
    }
    if (worst_ms > 5000.0f) {
        cleanup();
        result.error_message = vformat("Performance sanity budget exceeded: %.3f ms", worst_ms);
        return result;
    }

    result.stats = tile_renderer->get_last_render_stats();
    cleanup();
    result.passed = true;
    return result;
}

TileRendererRegressionTest::TestResult TileRendererRegressionTest::test_renderer_lifecycle_leak_detection(RenderingDevice *p_rd) {
    TestResult result;

    static constexpr int LIFECYCLE_ITERATIONS = 3;
    static constexpr uint32_t TEST_SPLAT_COUNT = 2048;
    static constexpr uint64_t ALLOCATION_SLACK = 32;
    static constexpr uint64_t MEMORY_SLACK_BYTES = 16ull * 1024ull * 1024ull;

    uint64_t cleanup_baseline_allocations = 0;
    uint64_t cleanup_baseline_memory = 0;
    bool cleanup_baseline_set = false;

    for (int iteration = 0; iteration < LIFECYCLE_ITERATIONS; iteration++) {
        Vector<Gaussian> gaussians = generate_test_gaussians(TEST_SPLAT_COUNT);
        RID gaussian_buffer = create_test_gaussian_buffer(p_rd, gaussians);
        RID sorted_indices = create_test_sorted_indices(p_rd, TEST_SPLAT_COUNT);
        auto free_cycle_buffers = [&]() {
            if (gaussian_buffer.is_valid()) {
                p_rd->free(gaussian_buffer);
                gaussian_buffer = RID();
            }
            if (sorted_indices.is_valid()) {
                p_rd->free(sorted_indices);
                sorted_indices = RID();
            }
        };

        if (!gaussian_buffer.is_valid() || !sorted_indices.is_valid()) {
            free_cycle_buffers();
            result.error_message = "Failed to create lifecycle leak detection buffers";
            return result;
        }

        TileRenderer::RenderParams params = make_render_params(gaussian_buffer, sorted_indices, TEST_SPLAT_COUNT,
                TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT, TEST_TILE_SIZE);
        for (int frame = 0; frame < 3; frame++) {
            RID output = tile_renderer->render(p_rd, params);
            if (!output.is_valid()) {
                free_cycle_buffers();
                result.error_message = vformat("Renderer lifecycle iteration %d failed to render", iteration);
                return result;
            }
            result.stats = tile_renderer->get_last_render_stats();
        }

        free_cycle_buffers();
        tile_renderer->cleanup();

        // Drain queued GPU work so allocation counters reflect post-cleanup state.
        p_rd->submit();
        p_rd->sync();

        const uint64_t allocations_after_cleanup = p_rd->get_device_allocation_count();
        const uint64_t memory_after_cleanup = p_rd->get_device_total_memory();
        if (!cleanup_baseline_set) {
            cleanup_baseline_set = true;
            cleanup_baseline_allocations = allocations_after_cleanup;
            cleanup_baseline_memory = memory_after_cleanup;
        } else {
            if (allocations_after_cleanup > cleanup_baseline_allocations + ALLOCATION_SLACK) {
                result.error_message = vformat(
                        "Allocation count grew across renderer lifecycle cleanup (baseline=%s current=%s slack=%s)",
                        String::num_uint64(cleanup_baseline_allocations),
                        String::num_uint64(allocations_after_cleanup),
                        String::num_uint64(ALLOCATION_SLACK));
                return result;
            }
            if (memory_after_cleanup > cleanup_baseline_memory + MEMORY_SLACK_BYTES) {
                result.error_message = vformat(
                        "Device memory grew across renderer lifecycle cleanup (baseline=%s current=%s slack=%s bytes)",
                        String::num_uint64(cleanup_baseline_memory),
                        String::num_uint64(memory_after_cleanup),
                        String::num_uint64(MEMORY_SLACK_BYTES));
                return result;
            }
        }

        if (iteration + 1 < LIFECYCLE_ITERATIONS) {
            Error err = tile_renderer->initialize(p_rd, Vector2i(TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT), TEST_TILE_SIZE);
            if (err != OK) {
                result.error_message = vformat("Failed to reinitialize tile renderer in lifecycle iteration %d", iteration);
                return result;
            }
        }
    }

    // Re-initialize the shared renderer after the final cleanup so subsequent
    // tests find it in a usable state.
    {
        Error err = tile_renderer->initialize(p_rd, Vector2i(TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT), TEST_TILE_SIZE);
        if (err != OK) {
            result.error_message = "Failed to reinitialize tile renderer after lifecycle leak test";
            return result;
        }
    }

    result.passed = true;
    return result;
}

TileRendererRegressionTest::TestResult TileRendererRegressionTest::test_zero_work_frame_resets_raster_timing(RenderingDevice *p_rd) {
    TestResult result;

    static constexpr uint32_t TEST_SPLAT_COUNT = 2048;

    Vector<Gaussian> gaussians = generate_test_gaussians(TEST_SPLAT_COUNT);
    RID gaussian_buffer = create_test_gaussian_buffer(p_rd, gaussians);
    RID sorted_indices = create_test_sorted_indices(p_rd, TEST_SPLAT_COUNT);
    auto cleanup = [&]() {
        if (gaussian_buffer.is_valid()) {
            p_rd->free(gaussian_buffer);
            gaussian_buffer = RID();
        }
        if (sorted_indices.is_valid()) {
            p_rd->free(sorted_indices);
            sorted_indices = RID();
        }
    };

    if (!gaussian_buffer.is_valid() || !sorted_indices.is_valid()) {
        cleanup();
        result.error_message = "Failed to create buffers for zero-work raster timing test";
        return result;
    }

    TileRenderer::RenderParams active_params = make_render_params(gaussian_buffer, sorted_indices, TEST_SPLAT_COUNT,
            TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT, TEST_TILE_SIZE);
    RID active_output = tile_renderer->render(p_rd, active_params);
    if (!active_output.is_valid()) {
        cleanup();
        result.error_message = "Failed to render active frame for zero-work timing test";
        return result;
    }

    TileRenderer::RenderParams idle_params = active_params;
    idle_params.splat_count = 0;
    idle_params.total_gaussians = 0;
    RID idle_output = tile_renderer->render(p_rd, idle_params);
    if (!idle_output.is_valid()) {
        cleanup();
        result.error_message = "Failed to render zero-work frame for timing reset test";
        return result;
    }

    const float idle_raster_ms = tile_renderer->get_rasterization_time();
    if (idle_raster_ms != 0.0f) {
        cleanup();
        result.error_message = vformat("Expected rasterization_ms to reset to 0 on zero-work frame (got %.6f)", idle_raster_ms);
        return result;
    }

    cleanup();
    result.passed = true;
    return result;
}

RID TileRendererRegressionTest::create_test_gaussian_buffer(RenderingDevice *p_rd, const Vector<Gaussian> &gaussians) {
    if (gaussians.size() == 0) {
        return RID();
    }

    // Pack into the GPU layout rather than memcpy'ing the CPU struct.
    //
    // This used to upload `Vector<Gaussian>` verbatim, which only ever worked
    // because `sizeof(Gaussian)` and `sizeof(PackedGaussian)` both happened to
    // be 144 -- and even then only the SIZE matched. The two layouts differ in
    // content regardless: the CPU struct carries `Vector3 sh_1[3]` (36 bytes)
    // where the GPU layout carries `sh_encoded[12]` (48), so the shader was
    // already reading SH from the wrong offsets. Shrinking PackedGaussian to
    // 128 turned that latent content mismatch into a stride mismatch too.
    //
    // Packing through the real `pack_gaussian()` fixes both: the buffer now
    // holds exactly what the shader's `Gaussian[]` declares, at its stride,
    // and it cannot silently desynchronise again the next time either struct
    // changes size.
    Vector<PackedGaussian> packed;
    packed.resize(gaussians.size());
    SHCompressionMetrics metrics;
    for (int i = 0; i < gaussians.size(); i++) {
        pack_gaussian(gaussians[i], packed.write[i], metrics);
    }

    Vector<uint8_t> buffer_data;
    buffer_data.resize(packed.size() * sizeof(PackedGaussian));
    memcpy(buffer_data.ptrw(), packed.ptr(), buffer_data.size());

    RID buffer = p_rd->storage_buffer_create(buffer_data.size(), buffer_data);
    p_rd->set_resource_name(buffer, "GS_Test_Regression_GaussianBuffer");
    return buffer;
}

RID TileRendererRegressionTest::create_test_sorted_indices(RenderingDevice *p_rd, uint32_t count) {
    Vector<uint32_t> indices;
    indices.resize(count);
    for (uint32_t i = 0; i < count; i++) {
        indices.write[i] = i;
    }

    Vector<uint8_t> buffer_data;
    buffer_data.resize(indices.size() * sizeof(uint32_t));
    memcpy(buffer_data.ptrw(), indices.ptr(), buffer_data.size());

    RID buffer = p_rd->storage_buffer_create(buffer_data.size(), buffer_data);
    p_rd->set_resource_name(buffer, "GS_Test_Regression_SortedIndices");
    return buffer;
}

bool TileRendererRegressionTest::compare_render_output(RID texture1, RID texture2, float tolerance) {
    if (!texture1.is_valid() || !texture2.is_valid()) {
        return false;
    }

    RenderingDevice *rd = tile_renderer->get_output_texture_owner();
    if (!rd) {
        return false;
    }

    Vector<uint8_t> pixels_a;
    Vector<uint8_t> pixels_b;
    if (!read_texture_pixels(rd, texture1, pixels_a) || !read_texture_pixels(rd, texture2, pixels_b)) {
        return false;
    }
    if (pixels_a.size() != pixels_b.size()) {
        return false;
    }

    const uint8_t *a = pixels_a.ptr();
    const uint8_t *b = pixels_b.ptr();
    double normalized_error = 0.0;
    for (int i = 0; i < pixels_a.size(); i++) {
        const int diff = int(a[i]) - int(b[i]);
        const int abs_diff = (diff >= 0) ? diff : -diff;
        normalized_error += double(abs_diff) / 255.0;
    }
    normalized_error /= double(pixels_a.size());
    return normalized_error <= double(tolerance);
}

bool TileRendererRegressionTest::generate_reference_captures(RenderingDevice *p_rd) {
    // Stub implementation
    return true;
}

TileRendererRegressionTest::TestResult TileRendererRegressionTest::test_hlod_content_capture(
        RenderingDevice *p_rd, bool p_capture, bool p_compute) {
    // Restore the caller's opt-in/output/stop state, including absent variables.
    struct EnvironmentScope {
        const char *names[3] = { "GS_RECORD_LOSS_CAPTURE", "GS_RECORD_LOSS_OUTPUT", "GS_RECORD_LOSS_STOP" };
        String values[3];
        bool present[3];
        EnvironmentScope() {
            for (int i = 0; i < 3; ++i) {
                present[i] = OS::get_singleton()->has_environment(names[i]);
                values[i] = OS::get_singleton()->get_environment(names[i]);
            }
        }
        ~EnvironmentScope() {
            for (int i = 0; i < 3; ++i) {
                if (present[i]) {
                    OS::get_singleton()->set_environment(names[i], values[i]);
                } else {
                    OS::get_singleton()->unset_environment(names[i]);
                }
            }
        }
    } environment_scope;
    OS::get_singleton()->set_environment("GS_RECORD_LOSS_CAPTURE", p_capture ? "1" : "0");
    OS::get_singleton()->set_environment("GS_RECORD_LOSS_STOP", "0");
    const String output = OS::get_singleton()->get_temp_path().path_join(
            "godotgs_hlod_content_capture_" + itos(OS::get_singleton()->get_process_id()) + "_" +
            itos(OS::get_singleton()->get_ticks_usec()));
    // The capture directory lives in the OS temp dir (hard-coded /tmp on Linux); remove it
    // on every exit path once the renderer that writes it is gone.
    struct CaptureDirectoryScope {
        String path;
        ~CaptureDirectoryScope() {
            Ref<DirAccess> directory = DirAccess::open(path);
            if (directory.is_valid()) {
                directory->erase_contents_recursive();
                directory.unref();
                DirAccess::remove_absolute(path);
            }
        }
    } capture_directory_scope{ output };
    OS::get_singleton()->set_environment("GS_RECORD_LOSS_OUTPUT", output);

    TestResult result;
    RID gaussian_buffer;
    RID indices;
    RID chunks;
    RID draw_list;
    RID sidecar;
    RID page_owner;
    InstancePipelineTestInputs instances;
    result.passed = [&]() -> bool {
        if (tile_renderer->initialize(p_rd, Vector2i(16, 16), 16) != OK) {
            result.error_message = "HLOD capture renderer initialization failed";
            return false;
        }
        Gaussian gaussian = {};
        gaussian.position = Vector3(0, 0, -5);
        gaussian.scale = Vector3(0.5, 0.5, 0.5);
        gaussian.rotation = Quaternion();
        gaussian.opacity = 0.5f;
        gaussian.sh_dc = Color(1, 0.5, 0.2, 1);
        gaussian.normal = Vector3(0, 0, 1);
        gaussian.brush_axes = Vector2(1, 1);
        PackedGaussian packed;
        SHCompressionMetrics metrics;
        pack_gaussian(gaussian, packed, metrics, nullptr, 0, 0, 0);
        auto upload = [&](const auto &p_data) {
            Vector<uint8_t> bytes;
            bytes.resize(sizeof(p_data));
            memcpy(bytes.ptrw(), &p_data, sizeof(p_data));
            return p_rd->storage_buffer_create(bytes.size(), bytes);
        };
        gaussian_buffer = upload(packed);
        indices = create_test_sorted_indices(p_rd, 1);
        instances = create_instance_pipeline_test_inputs(p_rd, 1);
        ChunkMetaGPU chunk = {};
        chunk.splat_count = 1;
        chunks = upload(chunk);
        const DrawnNodeGPU entry = { 0u, 0u, 1.0f, 0u, { 0.0f, 0.0f, 0.0f, 0.0f } };
        draw_list = upload(entry);
        sidecar = upload(uint32_t(0));
        page_owner = upload(UINT32_MAX);
        if (!gaussian_buffer.is_valid() || !indices.is_valid() || !instances.is_valid() ||
                !chunks.is_valid() || !draw_list.is_valid() || !sidecar.is_valid() || !page_owner.is_valid()) {
            result.error_message = "HLOD capture fixture allocation failed";
            return false;
        }
        // Match the packed SH0 input, with no optional SH payload or asset conversion.
        const SplatRefGPU splat_ref = { 0u, gs_splat_ref::gs_pack_splat_ref_atlas_index(0u, 0u) };
        if (p_rd->buffer_update(instances.splat_ref_buffer, 0, sizeof(splat_ref), &splat_ref) != OK) {
            result.error_message = "HLOD capture reference upload failed";
            return false;
        }
        auto params = make_render_params(gaussian_buffer, indices, 1, 16, 16, 16);
        bind_instance_pipeline_inputs(params, instances, 1);
        params.hlod_relative = true;
        params.hlod_draw_entry_buffer = sidecar;
        params.hlod_page_owner_buffer = page_owner;
        params.hlod_draw_list_buffer = draw_list;
        params.chunk_meta_buffer = chunks;
        params.hlod_source_generation = 1;
        params.hlod_content_generation = 1;
        params.debug_show_performance_hud = false;
        params.enable_direct_lighting = false;
        params.distance_cull_enabled = false;
        params.tiny_splat_screen_radius = 0.1f;
        params.request_sh_amortization = false;
        params.wind_enabled = false;
        params.compute_raster_policy = p_compute ? GaussianSplatting::ComputeRasterPolicy::ForceOn
                                                : GaussianSplatting::ComputeRasterPolicy::ForceOff;
        auto &capture = tile_renderer->_test_debug_stats();
        capture.membership_all_control = p_capture ? 3u : 0u; // Existing real no-drop full-packet control.
        // HLOD admission requires output/overlap resources warmed by the canonical
        // route. Suppress capture admission for this setup frame, without changing
        // descriptor recording or validation; neither HLOD observation may be faked
        // by counting this canonical frame.
        capture.membership_finished = true;
        auto warmup = params;
        warmup.hlod_relative = false;
        warmup.hlod_draw_entry_buffer = RID();
        warmup.hlod_draw_list_buffer = RID();
        warmup.chunk_meta_buffer = RID();
        warmup.hlod_source_generation = 0;
        warmup.hlod_content_generation = 0;
        warmup.frame_serial = ++params.frame_serial;
        if (!tile_renderer->render(p_rd, warmup).is_valid()) {
            result.error_message = "Canonical warm-up did not publish a rendered frame";
            return false;
        }
        if (p_rd->buffer_get_data(gaussian_buffer, 0, sizeof(packed)).size() != sizeof(packed)) {
            result.error_message = "Canonical warm-up readback failed";
            return false;
        }
        if (!tile_renderer->prepare_hlod_scratch(params, 64u * 1024u)) {
            uint64_t sorter_bytes = 0;
            const auto &sorter = tile_renderer->_test_global_sort_resources().sorter;
            const bool sorter_bytes_known = sorter.is_valid() && sorter->get_allocated_buffer_bytes(sorter_bytes);
            result.error_message = vformat("Bounded HLOD scratch admission failed; sorter_bytes_known=%s", sorter_bytes_known);
            return false;
        }
        if (capture.membership_captures != 0 || capture.membership_pending || capture.membership_armed) {
            result.error_message = "Canonical warm-up incorrectly admitted a diagnostic capture";
            return false;
        }
        capture.membership_finished = false;
        auto observe = [&]() -> bool {
            const uint64_t started = OS::get_singleton()->get_ticks_usec();
            do {
                ++params.frame_serial;
                const auto before = tile_renderer->_test_raster_metrics();
                if (!tile_renderer->render(p_rd, params).is_valid()) {
                    result.error_message = "HLOD observation did not publish a rendered frame";
                    return false;
                }
                const auto &after = tile_renderer->_test_raster_metrics();
                if (after.last_raster_used_compute != p_compute ||
                        after.compute_raster_frames != before.compute_raster_frames + (p_compute ? 1u : 0u) ||
                        after.fragment_raster_frames != before.fragment_raster_frames + (p_compute ? 0u : 1u)) {
                    result.error_message = "Requested HLOD raster route did not actually execute";
                    return false;
                }
                // Local test device only: submit/flush the existing work and async
                // callbacks, as in the RecordLoss controls. No production sync is added.
                if (p_rd->buffer_get_data(gaussian_buffer, 0, sizeof(packed)).size() != sizeof(packed) ||
                        OS::get_singleton()->get_ticks_usec() - started > 5000000u) {
                    result.error_message = "HLOD capture flush failed or exceeded five seconds";
                    return false;
                }
            } while (p_capture && !capture.membership_finished);
            if (p_capture && (!capture.membership_control_observed || !capture.membership_error.is_empty() ||
                    capture.membership_pending || capture.membership_followup_ready || capture.membership_armed ||
                    capture.membership_budget_reserved != 0 || capture.membership_invalid_observations != 0)) {
                result.error_message = "HLOD full capture incomplete or invalid: " + capture.membership_error;
                return false;
            }
            return true;
        };
        if (!observe()) {
            return false;
        }
        const auto before = tile_renderer->_test_descriptor_cache_snapshot();
        const RID before_raster = p_compute ? before.compute_params : before.fragment_params;
        if (!before.binning_params.is_valid() || !before_raster.is_valid() ||
                !before.depth_fallback.is_valid() || !before.depth_sampler.is_valid() ||
                (p_capture && (capture.membership_header_observations != 1 || capture.membership_full_observations != 1))) {
            result.error_message = "First HLOD observation did not populate live caches and a complete capture";
            return false;
        }
        if (p_capture) {
            // Re-arm only after the full asynchronous packet finished and released its
            // reservation. Keep all cached sets, creation records, nonces and counters;
            // resetting any of them here would hide the production update-path defect.
            capture.membership_finished = false;
            capture.membership_control_observed = false;
        }
        ++params.hlod_content_generation; // All input RIDs and source generation stay unchanged.
        if (!observe()) {
            return false;
        }
        const auto after = tile_renderer->_test_descriptor_cache_snapshot();
        const RID after_raster = p_compute ? after.compute_params : after.fragment_params;
        if (after.generation != before.generation + 1 || after.depth_fallback != before.depth_fallback ||
                after.depth_sampler != before.depth_sampler || !p_rd->texture_is_valid(after.depth_fallback)) {
            result.error_message = "HLOD content update changed depth resources or advanced the wrong generation";
            return false;
        }
        if (p_capture ? (capture.membership_captures != 2 || capture.membership_header_observations != 2 ||
                               capture.membership_full_observations != 2)
                      : (after.binning_params != before.binning_params || after_raster != before_raster ||
                               capture.membership_captures != 0)) {
            result.error_message = "Expected two completed captures, or unchanged diagnostics-off parameter caches";
            return false;
        }
        return true;
    }();
    // Descriptor owners must release bindings before their fixture inputs are freed.
    tile_renderer->cleanup();
    instances.free(p_rd);
    const RID fixture_rids[] = { gaussian_buffer, indices, chunks, draw_list, sidecar, page_owner };
    for (RID rid : fixture_rids) {
        if (rid.is_valid()) {
            p_rd->free(rid);
        }
    }
    if (p_capture) {
        print_line("[HLOD-CONTENT-CAPTURE] Native packet artifacts: " + output);
    }
    return result;
}

TileRendererRegressionTest::TestResult TileRendererRegressionTest::test_overlap_bootstrap_same_frame_grow(RenderingDevice *p_rd) {
    // BV-10 E3: the bootstrap allocates a small seed, so a close-up above the seed must grow inside
    // its first frame. 4000 large splats near the camera cover hundreds of tiles each, well above
    // the 100000-record adaptive floor that the seed starts from; without the synchronous sample the
    // first frame runs at the seed and drops records. The scene is built so a seed that happened to
    // fit fails the test instead of passing it.
    TestResult result;
    const uint32_t splat_count = 4000u;
    constexpr int FRAMES = 8;

    Error err = tile_renderer->initialize(p_rd, Vector2i(TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT), TEST_TILE_SIZE);
    if (err != OK) {
        result.error_message = "Failed to initialize tile renderer for the overlap bootstrap test";
        return result;
    }
    tile_renderer->set_debug_binning_counters_enabled(true);

    Vector<Gaussian> gaussians = generate_test_gaussians(splat_count);
    for (Gaussian &gaussian : gaussians) {
        gaussian.scale = Vector3(2, 2, 2);
    }
    RID gaussian_buffer = create_test_gaussian_buffer(p_rd, gaussians);
    RID sorted_indices = create_test_sorted_indices(p_rd, splat_count);
    InstancePipelineTestInputs instance_inputs = create_instance_pipeline_test_inputs(p_rd, splat_count);
    auto free_scene = [&]() {
        tile_renderer->cleanup();
        if (gaussian_buffer.is_valid()) {
            p_rd->free(gaussian_buffer);
        }
        if (sorted_indices.is_valid()) {
            p_rd->free(sorted_indices);
        }
        instance_inputs.free(p_rd);
    };
    if (!gaussian_buffer.is_valid() || !sorted_indices.is_valid() || !instance_inputs.is_valid()) {
        free_scene();
        result.error_message = "Failed to create overlap bootstrap scene buffers";
        return result;
    }

    TileRenderer::RenderParams params = make_render_params(gaussian_buffer, sorted_indices, splat_count,
            TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT, TEST_TILE_SIZE);
    bind_instance_pipeline_inputs(params, instance_inputs, splat_count);

    auto &sort_resources = tile_renderer->_test_global_sort_resources();
    const uint32_t seed_capacity = MAX(GaussianSplatting::overlap_demand_estimate(splat_count, 0u),
            g_gpu_sorting_config.get_overlap_records_adaptive_min());
    const uint32_t drop_events_before = tile_renderer->get_overflow_drop_events();

    if (!tile_renderer->render(p_rd, params).is_valid()) {
        free_scene();
        result.error_message = "First overlap bootstrap frame failed";
        return result;
    }
    const uint32_t first_frame_capacity = sort_resources.capacity;
    const uint32_t first_frame_rate_q8 = sort_resources.measured_records_per_splat_q8;
    const uint64_t first_frame_measured = uint64_t(first_frame_rate_q8) * splat_count / GaussianSplatting::OVERLAP_RECORDS_PER_SPLAT_ONE;
    const bool sampled = sort_resources.overlap_bootstrap_sampled;

    for (int frame = 1; frame < FRAMES; frame++) {
        if (!tile_renderer->render(p_rd, params).is_valid()) {
            free_scene();
            result.error_message = "Overlap bootstrap frame failed";
            return result;
        }
        // Local test RD: flush so the always-on drop signal readback completes.
        p_rd->buffer_get_data(gaussian_buffer, 0, sizeof(uint32_t));
    }
    const uint32_t drop_events_after = tile_renderer->get_overflow_drop_events();
    free_scene();

    if (!sampled || first_frame_rate_q8 == 0u) {
        result.error_message = "The first frame took no overlap measurement";
        return result;
    }
    if (first_frame_measured <= seed_capacity) {
        result.error_message = vformat("Scene demand %d does not exceed the seed %d: this run proves nothing about the same-frame grow",
                int(first_frame_measured), int(seed_capacity));
        return result;
    }
    if (first_frame_capacity < first_frame_measured) {
        result.error_message = vformat("First frame capacity %d is below its measured demand %d", int(first_frame_capacity), int(first_frame_measured));
        return result;
    }
    if (first_frame_capacity >= g_gpu_sorting_config.get_overlap_records_hard_cap()) {
        result.error_message = "First frame capacity sits at the hard cap: the bootstrap is not demand-driven";
        return result;
    }
    if (drop_events_after != drop_events_before) {
        result.error_message = vformat("The bootstrap dropped overlap records: overflow_drop_events %d -> %d", drop_events_before, drop_events_after);
        return result;
    }
    print_line(vformat("[BV-10] demand=%d seed=%d first_frame_capacity=%d", int(first_frame_measured), int(seed_capacity), int(first_frame_capacity)));
    result.passed = true;
    return result;
}

TileRendererRegressionTest::TestResult TileRendererRegressionTest::test_emit_bins_from_count_footprint(RenderingDevice *p_rd) {
    // #1393: on the beyond-VRAM lanes EMIT wrote records into tiles whose COUNT-reserved range was
    // already full (drop bit GS_OVERFLOW_DROP_BINNING_TILE_RANGE), because EMIT recomputed each
    // splat's footprint and the recomputation did not match COUNT's. This test makes the mismatch
    // certain: every frame COUNT sees small splats, then a hook swaps in 4x larger ones before EMIT.
    // An EMIT that recomputes covers more tiles than COUNT reserved and drops records; an EMIT that
    // bins from COUNT's footprint drops none.
    //   Phase A (calibration, no swap): the small and the large scene each render consistently. The
    //   large one must emit more records per frame, or the swap could not have caused a drop and
    //   the test would prove nothing.
    //   Phase B (swap every frame): tile-range drop events must not move, while the drop telemetry
    //   keeps sampling (a dead readback would also read as "no drops").
    TestResult result;
    const uint32_t splat_count = 1024u;
    constexpr int FRAMES = 12;

    Error err = tile_renderer->initialize(p_rd, Vector2i(TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT), TEST_TILE_SIZE);
    if (err != OK) {
        result.error_message = "Failed to initialize tile renderer for the COUNT/EMIT footprint test";
        return result;
    }
    tile_renderer->set_debug_binning_counters_enabled(true);

    auto pack_scene = [](const Vector<Gaussian> &p_gaussians) {
        Vector<uint8_t> bytes;
        bytes.resize(p_gaussians.size() * sizeof(PackedGaussian));
        SHCompressionMetrics metrics;
        PackedGaussian *packed = reinterpret_cast<PackedGaussian *>(bytes.ptrw());
        for (int i = 0; i < p_gaussians.size(); i++) {
            pack_gaussian(p_gaussians[i], packed[i], metrics);
        }
        return bytes;
    };
    const Vector<Gaussian> small_gaussians = generate_test_gaussians(splat_count); // scale 0.1
    Vector<Gaussian> large_gaussians = small_gaussians;
    for (Gaussian &gaussian : large_gaussians) {
        gaussian.scale = Vector3(0.4f, 0.4f, 0.4f);
    }
    const Vector<uint8_t> small_bytes = pack_scene(small_gaussians);
    const Vector<uint8_t> large_bytes = pack_scene(large_gaussians);

    RID gaussian_buffer = create_test_gaussian_buffer(p_rd, small_gaussians);
    RID sorted_indices = create_test_sorted_indices(p_rd, splat_count);
    InstancePipelineTestInputs instance_inputs = create_instance_pipeline_test_inputs(p_rd, splat_count);
    auto free_scene = [&]() {
        tile_renderer->test_before_emit_hook = nullptr;
        tile_renderer->cleanup();
        if (gaussian_buffer.is_valid()) {
            p_rd->free(gaussian_buffer);
        }
        if (sorted_indices.is_valid()) {
            p_rd->free(sorted_indices);
        }
        instance_inputs.free(p_rd);
    };
    if (!gaussian_buffer.is_valid() || !sorted_indices.is_valid() || !instance_inputs.is_valid() ||
            small_bytes.size() != large_bytes.size()) {
        free_scene();
        result.error_message = "Failed to create COUNT/EMIT footprint scene buffers";
        return result;
    }

    TileRenderer::RenderParams params = make_render_params(gaussian_buffer, sorted_indices, splat_count,
            TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT, TEST_TILE_SIZE);
    bind_instance_pipeline_inputs(params, instance_inputs, splat_count);

    // Renders FRAMES frames with p_count_bytes uploaded before each frame (COUNT sees them) and,
    // when p_emit_bytes is set, p_emit_bytes uploaded between COUNT and EMIT. Returns the mean
    // EMIT records per sampled frame, or -1 on failure.
    int hook_calls = 0;
    auto run_phase = [&](const Vector<uint8_t> &p_count_bytes, const Vector<uint8_t> *p_emit_bytes) -> double {
        tile_renderer->test_before_emit_hook = nullptr;
        if (p_emit_bytes) {
            tile_renderer->test_before_emit_hook = [&, p_emit_bytes](RenderingDevice *p_device) {
                ++hook_calls;
                p_device->buffer_update(gaussian_buffer, 0, p_emit_bytes->size(), p_emit_bytes->ptr());
            };
        }
        const uint64_t samples_before = tile_renderer->get_drop_signal_samples();
        const uint64_t records_before = tile_renderer->get_sampled_overlap_records_total();
        for (int frame = 0; frame < FRAMES; frame++) {
            if (p_rd->buffer_update(gaussian_buffer, 0, p_count_bytes.size(), p_count_bytes.ptr()) != OK ||
                    !tile_renderer->render(p_rd, params).is_valid()) {
                return -1.0;
            }
            // Local test RD: flush so the always-on drop signal readback completes.
            p_rd->buffer_get_data(gaussian_buffer, 0, sizeof(uint32_t));
        }
        tile_renderer->test_before_emit_hook = nullptr;
        const uint64_t samples = tile_renderer->get_drop_signal_samples() - samples_before;
        if (samples == 0u) {
            return -1.0;
        }
        return double(tile_renderer->get_sampled_overlap_records_total() - records_before) / double(samples);
    };

    // Large first: its first frames may grow the overlap capacity (and, sticky, report a budget
    // drop); the small phase after it settles before the swap phase is measured.
    const double large_records = run_phase(large_bytes, nullptr);
    const double small_records = run_phase(small_bytes, nullptr);
    const uint32_t tile_range_before = tile_renderer->get_binning_tile_range_drop_events();
    const uint32_t budget_before = tile_renderer->get_binning_budget_drop_events();
    const uint64_t samples_before_swap = tile_renderer->get_drop_signal_samples();
    const double swapped_records = run_phase(small_bytes, &large_bytes);
    const uint32_t tile_range_after = tile_renderer->get_binning_tile_range_drop_events();
    const uint32_t budget_after = tile_renderer->get_binning_budget_drop_events();
    const uint64_t swap_samples = tile_renderer->get_drop_signal_samples() - samples_before_swap;
    free_scene();

    if (small_records < 0.0 || large_records < 0.0 || swapped_records < 0.0) {
        result.error_message = "A footprint test frame failed to render, or no drop-signal readback completed";
        return result;
    }
    if (!(large_records > small_records)) {
        result.error_message = vformat("The large scene emits %f records per frame, not more than the small scene's %f: "
                "the swap cannot cause a drop, so this run proves nothing", large_records, small_records);
        return result;
    }
    if (hook_calls < FRAMES) {
        result.error_message = vformat("The between-pass hook ran %d times in %d swapped frames", hook_calls, FRAMES);
        return result;
    }
    if (swap_samples == 0u) {
        result.error_message = "No drop-signal readback completed during the swapped frames";
        return result;
    }
    if (tile_range_after != tile_range_before || budget_after != budget_before) {
        result.error_message = vformat("Swapping splat data between COUNT and EMIT dropped records: tile-range events %d -> %d, "
                "budget events %d -> %d (records/frame small %f, large %f, swapped %f)",
                tile_range_before, tile_range_after, budget_before, budget_after, small_records, large_records, swapped_records);
        return result;
    }
    print_line(vformat("[1393] records/frame small=%f large=%f swapped=%f samples=%d", small_records, large_records,
            swapped_records, int(swap_samples)));
    result.passed = true;
    return result;
}

// #2011, #1944: the list takes memory only in a grid of more than LARGE_SPLAT_TILES tiles. Creation, live bytes, the price in advance
// and COUNT's reset must agree in every grid and after every change of size. Every mismatch is reported, not only the first.
TileRendererRegressionTest::TestResult TileRendererRegressionTest::test_large_splat_list_follows_grid(RenderingDevice *p_rd) {
    TestResult result;
    constexpr uint32_t SPLATS = 256u;
    constexpr int FRAMES = 4;
    constexpr uint64_t SMALL_BYTES = 44u, LARGE_BYTES = 262188u;
    struct Step {
        const char *name;
        Vector2i view, grid;
        int tile_size;
        uint64_t bytes;
        bool lists;
    };
    const Step steps[] = {
        { "256 tiles", Vector2i(256, 256), Vector2i(), 16, SMALL_BYTES, false },
        { "1024 tiles", Vector2i(512, 512), Vector2i(), 16, LARGE_BYTES, true },
        { "256 tiles again", Vector2i(256, 256), Vector2i(), 16, SMALL_BYTES, false },
        { "272 tiles", Vector2i(272, 256), Vector2i(), 16, LARGE_BYTES, true },
        { "256 tiles of 8 pixels", Vector2i(128, 128), Vector2i(), 8, SMALL_BYTES, false },
        { "272 tiles of 8 pixels", Vector2i(136, 128), Vector2i(), 8, LARGE_BYTES, true },
        { "a small view in the grid of a large one", Vector2i(256, 256), Vector2i(512, 512), 16, LARGE_BYTES, false },
        { "the large view of that grid", Vector2i(512, 512), Vector2i(512, 512), 16, LARGE_BYTES, true },
        { "256 tiles at the end", Vector2i(256, 256), Vector2i(), 16, SMALL_BYTES, false },
    };

    if (tile_renderer->initialize(p_rd, steps[0].view, steps[0].tile_size) != OK) {
        result.error_message = "Failed to initialize tile renderer for the large-splat grid test";
        return result;
    }
    // The box of every splat has every tile of every grid.
    Vector<Gaussian> gaussians = generate_test_gaussians(SPLATS);
    for (uint32_t i = 0; i < SPLATS; i++) {
        gaussians.write[i].position = Vector3(0.0f, 0.0f, -5.0f - 0.01f * float(i));
        gaussians.write[i].scale = Vector3(3.5f, 3.5f, 0.02f);
        gaussians.write[i].rotation = Quaternion();
        gaussians.write[i].opacity = 0.3f;
    }
    RID gaussian_buffer = create_test_gaussian_buffer(p_rd, gaussians);
    RID sorted_indices = create_test_sorted_indices(p_rd, SPLATS);
    InstancePipelineTestInputs instance_inputs = create_instance_pipeline_test_inputs(p_rd, SPLATS);
    String problems;
    uint32_t frames_with_second_count = 0;
    String all_records;
    const bool inputs_valid = gaussian_buffer.is_valid() && sorted_indices.is_valid() && instance_inputs.is_valid();
    for (const Step &step : steps) {
        if (!inputs_valid) {
            problems += " [inputs] the scene buffers are missing";
            break;
        }
        auto report = [&](const String &p_text) { problems += vformat(" [%s] %s;", step.name, p_text); };
        TileRenderer::RenderParams params = make_render_params(gaussian_buffer, sorted_indices, SPLATS, step.view.x, step.view.y, step.tile_size);
        params.grid_size = step.grid;
        bind_instance_pipeline_inputs(params, instance_inputs, SPLATS);
        const Vector2i grid = step.grid == Vector2i() ? step.view : step.grid;
        const uint32_t tiles = (step.view.x / step.tile_size) * (step.view.y / step.tile_size);

        // Frame by frame with the list as it is, then once more with the list switched off.
        Vector<uint8_t> pictures[2];
        uint64_t records[2] = {};
        bool drawn = true;
        for (int frame = 0; frame <= FRAMES && drawn; frame++) {
            const bool off = frame == FRAMES;
            tile_renderer->test_large_splat_entries = off ? 0u : TileRenderer::LARGE_SPLAT_ENTRIES;
            const uint32_t passes_before = tile_renderer->test_count_passes;
            const RID output = tile_renderer->render(p_rd, params);
            p_rd->buffer_get_data(gaussian_buffer, 0, sizeof(uint32_t)); // Local test RD: flush.
            const uint32_t passes = tile_renderer->test_count_passes - passes_before;
            frames_with_second_count += passes > 1u;
            auto &sort = tile_renderer->_test_global_sort_resources();
            const Vector<uint8_t> list = p_rd->buffer_get_data(sort.large_splat_list_buffer); // The whole buffer, as created.
            const Vector<uint8_t> ranges = p_rd->buffer_get_data(sort.tile_ranges_buffer, 0, tiles * 2u * sizeof(uint32_t));
            const Vector<uint8_t> cursors = p_rd->buffer_get_data(sort.get_tile_counts_buffer(), 0, tiles * sizeof(uint32_t));
            drawn = output.is_valid() && passes > 0u && list.size() >= int(sizeof(GaussianSplatting::TileLargeSplatHeaderGPU)) &&
                    ranges.size() == int(tiles * 2u * sizeof(uint32_t)) && cursors.size() == int(tiles * sizeof(uint32_t)) &&
                    read_texture_pixels(tile_renderer->get_output_texture_owner(), output, pictures[off]);
            if (!drawn) {
                report(vformat("frame %d failed to render or to read back", frame));
                break;
            }
            GaussianSplatting::TileLargeSplatHeaderGPU header;
            memcpy(&header, list.ptr(), sizeof(header));
            const uint32_t room = uint32_t(list.size() - sizeof(header)) / GaussianSplatting::TILE_LARGE_SPLAT_ENTRY_BYTES;
            const uint32_t listed = header.used >> GaussianSplatting::TILE_LARGE_SPLAT_BLOCK_BITS;
            const uint32_t expected = step.lists && !off ? SPLATS : 0u;
            if (header.entry_capacity != (off ? 0u : room)) {
                report(vformat("frame %d: COUNT was given %d entries, the buffer holds %d", frame, header.entry_capacity, room));
            }
            if (listed != expected || header.entry_count != expected || (header.groups[0] != 0u) != (expected != 0u)) {
                report(vformat("frame %d (%d COUNT passes): %d splats listed, %d asked, %d groups, not %d splats", frame, passes, listed,
                        header.entry_count, header.groups[0], expected));
            }
            if (frame == 0) {
                const uint64_t created = uint64_t(list.size()) + TileRenderer::LARGE_SPLAT_INDIRECT_BYTES;
                const uint64_t live = sort.route_live_bytes();
                const RID list_buffer = sort.large_splat_list_buffer, indirect_buffer = sort.large_splat_indirect_buffer;
                sort.large_splat_list_buffer = RID();
                sort.large_splat_indirect_buffer = RID();
                const uint64_t counted = live - sort.route_live_bytes();
                sort.large_splat_list_buffer = list_buffer;
                sort.large_splat_indirect_buffer = indirect_buffer;
                uint64_t sorter = 0;
                if (sort.sorter.is_valid() && !sort.sorter->get_allocated_buffer_bytes(sorter)) { sorter = 0; } // As route_live_bytes does.
                const uint64_t tile_buffers = live - sorter - sort.keys_bytes_live - sort.values_bytes_live;
                const uint64_t priced = GaussianSplatRenderer::test_hlod_grid_buffer_bytes(grid, step.tile_size);
                if (created != step.bytes) { report(vformat("created %d bytes, not %d", created, step.bytes)); }
                if (counted != step.bytes) { report(vformat("the live bytes count %d, not %d", counted, step.bytes)); }
                // The price rounds the prefix, the indirect arguments and the workgroup arrays up by less than 128 bytes.
                if (priced < tile_buffers || priced - tile_buffers >= 128u) { report(vformat("priced at %d bytes, the buffers take %d", priced, tile_buffers)); }
            }
            records[off] = 0;
            for (uint32_t tile = 0; tile < tiles; tile++) {
                const uint32_t emitted = reinterpret_cast<const uint32_t *>(cursors.ptr())[tile];
                const uint32_t reserved = reinterpret_cast<const uint32_t *>(ranges.ptr())[tile * 2u + 1u];
                records[off] += emitted;
                if (frame > 0 && emitted != reserved) {
                    report(vformat("frame %d, tile %d: COUNT reserved %d records, EMIT wrote %d", frame, tile, reserved, emitted));
                    break;
                }
            }
        }
        if (drawn && (records[0] != records[1] || records[1] < uint64_t(SPLATS) * tiles / 2u)) { // Not every tile of a box gets a record.
            report(vformat("%d records with the list, %d without it, of at most %d", records[0], records[1], uint64_t(SPLATS) * tiles));
        }
        all_records += vformat(" %d/%d", records[0], uint64_t(SPLATS) * tiles);
        if (drawn && pictures[0] != pictures[1]) { report("another picture without the list"); }
    }
    if (frames_with_second_count == 0u) { problems += " no frame ran COUNT a second time after the record storage grew;"; }
    tile_renderer->test_large_splat_entries = TileRenderer::LARGE_SPLAT_ENTRIES;
    tile_renderer->cleanup();
    if (gaussian_buffer.is_valid()) { p_rd->free(gaussian_buffer); }
    if (sorted_indices.is_valid()) { p_rd->free(sorted_indices); }
    instance_inputs.free(p_rd);

    result.passed = problems.is_empty();
    result.error_message = problems;
    if (result.passed) { print_line(vformat("[2011] %d grids, %d frames with a second COUNT, records%s", int(std::size(steps)), frames_with_second_count, all_records)); }
    return result;
}

TileRendererRegressionTest::TestResult TileRendererRegressionTest::test_large_splat_list(RenderingDevice *p_rd) {
    TestResult result;
    const uint32_t splat_count = 1024u;
    constexpr int FRAMES = 6;

    if (tile_renderer->initialize(p_rd, Vector2i(TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT), TEST_TILE_SIZE) != OK) {
        result.error_message = "Failed to initialize tile renderer for the large-splat list test";
        return result;
    }
    tile_renderer->set_debug_binning_counters_enabled(true);
    // Every 16th splat covers a large part of the screen, at its own depth and size.
    Vector<Gaussian> gaussians = generate_test_gaussians(splat_count);
    for (uint32_t i = 0; i < splat_count; i += 16u) {
        const float size = 1.0f + 0.02f * float(i / 16u);
        gaussians.write[i].scale = Vector3(size, 0.6f * size, 0.02f);
        gaussians.write[i].position.z = -5.0f - 0.03f * float(i / 16u);
        gaussians.write[i].opacity = 0.3f;
    }
    RID gaussian_buffer = create_test_gaussian_buffer(p_rd, gaussians);
    RID sorted_indices = create_test_sorted_indices(p_rd, splat_count);
    InstancePipelineTestInputs instance_inputs = create_instance_pipeline_test_inputs(p_rd, splat_count);
    auto free_scene = [&]() {
        tile_renderer->test_large_splat_entries = TileRenderer::LARGE_SPLAT_ENTRIES;
        tile_renderer->test_large_splat_blocks = TileRenderer::LARGE_SPLAT_BLOCKS;
        tile_renderer->cleanup();
        if (gaussian_buffer.is_valid()) {
            p_rd->free(gaussian_buffer);
        }
        if (sorted_indices.is_valid()) {
            p_rd->free(sorted_indices);
        }
        instance_inputs.free(p_rd);
    };
    if (!gaussian_buffer.is_valid() || !sorted_indices.is_valid() || !instance_inputs.is_valid()) {
        free_scene();
        result.error_message = "Failed to create the large-splat scene buffers";
        return result;
    }
    TileRenderer::RenderParams params = make_render_params(gaussian_buffer, sorted_indices, splat_count,
            TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT, TEST_TILE_SIZE);
    bind_instance_pipeline_inputs(params, instance_inputs, splat_count);

    const uint32_t tiles = (TEST_VIEWPORT_WIDTH / TEST_TILE_SIZE) * (TEST_VIEWPORT_HEIGHT / TEST_TILE_SIZE);
    struct Drawn {
        GaussianSplatting::TileLargeSplatHeaderGPU list = {};
        Vector<uint8_t> counted; // COUNT's ranges
        Vector<uint8_t> emitted; // EMIT's cursors
        Vector<uint8_t> picture;
        uint64_t records = 0;
    };
    auto draw = [&](uint32_t p_entries, uint32_t p_blocks, Drawn &r_drawn) -> bool {
        tile_renderer->test_large_splat_entries = p_entries;
        tile_renderer->test_large_splat_blocks = p_blocks;
        RID output;
        for (int frame = 0; frame < FRAMES; frame++) {
            output = tile_renderer->render(p_rd, params);
            if (!output.is_valid()) {
                return false;
            }
            // Local test RD: flush so the always-on drop signal readback completes.
            p_rd->buffer_get_data(gaussian_buffer, 0, sizeof(uint32_t));
        }
        const GaussianSplatting::TileGlobalSortResources &sort = tile_renderer->_test_global_sort_resources();
        const Vector<uint8_t> header = p_rd->buffer_get_data(sort.large_splat_list_buffer, 0, sizeof(r_drawn.list));
        r_drawn.counted = p_rd->buffer_get_data(sort.tile_ranges_buffer, 0, tiles * 2u * sizeof(uint32_t));
        r_drawn.emitted = p_rd->buffer_get_data(sort.get_tile_counts_buffer(), 0, tiles * sizeof(uint32_t));
        if (header.size() != int(sizeof(r_drawn.list)) || r_drawn.counted.size() != int(tiles * 2u * sizeof(uint32_t)) ||
                r_drawn.emitted.size() != int(tiles * sizeof(uint32_t)) || !read_texture_pixels(tile_renderer->get_output_texture_owner(), output, r_drawn.picture)) {
            return false;
        }
        memcpy(&r_drawn.list, header.ptr(), sizeof(r_drawn.list));
        const uint32_t *ranges = reinterpret_cast<const uint32_t *>(r_drawn.counted.ptr());
        const uint32_t *cursors = reinterpret_cast<const uint32_t *>(r_drawn.emitted.ptr());
        for (uint32_t tile = 0; tile < tiles; tile++) {
            r_drawn.records += cursors[tile];
            if (cursors[tile] != ranges[tile * 2u + 1u]) {
                result.error_message = vformat("Tile %d: COUNT reserved %d records, EMIT wrote %d (list %d entries, %d blocks)", int(tile),
                        int(ranges[tile * 2u + 1u]), int(cursors[tile]), int(p_entries), int(p_blocks));
                return false;
            }
        }
        return true;
    };

    constexpr uint32_t FEW_ENTRIES = 5u, FEW_BLOCKS = 37u;
    const char *names[] = { "off", "on", "few entries", "few blocks", "off again" };
    const uint32_t entries[] = { 0u, TileRenderer::LARGE_SPLAT_ENTRIES, FEW_ENTRIES, TileRenderer::LARGE_SPLAT_ENTRIES, 0u };
    const uint32_t blocks[] = { TileRenderer::LARGE_SPLAT_BLOCKS, TileRenderer::LARGE_SPLAT_BLOCKS, TileRenderer::LARGE_SPLAT_BLOCKS, FEW_BLOCKS,
        TileRenderer::LARGE_SPLAT_BLOCKS };
    Drawn drawn[5];
    // The first frames may grow the record storage and report a budget drop for it.
    Drawn settle;
    if (!draw(0u, TileRenderer::LARGE_SPLAT_BLOCKS, settle)) {
        free_scene();
        if (result.error_message.is_empty()) { result.error_message = "The settling frames failed to render"; }
        return result;
    }
    const uint32_t drops_before = tile_renderer->get_overflow_drop_events();
    const uint64_t samples_before = tile_renderer->get_drop_signal_samples();
    for (int i = 0; i < 5; i++) {
        if (!draw(entries[i], blocks[i], drawn[i])) {
            free_scene();
            if (result.error_message.is_empty()) { result.error_message = vformat("'%s' failed to render or to read back", names[i]); }
            return result;
        }
    }
    const uint32_t drops_after = tile_renderer->get_overflow_drop_events();
    const uint64_t samples_after = tile_renderer->get_drop_signal_samples();
    const RID list_buffer = tile_renderer->_test_global_sort_resources().large_splat_list_buffer;
    const RID indirect_buffer = tile_renderer->_test_global_sort_resources().large_splat_indirect_buffer;
    const uint64_t live_bytes = tile_renderer->get_hlod_route_buffer_bytes();
    free_scene();

    // The scene must need the list, and the two short lists must have run out, or the comparison below proves nothing.
    const GaussianSplatting::TileLargeSplatHeaderGPU &on = drawn[1].list;
    uint32_t listed[5], block_end[5];
    for (int i = 0; i < 5; i++) {
        listed[i] = drawn[i].list.used >> GaussianSplatting::TILE_LARGE_SPLAT_BLOCK_BITS;
        block_end[i] = drawn[i].list.used & ((1u << GaussianSplatting::TILE_LARGE_SPLAT_BLOCK_BITS) - 1u);
    }
    if (on.entry_count <= FEW_ENTRIES || on.block_count <= FEW_BLOCKS || block_end[1] != on.block_count || listed[1] != on.entry_count ||
            on.groups[0] != (block_end[1] + 255u) / 256u) {
        result.error_message = vformat("The list holds %d splats in %d blocks (end %d, groups %d): not the scene this test needs", int(on.entry_count),
                int(on.block_count), int(block_end[1]), int(on.groups[0]));
        return result;
    }
    if (drawn[0].list.entry_count != 0u || drawn[0].list.groups[0] != 0u || drawn[2].list.entry_count < FEW_ENTRIES || listed[2] != FEW_ENTRIES ||
            block_end[2] >= block_end[1] || drawn[3].list.block_count <= FEW_BLOCKS || block_end[3] == 0u || block_end[3] > FEW_BLOCKS) {
        result.error_message = vformat("The short lists did not run out as set: off %d; few entries %d (end %d); few blocks %d (end %d)", int(drawn[0].list.entry_count),
                int(drawn[2].list.entry_count), int(block_end[2]), int(drawn[3].list.block_count), int(block_end[3]));
        return result;
    }
    if (drawn[0].records == 0u || compute_texture_metrics(drawn[0].picture).non_zero_pixels == 0u) {
        result.error_message = "The large-splat scene drew nothing";
        return result;
    }
    for (int i = 1; i < 5; i++) {
        if (drawn[i].records != drawn[0].records || drawn[i].counted != drawn[0].counted || drawn[i].emitted != drawn[0].emitted) {
            result.error_message = vformat("'%s': %d records, not the %d of 'off', or in other tiles", names[i], int(drawn[i].records), int(drawn[0].records));
            return result;
        }
        if (drawn[i].picture != drawn[0].picture) {
            result.error_message = vformat("'%s' draws another picture than 'off'", names[i]);
            return result;
        }
    }
    if (samples_after == samples_before || drops_after != drops_before) {
        result.error_message = vformat("Dropped records: %d events in %d samples", int(drops_after - drops_before), int(samples_after - samples_before));
        return result;
    }
    if (live_bytes < TileRenderer::large_splat_bytes(tiles) || p_rd->buffer_is_valid(list_buffer) || p_rd->buffer_is_valid(indirect_buffer) ||
            tile_renderer->get_hlod_route_buffer_bytes() != 0u) {
        result.error_message = "The list is not in the live bytes, or outlives the renderer's cleanup";
        return result;
    }
    print_line(vformat("[2011] records=%d listed=%d blocks=%d; few entries: end %d; few blocks: end %d", int(drawn[0].records), int(on.entry_count),
            int(on.block_count), int(block_end[2]), int(block_end[3])));
    result.passed = true;
    return result;
}

TileRendererRegressionTest::TestResult TileRendererRegressionTest::test_overflow_drop_telemetry(RenderingDevice *p_rd) {
	const String all_control = OS::get_singleton()->get_environment("GS_RECORD_LOSS_CONTROL");
	if (!all_control.is_empty()) {
		TestResult capture_result;
		RID capture_gaussian;
		RID capture_indices;
		InstancePipelineTestInputs capture_instances;
		print_line("[RECORD-LOSS-CONTROL] BEGIN FORCED_CONTROL; synthetic SH0 input; mode=" + all_control);
		capture_result.passed = [&]() -> bool {
			auto &capture = tile_renderer->_test_debug_stats();
			const uint32_t control_kind =
			        all_control == "dirty_cursor"
			                ? 1u
			                : (all_control == "count_disagreement"
			                           ? 2u
			                           : (all_control == "no_drop"
			                                      ? 3u
			                                      : (all_control == "global"
			                                                 ? 4u
			                                                 : (all_control == "raster_cap" ? 5u : 0u))));
			if (control_kind == 0u || !capture.membership_enabled() ||
			    tile_renderer->initialize(p_rd, Vector2i(16, 16), 16) != OK) {
				capture_result.error_message = "Explicit capture opt-in and initialized renderer required";
				return false;
			}
			Gaussian gaussian = {};
			gaussian.position = Vector3(0, 0, -5);
			// Visible footprint in the one-tile 16px viewport; no culling threshold changes.
			gaussian.scale = Vector3(0.5, 0.5, 0.5);
			gaussian.rotation = Quaternion();
			gaussian.opacity = 0.5f;
			gaussian.sh_dc = Color(1, 0.5, 0.2, 1);
			gaussian.normal = Vector3(0, 0, 1);
			gaussian.brush_axes = Vector2(1, 1);
			Vector<Gaussian> gaussians;
			const uint32_t fixture_count = control_kind == 5u ? tile_renderer->get_raster_tile_cap() + 1u
			                                                  : ((control_kind == 2u || control_kind == 4u) ? 2u : 1u);
			gaussians.resize(fixture_count);
			gaussians.fill(gaussian); // Real identical geometry with distinct full reference IDs.

			capture_gaussian = create_test_gaussian_buffer(p_rd, gaussians);
			capture_indices = create_test_sorted_indices(p_rd, fixture_count);
			capture_instances = create_instance_pipeline_test_inputs(p_rd, fixture_count);
			if (!capture_gaussian.is_valid() || !capture_indices.is_valid() || !capture_instances.is_valid()) {
				capture_result.error_message = "Capture control fixture allocation failed";
				return false;
			}
			PackedGaussian packed;
			SHCompressionMetrics metrics;
			pack_gaussian(gaussian, packed, metrics, nullptr, 0, 0, 0);
			Vector<PackedGaussian> packed_fixture;
			packed_fixture.resize(fixture_count);
			packed_fixture.fill(packed);
			if (p_rd->buffer_update(capture_gaussian, 0, fixture_count * sizeof(packed), packed_fixture.ptr()) != OK) {
				capture_result.error_message = "Capture control SH0 upload failed";
				return false;
			}
			if (control_kind == 2u) {
				const uint32_t count_visible = 1u;
				if (p_rd->buffer_update(capture_instances.indirect_count_buffer, 12u, 4u, &count_visible) != OK) {
					capture_result.error_message = "COUNT visible-input setup failed";
					return false;
				}
			}
			TileRenderer::RenderParams capture_params =
			        make_render_params(capture_gaussian, capture_indices, fixture_count, 16, 16, 16);
			bind_instance_pipeline_inputs(capture_params, capture_instances, fixture_count);
			capture_params.debug_show_performance_hud = false;
			capture_params.enable_direct_lighting = false;
			capture_params.distance_cull_enabled = false;
			capture_params.tiny_splat_screen_radius = 0.1f;
			capture_params.request_sh_amortization = false;
			capture_params.wind_enabled = false;
			capture.membership_all_control = control_kind;
			const uint64_t capture_start = OS::get_singleton()->get_ticks_usec();
			while (!capture.membership_finished) {
				if (OS::get_singleton()->get_ticks_usec() - capture_start > 5000000u ||
				    !tile_renderer->render(p_rd, capture_params).is_valid()) {
					capture_result.error_message = "Control render failed or exceeded five seconds";
					return false;
				}
				// Local test RD only. Flush the test's existing submission and async
				// callback; the scene capture never introduces synchronous readback.
				if (p_rd->buffer_get_data(capture_gaussian, 0, sizeof(packed)).size() != sizeof(packed)) {
					capture_result.error_message = "Control observation flush failed";
					return false;
				}
			}
			if (!capture.membership_control_observed || !capture.membership_error.is_empty() ||
			    OS::get_singleton()->get_ticks_usec() - capture_start > 5000000u) {
				capture_result.error_message =
				        "Missing completed same-frame control packet: " + capture.membership_error;
				return false;
			}
			return true;
		}();
		// Descriptor owners release their bindings before fixture input owners free.
		tile_renderer->cleanup();
		capture_instances.free(p_rd);
		if (capture_indices.is_valid()) {
			p_rd->free(capture_indices);
		}
		if (capture_gaussian.is_valid()) {
			p_rd->free(capture_gaussian);
		}
		if (!capture_result.passed) {
			print_line("[RECORD-LOSS-CONTROL] ERROR " + capture_result.error_message);
		}
		print_line(String("[RECORD-LOSS-CONTROL] COMPLETE ") + (capture_result.passed ? "PASS" : "FAIL"));
		return capture_result;
	}
	// C4b / exit criterion G4 ("no silent degradation"), Channel A: on-GPU proof that a real
    // binning overlap-record drop makes the always-on resident-signal telemetry fire, and that
    // it does NOT fire without one. This drives TileRenderer::render() through the actual
    // instance pipeline (build_instance_pipeline_test_inputs supplies the splat_ref / instance /
    // grading / indirect buffers the post-instance-routing render() now requires), so the
    // tile_binning EMIT pass runs for real.
    //
    // Two phases, control first so the sticky drop signal cannot leak across them:
    //   1. Control: a small 512-splat scene whose overlap records stay far under the forced-low
    //      budget. It renders cleanly and overflow_drop_events MUST stay put -- this is what
    //      makes the test discriminate (a drop counter that ticked here would be broken).
    //   2. Overflow: force max_overlap_records to its minimum valid value (100000) so a dense
    //      100K-splat cloud at 512x512 (each splat covering several tiles) exhausts the global
    //      overlap-record budget -> the EMIT-pass drop sites set overflow_drop_signal, which the
    //      always-on async readback surfaces as a non-zero get_overflow_drop_events(). The signal
    //      is sticky (not cleared per frame), so the drop cannot be lost to async-readback timing.
    //
    // Runs on the self-hosted GPU harness lane (needs a real device); it cannot execute on the
    // agent's rasterless environment (REQUIRE_LOCAL_GPU_DEVICE skips there).
    TestResult result;

    ProjectSettings *ps = ProjectSettings::get_singleton();
    {
        // Scope the guard so it restores the setting BEFORE we re-sync the global config below.
        ProjectSettingGuard overlap_guard(ps, GPUSortingConfig::MAX_OVERLAP_RECORDS_PATH);
        if (ps) {
            ps->set_setting(GPUSortingConfig::MAX_OVERLAP_RECORDS_PATH, 100000); // MIN_OVERLAP_RECORDS
        }
        g_gpu_sorting_config.load_from_project_settings();

        result = [&]() -> TestResult {
            TestResult r;

            Error err = tile_renderer->initialize(p_rd, Vector2i(TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT), TEST_TILE_SIZE);
            if (err != OK) {
                r.error_message = "Failed to initialize tile renderer for overflow-drop telemetry test";
                return r;
            }
            tile_renderer->set_debug_binning_counters_enabled(true);

            // Build the full instance-pipeline input set for a given splat count, wire it into
            // params, and render it p_frames times. On failure r_error is set and false returned.
            auto render_scene = [&](uint32_t p_splat_count, int p_frames, uint32_t &r_max_clamped,
                    String &r_error) -> bool {
                r_max_clamped = 0;
                Vector<Gaussian> gaussians = generate_test_gaussians(p_splat_count);
                RID gaussian_buffer = create_test_gaussian_buffer(p_rd, gaussians);
                RID sorted_indices = create_test_sorted_indices(p_rd, p_splat_count);
                InstancePipelineTestInputs instance_inputs = create_instance_pipeline_test_inputs(p_rd, p_splat_count);
                auto free_scene = [&]() {
                    if (gaussian_buffer.is_valid()) {
                        p_rd->free(gaussian_buffer);
                    }
                    if (sorted_indices.is_valid()) {
                        p_rd->free(sorted_indices);
                    }
                    instance_inputs.free(p_rd);
                };
                if (!gaussian_buffer.is_valid() || !sorted_indices.is_valid() || !instance_inputs.is_valid()) {
                    free_scene();
                    r_error = "Failed to create overflow-drop telemetry scene buffers";
                    return false;
                }

                TileRenderer::RenderParams params = make_render_params(gaussian_buffer, sorted_indices,
                        p_splat_count, TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT, TEST_TILE_SIZE);
                bind_instance_pipeline_inputs(params, instance_inputs, p_splat_count);

                const uint32_t drop_events_before = tile_renderer->get_overflow_drop_events();
                for (int frame = 0; frame < p_frames; frame++) {
                    RID output = tile_renderer->render(p_rd, params);
                    if (!output.is_valid()) {
                        free_scene();
                        r_error = "Render failed under overflow-drop telemetry workload";
                        return false;
                    }
                    r_max_clamped = MAX<uint32_t>(r_max_clamped, tile_renderer->get_overflow_stats().overflow_splats_clamped);
                    // Early out once the drop counter has moved (overflow phase only benefits).
                    if (tile_renderer->get_overflow_drop_events() > drop_events_before) {
                        break;
                    }
                }
                free_scene();
                return true;
            };

            // --- Phase 1: control. A small, non-overflowing scene must leave the counter at 0. ---
            const uint32_t control_baseline = tile_renderer->get_overflow_drop_events();
            uint32_t control_clamped = 0;
            String control_error;
            if (!render_scene(512u, 8, control_clamped, control_error)) {
                r.error_message = control_error;
                return r;
            }
            const uint32_t control_after = tile_renderer->get_overflow_drop_events();
            if (control_after != control_baseline) {
                r.error_message = vformat(
                        "Control (no-overflow) scene raised overflow_drop_events %d->%d (overflow_splats_clamped "
                        "observed=%d). The Channel A drop counter fired without any binning overlap-record drop; "
                        "the telemetry does not discriminate.",
                        control_baseline, control_after, control_clamped);
                return r;
            }

            // --- Phase 2: overflow. The dense workload must drive the counter above baseline. ---
            const uint32_t baseline_drop_events = tile_renderer->get_overflow_drop_events();
            const uint64_t baseline_drop_frames = tile_renderer->get_drop_frame_samples();
            uint32_t clamped_seen = 0;
            String overflow_error;
            if (!render_scene(OVERFLOW_TEST_SPLAT_COUNT, 24, clamped_seen, overflow_error)) {
                r.error_message = overflow_error;
                return r;
            }
            const uint32_t drop_events = tile_renderer->get_overflow_drop_events();
            if (drop_events <= baseline_drop_events) {
                r.error_message = vformat(
                        "overflow_drop_events did not increment after 24 frames of a dense overflow workload "
                        "(baseline=%d final=%d; overflow_splats_clamped observed=%d). clamped==0 => the workload "
                        "did not provoke a binning overlap-record drop; clamped>0 => the Channel A resident-signal "
                        "telemetry did not fire.",
                        baseline_drop_events, drop_events, clamped_seen);
                return r;
            }

            // #1457: each lost record is counted once. In this scene only the global overlap budget
            // drops records (the cap is far above any tile here), so the sampled dropping frame lost
            // exactly the records EMIT attempted beyond the allocation, plus any raster-cap loss.
            // The old accounting added the cut tile's tail a second time in the rasterizer.
            if (tile_renderer->get_drop_frame_samples() <= baseline_drop_frames) {
                r.error_message = vformat(
                        "The drop readback raised overflow_drop_events (%d->%d) but no sampled frame carried "
                        "lost records (drop_frame_samples=%d): the dropping frame was not captured.",
                        baseline_drop_events, drop_events, int(tile_renderer->get_drop_frame_samples()));
                return r;
            }
            const GaussianSplatting::TileDropFrameSample drop_frame = tile_renderer->get_last_drop_frame();
            if (!drop_frame.allocation_measured || drop_frame.overlap_records_attempted <= drop_frame.overlap_allocation_records) {
                r.error_message = vformat(
                        "The sampled dropping frame is not a measured budget overflow (allocation_measured=%s "
                        "attempted=%d allocation=%d dropped=%d).",
                        drop_frame.allocation_measured ? "true" : "false", int(drop_frame.overlap_records_attempted),
                        int(drop_frame.overlap_allocation_records), int(drop_frame.dropped_records));
                return r;
            }
            const uint64_t expected_lost = uint64_t(drop_frame.overlap_records_attempted - drop_frame.overlap_allocation_records) +
                    uint64_t(drop_frame.raster_cap_dropped_records);
            if (uint64_t(drop_frame.dropped_records) != expected_lost) {
                r.error_message = vformat(
                        "Lost overlap records are not counted once: the sampled frame %d reports %d dropped records, "
                        "but EMIT attempted %d against an allocation of %d (%d lost there) and the raster cap dropped %d.",
                        int(drop_frame.frame_serial), int(drop_frame.dropped_records), int(drop_frame.overlap_records_attempted),
                        int(drop_frame.overlap_allocation_records),
                        int(drop_frame.overlap_records_attempted - drop_frame.overlap_allocation_records),
                        int(drop_frame.raster_cap_dropped_records));
                return r;
            }
            // #1461: the dropping frame carries its per-tile record maximum and that tile.
            if (drop_frame.max_tile_records == 0u || !drop_frame.max_tile_identified ||
                    drop_frame.max_tile_x >= uint32_t(TEST_VIEWPORT_WIDTH / TEST_TILE_SIZE) ||
                    drop_frame.max_tile_y >= uint32_t(TEST_VIEWPORT_HEIGHT / TEST_TILE_SIZE)) {
                r.error_message = vformat(
                        "The sampled dropping frame has no usable per-tile record maximum (max_tile_records=%d "
                        "identified=%s tile=(%d,%d)).",
                        int(drop_frame.max_tile_records), drop_frame.max_tile_identified ? "true" : "false",
                        int(drop_frame.max_tile_x), int(drop_frame.max_tile_y));
                return r;
            }

            r.passed = true;
            return r;
        }();
    }
    // Guard has restored the project setting; re-sync the global config so later tests see the
    // original max_overlap_records rather than the forced-low value.
    g_gpu_sorting_config.load_from_project_settings();

    return result;
}

TileRendererRegressionTest::TestResult TileRendererRegressionTest::test_raster_tile_cap_dense_tile(RenderingDevice *p_rd,
        uint32_t p_splat_count, int64_t p_cap_setting, bool p_expect_drop, uint32_t p_min_tile_records) {
    // #1137: a far view of a real scan collapses an object into a few 16 px tiles whose depth
    // complexity exceeds the per-tile raster cap; the rasterizer then drew only the nearest
    // cap records and dropped the rest without any production signal. This reproduces that
    // shape synthetically: p_splat_count small, faint splats stacked in depth inside ONE tile.
    TestResult result;
    ProjectSettings *ps = ProjectSettings::get_singleton();
    if (!ps) {
        result.error_message = "ProjectSettings singleton unavailable";
        return result;
    }
    {
        ProjectSettingGuard preset_guard(ps, GPUSortingConfig::GPU_PRESET_PATH);
        ProjectSettingGuard cap_guard(ps, GPUSortingConfig::MAX_RASTER_SPLATS_PER_TILE_PATH);
        // The SHIPPED default preset (whatever the harness project sets) plus an explicit cap,
        // which a named preset now honours (#1137).
        ps->set_setting(GPUSortingConfig::GPU_PRESET_PATH, ps->property_get_revert(GPUSortingConfig::GPU_PRESET_PATH));
        ps->set_setting(GPUSortingConfig::MAX_RASTER_SPLATS_PER_TILE_PATH, p_cap_setting);
        g_gpu_sorting_config.load_from_project_settings();

        result = [&]() -> TestResult {
            TestResult r;
            Error err = tile_renderer->initialize(p_rd, Vector2i(TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT), TEST_TILE_SIZE);
            if (err != OK) {
                r.error_message = "Failed to initialize tile renderer for the #1137 dense-tile test";
                return r;
            }

            // make_render_params: 60 deg vertical FOV, camera at the origin looking down -Z.
            // Place every splat 8 px right/up of the viewport centre (the middle of one tile,
            // since the centre is a tile corner), jittered by < 1 px, sigma 0.5 px, depth
            // spread over z in [-5, -6] so the records are distinct in depth.
            Vector<Gaussian> gaussians;
            gaussians.resize(p_splat_count);
            for (uint32_t i = 0; i < p_splat_count; i++) {
                const float z = -5.0f - float(i) / float(p_splat_count);
                const float px = (2.0f * -z * Math::tan(Math::deg_to_rad(30.0f))) / float(TEST_VIEWPORT_HEIGHT);
                const float jx = (float((i * 37u) % 5u) - 2.0f) * 0.4f;
                const float jy = (float((i * 91u) % 5u) - 2.0f) * 0.4f;
                gaussians.write[i] = _create_test_gaussian(Vector3((8.0f + jx) * px, (8.0f + jy) * px, z),
                        Vector3(0.5f * px, 0.5f * px, 0.5f * px), 0.02f);
            }
            RID gaussian_buffer = create_test_gaussian_buffer(p_rd, gaussians);
            RID sorted_indices = create_test_sorted_indices(p_rd, p_splat_count);
            InstancePipelineTestInputs instance_inputs = create_instance_pipeline_test_inputs(p_rd, p_splat_count);
            auto free_scene = [&]() {
                if (gaussian_buffer.is_valid()) {
                    p_rd->free(gaussian_buffer);
                }
                if (sorted_indices.is_valid()) {
                    p_rd->free(sorted_indices);
                }
                instance_inputs.free(p_rd);
            };
            if (!gaussian_buffer.is_valid() || !sorted_indices.is_valid() || !instance_inputs.is_valid()) {
                free_scene();
                r.error_message = "Failed to create #1137 dense-tile scene buffers";
                return r;
            }
            TileRenderer::RenderParams params = make_render_params(gaussian_buffer, sorted_indices,
                    p_splat_count, TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT, TEST_TILE_SIZE);
            bind_instance_pipeline_inputs(params, instance_inputs, p_splat_count);

            const uint32_t cap_events_before = tile_renderer->get_raster_tile_cap_drop_events();
            const uint64_t drop_frames_before = tile_renderer->get_drop_frame_samples();
            uint32_t peak_tile_records = 0;
            uint32_t max_sampled_dropped = 0;
            // #1461: the exported per-tile record maximum of each sampled frame, read through the
            // render-stats export the probe reads (the rasterizer's atomicMax, before the cap clamp).
            uint32_t peak_exported_tile_records = 0;
            int exported_max_samples = 0;
            int sampled_frames = 0;
            uint64_t last_sample_serial = tile_renderer->get_sampled_drop_frame_serial();
            ScopedTileWarningCapture capture;
            for (int frame = 0; frame < 24; frame++) {
                RID output = tile_renderer->render(p_rd, params);
                if (!output.is_valid()) {
                    free_scene();
                    r.error_message = "Render failed in the #1137 dense-tile test";
                    return r;
                }
                peak_tile_records = MAX<uint32_t>(peak_tile_records, tile_renderer->get_last_render_stats().max_splats_in_tile);
                if (tile_renderer->get_sampled_drop_frame_serial() != last_sample_serial) {
                    last_sample_serial = tile_renderer->get_sampled_drop_frame_serial();
                    sampled_frames++;
                    max_sampled_dropped = MAX<uint32_t>(max_sampled_dropped, tile_renderer->get_sampled_dropped_records());
                    Dictionary exported;
                    tile_renderer->append_drop_frame_telemetry(exported);
                    const Variant sampled_max = exported.get("sampled_max_tile_records", Variant());
                    if (sampled_max.get_type() == Variant::INT) {
                        exported_max_samples++;
                        peak_exported_tile_records = MAX<uint32_t>(peak_exported_tile_records, uint32_t(int64_t(sampled_max)));
                    }
                }
            }
            free_scene();
            const uint32_t cap_events = tile_renderer->get_raster_tile_cap_drop_events() - cap_events_before;
            const uint32_t cap = tile_renderer->get_raster_tile_cap();
            const String state = vformat("splats=%d cap=%d peak_tile_records=%d sampled_frames=%d max_sampled_dropped=%d raster_cap_events=%d",
                    p_splat_count, cap, peak_tile_records, sampled_frames, max_sampled_dropped, cap_events);

            // Not vacuous: the production readback must have sampled frames, the explicit cap
            // must be the one in force, and the tile must really be that dense.
            if (sampled_frames < 2) {
                r.error_message = "The production drop readback sampled fewer than 2 frames; " + state;
                return r;
            }
            if (int64_t(cap) != p_cap_setting) {
                r.error_message = "The explicit max_raster_splats_per_tile is not the cap in force; " + state;
                return r;
            }
            if (peak_tile_records <= p_min_tile_records) {
                r.error_message = vformat("The scene did not put more than %d records in one tile; ", p_min_tile_records) + state;
                return r;
            }
            if (p_expect_drop) {
                if (cap_events == 0 || max_sampled_dropped == 0) {
                    r.error_message = "The per-tile raster cap truncated a tile but the production telemetry stayed silent; " + state;
                    return r;
                }
                if (!capture.captured_containing("Per-tile raster cap reached")) {
                    r.error_message = "The per-tile raster cap fired without its warning; " + state;
                    return r;
                }
            } else if (cap_events != 0 || max_sampled_dropped != 0) {
                r.error_message = "The raster-cap telemetry fired for a tile below the cap; " + state;
                return r;
            }

            // #1461: the exported per-tile record maximum must see the dense tile in both phases:
            // above p_min_tile_records always, above the cap exactly when the cap truncates it. A
            // maximum taken after the cap clamp, or not exported, cannot pass the drop phase.
            const String max_state = state + vformat(" exported_max_samples=%d peak_exported_tile_records=%d",
                                                     exported_max_samples, peak_exported_tile_records);
            if (exported_max_samples < 2) {
                r.error_message = "The render stats exported no measured per-tile record maximum in 2 sampled frames; " + max_state;
                return r;
            }
            if (peak_exported_tile_records <= p_min_tile_records) {
                r.error_message = vformat("The exported per-tile record maximum did not see the tile of more than %d records; ",
                                          p_min_tile_records) + max_state;
                return r;
            }
            if (!p_expect_drop) {
                if (peak_exported_tile_records > cap) {
                    r.error_message = "The exported per-tile record maximum exceeds a cap that dropped nothing; " + max_state;
                    return r;
                }
            } else {
                if (peak_exported_tile_records <= cap) {
                    r.error_message = "The cap truncated the tile but the exported per-tile record maximum is not above the cap; " + max_state;
                    return r;
                }
                if (tile_renderer->get_drop_frame_samples() <= drop_frames_before) {
                    r.error_message = "The raster cap dropped records but no sampled dropping frame was recorded; " + max_state;
                    return r;
                }
                // The splats sit 8 px right of and 8 px above the viewport centre, a tile corner:
                // tile column W/2/T exactly; the row is H/2/T - 1 or H/2/T depending on the y flip.
                const GaussianSplatting::TileDropFrameSample drop_frame = tile_renderer->get_last_drop_frame();
                const uint32_t dense_x = uint32_t(TEST_VIEWPORT_WIDTH / (2 * TEST_TILE_SIZE));
                const uint32_t dense_row = uint32_t(TEST_VIEWPORT_HEIGHT / (2 * TEST_TILE_SIZE));
                const String frame_state = max_state + vformat(" drop_frame{max_tile_records=%d identified=%s tile=(%d,%d) cap=%d raster_cap_dropped=%d truncated_tiles=%d}",
                                                               int(drop_frame.max_tile_records), drop_frame.max_tile_identified ? "true" : "false",
                                                               int(drop_frame.max_tile_x), int(drop_frame.max_tile_y), int(drop_frame.raster_tile_cap),
                                                               int(drop_frame.raster_cap_dropped_records), int(drop_frame.raster_truncated_tiles));
                if (drop_frame.raster_tile_cap != cap || drop_frame.max_tile_records <= cap) {
                    r.error_message = "The sampled dropping frame does not report a per-tile maximum above its cap; " + frame_state;
                    return r;
                }
                if (!drop_frame.max_tile_identified || drop_frame.max_tile_x != dense_x ||
                        (drop_frame.max_tile_y != dense_row - 1u && drop_frame.max_tile_y != dense_row)) {
                    r.error_message = "The sampled dropping frame does not name the dense tile as its maximum; " + frame_state;
                    return r;
                }
                // One tile is over the cap, so the raster cap lost exactly its records past the cap.
                if (drop_frame.raster_truncated_tiles != 1u || drop_frame.raster_cap_dropped_records != drop_frame.max_tile_records - cap) {
                    r.error_message = "The raster-cap loss of the single overfull tile is not its maximum minus the cap; " + frame_state;
                    return r;
                }
                Dictionary exported;
                tile_renderer->append_drop_frame_telemetry(exported);
                const Variant peak = exported.get("drop_frame_max_tile_records_peak", Variant());
                if (peak.get_type() != Variant::INT || int64_t(peak) <= int64_t(cap)) {
                    r.error_message = "The render stats do not export a dropping-frame per-tile peak above the cap; " + frame_state;
                    return r;
                }
            }
            r.passed = true;
            return r;
        }();
    }
    // The guards restored the settings; re-sync the global config for later tests.
    g_gpu_sorting_config.load_from_project_settings();
    return result;
}

TileRendererRegressionTest::TestResult TileRendererRegressionTest::test_fragment_drop_counters_count_tiles_once(RenderingDevice *p_rd) {
    // Force the global overlap budget to its minimum (as test_overflow_drop_telemetry does) so the
    // dense 100K cloud exhausts it: the later tiles' record ranges then start past the records that
    // exist, and the rasterizer's availability clamp drops those tiles WHOLE. Rendered on the
    // fragment path (ForceOff), whose drop atomics used to run in every fragment of the tile, so
    // overflow_tile_count -- and the production sampled_raster_truncated_tiles copied from it -- reported up
    // to 256x the real tile count. A per-tile count can never exceed the number of tiles.
    TestResult result;
    ProjectSettings *ps = ProjectSettings::get_singleton();
    if (!ps) {
        result.error_message = "ProjectSettings singleton unavailable";
        return result;
    }
    {
        ProjectSettingGuard overlap_guard(ps, GPUSortingConfig::MAX_OVERLAP_RECORDS_PATH);
        ps->set_setting(GPUSortingConfig::MAX_OVERLAP_RECORDS_PATH, 100000); // MIN_OVERLAP_RECORDS
        g_gpu_sorting_config.load_from_project_settings();

        result = [&]() -> TestResult {
            TestResult r;
            if (tile_renderer->initialize(p_rd, Vector2i(TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT), TEST_TILE_SIZE) != OK) {
                r.error_message = "Failed to initialize tile renderer for the #1137 fragment drop-counter test";
                return r;
            }
            const uint32_t splat_count = OVERFLOW_TEST_SPLAT_COUNT;
            Vector<Gaussian> gaussians = generate_test_gaussians(splat_count);
            RID gaussian_buffer = create_test_gaussian_buffer(p_rd, gaussians);
            RID sorted_indices = create_test_sorted_indices(p_rd, splat_count);
            InstancePipelineTestInputs instance_inputs = create_instance_pipeline_test_inputs(p_rd, splat_count);
            auto free_scene = [&]() {
                if (gaussian_buffer.is_valid()) {
                    p_rd->free(gaussian_buffer);
                }
                if (sorted_indices.is_valid()) {
                    p_rd->free(sorted_indices);
                }
                instance_inputs.free(p_rd);
            };
            if (!gaussian_buffer.is_valid() || !sorted_indices.is_valid() || !instance_inputs.is_valid()) {
                free_scene();
                r.error_message = "Failed to create #1137 fragment drop-counter scene buffers";
                return r;
            }
            TileRenderer::RenderParams params = make_render_params(gaussian_buffer, sorted_indices,
                    splat_count, TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT, TEST_TILE_SIZE);
            bind_instance_pipeline_inputs(params, instance_inputs, splat_count);
            params.compute_raster_policy = GaussianSplatting::ComputeRasterPolicy::ForceOff;

            const uint32_t total_tiles = uint32_t((TEST_VIEWPORT_WIDTH / TEST_TILE_SIZE) * (TEST_VIEWPORT_HEIGHT / TEST_TILE_SIZE));
            uint64_t last_serial = tile_renderer->get_sampled_drop_frame_serial();
            int sampled_frames = 0;
            uint32_t max_tiles = 0;
            bool used_compute = false;
            for (int frame = 0; frame < 24; frame++) {
                if (!tile_renderer->render(p_rd, params).is_valid()) {
                    free_scene();
                    r.error_message = "Render failed in the #1137 fragment drop-counter test";
                    return r;
                }
                used_compute = used_compute || tile_renderer->get_last_render_stats().last_raster_used_compute;
                if (tile_renderer->get_sampled_drop_frame_serial() != last_serial) {
                    last_serial = tile_renderer->get_sampled_drop_frame_serial();
                    sampled_frames++;
                    max_tiles = MAX<uint32_t>(max_tiles, tile_renderer->get_sampled_raster_truncated_tiles());
                }
            }
            free_scene();
            const String state = vformat("total_tiles=%d sampled_frames=%d max_sampled_raster_truncated_tiles=%d used_compute=%s",
                    total_tiles, sampled_frames, max_tiles, used_compute ? "yes" : "no");
            if (used_compute) {
                r.error_message = "ForceOff still rendered on the compute rasterizer; " + state;
                return r;
            }
            if (sampled_frames < 2 || max_tiles == 0) {
                r.error_message = "The workload did not make the fragment rasterizer drop any tile; " + state;
                return r;
            }
            if (max_tiles > total_tiles) {
                r.error_message = "More dropped tiles reported than the frame has: the fragment path counts per fragment; " + state;
                return r;
            }
            r.passed = true;
            return r;
        }();
    }
    g_gpu_sorting_config.load_from_project_settings();
    return result;
}

TileRendererRegressionTest::TestResult TileRendererRegressionTest::test_sorter_unavailable_rejects_frame(RenderingDevice *p_rd) {
    // #586 on-GPU proof, driving the REAL failure path rather than an injected end state.
    //
    // The defect: when TileGlobalSortResources::sorter is invalid and there is translucent
    // work, TileRenderer::render() fell straight through binning/emit/raster and PRESENTED
    // tiles in atomic-append order -- mathematically wrong alpha compositing dressed up as a
    // normal render (unsorted_composite_frames counted it; nothing stopped it). The fix turns
    // that into a publish reject: render() returns an invalid RID, the caller presents
    // nothing, and global_composite_rejected_frames counts it.
    //
    // How the sorter is made unavailable -- the production path, not a test hook:
    // radix_bits=8 x workgroup_size=64 x key_bits=64 makes RadixSort's histogram buffer
    // 128 bytes per element (workgroups * 256 bins * 8 passes * 4 bytes), so a capacity
    // request of REFUSED_CAPACITY (34,000,000) records needs 4,352,000,000 bytes for that
    // one buffer, above the RenderingDevice uint32 size limit. The renderer's FIRST sort
    // capacity request -- before any sorter exists -- asks for it; ensure_resources()'s
    // allocation-free size preflight (#586 PR 2; before it, RadixSort::initialize()'s own
    // guard after a full shader compile) refuses, and TileGlobalSortResources::
    // ensure_resources() runs its disable_sorter() lambda for real: sorter_available
    // cleared, failure counted. The key/value buffers (34M * 12 B = 408 MB) are then
    // allocated normally, which is exactly the state the choke point sees in the field.
    // The same recipe reproduces the defect in the QA project from project settings alone
    // (max_overlap_records_adaptive_min), so this is the live trigger, not a simulation of
    // one. It is provoked as a FIRST creation rather than a grow because since #586 PR 3 a
    // refused grow keeps the working sorter -- a first-creation failure is the production
    // route to "no sorter" (the other is a device change/teardown). NOT covered here: the
    // capability-probe-false cause (no supported desktop GPU fails the probe) and the
    // VRAM-pressure allocation-failure cause (not deterministically reproducible on NVIDIA,
    // which spills to host memory).
    //
    // Phases; the discriminating assertion is the OBSERVABLE CONSEQUENCE (was a frame
    // published?), never a log line:
    //   1. FIRST CREATION REFUSED -- the real trigger above on the fresh renderer; premises:
    //      no sorter, sorter_available false, buffers live (so the frame reaches the choke
    //      point, not the pre-binning exit), failure count 1.
    //   2. SORTER UNAVAILABLE -- same scene, splat_count > 0, next frame serial: render()
    //      must return an INVALID RID, global_composite_rejected_frames must go +1 with reason
    //      SORTER_UNAVAILABLE, unsorted_composite_frames must NOT move, the assignment stage
    //      (which DID run: count, prefix, emit) must still report its measured CPU cost, and
    //      rasterization (which did not run) must report none. Pre-fix this phase publishes a
    //      valid RID and increments unsorted_composite_frames: RED on base by design.
    //   3. RECOVERY / HEALTHY CONTROL -- config restored and the unavailable flag cleared
    //      through the test accessor: the renderer must rebuild a sorter and publish again,
    //      with neither counter moving on that healthy frame. That is the control that keeps
    //      "reject everything" from passing, and it proves the reject is a per-frame decision,
    //      not a one-way kill switch. Clearing the flag here is a TEST action so this case
    //      stays about the reject; the production retry (on the shared GPU-003 backoff) is
    //      proven by the retries-and-recovers case below.
    //
    // Premise assertions guard every link, so a RED run shows the branch was actually reached
    // rather than the test having quietly missed it. Missing preconditions FAIL, never skip.
    TestResult result;

    Error err = tile_renderer->initialize(p_rd, Vector2i(TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT), TEST_TILE_SIZE);
    if (err != OK) {
        result.error_message = "Failed to initialize tile renderer for the #586 sorter-unavailable reject test";
        return result;
    }

    const uint32_t splat_count = 4096u;
    // Above the uint32 buffer limit for radix_bits=8 x workgroup_size=64 x key_bits=64 (128 B/record),
    // and below max_overlap_records' validation ceiling (200M) so ensure_resources does not clamp it away.
    const uint32_t REFUSED_CAPACITY = 34000000u;

    Vector<Gaussian> gaussians = generate_test_gaussians(splat_count);
    RID gaussian_buffer = create_test_gaussian_buffer(p_rd, gaussians);
    RID sorted_indices = create_test_sorted_indices(p_rd, splat_count);
    InstancePipelineTestInputs instance_inputs = create_instance_pipeline_test_inputs(p_rd, splat_count);
    auto free_scene = [&]() {
        if (gaussian_buffer.is_valid()) {
            p_rd->free(gaussian_buffer);
            gaussian_buffer = RID();
        }
        if (sorted_indices.is_valid()) {
            p_rd->free(sorted_indices);
            sorted_indices = RID();
        }
        instance_inputs.free(p_rd);
    };
    if (!gaussian_buffer.is_valid() || !sorted_indices.is_valid() || !instance_inputs.is_valid()) {
        free_scene();
        result.error_message = "Failed to create scene buffers for the #586 sorter-unavailable reject test";
        return result;
    }

    TileRenderer::RenderParams params = make_render_params(gaussian_buffer, sorted_indices, splat_count,
            TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT, TEST_TILE_SIZE);
    bind_instance_pipeline_inputs(params, instance_inputs, splat_count);

    auto &sort_resources = tile_renderer->_test_global_sort_resources();
    ProjectSettings *ps = ProjectSettings::get_singleton();

    result = [&]() -> TestResult {
        TestResult r;

        // ---- Phase 1: the renderer's FIRST creation is refused through the production path. ----
        // The frame serial is driven explicitly so the failure is stamped with a known frame
        // and the degraded render below lands 1 frame later, inside the backoff window.
        const uint64_t FIRST_FRAME_SERIAL = 3000u;
        tile_renderer->set_frame_serial(FIRST_FRAME_SERIAL);
        const uint64_t rejected_before = tile_renderer->get_global_composite_rejected_frames();
        const uint64_t unsorted_before = tile_renderer->get_unsorted_composite_frames();
        if (sort_resources.sorter.is_valid()) {
            r.error_message = "Premise failed: a global-composite sorter already exists before the first capacity "
                              "request, so the refusal below would be a grow, which since PR 3 keeps the sorter.";
            return r;
        }
        {
            // Scoped so the settings are restored BEFORE the recovery phase re-syncs the config.
            // A named gpu_preset would override the manual radix/workgroup values below
            // (load_from_project_settings applies the preset first), so pin "custom".
            ProjectSettingGuard preset_guard(ps, GPUSortingConfig::GPU_PRESET_PATH);
            ProjectSettingGuard radix_guard(ps, GPUSortingConfig::RADIX_BITS_PATH);
            ProjectSettingGuard workgroup_guard(ps, GPUSortingConfig::WORKGROUP_SIZE_PATH);
            ProjectSettingGuard key_bits_guard(ps, GPUSortingConfig::KEY_BITS_PATH);
            ProjectSettingGuard overlap_guard(ps, GPUSortingConfig::MAX_OVERLAP_RECORDS_PATH);
            if (ps) {
                ps->set_setting(GPUSortingConfig::GPU_PRESET_PATH, "custom");
                ps->set_setting(GPUSortingConfig::RADIX_BITS_PATH, 8);
                ps->set_setting(GPUSortingConfig::WORKGROUP_SIZE_PATH, 64);
                ps->set_setting(GPUSortingConfig::KEY_BITS_PATH, 64);
                ps->set_setting(GPUSortingConfig::MAX_OVERLAP_RECORDS_PATH, 200000000);
            }
            g_gpu_sorting_config.load_from_project_settings();

            // Premise: with the config as loaded, the request really is above the device limit,
            // so create_sorter() MUST refuse. If it is not, no latch would be provoked and the
            // case would be testing nothing.
            const uint64_t largest_bytes = GPUSortingConstants::sort_path_max_buffer_bytes(
                    uint64_t(REFUSED_CAPACITY), g_gpu_sorting_config.radix_bits, g_gpu_sorting_config.workgroup_size,
                    g_gpu_sorting_config.key_bits);
            if (largest_bytes <= uint64_t(UINT32_MAX)) {
                r.error_message = vformat(
                        "Premise failed: %d records at radix_bits=%d workgroup_size=%d key_bits=%d need %s bytes for the "
                        "largest sort buffer, which does NOT exceed the uint32 limit, so create_sorter() would succeed and "
                        "the production latch could not be provoked (ProjectSettings present=%s).",
                        int(REFUSED_CAPACITY), int(g_gpu_sorting_config.radix_bits), int(g_gpu_sorting_config.workgroup_size),
                        int(g_gpu_sorting_config.key_bits), String::num_uint64(largest_bytes), ps ? "true" : "false");
                return r;
            }

            // The first capacity request goes through the production function: no sorter exists
            // yet, the size preflight refuses, disable_sorter() clears sorter_available and counts
            // the failure, and the buffers are allocated at the refused capacity.
            tile_renderer->_test_ensure_global_sort_resources(REFUSED_CAPACITY);
        }
        // The guards restored the project settings; re-sync so the recovery phase and every
        // later case in this process see the original sorter configuration.
        g_gpu_sorting_config.load_from_project_settings();

        if (sort_resources.sorter.is_valid() || sort_resources.sorter_available) {
            r.error_message = vformat(
                    "Premise failed: the refused first capacity request did not leave the global-composite sorter "
                    "unavailable (sorter_valid=%s sorter_available=%s capacity=%d), so the frame below would not "
                    "reach the sorter-unavailable branch.",
                    sort_resources.sorter.is_valid() ? "true" : "false",
                    sort_resources.sorter_available ? "true" : "false", int(sort_resources.capacity));
            return r;
        }
        if (!sort_resources.keys_buffer.is_valid() || !sort_resources.values_buffer.is_valid()) {
            r.error_message = "Premise failed: the key/value sort buffers were not allocated after the sorter was "
                              "disabled, so the frame would exit at the pre-binning resource check instead of reaching "
                              "the choke point this case is about (out of VRAM?).";
            return r;
        }

        // ---- Phase 2: the next frame carries translucent work and no sorter. ----
        params.frame_serial = FIRST_FRAME_SERIAL + 1u;
        RID degraded_output = tile_renderer->render(p_rd, params);

        // Premise: the unavailable state held across ensure_resources (1 frame after the failure
        // is inside the backoff window) -- no sorter was rebuilt, so the frame really reached the
        // draw path with no sorter.
        if (sort_resources.sorter.is_valid()) {
            r.error_message = "Premise failed: a global-composite sorter was rebuilt during the degraded frame, so the "
                              "sorter-unavailable branch was never reached and this case proves nothing.";
            return r;
        }
        if (params.splat_count == 0) {
            r.error_message = "Premise failed: the degraded frame carried splat_count == 0, so there was nothing to "
                              "composite and no wrong output was possible.";
            return r;
        }

        // DISCRIMINATING ASSERTION: the observable consequence. Nothing was published.
        if (degraded_output.is_valid()) {
            r.error_message = vformat(
                    "#586 REGRESSION: with the global-composite sorter unavailable and splat_count=%d, render() "
                    "PUBLISHED a frame (valid output RID). That frame rasterizes tiles in unsorted atomic-append "
                    "order, i.e. mathematically incorrect alpha compositing presented as a normal render. It must be "
                    "rejected instead. (global_composite_rejected_frames=%d, unsorted_composite_frames %d -> %d)",
                    int(params.splat_count),
                    int(tile_renderer->get_global_composite_rejected_frames()),
                    int(unsorted_before), int(tile_renderer->get_unsorted_composite_frames()));
            return r;
        }
        // ... and the reject is visible in telemetry, per frame, not as a one-shot log line.
        const uint64_t rejected_after = tile_renderer->get_global_composite_rejected_frames();
        if (rejected_after != rejected_before + 1u) {
            r.error_message = vformat(
                    "The degraded frame was not published but global_composite_rejected_frames went %d -> %d "
                    "(expected +1). The reject is invisible in telemetry, which is half the defect.",
                    int(rejected_before), int(rejected_after));
            return r;
        }
        if (tile_renderer->get_global_composite_last_reject_reason() !=
                uint8_t(GaussianSplatting::UnsortedCompositeReason::SORTER_UNAVAILABLE)) {
            r.error_message = vformat(
                    "Reject reason was %d, expected SORTER_UNAVAILABLE (%d). Telemetry cannot attribute the "
                    "degradation without log scraping.",
                    int(tile_renderer->get_global_composite_last_reject_reason()),
                    int(GaussianSplatting::UnsortedCompositeReason::SORTER_UNAVAILABLE));
            return r;
        }
        // A rejected frame must NOT also be counted as presented-unsorted: the two counters answer
        // different questions and a frame lands in exactly one of them.
        if (tile_renderer->get_unsorted_composite_frames() != unsorted_before) {
            r.error_message = vformat(
                    "A REJECTED frame also incremented unsorted_composite_frames (%d -> %d). That counter means "
                    "\"wrong pixels were shipped\"; nothing was shipped.",
                    int(unsorted_before), int(tile_renderer->get_unsorted_composite_frames()));
            return r;
        }
        // The instruments must not lie (renderer/AGENTS.md, timing honesty). The assignment
        // stage ran up to the choke point -- count, prefix/range, emit -- so the rejected frame
        // must still report that measured CPU cost (it is what the degraded path burns every
        // frame); rasterization did not run, so it must report none rather than the healthy
        // frame's value.
        if (!(tile_renderer->get_tile_assignment_time() > 0.0f) || !(tile_renderer->get_last_setup_cpu_ms() > 0.0f)) {
            r.error_message = vformat(
                    "The rejected frame reports no assignment cost (assignment=%f setup_cpu=%f) although count/prefix/emit "
                    "ran before the reject; hiding that work misreports the degraded path as free.",
                    double(tile_renderer->get_tile_assignment_time()), double(tile_renderer->get_last_setup_cpu_ms()));
            return r;
        }
        if (tile_renderer->get_rasterization_time() != 0.0f) {
            r.error_message = vformat(
                    "The rejected frame still reports a rasterization time (%f ms); rasterization never ran, so it is "
                    "describing the last successful frame.",
                    double(tile_renderer->get_rasterization_time()));
            return r;
        }

        // ---- Phase 3: recovery control. With the flag cleared, frames must publish again. ----
        // Proves the reject is a per-frame decision driven by sorter availability, not a one-way
        // kill switch. The config is back at its defaults, so ensure_resources rebuilds a sorter at
        // the scene's demand on this render (the next frame serial is 1 after the failure, inside
        // the backoff window, so without this flag flip the production retry would NOT fire yet --
        // which is what makes the accessor necessary here).
        sort_resources.sorter_available = true;
        params.frame_serial = FIRST_FRAME_SERIAL + 2u;
        RID recovered_output = tile_renderer->render(p_rd, params);
        if (!recovered_output.is_valid()) {
            r.error_message = "Recovery control failed: with sorter_available restored and the default sorter config, "
                              "render() still published nothing. The reject is not recovering, which would black-screen "
                              "the renderer.";
            return r;
        }
        // Healthy control: a published frame with a working sorter moves neither counter.
        if (tile_renderer->get_unsorted_composite_frames() != unsorted_before) {
            r.error_message = "The recovered, published frame was counted as UNSORTED with a working sorter.";
            return r;
        }
        if (!sort_resources.sorter.is_valid()) {
            r.error_message = "Recovery control is vacuous: no sorter was rebuilt, so the recovered frame did not prove "
                              "the sorted path came back.";
            return r;
        }
        if (tile_renderer->get_global_composite_rejected_frames() != rejected_after) {
            r.error_message = vformat(
                    "The recovered frame was ALSO counted as rejected (%d -> %d) even though it published.",
                    int(rejected_after), int(tile_renderer->get_global_composite_rejected_frames()));
            return r;
        }
        // The timing invalidation must clear timings for rejected frames only, not wedge them at 0.
        if (!(tile_renderer->get_tile_assignment_time() > 0.0f) || !(tile_renderer->get_rasterization_time() > 0.0f)) {
            r.error_message = vformat(
                    "The recovered, PUBLISHED frame reports no stage timings (assignment=%f raster=%f).",
                    double(tile_renderer->get_tile_assignment_time()), double(tile_renderer->get_rasterization_time()));
            return r;
        }

        // A failed raster stage must reject a new frame after a good output
        // exists. Prove actual fragment and compute execution: ForceOn can fall
        // back, so a policy request alone is not a compute coverage premise.
        for (int path = 0; path < 2; ++path) {
            params.compute_raster_policy = path == 0 ? GaussianSplatting::ComputeRasterPolicy::ForceOff : GaussianSplatting::ComputeRasterPolicy::ForceOn;
            const bool expect_compute = path == 1;
            auto recorded_once = [&](const auto &before) {
                const auto &after = tile_renderer->_test_raster_metrics();
                return after.last_raster_used_compute == expect_compute &&
                        after.compute_raster_frames == before.compute_raster_frames + (expect_compute ? 1 : 0) &&
                        after.fragment_raster_frames == before.fragment_raster_frames + (expect_compute ? 0 : 1);
            };
            const auto control_before = tile_renderer->_test_raster_metrics();
            params.frame_serial++;
            if (!tile_renderer->render(p_rd, params).is_valid() || !recorded_once(control_before)) {
                r.error_message = vformat("Required %s raster control did not execute; both stages require qualified GPU support.", expect_compute ? "compute" : "fragment");
                return r;
            }
            for (int failure_mode = 1; failure_mode <= 3; ++failure_mode) {
                const auto failure_before = tile_renderer->_test_raster_metrics();
                params.frame_serial++;
                tile_renderer->_test_fail_next_raster_dispatch(failure_mode);
                RID rejected_raster = tile_renderer->render(p_rd, params);
                if (tile_renderer->_test_raster_failure_pending()) {
                    r.error_message = "Raster failure premise not reached; an earlier stage rejected the frame.";
                    return r;
                }
                if (rejected_raster.is_valid()) {
                    r.error_message = "Failed raster dispatch published a stale output as a valid new frame.";
                    return r;
                }
                const auto &failure_after = tile_renderer->_test_raster_metrics();
                if (failure_after.compute_raster_frames != failure_before.compute_raster_frames ||
                        failure_after.fragment_raster_frames != failure_before.fragment_raster_frames) {
                    r.error_message = "Failed raster dispatch incremented a recorded-frame counter.";
                    return r;
                }
                const auto recovery_before = failure_after;
                params.frame_serial++;
                if (!tile_renderer->render(p_rd, params).is_valid() || !recorded_once(recovery_before)) {
                    r.error_message = "Raster publication did not recover through the required stage after the injected resource failure.";
                    return r;
                }
            }
        }

        r.passed = true;
        return r;
    }();

    free_scene();
    return result;
}

TileRendererRegressionTest::TestResult TileRendererRegressionTest::test_sorter_unavailable_retries_and_recovers(RenderingDevice *p_rd) {
    // #586 PR 2 on-GPU proof: the tile sorter's "unavailable" state is a RETRY state on the
    // shared GPU-003 backoff, not a latch.
    //
    // At the base of this change TileGlobalSortResources::ensure_resources() never called
    // create_sorter() again once disable_sorter() had cleared sorter_available: the only
    // creation branch sat behind `else if`, so one failure -- a refused grow, a transient
    // allocation failure -- left the renderer with no sorter until reset_state(), i.e. every
    // translucent frame rejected (#976) for the rest of the session. The PR-1 case above
    // proves the reject; it has to clear the latch THROUGH THE TEST ACCESSOR to show the
    // sorted path can come back. This case removes that intervention: after the same real
    // failure, the production code must rebuild the sorter by itself, and it must do so on
    // the policy's schedule -- not before the backoff window has elapsed (the rate bound
    // that keeps a persistent failure from becoming an allocation/compile storm) and not
    // later than it (the retry that ends the episode).
    //
    // The frame serial is driven explicitly through RenderParams::frame_serial, so the
    // backoff window is measured in exactly the frames the policy counts; no wall clock,
    // no machine-speed dependence.
    //
    // Phases:
    //   1-2. FIRST CREATION REFUSED through the production path -- the same refused capacity
    //      as the PR-1 case (34M records at radix 8 x wg 64 x 64-bit keys is above the
    //      RenderingDevice 32-bit buffer limit), requested before any sorter exists. Since
    //      #586 PR 3 a refused GROW keeps a working sorter, so "no sorter" is reached the way
    //      production reaches it: the first creation failing. Premises: no sorter,
    //      sorter_available false, failure count 1, key/value buffers live (so frames reject
    //      at the choke point), failure frame stamped with the explicit serial.
    //   3. INSIDE THE BACKOFF WINDOW -- render frames failure+1 .. failure+backoff-1 with the
    //      DEFAULT configuration restored: every one must be rejected, and no sorter may be
    //      rebuilt. A retry gate that fires every frame (the M2 mutation) goes RED here.
    //   4. AT failure+backoff -- ensure_resources() is driven (through the production
    //      function) at the SAME capacity the buffers were sized for, which fits again now
    //      that the default configuration is back: the retry must succeed and KEEP the
    //      existing key/value/tile buffers -- a transient failure recovers at an unchanged
    //      capacity and key layout, and reallocating hundreds of MB under the same pressure
    //      would turn the recovery into another rejected frame (#977 round 2). The episode
    //      must still be OPEN here (failure count 1, recoveries unchanged): resources being
    //      live is not a presented frame (#977 round 3). A deleted retry (the M1 mutation,
    //      also the base behaviour) goes RED here; so does a success path that still
    //      reallocates (M3), and so does an episode closed before publication (M4).
    //   5. PUBLISH -- the next frame publishes with the recovered sorter and the preserved
    //      buffers; only now the episode closes: failure count 0, recoveries +1, the reject
    //      counter unchanged.
    //   6. SECOND EPISODE -- the episode close must also have re-armed the one-shot guard for
    //      disable_sorter()'s root-cause line (sorter_missing_logged), so an independent later
    //      failure logs its own cause instead of only the generic attempt line (#977 round 4).
    //      (Since PR 3 a refused grow keeps the working sorter, so this phase first drops the
    //      live sorter through the accessor and then provokes the real refusal.)
    //      The guard is the sole gate of that line and is set only inside the branch that
    //      emits it, so its transitions ARE the emission: false after the close, true again
    //      after the second episode's first failure. A close that leaves it set (the M5
    //      mutation, also the round-3 behaviour) goes RED here.
    TestResult result;

    Error err = tile_renderer->initialize(p_rd, Vector2i(TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT), TEST_TILE_SIZE);
    if (err != OK) {
        result.error_message = "Failed to initialize tile renderer for the #586 sorter-retry test";
        return result;
    }

    const uint32_t splat_count = 4096u;
    const uint32_t REFUSED_CAPACITY = 34000000u;
    const uint64_t FIRST_FRAME_SERIAL = 1000u;

    Vector<Gaussian> gaussians = generate_test_gaussians(splat_count);
    RID gaussian_buffer = create_test_gaussian_buffer(p_rd, gaussians);
    RID sorted_indices = create_test_sorted_indices(p_rd, splat_count);
    InstancePipelineTestInputs instance_inputs = create_instance_pipeline_test_inputs(p_rd, splat_count);
    auto free_scene = [&]() {
        if (gaussian_buffer.is_valid()) {
            p_rd->free(gaussian_buffer);
            gaussian_buffer = RID();
        }
        if (sorted_indices.is_valid()) {
            p_rd->free(sorted_indices);
            sorted_indices = RID();
        }
        instance_inputs.free(p_rd);
    };
    if (!gaussian_buffer.is_valid() || !sorted_indices.is_valid() || !instance_inputs.is_valid()) {
        free_scene();
        result.error_message = "Failed to create scene buffers for the #586 sorter-retry test";
        return result;
    }

    TileRenderer::RenderParams params = make_render_params(gaussian_buffer, sorted_indices, splat_count,
            TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT, TEST_TILE_SIZE);
    bind_instance_pipeline_inputs(params, instance_inputs, splat_count);

    auto &sort_resources = tile_renderer->_test_global_sort_resources();
    ProjectSettings *ps = ProjectSettings::get_singleton();

    result = [&]() -> TestResult {
        TestResult r;

        // ---- Phases 1-2: the renderer's FIRST creation is refused through the production path. ----
        tile_renderer->set_frame_serial(FIRST_FRAME_SERIAL);
        const uint64_t recoveries_before = tile_renderer->get_global_sort_sorter_recoveries();
        if (sort_resources.sorter.is_valid() || tile_renderer->get_global_sort_sorter_init_failure_count() != 0u) {
            r.error_message = "Premise failed: a sorter or a failure count already exists before the first capacity request.";
            return r;
        }
        {
            ProjectSettingGuard preset_guard(ps, GPUSortingConfig::GPU_PRESET_PATH);
            ProjectSettingGuard radix_guard(ps, GPUSortingConfig::RADIX_BITS_PATH);
            ProjectSettingGuard workgroup_guard(ps, GPUSortingConfig::WORKGROUP_SIZE_PATH);
            ProjectSettingGuard key_bits_guard(ps, GPUSortingConfig::KEY_BITS_PATH);
            ProjectSettingGuard overlap_guard(ps, GPUSortingConfig::MAX_OVERLAP_RECORDS_PATH);
            if (ps) {
                ps->set_setting(GPUSortingConfig::GPU_PRESET_PATH, "custom");
                ps->set_setting(GPUSortingConfig::RADIX_BITS_PATH, 8);
                ps->set_setting(GPUSortingConfig::WORKGROUP_SIZE_PATH, 64);
                ps->set_setting(GPUSortingConfig::KEY_BITS_PATH, 64);
                ps->set_setting(GPUSortingConfig::MAX_OVERLAP_RECORDS_PATH, 200000000);
            }
            g_gpu_sorting_config.load_from_project_settings();
            if (GPUSortingConstants::sort_path_allocation_fits_device_size(uint64_t(REFUSED_CAPACITY),
                        g_gpu_sorting_config.radix_bits, g_gpu_sorting_config.workgroup_size, g_gpu_sorting_config.key_bits)) {
                r.error_message = vformat(
                        "Premise failed: %d records at radix_bits=%d workgroup_size=%d key_bits=%d fit the device size limit, "
                        "so no creation failure could be provoked (ProjectSettings present=%s).",
                        int(REFUSED_CAPACITY), int(g_gpu_sorting_config.radix_bits), int(g_gpu_sorting_config.workgroup_size),
                        int(g_gpu_sorting_config.key_bits), ps ? "true" : "false");
                return r;
            }
            tile_renderer->_test_ensure_global_sort_resources(REFUSED_CAPACITY);
        }
        g_gpu_sorting_config.load_from_project_settings();

        if (sort_resources.sorter.is_valid() || sort_resources.sorter_available) {
            r.error_message = "Premise failed: the refused capacity request did not disable the global-composite sorter.";
            return r;
        }
        if (tile_renderer->get_global_sort_sorter_init_failure_count() != 1u) {
            r.error_message = vformat(
                    "Premise failed: after one refused creation the failure count is %d, expected 1; the failure was "
                    "not recorded, so no backoff schedule exists to test.",
                    int(tile_renderer->get_global_sort_sorter_init_failure_count()));
            return r;
        }
        if (!sort_resources.keys_buffer.is_valid() || !sort_resources.values_buffer.is_valid() ||
                !sort_resources.tile_ranges_buffer.is_valid() || !sort_resources.indirect_dispatch_buffer.is_valid()) {
            r.error_message = "Premise failed: the key/value/tile/indirect sort buffers are not all live after the failure, so "
                              "frames would exit at the pre-binning check rather than the choke point (out of VRAM?).";
            return r;
        }
        const uint64_t failure_frame = sort_resources.last_sorter_init_failure_frame;
        if (failure_frame != FIRST_FRAME_SERIAL) {
            r.error_message = vformat(
                    "Premise failed: the failure was stamped with frame %d, expected the healthy frame's serial %d; the "
                    "backoff window below would be measured from the wrong frame.",
                    int(failure_frame), int(FIRST_FRAME_SERIAL));
            return r;
        }
        const uint64_t backoff = GaussianSplatting::sorter_init_backoff_frames(1u);
        if (backoff < 2u) {
            r.error_message = vformat("Premise failed: the first backoff is %d frames, too short to observe a window.", int(backoff));
            return r;
        }

        // ---- Phase 3: inside the backoff window, every frame rejects and nothing is rebuilt. ----
        const uint64_t rejected_before_window = tile_renderer->get_global_composite_rejected_frames();
        uint64_t frames_in_window = 0;
        for (uint64_t serial = failure_frame + 1u; serial < failure_frame + backoff; serial++) {
            params.frame_serial = serial;
            RID output = tile_renderer->render(p_rd, params);
            frames_in_window++;
            if (sort_resources.sorter.is_valid() || sort_resources.sorter_available) {
                r.error_message = vformat(
                        "RATE BOUND VIOLATED: a sorter was rebuilt at frame %d, only %d frame(s) after the failure at %d, "
                        "inside the %d-frame backoff window. A persistent failure would be re-attempted every frame.",
                        int(serial), int(serial - failure_frame), int(failure_frame), int(backoff));
                return r;
            }
            if (output.is_valid()) {
                r.error_message = vformat(
                        "Frame %d inside the backoff window PUBLISHED with no sorter (%d frame(s) after the failure).",
                        int(serial), int(serial - failure_frame));
                return r;
            }
        }
        if (tile_renderer->get_global_composite_rejected_frames() != rejected_before_window + frames_in_window) {
            r.error_message = vformat(
                    "Inside the backoff window %d frames were rendered but global_composite_rejected_frames moved %d -> %d.",
                    int(frames_in_window), int(rejected_before_window), int(tile_renderer->get_global_composite_rejected_frames()));
            return r;
        }

        // ---- Phase 4: at failure+backoff the production code rebuilds at the same capacity and keeps the buffers. ----
        const RID keys_before = sort_resources.keys_buffer;
        const RID values_before = sort_resources.values_buffer;
        const RID ranges_before = sort_resources.tile_ranges_buffer;
        const RID indirect_before = sort_resources.indirect_dispatch_buffer;
        const uint32_t capacity_before = sort_resources.capacity;
        const uint64_t rejected_before_retry = tile_renderer->get_global_composite_rejected_frames();
        tile_renderer->set_frame_serial(failure_frame + backoff);
        tile_renderer->_test_ensure_global_sort_resources(REFUSED_CAPACITY);
        if (!sort_resources.sorter.is_valid() || !sort_resources.sorter_available) {
            r.error_message = vformat(
                    "#586 RETRY REGRESSION: %d frames after the creation failure (backoff %d) the renderer still has no "
                    "global-composite sorter (sorter_valid=%s sorter_available=%s failures=%d). The unavailable state "
                    "latched; translucent frames stay rejected for the session.",
                    int(backoff), int(backoff), sort_resources.sorter.is_valid() ? "true" : "false",
                    sort_resources.sorter_available ? "true" : "false",
                    int(tile_renderer->get_global_sort_sorter_init_failure_count()));
            return r;
        }
        if (sort_resources.capacity != capacity_before) {
            r.error_message = vformat(
                    "Premise failed: the retry changed the sort capacity (%d -> %d); this phase is about a recovery at an "
                    "unchanged capacity, so the buffer-preservation assertion below would not apply.",
                    int(capacity_before), int(sort_resources.capacity));
            return r;
        }
        if (sort_resources.keys_buffer != keys_before || sort_resources.values_buffer != values_before ||
                sort_resources.tile_ranges_buffer != ranges_before || sort_resources.indirect_dispatch_buffer != indirect_before) {
            r.error_message = vformat(
                    "BUFFER CHURN: a retry that succeeded at the unchanged capacity %d and key layout freed and reallocated "
                    "the sort buffers (keys %s, values %s, ranges %s, indirect %s). Under the VRAM pressure that caused the "
                    "failure, that reallocation is what turns a recovery into another rejected frame.",
                    int(capacity_before),
                    sort_resources.keys_buffer != keys_before ? "changed" : "kept",
                    sort_resources.values_buffer != values_before ? "changed" : "kept",
                    sort_resources.tile_ranges_buffer != ranges_before ? "changed" : "kept",
                    sort_resources.indirect_dispatch_buffer != indirect_before ? "changed" : "kept");
            return r;
        }
        // Resources are back, but nothing has been PRESENTED yet: the episode must still be open.
        if (tile_renderer->get_global_sort_sorter_init_failure_count() != 1u ||
                tile_renderer->get_global_sort_sorter_recoveries() != recoveries_before) {
            r.error_message = vformat(
                    "PREMATURE RECOVERY: the sorter and buffers were rebuilt but no frame has been published, yet the "
                    "episode was closed (failures=%d, recoveries %d -> %d). Telemetry must not report a recovery the user "
                    "has not seen -- the uniform-set, tile-range and raster stages can still fail after this point.",
                    int(tile_renderer->get_global_sort_sorter_init_failure_count()),
                    int(recoveries_before), int(tile_renderer->get_global_sort_sorter_recoveries()));
            return r;
        }

        // ---- Phase 5: the next frame publishes with the recovered sorter; only now the episode closes. ----
        params.frame_serial = failure_frame + backoff + 1u;
        RID steady_output = tile_renderer->render(p_rd, params);
        if (!steady_output.is_valid()) {
            r.error_message = "The frame after the resource recovery did not publish.";
            return r;
        }
        if (!sort_resources.sorter.is_valid() || sort_resources.keys_buffer != keys_before ||
                tile_renderer->get_global_composite_rejected_frames() != rejected_before_retry) {
            r.error_message = vformat(
                    "The published frame after the recovery did not keep the recovered state (sorter_valid=%s keys_kept=%s rejected %d -> %d).",
                    sort_resources.sorter.is_valid() ? "true" : "false",
                    sort_resources.keys_buffer == keys_before ? "true" : "false",
                    int(rejected_before_retry), int(tile_renderer->get_global_composite_rejected_frames()));
            return r;
        }
        if (tile_renderer->get_global_sort_sorter_init_failure_count() != 0u) {
            r.error_message = vformat(
                    "A sorted frame was published after the failure but the failure count is still %d; the episode was "
                    "not closed, so the next failure would start from a longer backoff than it should.",
                    int(tile_renderer->get_global_sort_sorter_init_failure_count()));
            return r;
        }
        if (tile_renderer->get_global_sort_sorter_recoveries() != recoveries_before + 1u) {
            r.error_message = vformat(
                    "A sorted frame was published after the failure but global_sort_sorter_recoveries went %d -> %d "
                    "(expected +1); the recovery is invisible in telemetry.",
                    int(recoveries_before), int(tile_renderer->get_global_sort_sorter_recoveries()));
            return r;
        }

        // ---- Phase 6: a second, independent episode must surface its own root cause. ----
        if (sort_resources.sorter_missing_logged) {
            r.error_message = "LOG GUARD NOT RESET: the episode closed (failure count 0, recovery counted) but "
                              "sorter_missing_logged is still set, so the next episode's disable_sorter() root-cause "
                              "line would be suppressed: the log would report the first degradation and go quiet while "
                              "the counters keep moving.";
            return r;
        }
        {
            ProjectSettingGuard preset_guard2(ps, GPUSortingConfig::GPU_PRESET_PATH);
            ProjectSettingGuard radix_guard2(ps, GPUSortingConfig::RADIX_BITS_PATH);
            ProjectSettingGuard workgroup_guard2(ps, GPUSortingConfig::WORKGROUP_SIZE_PATH);
            ProjectSettingGuard key_bits_guard2(ps, GPUSortingConfig::KEY_BITS_PATH);
            ProjectSettingGuard overlap_guard2(ps, GPUSortingConfig::MAX_OVERLAP_RECORDS_PATH);
            if (ps) {
                ps->set_setting(GPUSortingConfig::GPU_PRESET_PATH, "custom");
                ps->set_setting(GPUSortingConfig::RADIX_BITS_PATH, 8);
                ps->set_setting(GPUSortingConfig::WORKGROUP_SIZE_PATH, 64);
                ps->set_setting(GPUSortingConfig::KEY_BITS_PATH, 64);
                ps->set_setting(GPUSortingConfig::MAX_OVERLAP_RECORDS_PATH, 200000000);
            }
            g_gpu_sorting_config.load_from_project_settings();
            // Since #586 PR 3 a refused GROW keeps the working sorter (its own episode kind),
            // so a second NO-SORTER episode must start from a missing sorter: drop the live
            // one through the accessor (the state a device-side loss leaves) and let the
            // real size-preflight refusal open the episode. The refusal, its accounting and
            // its root-cause line are all production code.
            sort_resources.sorter->shutdown();
            sort_resources.sorter.unref();
            tile_renderer->set_frame_serial(failure_frame + backoff + 2u);
            tile_renderer->_test_ensure_global_sort_resources(REFUSED_CAPACITY);
        }
        g_gpu_sorting_config.load_from_project_settings();
        if (sort_resources.sorter.is_valid() || sort_resources.sorter_available ||
                tile_renderer->get_global_sort_sorter_init_failure_count() != 1u) {
            r.error_message = vformat(
                    "Premise failed: the second refused grow did not open a new episode (sorter_valid=%s "
                    "sorter_available=%s failures=%d, expected an unavailable sorter with failure count 1).",
                    sort_resources.sorter.is_valid() ? "true" : "false",
                    sort_resources.sorter_available ? "true" : "false",
                    int(tile_renderer->get_global_sort_sorter_init_failure_count()));
            return r;
        }
        if (!sort_resources.sorter_missing_logged) {
            r.error_message = "The second episode's first failure did not set sorter_missing_logged, i.e. disable_sorter() "
                              "did not take the branch that emits the root-cause line.";
            return r;
        }

        r.passed = true;
        return r;
    }();

    free_scene();
    return result;
}

TileRendererRegressionTest::TestResult TileRendererRegressionTest::test_failed_grow_keeps_working_sorter(RenderingDevice *p_rd) {
    // #586 PR 3 on-GPU proof: a grow that cannot build its replacement keeps the WORKING
    // sorter, and the pending grow is retried on the shared backoff.
    //
    // At the base of this change TileGlobalSortResources::ensure_resources() shut down and
    // unref'd the live sorter BEFORE the preflights and create_sorter() ran for a grow (the
    // `must_recreate` block), so a grow that failed at the one moment it is likely to fail
    // (VRAM pressure) traded a working, slightly-too-small sorter for a missing one: every
    // translucent frame rejected (#976) until the no-sorter retry (#977). The optional shrink
    // already built before retiring; this change makes the grow do the same.
    //
    // The failure is provoked through the production path exactly as in the PR-1/PR-2 cases:
    // the refusing configuration (radix 8 x wg 64 x 64-bit keys) makes a 34M-record request
    // fail the allocation-free size preflight. The frame serial is driven explicitly.
    //
    // Phases:
    //   1. HEALTHY CONTROL -- publishes; sorter live at the scene's capacity C; sorter object
    //      identity and key-buffer RID captured.
    //   2. REFUSED GROW -- request 34M under the refusing config. The working sorter must
    //      SURVIVE: same object, still available, capacity still C, key buffer unchanged, grow
    //      failure count 1, no-sorter failure count still 0. Base: the sorter is gone -> RED.
    //   3. FRAMES KEEP PUBLISHING -- with the default config restored, a frame at the scene's
    //      demand publishes (base: rejected); the reject counter does not move.
    //   4. RATE BOUND -- inside the backoff window a second refused grow request must not be
    //      attempted (grow failure count still 1, sorter untouched).
    //   5. GROW SUCCEEDS -- at failure+backoff the same 34M request under the default config
    //      builds the replacement: a different sorter object at capacity 34M, buffers
    //      reallocated (key RID changed), the old sorter retired only now. The grow episode
    //      stays OPEN (grow failure count still 1, recoveries unchanged) until the next frame
    //      has PUBLISHED through the replacement and its enlarged buffers; only then grow
    //      failure count 0 and grow recoveries +1 (#982 review round 2, mirroring #977's
    //      no-sorter episode close).
    TestResult result;

    Error err = tile_renderer->initialize(p_rd, Vector2i(TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT), TEST_TILE_SIZE);
    if (err != OK) {
        result.error_message = "Failed to initialize tile renderer for the #586 failed-grow test";
        return result;
    }

    const uint32_t splat_count = 4096u;
    const uint32_t REFUSED_CAPACITY = 34000000u;
    const uint64_t FIRST_FRAME_SERIAL = 5000u;

    Vector<Gaussian> gaussians = generate_test_gaussians(splat_count);
    RID gaussian_buffer = create_test_gaussian_buffer(p_rd, gaussians);
    RID sorted_indices = create_test_sorted_indices(p_rd, splat_count);
    InstancePipelineTestInputs instance_inputs = create_instance_pipeline_test_inputs(p_rd, splat_count);
    auto free_scene = [&]() {
        if (gaussian_buffer.is_valid()) {
            p_rd->free(gaussian_buffer);
            gaussian_buffer = RID();
        }
        if (sorted_indices.is_valid()) {
            p_rd->free(sorted_indices);
            sorted_indices = RID();
        }
        instance_inputs.free(p_rd);
    };
    if (!gaussian_buffer.is_valid() || !sorted_indices.is_valid() || !instance_inputs.is_valid()) {
        free_scene();
        result.error_message = "Failed to create scene buffers for the #586 failed-grow test";
        return result;
    }

    TileRenderer::RenderParams params = make_render_params(gaussian_buffer, sorted_indices, splat_count,
            TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT, TEST_TILE_SIZE);
    bind_instance_pipeline_inputs(params, instance_inputs, splat_count);

    auto &sort_resources = tile_renderer->_test_global_sort_resources();
    ProjectSettings *ps = ProjectSettings::get_singleton();

    // Drives ensure_resources() at REFUSED_CAPACITY under the refusing configuration, with
    // the settings restored (and the global config re-synced) before returning.
    auto request_refused_grow = [&](uint64_t p_frame_serial) {
        ProjectSettingGuard preset_guard(ps, GPUSortingConfig::GPU_PRESET_PATH);
        ProjectSettingGuard radix_guard(ps, GPUSortingConfig::RADIX_BITS_PATH);
        ProjectSettingGuard workgroup_guard(ps, GPUSortingConfig::WORKGROUP_SIZE_PATH);
        ProjectSettingGuard key_bits_guard(ps, GPUSortingConfig::KEY_BITS_PATH);
        ProjectSettingGuard overlap_guard(ps, GPUSortingConfig::MAX_OVERLAP_RECORDS_PATH);
        if (ps) {
            ps->set_setting(GPUSortingConfig::GPU_PRESET_PATH, "custom");
            ps->set_setting(GPUSortingConfig::RADIX_BITS_PATH, 8);
            ps->set_setting(GPUSortingConfig::WORKGROUP_SIZE_PATH, 64);
            ps->set_setting(GPUSortingConfig::KEY_BITS_PATH, 64);
            ps->set_setting(GPUSortingConfig::MAX_OVERLAP_RECORDS_PATH, 200000000);
        }
        g_gpu_sorting_config.load_from_project_settings();
        const bool refused = !GPUSortingConstants::sort_path_allocation_fits_device_size(uint64_t(REFUSED_CAPACITY),
                g_gpu_sorting_config.radix_bits, g_gpu_sorting_config.workgroup_size, g_gpu_sorting_config.key_bits);
        if (refused) {
            tile_renderer->set_frame_serial(p_frame_serial);
            tile_renderer->_test_ensure_global_sort_resources(REFUSED_CAPACITY);
        }
        return refused;
    };

    result = [&]() -> TestResult {
        TestResult r;

        // ---- Phase 1: healthy control. ----
        params.frame_serial = FIRST_FRAME_SERIAL;
        RID healthy_output = tile_renderer->render(p_rd, params);
        if (!healthy_output.is_valid() || !sort_resources.sorter.is_valid() || !sort_resources.sorter_available) {
            r.error_message = "Healthy control did not publish with a live sorter; the scene setup, not the grow path, is at fault.";
            return r;
        }
        const IGPUSorter *working_sorter = sort_resources.sorter.ptr();
        const uint32_t working_capacity = sort_resources.capacity;
        const RID keys_before = sort_resources.keys_buffer;
        const uint64_t grow_recoveries_before = tile_renderer->get_global_sort_sorter_grow_recoveries();
        if (working_capacity >= REFUSED_CAPACITY) {
            r.error_message = vformat("Premise failed: the healthy capacity %d is not below the refused request %d, so no grow would occur.",
                    int(working_capacity), int(REFUSED_CAPACITY));
            return r;
        }

        // ---- Phase 2: a refused grow must keep the working sorter. ----
        if (!request_refused_grow(FIRST_FRAME_SERIAL)) {
            r.error_message = "Premise failed: the refusing configuration did not make the grow request exceed the device size limit.";
            return r;
        }
        g_gpu_sorting_config.load_from_project_settings();
        if (!sort_resources.sorter.is_valid() || !sort_resources.sorter_available) {
            r.error_message = vformat(
                    "#586 REGRESSION (GROW DESTROYED A WORKING SORTER): a grow to %d that could not build its replacement left "
                    "the renderer with no sorter (sorter_valid=%s sorter_available=%s, no-sorter failures=%d). Every translucent "
                    "frame is now rejected until the no-sorter retry, although a correct sorter at capacity %d existed.",
                    int(REFUSED_CAPACITY), sort_resources.sorter.is_valid() ? "true" : "false",
                    sort_resources.sorter_available ? "true" : "false",
                    int(tile_renderer->get_global_sort_sorter_init_failure_count()), int(working_capacity));
            return r;
        }
        if (sort_resources.sorter.ptr() != working_sorter || sort_resources.capacity != working_capacity ||
                sort_resources.keys_buffer != keys_before) {
            r.error_message = vformat(
                    "The refused grow replaced or resized the working sorter (same_object=%s capacity %d -> %d keys_kept=%s); "
                    "the failed grow must leave the working sorter and its buffers exactly as they were.",
                    sort_resources.sorter.ptr() == working_sorter ? "true" : "false", int(working_capacity),
                    int(sort_resources.capacity), sort_resources.keys_buffer == keys_before ? "true" : "false");
            return r;
        }
        if (tile_renderer->get_global_sort_sorter_grow_failure_count() != 1u ||
                tile_renderer->get_global_sort_sorter_init_failure_count() != 0u) {
            r.error_message = vformat(
                    "The refused grow was not accounted as a grow failure (grow failures=%d, expected 1; no-sorter failures=%d, "
                    "expected 0), so no grow backoff schedule exists and telemetry cannot tell the state apart.",
                    int(tile_renderer->get_global_sort_sorter_grow_failure_count()),
                    int(tile_renderer->get_global_sort_sorter_init_failure_count()));
            return r;
        }
        const uint64_t grow_failure_frame = sort_resources.last_sorter_grow_failure_frame;
        const uint64_t backoff = GaussianSplatting::sorter_init_backoff_frames(1u);

        // ---- Phase 3: frames keep publishing, sorted at the old budget. ----
        const uint64_t rejected_before = tile_renderer->get_global_composite_rejected_frames();
        params.frame_serial = grow_failure_frame + 1u;
        RID kept_output = tile_renderer->render(p_rd, params);
        if (!kept_output.is_valid()) {
            r.error_message = "After the refused grow the next frame did not publish although a working sorter was kept.";
            return r;
        }
        if (tile_renderer->get_global_composite_rejected_frames() != rejected_before) {
            r.error_message = vformat("The frame after the refused grow was counted as rejected (%d -> %d).",
                    int(rejected_before), int(tile_renderer->get_global_composite_rejected_frames()));
            return r;
        }
        if (sort_resources.sorter.ptr() != working_sorter || tile_renderer->get_global_sort_sorter_grow_failure_count() != 1u) {
            r.error_message = "The published frame after the refused grow altered the kept sorter or closed the grow episode prematurely.";
            return r;
        }

        // ---- Phase 4: inside the backoff window the grow must not be re-attempted. ----
        if (!request_refused_grow(grow_failure_frame + 2u)) {
            r.error_message = "Premise failed (phase 4): the refusing configuration did not make the grow request exceed the device size limit.";
            return r;
        }
        g_gpu_sorting_config.load_from_project_settings();
        if (tile_renderer->get_global_sort_sorter_grow_failure_count() != 1u || sort_resources.sorter.ptr() != working_sorter) {
            r.error_message = vformat(
                    "RATE BOUND VIOLATED: a grow was re-attempted %d frame(s) after its failure, inside the %d-frame backoff "
                    "window (grow failures now %d, same sorter object=%s). A persistent failure would be re-attempted every frame.",
                    2, int(backoff), int(tile_renderer->get_global_sort_sorter_grow_failure_count()),
                    sort_resources.sorter.ptr() == working_sorter ? "true" : "false");
            return r;
        }

        // ---- Phase 5: at failure+backoff the grow succeeds under the default config. ----
        tile_renderer->set_frame_serial(grow_failure_frame + backoff);
        tile_renderer->_test_ensure_global_sort_resources(REFUSED_CAPACITY);
        if (!sort_resources.sorter.is_valid() || !sort_resources.sorter_available) {
            r.error_message = "The grow retry at failure+backoff left no sorter.";
            return r;
        }
        if (sort_resources.sorter.ptr() == working_sorter || sort_resources.capacity != REFUSED_CAPACITY) {
            r.error_message = vformat(
                    "The grow retry at failure+backoff did not build the replacement (same_object=%s capacity=%d, expected %d). "
                    "Either the grow was not re-attempted when due or the replacement was not swapped in.",
                    sort_resources.sorter.ptr() == working_sorter ? "true" : "false", int(sort_resources.capacity),
                    int(REFUSED_CAPACITY));
            return r;
        }
        if (sort_resources.keys_buffer == keys_before) {
            r.error_message = "The grow succeeded but the key buffer was not reallocated for the larger capacity.";
            return r;
        }
        if (tile_renderer->get_global_sort_sorter_grow_failure_count() != 1u ||
                tile_renderer->get_global_sort_sorter_grow_recoveries() != grow_recoveries_before) {
            r.error_message = vformat(
                    "#982 ROUND-2 REGRESSION (GROW CLOSED BEFORE PUBLISH): the grow episode was closed as soon as the replacement "
                    "sorter was built (grow failures=%d, grow recoveries %d -> %d), before its enlarged buffers were allocated and "
                    "before any frame went through it; a buffer failure after the build would be reported as a recovery and the "
                    "accumulated backoff lost.",
                    int(tile_renderer->get_global_sort_sorter_grow_failure_count()),
                    int(grow_recoveries_before), int(tile_renderer->get_global_sort_sorter_grow_recoveries()));
            return r;
        }
        params.frame_serial = grow_failure_frame + backoff + 1u;
        RID grown_output = tile_renderer->render(p_rd, params);
        if (!grown_output.is_valid() || tile_renderer->get_global_composite_rejected_frames() != rejected_before) {
            r.error_message = "The first frame after the successful grow did not publish cleanly.";
            return r;
        }
        if (tile_renderer->get_global_sort_sorter_grow_failure_count() != 0u ||
                tile_renderer->get_global_sort_sorter_grow_recoveries() != grow_recoveries_before + 1u) {
            r.error_message = vformat(
                    "A sorted frame was published through the grown sorter but the grow episode was not closed "
                    "(grow failures=%d, grow recoveries %d -> %d).",
                    int(tile_renderer->get_global_sort_sorter_grow_failure_count()),
                    int(grow_recoveries_before), int(tile_renderer->get_global_sort_sorter_grow_recoveries()));
            return r;
        }

        r.passed = true;
        return r;
    }();

    free_scene();
    return result;
}

TileRendererRegressionTest::TestResult TileRendererRegressionTest::test_failed_relayout_leaves_no_mismatched_sorter(RenderingDevice *p_rd) {
    // #586 PR 3, #982 review round 1 (P1): a KEY-LAYOUT change is not a grow.
    //
    // TileRenderer recompiles the binning/raster shaders from _get_effective_sort_key_config()
    // whenever the effective layout changes (_check_pipeline_validity folds it into the shader
    // defines hash, and _ensure_resources() runs before the sort stages), while
    // TileGlobalSortResources sizes its key buffer from ITS OWN key_config (one word per record
    // for 32-bit keys, two for 64-bit). The first cut of PR 3 treated a layout change like a
    // capacity grow and KEPT the old sorter and buffers when the replacement could not be
    // built; the next frame would then write keys in the new layout into buffers sized for the
    // old one -- a 32 -> 64-bit change writes two-word keys past the end of a one-word key
    // buffer. This case drives exactly that change through the production path and asserts
    // that a failed layout change leaves NO sorter (rejected frames, #976), the buffers
    // re-sized for the new layout, and the no-sorter retry (#977) rebuilding at the new layout.
    //
    // Phases (frame serial driven explicitly; settings through guards; the sorting config is
    // re-synced after every change):
    //   1. HEALTHY CONTROL at 32-bit keys (custom preset, tile_bits 16 / depth_bits 16 so the
    //      32-bit layout is actually effective): publishes with a live sorter; sorter object,
    //      capacity C and key-buffer RID captured.
    //   2. PENDING GROW: a refused capacity-only grow (68M records at radix 8 x wg 64 x 32-bit
    //      keys is above the 32-bit buffer limit) keeps the sorter and opens a grow episode
    //      (grow failures 1) -- the state a later layout change must not be held back by.
    //   3. FAILED LAYOUT CHANGE one frame later, inside that grow backoff: the layout becomes
    //      64-bit and the request 34M at radix 8 x wg 64 (refused). The old sorter must be
    //      GONE: no sorter, sorter_available false, no-sorter failure count +1, key_config
    //      already the 64-bit layout, capacity 34M, key buffer reallocated (RID changed), the
    //      grow episode abandoned (grow failures 0, recoveries unchanged). First cut of PR 3:
    //      the 32-bit sorter and its one-word key buffer are kept -> RED.
    //   4. REJECT: the next frame is rejected (no RID published, reject counter +1); nothing
    //      is rendered through the old sorter.
    //   5. RETRY at failure+backoff under the buildable custom defaults (radix 4 x wg 256): a
    //      sorter exists again, at the 64-bit layout and 34M, and the next frame publishes.
    //   6. PENDING GROW AGAIN: a refused 64-bit grow (68M at radix 8 x wg 64) keeps the 34M
    //      sorter and opens a grow episode (grow failures 1).
    //   7. SUCCESSFUL LAYOUT CHANGE (64 -> 32-bit, at the scene's capacity C) with that episode
    //      pending: the replacement is built and is no larger than the retired sorter. The
    //      episode must be ABANDONED, not counted: grow failures 0, grow recoveries unchanged,
    //      also after the next frame publishes. Round-1 head: counted as a grow recovery -> RED
    //      (#982 review round 2).
    TestResult result;

    Error err = tile_renderer->initialize(p_rd, Vector2i(TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT), TEST_TILE_SIZE);
    if (err != OK) {
        result.error_message = "Failed to initialize tile renderer for the #586 failed-relayout test";
        return result;
    }

    const uint32_t splat_count = 4096u;
    // Above the RenderingDevice uint32 buffer limit at radix_bits=8 x workgroup_size=64:
    // 34M records for 64-bit keys (128 B/record histogram), 68M for 32-bit keys (64 B/record);
    // both below max_overlap_records' 200M validation ceiling.
    const uint32_t REFUSED_CAPACITY_64 = 34000000u;
    const uint32_t REFUSED_CAPACITY_32 = 68000000u;
    const uint64_t FIRST_FRAME_SERIAL = 7000u;

    Vector<Gaussian> gaussians = generate_test_gaussians(splat_count);
    RID gaussian_buffer = create_test_gaussian_buffer(p_rd, gaussians);
    RID sorted_indices = create_test_sorted_indices(p_rd, splat_count);
    InstancePipelineTestInputs instance_inputs = create_instance_pipeline_test_inputs(p_rd, splat_count);
    auto free_scene = [&]() {
        if (gaussian_buffer.is_valid()) {
            p_rd->free(gaussian_buffer);
            gaussian_buffer = RID();
        }
        if (sorted_indices.is_valid()) {
            p_rd->free(sorted_indices);
            sorted_indices = RID();
        }
        instance_inputs.free(p_rd);
    };
    if (!gaussian_buffer.is_valid() || !sorted_indices.is_valid() || !instance_inputs.is_valid()) {
        free_scene();
        result.error_message = "Failed to create scene buffers for the #586 failed-relayout test";
        return result;
    }

    TileRenderer::RenderParams params = make_render_params(gaussian_buffer, sorted_indices, splat_count,
            TEST_VIEWPORT_WIDTH, TEST_VIEWPORT_HEIGHT, TEST_TILE_SIZE);
    bind_instance_pipeline_inputs(params, instance_inputs, splat_count);

    auto &sort_resources = tile_renderer->_test_global_sort_resources();
    ProjectSettings *ps = ProjectSettings::get_singleton();

    result = [&]() -> TestResult {
        TestResult r;
        // The key layout is held for the whole case and restored when this lambda returns:
        // the custom preset first (a named preset pins tile_bits/depth_bits to 32/32 and
        // would undo the manual layout), then the layout itself.
        ProjectSettingGuard preset_guard(ps, GPUSortingConfig::GPU_PRESET_PATH);
        ProjectSettingGuard key_bits_guard(ps, GPUSortingConfig::KEY_BITS_PATH);
        ProjectSettingGuard tile_bits_guard(ps, GPUSortingConfig::TILE_BITS_PATH);
        ProjectSettingGuard depth_bits_guard(ps, GPUSortingConfig::DEPTH_BITS_PATH);
        auto set_key_layout = [&](int p_key_bits, int p_tile_bits, int p_depth_bits) {
            if (ps) {
                ps->set_setting(GPUSortingConfig::GPU_PRESET_PATH, "custom");
                ps->set_setting(GPUSortingConfig::KEY_BITS_PATH, p_key_bits);
                ps->set_setting(GPUSortingConfig::TILE_BITS_PATH, p_tile_bits);
                ps->set_setting(GPUSortingConfig::DEPTH_BITS_PATH, p_depth_bits);
            }
            g_gpu_sorting_config.load_from_project_settings();
        };
        // Drives ensure_resources() at p_capacity under the refusing radix/workgroup pair.
        // Those settings (and the overlap ceiling) are restored before returning; the key
        // layout from set_key_layout() stays. The caller re-syncs the config afterwards.
        auto request_refused = [&](uint64_t p_frame_serial, uint32_t p_capacity) {
            ProjectSettingGuard radix_guard(ps, GPUSortingConfig::RADIX_BITS_PATH);
            ProjectSettingGuard workgroup_guard(ps, GPUSortingConfig::WORKGROUP_SIZE_PATH);
            ProjectSettingGuard overlap_guard(ps, GPUSortingConfig::MAX_OVERLAP_RECORDS_PATH);
            if (ps) {
                ps->set_setting(GPUSortingConfig::RADIX_BITS_PATH, 8);
                ps->set_setting(GPUSortingConfig::WORKGROUP_SIZE_PATH, 64);
                ps->set_setting(GPUSortingConfig::MAX_OVERLAP_RECORDS_PATH, 200000000);
            }
            g_gpu_sorting_config.load_from_project_settings();
            const bool refused = !GPUSortingConstants::sort_path_allocation_fits_device_size(uint64_t(p_capacity),
                    g_gpu_sorting_config.radix_bits, g_gpu_sorting_config.workgroup_size, g_gpu_sorting_config.key_bits);
            if (refused) {
                tile_renderer->set_frame_serial(p_frame_serial);
                tile_renderer->_test_ensure_global_sort_resources(p_capacity);
            }
            return refused;
        };

        // ---- Phase 1: healthy control at the 32-bit layout. ----
        set_key_layout(32, 16, 16);
        if (g_gpu_sorting_config.key_bits != 32) {
            r.error_message = vformat(
                    "Premise failed: the sorting config did not take the 32-bit layout (key_bits=%d, ProjectSettings present=%s).",
                    int(g_gpu_sorting_config.key_bits), ps ? "true" : "false");
            return r;
        }
        params.frame_serial = FIRST_FRAME_SERIAL;
        RID healthy_output = tile_renderer->render(p_rd, params);
        if (!healthy_output.is_valid() || !sort_resources.sorter.is_valid() || !sort_resources.sorter_available) {
            r.error_message = "Healthy control at 32-bit keys did not publish with a live sorter; the scene setup or the "
                              "32-bit key path, not the layout-change path, is at fault.";
            return r;
        }
        if (sort_resources.key_config.key_bits != 32) {
            r.error_message = vformat(
                    "Premise failed: the live sorter's effective layout is %d-bit, not 32-bit (the renderer fell back), so "
                    "no key-width change could be provoked.",
                    int(sort_resources.key_config.key_bits));
            return r;
        }
        const IGPUSorter *sorter_32 = sort_resources.sorter.ptr();
        const uint32_t capacity_32 = sort_resources.capacity;
        const RID keys_32 = sort_resources.keys_buffer;
        const uint64_t init_failures_before = tile_renderer->get_global_sort_sorter_init_failure_count();
        const uint64_t grow_recoveries_before = tile_renderer->get_global_sort_sorter_grow_recoveries();
        if (capacity_32 >= REFUSED_CAPACITY_32) {
            r.error_message = vformat("Premise failed: the healthy capacity %d is not below the refused request %d, so no grow would occur.",
                    int(capacity_32), int(REFUSED_CAPACITY_32));
            return r;
        }

        // ---- Phase 2: a refused capacity-only grow keeps the sorter and opens a grow episode. ----
        if (!request_refused(FIRST_FRAME_SERIAL, REFUSED_CAPACITY_32)) {
            r.error_message = "Premise failed (phase 2): the refusing configuration did not make the 32-bit grow request exceed the device size limit.";
            return r;
        }
        g_gpu_sorting_config.load_from_project_settings();
        if (sort_resources.sorter.ptr() != sorter_32 || !sort_resources.sorter_available ||
                tile_renderer->get_global_sort_sorter_grow_failure_count() != 1u) {
            r.error_message = vformat(
                    "Premise failed (phase 2): the refused 32-bit capacity grow did not keep the sorter and open a grow episode "
                    "(same_object=%s available=%s grow failures=%d); the capacity-grow path this case builds on is broken.",
                    sort_resources.sorter.ptr() == sorter_32 ? "true" : "false",
                    sort_resources.sorter_available ? "true" : "false",
                    int(tile_renderer->get_global_sort_sorter_grow_failure_count()));
            return r;
        }
        const uint64_t grow_failure_frame = sort_resources.last_sorter_grow_failure_frame;

        // ---- Phase 3: a failed key-layout change, inside the grow backoff, must retire the old sorter. ----
        set_key_layout(64, 32, 32);
        const uint64_t relayout_frame = grow_failure_frame + 1u;
        if (!request_refused(relayout_frame, REFUSED_CAPACITY_64)) {
            r.error_message = "Premise failed (phase 3): the refusing configuration did not make the 64-bit request exceed the device size limit.";
            return r;
        }
        g_gpu_sorting_config.load_from_project_settings();
        if (sort_resources.sorter.is_valid() || sort_resources.sorter_available) {
            r.error_message = vformat(
                    "#982 REVIEW REGRESSION (MISMATCHED SORTER KEPT): a key-layout change (32 -> 64-bit keys) whose replacement "
                    "could not be built kept the old sorter (same_object=%s sorter_available=%s key_config.key_bits=%d "
                    "capacity=%d, no-sorter failures=%d, grow failures=%d). The binning shaders already compile for the new "
                    "layout, so the next frame would write two-word keys into the one-word key buffer.",
                    sort_resources.sorter.ptr() == sorter_32 ? "true" : "false",
                    sort_resources.sorter_available ? "true" : "false", int(sort_resources.key_config.key_bits),
                    int(sort_resources.capacity), int(tile_renderer->get_global_sort_sorter_init_failure_count()),
                    int(tile_renderer->get_global_sort_sorter_grow_failure_count()));
            return r;
        }
        if (sort_resources.key_config.key_bits != 64 || sort_resources.key_config.tile_bits != 32 ||
                sort_resources.key_config.depth_bits != 32) {
            r.error_message = vformat(
                    "After the failed layout change the sort resources still carry the old layout (key_bits=%d tile_bits=%d "
                    "depth_bits=%d); the buffers would be sized for it while the shaders write the new one.",
                    int(sort_resources.key_config.key_bits), int(sort_resources.key_config.tile_bits),
                    int(sort_resources.key_config.depth_bits));
            return r;
        }
        if (sort_resources.capacity != REFUSED_CAPACITY_64 || !sort_resources.keys_buffer.is_valid() ||
                sort_resources.keys_buffer == keys_32) {
            r.error_message = vformat(
                    "After the failed layout change the key buffer was not reallocated for the new layout and capacity "
                    "(capacity=%d expected %d, keys_valid=%s, keys_reallocated=%s).",
                    int(sort_resources.capacity), int(REFUSED_CAPACITY_64),
                    sort_resources.keys_buffer.is_valid() ? "true" : "false",
                    sort_resources.keys_buffer != keys_32 ? "true" : "false");
            return r;
        }
        if (tile_renderer->get_global_sort_sorter_init_failure_count() != init_failures_before + 1u) {
            r.error_message = vformat(
                    "The failed layout change was not accounted as a no-sorter failure (%d -> %d), so no retry schedule exists.",
                    int(init_failures_before), int(tile_renderer->get_global_sort_sorter_init_failure_count()));
            return r;
        }
        if (tile_renderer->get_global_sort_sorter_grow_failure_count() != 0u ||
                tile_renderer->get_global_sort_sorter_grow_recoveries() != grow_recoveries_before) {
            r.error_message = vformat(
                    "The grow episode of the retired sorter was not abandoned (grow failures=%d, grow recoveries %d -> %d); "
                    "a fresh sorter's first grow would inherit a stale schedule and its success be reported as a recovery.",
                    int(tile_renderer->get_global_sort_sorter_grow_failure_count()),
                    int(grow_recoveries_before), int(tile_renderer->get_global_sort_sorter_grow_recoveries()));
            return r;
        }
        const uint64_t failure_frame = sort_resources.last_sorter_init_failure_frame;
        if (failure_frame != relayout_frame) {
            r.error_message = vformat(
                    "Premise failed: the no-sorter failure was stamped at frame %d, expected %d, so the backoff window below "
                    "would be measured from the wrong frame.",
                    int(failure_frame), int(relayout_frame));
            return r;
        }
        const uint64_t backoff = GaussianSplatting::sorter_init_backoff_frames(1u);

        // ---- Phase 4: the next frame is rejected, never rendered through a mismatched sorter. ----
        const uint64_t rejected_before = tile_renderer->get_global_composite_rejected_frames();
        params.frame_serial = failure_frame + 1u;
        RID rejected_output = tile_renderer->render(p_rd, params);
        if (rejected_output.is_valid() || tile_renderer->get_global_composite_rejected_frames() != rejected_before + 1u) {
            r.error_message = vformat("The frame after the failed layout change was not rejected (published=%s, rejected %d -> %d).",
                    rejected_output.is_valid() ? "true" : "false", int(rejected_before),
                    int(tile_renderer->get_global_composite_rejected_frames()));
            return r;
        }
        if (sort_resources.sorter.is_valid()) {
            r.error_message = "A sorter was rebuilt inside the backoff window after the failed layout change.";
            return r;
        }

        // ---- Phase 5: the no-sorter retry rebuilds at the NEW layout; the next frame publishes. ----
        tile_renderer->set_frame_serial(failure_frame + backoff);
        tile_renderer->_test_ensure_global_sort_resources(REFUSED_CAPACITY_64);
        if (!sort_resources.sorter.is_valid() || !sort_resources.sorter_available ||
                sort_resources.key_config.key_bits != 64 || sort_resources.capacity != REFUSED_CAPACITY_64) {
            r.error_message = vformat(
                    "The retry at failure+backoff did not rebuild at the 64-bit layout (sorter_valid=%s available=%s key_bits=%d "
                    "capacity=%d expected %d).",
                    sort_resources.sorter.is_valid() ? "true" : "false", sort_resources.sorter_available ? "true" : "false",
                    int(sort_resources.key_config.key_bits), int(sort_resources.capacity), int(REFUSED_CAPACITY_64));
            return r;
        }
        params.frame_serial = failure_frame + backoff + 1u;
        RID recovered_output = tile_renderer->render(p_rd, params);
        if (!recovered_output.is_valid() || tile_renderer->get_global_composite_rejected_frames() != rejected_before + 1u) {
            r.error_message = "The first frame after the rebuilt 64-bit sorter did not publish cleanly.";
            return r;
        }

        // ---- Phase 6: a refused 64-bit grow opens a grow episode on the rebuilt sorter. ----
        const IGPUSorter *sorter_64 = sort_resources.sorter.ptr();
        const uint64_t recoveries_before_relayout = tile_renderer->get_global_sort_sorter_grow_recoveries();
        // Above the 32-bit buffer limit at radix 8 x wg 64 x 64-bit keys (128 B/record), below the 200M ceiling.
        const uint32_t REFUSED_GROW_64 = 68000000u;
        if (!request_refused(failure_frame + backoff + 2u, REFUSED_GROW_64)) {
            r.error_message = "Premise failed (phase 6): the refusing configuration did not make the 64-bit grow request exceed the device size limit.";
            return r;
        }
        g_gpu_sorting_config.load_from_project_settings();
        if (sort_resources.sorter.ptr() != sorter_64 || !sort_resources.sorter_available ||
                tile_renderer->get_global_sort_sorter_grow_failure_count() != 1u) {
            r.error_message = vformat(
                    "Premise failed (phase 6): the refused 64-bit grow did not keep the sorter and open a grow episode "
                    "(same_object=%s available=%s grow failures=%d).",
                    sort_resources.sorter.ptr() == sorter_64 ? "true" : "false",
                    sort_resources.sorter_available ? "true" : "false",
                    int(tile_renderer->get_global_sort_sorter_grow_failure_count()));
            return r;
        }

        // ---- Phase 7: a SUCCESSFUL layout change with that episode pending abandons it; it is not a grow recovery. ----
        set_key_layout(32, 16, 16);
        tile_renderer->set_frame_serial(failure_frame + backoff + 3u);
        tile_renderer->_test_ensure_global_sort_resources(capacity_32);
        if (!sort_resources.sorter.is_valid() || !sort_resources.sorter_available || sort_resources.sorter.ptr() == sorter_64 ||
                sort_resources.key_config.key_bits != 32) {
            r.error_message = vformat(
                    "Premise failed (phase 7): the 64 -> 32-bit layout change at capacity %d did not build a replacement "
                    "(sorter_valid=%s available=%s same_object=%s key_bits=%d).",
                    int(capacity_32), sort_resources.sorter.is_valid() ? "true" : "false",
                    sort_resources.sorter_available ? "true" : "false",
                    sort_resources.sorter.ptr() == sorter_64 ? "true" : "false", int(sort_resources.key_config.key_bits));
            return r;
        }
        if (tile_renderer->get_global_sort_sorter_grow_recoveries() != recoveries_before_relayout ||
                tile_renderer->get_global_sort_sorter_grow_failure_count() != 0u) {
            r.error_message = vformat(
                    "#982 ROUND-2 REGRESSION (RELAYOUT COUNTED AS GROW RECOVERY): a successful key-layout change with a grow "
                    "episode pending was reported as a grow recovery (grow recoveries %d -> %d, grow failures=%d, capacity now %d). "
                    "The replacement is no larger than the retired sorter; the episode must be abandoned, not recovered, so the "
                    "grow backoff is not cleared by an unrelated replacement.",
                    int(recoveries_before_relayout), int(tile_renderer->get_global_sort_sorter_grow_recoveries()),
                    int(tile_renderer->get_global_sort_sorter_grow_failure_count()), int(sort_resources.capacity));
            return r;
        }
        params.frame_serial = failure_frame + backoff + 4u;
        RID relaid_output = tile_renderer->render(p_rd, params);
        if (!relaid_output.is_valid() || tile_renderer->get_global_composite_rejected_frames() != rejected_before + 1u) {
            r.error_message = "The first frame after the successful 64 -> 32-bit layout change did not publish cleanly.";
            return r;
        }
        if (tile_renderer->get_global_sort_sorter_grow_recoveries() != recoveries_before_relayout) {
            r.error_message = vformat(
                    "The published frame after the layout change closed the abandoned grow episode as a recovery (%d -> %d).",
                    int(recoveries_before_relayout), int(tile_renderer->get_global_sort_sorter_grow_recoveries()));
            return r;
        }

        r.passed = true;
        return r;
    }();
    // The guards restored the project settings when the lambda returned; re-sync so every
    // later case in this process sees the original sorter configuration.
    g_gpu_sorting_config.load_from_project_settings();

    free_scene();
    return result;
}

bool TileRendererRegressionTest::validate_against_reference(RID output_texture, const String &reference_name) {
    // Stub implementation
    return true;
}

// TEST_CASE wrapper to integrate with doctest framework
#include "test_macros.h"

TEST_CASE("[TileRenderer] Range pipeline regression test") {
    RenderingServer *rs = RenderingServer::get_singleton();
    if (!rs) {
        MESSAGE("[TileRenderer] RenderingServer not available, skipping regression tests");
        return;
    }

    RenderingDevice *rd = rs->create_local_rendering_device();
    if (!rd) {
        MESSAGE("[TileRenderer] Could not create local rendering device, skipping regression tests");
        return;
    }

    Ref<TileRendererRegressionTest> regression_test;
    regression_test.instantiate();

    bool all_passed = regression_test->run_all_tests(rd);

    memdelete(rd);

    CHECK(all_passed);
}

// Force-link anchor (#178): a doctest TEST_CASE registers via a file-scope static
// initializer; MSVC drops this whole object from the module static library when
// nothing references it, silently discarding the cases. test_gaussian_splatting.h
// calls this symbol so the linker keeps the object and the cases actually run.
extern "C" int tile_renderer_regression_test_cpp_force_link() {
    return 0;
}

// C4b / exit criterion G4 ("no silent degradation"), Channel A on-GPU evidence. Tagged
// [RequiresGPU] so the self-hosted "GPU Harness + Visual Gate" lane runs it (the gs-gpu-test
// runner's TileRenderer batch filters `*TileRenderer*][RequiresGPU]*`). It drives
// TileRenderer::render() through the real instance pipeline, provokes a genuine binning
// overlap-record drop, and asserts the always-on resident-signal telemetry counter
// (overflow_drop_events) goes non-zero -- plus a control scene showing it stays 0 without a drop.
//
// Device acquisition uses REQUIRE_LOCAL_GPU_DEVICE() rather than
// RenderingServer::get_singleton(): under --gs-gpu-test there is NO RenderingServer (the test
// listener builds one only for [SceneTree] cases, tests/test_main.cpp), so the old
// RenderingServer gate early-returned with ZERO assertions on the harness -- a vacuous pass
// (#727). REQUIRE_LOCAL_GPU_DEVICE() creates a local device from the harness-bootstrapped
// RenderingDevice::get_singleton() instead, so the case actually runs its assertions there and
// only skips in the agent's rasterless environment where no device bootstrap exists.
TEST_CASE("[GaussianSplatting][TileRenderer][RequiresGPU] Overflow-record drop raises the C4b telemetry counter") {
    REQUIRE_LOCAL_GPU_DEVICE();

    Ref<TileRendererRegressionTest> regression_test;
    regression_test.instantiate();

    TileRendererRegressionTest::TestResult result = regression_test->test_overflow_drop_telemetry(local_device);

    // Release the regression test (its ~TileRenderer runs cleanup() on the device) BEFORE the
    // ScopedLocalRD guard frees local_device at scope exit -- the guard is declared first by the
    // macro, so it destructs last. Matches the other [RequiresGPU] teardown idiom (unref the
    // device user before its device); running ~TileRenderer after the device is freed
    // would dereference a freed device (use-after-free at teardown).
    regression_test.unref();

    if (!result.passed) {
        MESSAGE(result.error_message.utf8().get_data());
    }
    CHECK(result.passed);
}

TEST_CASE("[GaussianSplatting][TileRenderer][RequiresGPU] Overlap bootstrap grows above the seed inside the first frame (BV-10)") {
    REQUIRE_RENDERING_DEVICE_SINGLETON();
    ScopedLocalRD local_rd_scope;
    RenderingDevice *local_device = local_rd_scope.rd;
    if (local_device == nullptr) {
        FAIL("The overlap bootstrap regression requires a real local RenderingDevice from the GPU harness.");
        return;
    }

    Ref<TileRendererRegressionTest> regression_test;
    regression_test.instantiate();

    TileRendererRegressionTest::TestResult result = regression_test->test_overlap_bootstrap_same_frame_grow(local_device);

    // Release before the ScopedLocalRD guard frees local_device, as in the overflow-drop case above.
    regression_test.unref();

    if (!result.passed) {
        MESSAGE(result.error_message.utf8().get_data());
    }
    CHECK(result.passed);
}

TEST_CASE("[GaussianSplatting][TileRenderer][RequiresGPU] EMIT bins from COUNT's footprint when splat data changes between the passes (#1393)") {
    REQUIRE_RENDERING_DEVICE_SINGLETON();
    ScopedLocalRD local_rd_scope;
    RenderingDevice *local_device = local_rd_scope.rd;
    if (local_device == nullptr) {
        FAIL("The COUNT/EMIT footprint regression requires a real local RenderingDevice from the GPU harness.");
        return;
    }

    Ref<TileRendererRegressionTest> regression_test;
    regression_test.instantiate();

    TileRendererRegressionTest::TestResult result = regression_test->test_emit_bins_from_count_footprint(local_device);

    // Release before the ScopedLocalRD guard frees local_device, as in the overflow-drop case above.
    regression_test.unref();

    if (!result.passed) {
        MESSAGE(result.error_message.utf8().get_data());
    }
    CHECK(result.passed);
}

TEST_CASE("[GaussianSplatting][TileRenderer][RequiresGPU] Splats over many tiles keep their records and picture when the block pass's list runs full (#2011)") {
    REQUIRE_RENDERING_DEVICE_SINGLETON();
    ScopedLocalRD local_rd_scope;
    RenderingDevice *local_device = local_rd_scope.rd;
    if (local_device == nullptr) {
        FAIL("The large-splat list test requires a real local RenderingDevice from the GPU harness.");
        return;
    }

    Ref<TileRendererRegressionTest> regression_test;
    regression_test.instantiate();
    TileRendererRegressionTest::TestResult result = regression_test->test_large_splat_list(local_device);
    // Release before the ScopedLocalRD guard frees local_device, as in the overflow-drop case above.
    regression_test.unref();

    if (!result.passed) {
        MESSAGE(result.error_message);
    }
    CHECK(result.passed);
}

TEST_CASE("[GaussianSplatting][TileRenderer][RequiresGPU] The large-splat list takes 44 bytes in a grid of up to 256 tiles and 262188 in a larger one (#2011)") {
    REQUIRE_RENDERING_DEVICE_SINGLETON();
    ScopedLocalRD local_rd_scope;
    RenderingDevice *local_device = local_rd_scope.rd;
    if (local_device == nullptr) {
        FAIL("The large-splat grid test requires a real local RenderingDevice from the GPU harness.");
        return;
    }

    Ref<TileRendererRegressionTest> regression_test;
    regression_test.instantiate();
    TileRendererRegressionTest::TestResult result = regression_test->test_large_splat_list_follows_grid(local_device);
    // Release before the ScopedLocalRD guard frees local_device, as in the overflow-drop case above.
    regression_test.unref();

    if (!result.passed) {
        MESSAGE(result.error_message);
    }
    CHECK(result.passed);
}

TEST_CASE("[GaussianSplatting][TileRenderer][RequiresGPU] HLOD content generations preserve completed RecordLoss captures") {
    REQUIRE_RENDERING_DEVICE_SINGLETON();
    ScopedLocalRD local_rd_scope;
    RenderingDevice *local_device = local_rd_scope.rd;
    if (local_device == nullptr) {
        FAIL("HLOD content capture regression requires a real local RenderingDevice from the GPU harness.");
        return;
    }
    ScopedTileCaptureManagerDevice manager_device(local_device);
    if (!manager_device.is_valid()) {
        FAIL("HLOD content capture regression requires the GPU-sorter manager/device lifetime contract.");
        return;
    }
    // Separate renderer lifetimes for diagnostics off/on and both actual raster
    // routes. Each capture phase retains the same renderer and input RIDs for
    // both observations, exercising _update_instance_pipeline_bindings itself.
    for (bool compute : { false, true }) {
        for (bool capture : { false, true }) {
            Ref<TileRendererRegressionTest> regression_test;
            regression_test.instantiate();
            const auto result = regression_test->test_hlod_content_capture(local_device, capture, compute);
            regression_test.unref();
            print_line(vformat("[HLOD-CONTENT-CAPTURE] capture=%s compute=%s passed=%s detail=%s",
                    capture, compute, result.passed, result.error_message));
            INFO("capture=", capture, ", compute=", compute, ": ", doctest::String(result.error_message.utf8().get_data()));
            CHECK(result.passed);
        }
    }
}

// #1137, on a real device through the real instance pipeline (fail-closed device idiom of the
// #586 cases). One 16 px tile holds 6000 records. Control first: under an explicit 8192 cap
// nothing is truncated and the telemetry must stay silent. Then under an explicit 4096 cap the
// rasterizer truncates the tile, and the production telemetry (sampled drop counters,
// raster-cap events, the warning) must say so. Before #1137 the rasterizers never raised the
// resident drop signal, and a named preset ignored the explicit cap. #1461: in both phases the
// exported per-tile record maximum must see the 6000-record tile, above the cap in the second.
TEST_CASE("[GaussianSplatting][TileRenderer][RequiresGPU] A tile past the per-tile raster cap raises the production drop telemetry (#1137)") {
    REQUIRE_RENDERING_DEVICE_SINGLETON();
    // Fail-closed device idiom of the #586 cases below (an environment skip may not be added).
    // Declared before the Ref so it destructs LAST (~TileRenderer runs cleanup() on it).
    ScopedLocalRD local_rd_scope;
    RenderingDevice *local_device = local_rd_scope.rd;
    if (local_device == nullptr) {
        FAIL("Could not create a local RenderingDevice from the harness-bootstrapped singleton. "
             "This [RequiresGPU] case must run under tests/ci/run_gpu_harness.py.");
        return;
    }

    auto run_phase = [&](int64_t p_cap, bool p_expect_drop) {
        Ref<TileRendererRegressionTest> regression_test;
        regression_test.instantiate();
        TileRendererRegressionTest::TestResult result =
                regression_test->test_raster_tile_cap_dense_tile(local_device, 6000u, p_cap, p_expect_drop, 4096u);
        regression_test.unref(); // before local_rd_scope frees local_device
        if (!result.passed) {
            MESSAGE(result.error_message);
        }
        return result.passed;
    };
    CHECK(run_phase(8192, false)); // control: same tile, below the cap
    CHECK(run_phase(4096, true));
}

// #1137 review (P2), on a real device through the real instance pipeline (fail-closed device
// idiom of the #586 cases): the fragment rasterizer's drop counters count each tile once.
TEST_CASE("[GaussianSplatting][TileRenderer][RequiresGPU] Fragment-path drop counters count each dropped tile once (#1137)") {
    REQUIRE_RENDERING_DEVICE_SINGLETON();
    ScopedLocalRD local_rd_scope; // destructs LAST: ~TileRenderer runs cleanup() on it
    RenderingDevice *local_device = local_rd_scope.rd;
    if (local_device == nullptr) {
        FAIL("Could not create a local RenderingDevice from the harness-bootstrapped singleton. "
             "This [RequiresGPU] case must run under tests/ci/run_gpu_harness.py.");
        return;
    }
    Ref<TileRendererRegressionTest> regression_test;
    regression_test.instantiate();
    TileRendererRegressionTest::TestResult result = regression_test->test_fragment_drop_counters_count_tiles_once(local_device);
    regression_test.unref(); // before local_rd_scope frees local_device
    if (!result.passed) {
        MESSAGE(result.error_message);
    }
    CHECK(result.passed);
}

// #586: the global-composite sorter-unavailable reject, on a real device. See
// test_sorter_unavailable_rejects_frame for the phases and for why the sorter is made
// unavailable through the production create_sorter() refusal rather than a test hook.
//
// Device acquisition: the TileRenderer constructor dereferences the RenderingDevice
// singleton through upstream ShaderRD (see REQUIRE_RENDERING_DEVICE_SINGLETON), so its
// absence is an unmet precondition and FAILs; the owned local device is then taken through
// the same ScopedLocalRD RAII as the other [RequiresGPU] cases in this file and FAILs
// (never skips) if it cannot be created. Headless lanes exclude *][RequiresGPU]*, so no
// headless lane can reach this case; the --gs-gpu-test harness (tests/ci/run_gpu_harness.py,
// TileRenderer batch) is where it runs.
TEST_CASE("[GaussianSplatting][TileRenderer][RequiresGPU] Sorter-unavailable global composite rejects the frame instead of rasterizing unsorted tiles (#586)") {
    REQUIRE_RENDERING_DEVICE_SINGLETON();

    // Declared before the Ref below so it destructs LAST: ~TileRenderer runs cleanup() on this
    // device, so freeing the device first would be a use-after-free at teardown.
    ScopedLocalRD local_rd_scope;
    RenderingDevice *local_device = local_rd_scope.rd;
    if (local_device == nullptr) {
        FAIL("Could not create a local RenderingDevice from the harness-bootstrapped singleton. "
             "This [RequiresGPU] case must run under tests/ci/run_gpu_harness.py.");
        return;
    }

    Ref<TileRendererRegressionTest> regression_test;
    regression_test.instantiate();

    TileRendererRegressionTest::TestResult result = regression_test->test_sorter_unavailable_rejects_frame(local_device);

    // Same teardown ordering constraint as the cases above: ~TileRenderer must run cleanup()
    // while local_device is still alive.
    regression_test.unref();

    // ::String is stringified by tests/test_macros.h; the .utf8().get_data() idiom used by
    // older cases in this file prints the pointer, not the text.
    if (!result.passed) {
        MESSAGE(result.error_message);
    }
    CHECK(result.passed);
}

// #586 PR 2: the tile sorter's unavailable state retries on the shared GPU-003 backoff and
// recovers without any test intervention. See test_sorter_unavailable_retries_and_recovers
// for the phases; same device/teardown idiom as the reject case above.
TEST_CASE("[GaussianSplatting][TileRenderer][RequiresGPU] Sorter-unavailable global composite retries on the shared backoff and recovers without intervention (#586)") {
    REQUIRE_RENDERING_DEVICE_SINGLETON();

    ScopedLocalRD local_rd_scope;
    RenderingDevice *local_device = local_rd_scope.rd;
    if (local_device == nullptr) {
        FAIL("Could not create a local RenderingDevice from the harness-bootstrapped singleton. "
             "This [RequiresGPU] case must run under tests/ci/run_gpu_harness.py.");
        return;
    }

    Ref<TileRendererRegressionTest> regression_test;
    regression_test.instantiate();

    TileRendererRegressionTest::TestResult result = regression_test->test_sorter_unavailable_retries_and_recovers(local_device);

    regression_test.unref();

    if (!result.passed) {
        MESSAGE(result.error_message);
    }
    CHECK(result.passed);
}

// #586 PR 3: a grow that cannot build its replacement keeps the working sorter and is
// retried on the shared backoff. See test_failed_grow_keeps_working_sorter for the phases;
// same device/teardown idiom as the cases above.
TEST_CASE("[GaussianSplatting][TileRenderer][RequiresGPU] A failed global composite sort grow keeps the working sorter and retries on the shared backoff (#586)") {
    REQUIRE_RENDERING_DEVICE_SINGLETON();

    ScopedLocalRD local_rd_scope;
    RenderingDevice *local_device = local_rd_scope.rd;
    if (local_device == nullptr) {
        FAIL("Could not create a local RenderingDevice from the harness-bootstrapped singleton. "
             "This [RequiresGPU] case must run under tests/ci/run_gpu_harness.py.");
        return;
    }

    Ref<TileRendererRegressionTest> regression_test;
    regression_test.instantiate();

    TileRendererRegressionTest::TestResult result = regression_test->test_failed_grow_keeps_working_sorter(local_device);

    regression_test.unref();

    if (!result.passed) {
        MESSAGE(result.error_message);
    }
    CHECK(result.passed);
}

// #586 PR 3, #982 review (P1): a key-layout change whose replacement cannot be built must
// retire the old sorter (the shaders already follow the new layout) instead of keeping one
// that no longer matches. See test_failed_relayout_leaves_no_mismatched_sorter for the phases;
// same device/teardown idiom as the cases above.
TEST_CASE("[GaussianSplatting][TileRenderer][RequiresGPU] A failed global composite sort key-layout change retires the old sorter instead of keeping one that no longer matches the shaders (#586)") {
    REQUIRE_RENDERING_DEVICE_SINGLETON();

    ScopedLocalRD local_rd_scope;
    RenderingDevice *local_device = local_rd_scope.rd;
    if (local_device == nullptr) {
        FAIL("Could not create a local RenderingDevice from the harness-bootstrapped singleton. "
             "This [RequiresGPU] case must run under tests/ci/run_gpu_harness.py.");
        return;
    }

    Ref<TileRendererRegressionTest> regression_test;
    regression_test.instantiate();

    TileRendererRegressionTest::TestResult result = regression_test->test_failed_relayout_leaves_no_mismatched_sorter(local_device);

    regression_test.unref();

    if (!result.passed) {
        MESSAGE(result.error_message);
    }
    CHECK(result.passed);
}

// C4b / exit criterion G4 ("no silent degradation"), Channel A OVER-COUNT de-dup (PR #508 review).
// The overlap-record drop signal is STICKY between reads, so a re-poll that samples a signal an
// earlier readback already counted would count the ORIGINAL drop twice. Since the #1137 review the
// poll is a READ-AND-RESET: it records the copy and then clears the signal word in the same command
// stream, so the copy sees every bit set before it and the next copy sees only bits set after it.
// This drives the REAL state machine end-to-end -- poll -> async readback -> callback -> count --
// on a real device and asserts: one sticky drop is counted EXACTLY once across a re-poll with no
// new drop; the frame-start clear_counters does NOT erase an unread signal; and a genuinely new
// drop is counted again.
//
// [RequiresGPU] + REQUIRE_RENDERING_DEVICE_SINGLETON(): constructing TileRenderer dereferences the
// RD singleton (ShaderRD ctor), which only the --gs-gpu-test harness (tests/ci/run_gpu_harness.py)
// bootstraps; it matches the harness TileRenderer batch (`*TileRenderer*][RequiresGPU]*`).
TEST_CASE("[GaussianSplatting][TileRenderer][RequiresGPU] Sticky overflow drop is counted exactly once across a pre-re-arm re-poll (C4b/G4 over-count fix)") {
    REQUIRE_RENDERING_DEVICE_SINGLETON();
    RenderingDevice *rd = RenderingDevice::get_singleton();

    TileRenderer renderer;
    auto &ds = renderer._test_debug_stats();
    ds.create_buffers(rd);
    if (!ds.overflow_statistics_buffer.is_valid()) {
        FAIL("Failed to create overflow statistics buffer for the C4b over-count reproduction");
        return;
    }

    const uint32_t signal_offset = (uint32_t)offsetof(TileRenderer::OverflowStatsSnapshot, overflow_drop_signal);

    auto write_signal = [&](uint32_t v) {
        rd->buffer_update(ds.overflow_statistics_buffer, signal_offset, sizeof(uint32_t), &v);
    };
    // Fire any pending async overflow-signal readback. A synchronous buffer_get_data stalls all
    // frames (RenderingDevice::_flush_and_stall_for_all_frames -> _stall_for_previous_frames), which
    // flushes the recorded async download callbacks. Two reads guarantee the frame carrying the
    // async copy has been both submitted and stalled, regardless of the frame-ring depth.
    auto flush = [&]() {
        for (int i = 0; i < 2; ++i) {
            rd->buffer_get_data(ds.overflow_statistics_buffer, signal_offset, sizeof(uint32_t));
        }
    };

    // A drop set the sticky signal on an earlier frame; it persists in the SSBO.
    write_signal(GaussianSplatting::OVERFLOW_DROP_SIGNAL_BINNING);
    flush();
    const uint32_t base = renderer.get_overflow_drop_events();

    // "Frame 10": poll records the copy and resets the word; the callback counts the drop once.
    ds.poll_overflow_drop_signal(rd, 10);
    CHECK(ds.overflow_signal_readback.pending); // a readback is in flight
    flush();
    CHECK(renderer.get_overflow_drop_events() == base + 1u);
    CHECK_FALSE(ds.overflow_signal_readback.pending);

    // "Frame 11": no new drop. The re-poll reads the reset word and must not count the original
    // drop a second time.
    ds.poll_overflow_drop_signal(rd, 11);
    flush();
    CHECK(renderer.get_overflow_drop_events() == base + 1u);

    // A new drop, then a frame-start clear_counters BEFORE the next poll: the clear must leave the
    // unread signal intact, and the next poll counts it.
    write_signal(GaussianSplatting::OVERFLOW_DROP_SIGNAL_BINNING);
    ds.clear_counters(rd);
    flush();
    ds.poll_overflow_drop_signal(rd, 12);
    flush();
    CHECK(renderer.get_overflow_drop_events() == base + 2u);

    ds.free_buffers(rd);
}

// #1137: the per-tile raster cap used to drop the farthest records of the densest tiles with no
// production signal (only the debug-gated readback counted them). The rasterizers now OR
// OVERFLOW_DROP_SIGNAL_RASTER_TILE_CAP into the resident C4b signal; this drives the production
// readback state machine with a sampled frame carrying that bit and checks that it warns (with
// the raster-cap text, once per renderer), counts the raster channel separately from the
// binning channel, and exposes the sampled frame's drop counts.
TEST_CASE("[GaussianSplatting][TileRenderer][RequiresGPU] A per-tile raster cap drop warns and fills the production drop counters (#1137)") {
    REQUIRE_RENDERING_DEVICE_SINGLETON();
    RenderingDevice *rd = RenderingDevice::get_singleton();

    TileRenderer renderer;
    auto &ds = renderer._test_debug_stats();
    ds.create_buffers(rd);
    if (!ds.overflow_statistics_buffer.is_valid()) {
        FAIL("Failed to create overflow statistics buffer for the #1137 raster-cap telemetry test");
        return;
    }

    auto write_sample = [&](uint32_t p_signal, uint32_t p_records, uint32_t p_tiles) {
        TileRenderer::OverflowStatsSnapshot snapshot;
        snapshot.overflow_tile_count = p_tiles;
        snapshot.overflow_splats_clamped = p_records;
        snapshot.overflow_drop_signal = p_signal;
        rd->buffer_update(ds.overflow_statistics_buffer, 0, sizeof(snapshot), &snapshot);
    };
    // Same flush idiom as the sticky re-poll test above: two synchronous reads stall every
    // frame, which runs the recorded async readback callbacks.
    auto flush = [&]() {
        for (int i = 0; i < 2; ++i) {
            rd->buffer_get_data(ds.overflow_statistics_buffer, 0, sizeof(uint32_t));
        }
    };
    const char *kRasterCapText = "Per-tile raster cap reached";

    // Sampled frame 7: the rasterizer truncated one tile by 600 records.
    write_sample(GaussianSplatting::OVERFLOW_DROP_SIGNAL_RASTER_TILE_CAP, 600u, 1u);
    flush();
    const uint32_t events_before = renderer.get_overflow_drop_events();
    {
        ScopedTileWarningCapture capture;
        ds.poll_overflow_drop_signal(rd, 7);
        flush();
        CHECK(capture.captured_containing(kRasterCapText));
        CHECK(capture.captured_containing("max_raster_splats_per_tile"));
    }
    CHECK(renderer.get_raster_tile_cap_drop_events() == 1u);
    CHECK(renderer.get_overflow_drop_events() == events_before + 1u);
    CHECK(renderer.get_sampled_dropped_records() == 600u);
    CHECK(renderer.get_sampled_raster_truncated_tiles() == 1u);
    CHECK(renderer.get_sampled_drop_frame_serial() == 7u);

    // Next frame (frame-start clear, then a binning-only drop): an overflow event, but NOT a
    // raster-cap event and not the raster-cap text.
    ds.clear_counters(rd);
    flush();
    write_sample(GaussianSplatting::OVERFLOW_DROP_SIGNAL_BINNING, 5u, 2u);
    flush();
    {
        ScopedTileWarningCapture capture;
        ds.poll_overflow_drop_signal(rd, 8);
        flush();
        CHECK_FALSE(capture.captured_containing(kRasterCapText));
    }
    CHECK(renderer.get_raster_tile_cap_drop_events() == 1u);
    CHECK(renderer.get_overflow_drop_events() == events_before + 2u);
    CHECK(renderer.get_sampled_dropped_records() == 5u);

    // Next frame, a clean one: the per-frame counters return to 0, no event.
    ds.clear_counters(rd);
    flush();
    ds.poll_overflow_drop_signal(rd, 9);
    flush();
    CHECK(renderer.get_sampled_dropped_records() == 0u);
    CHECK(renderer.get_sampled_drop_frame_serial() == 9u);
    CHECK(renderer.get_overflow_drop_events() == events_before + 2u);

    // A second raster-cap interval on the same renderer counts again but does not warn again.
    write_sample(GaussianSplatting::OVERFLOW_DROP_SIGNAL_RASTER_TILE_CAP, 40u, 1u);
    flush();
    {
        ScopedTileWarningCapture capture;
        ds.poll_overflow_drop_signal(rd, 10);
        flush();
        CHECK_FALSE(capture.captured_containing(kRasterCapText));
    }
    CHECK(renderer.get_raster_tile_cap_drop_events() == 2u);

    // #1137 review (P1): a SECOND channel whose bit lands while a readback of the first is in
    // flight must not be lost. Binning drop -> poll (copy in flight) -> a raster-cap drop ORs its
    // bit into the word before the callback runs -> next frame's clear_counters -> next poll.
    // The earlier design re-armed by full-clearing the word at that frame start, which erased the
    // unseen raster bit: no raster-cap event, no warning. Read-and-reset keeps it.
    ds.clear_counters(rd);
    flush();
    write_sample(GaussianSplatting::OVERFLOW_DROP_SIGNAL_BINNING, 3u, 0u);
    flush();
    ds.poll_overflow_drop_signal(rd, 11);
    const uint32_t raster_bit = GaussianSplatting::OVERFLOW_DROP_SIGNAL_RASTER_TILE_CAP;
    const uint32_t signal_offset = (uint32_t)offsetof(TileRenderer::OverflowStatsSnapshot, overflow_drop_signal);
    rd->buffer_update(ds.overflow_statistics_buffer, signal_offset, sizeof(uint32_t), &raster_bit);
    flush(); // the frame-11 callback sees only the binning bit
    CHECK(renderer.get_raster_tile_cap_drop_events() == 2u);
    ds.clear_counters(rd); // frame 12 starts
    flush();
    ds.poll_overflow_drop_signal(rd, 12);
    flush();
    CHECK(renderer.get_raster_tile_cap_drop_events() == 3u); // ec69133: stays 2 (bit erased)

    ds.free_buffers(rd);
}


// C's observations use the production TileRenderer (including its SH cache,
// binning COUNT/EMIT and raster), never a color-composition mirror.
#ifdef TESTS_ENABLED
#include "../resources/gaussian_splat_region_override.h"
#include "../renderer/gs_region_override_buffer.h"

TEST_CASE("[GaussianSplatting][HLOD][Sort][RequiresGPU][C] R1 every region pixel and no foreign pixel at two LOD levels") {
    RenderingDevice *rd = RenderingDevice::get_singleton();
    if (!rd) { FAIL("C R1 requires GpuSorting device"); return; }
    ScopedTileCaptureManagerDevice manager_device(rd);
    struct Owned {
        RenderingDevice *rd; LocalVector<RID> rids;
        ~Owned() { for (uint32_t i = rids.size(); i-- > 0;) { rd->free(rids[i]); } }
        RID upload(const void *data, uint32_t size) {
            Vector<uint8_t> bytes; if (bytes.resize(size) != OK) { return RID(); }
            memcpy(bytes.ptrw(), data, size); RID value = rd->storage_buffer_create(size, bytes);
            if (value.is_valid()) { rids.push_back(value); } return value;
        }
    } owned{rd, {}};
    Ref<TileRenderer> tile; tile.instantiate();
    if (tile->initialize(rd, Vector2i(64, 32), 16) != OK) { FAIL("C R1 tile init"); return; }
    struct InstanceOwner {
        RenderingDevice *rd; InstancePipelineTestInputs data;
        ~InstanceOwner() { data.free(rd); }
    } instances{rd, create_instance_pipeline_test_inputs(rd, 2)};
    if (!instances.data.is_valid()) { FAIL("C R1 instance buffers"); return; }
    PackedGaussian gaussians[2] = {};
    for (int i = 0; i < 2; ++i) {
        Gaussian g = {}; g.position = Vector3(i == 0 ? -1.0 : 1.0, 0, -5);
        g.scale = Vector3(.16, .16, .16); g.rotation = Quaternion(); g.opacity = .9;
        g.sh_dc = Color(.5, .5, .5); g.normal = Vector3(0,0,1); g.brush_axes = Vector2(1,1);
        g.semantic = gaussian_pack_semantic(i + 1, 0);
        SHCompressionMetrics metrics;
        pack_gaussian(g, gaussians[i], metrics, nullptr, 0, 0, 0);
    }
    const uint32_t order[2] = {0,1}, sidecar[2] = {0,0}, no_owner = UINT32_MAX;
    const RID atlas = owned.upload(gaussians, sizeof(gaussians));
    const RID indices = owned.upload(order, sizeof(order));
    ChunkMetaGPU chunk = {}; chunk.splat_count = 2;
    const RID chunks = owned.upload(&chunk, sizeof(chunk));
    DrawnNodeGPU draw = {0,0,1,0,{0,0,0,0}};
    const RID draws = owned.upload(&draw, sizeof(draw));
    const RID sidecars = owned.upload(sidecar, sizeof(sidecar));
    const RID owners = owned.upload(&no_owner, sizeof(no_owner));
    if (!atlas.is_valid() || !indices.is_valid() || !chunks.is_valid() || !draws.is_valid() || !sidecars.is_valid() || !owners.is_valid()) { FAIL("C R1 fixture buffers"); return; }
    SplatRefGPU refs[2] = {{0,0}, {0,1}};
    if (rd->buffer_update(instances.data.splat_ref_buffer,0,sizeof(refs),refs) != OK) { FAIL("C R1 references"); return; }
    auto params = make_render_params(atlas, indices, 2, 64,32,16);
    bind_instance_pipeline_inputs(params, instances.data, 2);
    params.debug_show_performance_hud = false; params.enable_direct_lighting = false;
    params.distance_cull_enabled = false; params.request_sh_amortization = true; params.wind_enabled = false;
    params.compute_raster_policy = GaussianSplatting::ComputeRasterPolicy::ForceOff;
    InstanceDataGPU row = {};
    row.rotation[3] = row.inv_rotation[3] = row.translation_scale[3] = 1;
    row.params[0] = 1; row.lod[1] = 0; row.placement_pad[0] = 2;
    GSRegionOverrideBuffer overrides;
    // Region 2 deliberately has no explicit entry: it must use entry 0.
    LocalVector<RegionOverrideGPU> entries; entries.resize(2);
    for (auto &entry : entries) { entry = GSRegionOverrideBuffer::neutral(); }
    auto render = [&](Vector<uint8_t> &pixels) {
        if (!overrides.update(rd, entries) || rd->buffer_update(instances.data.instance_buffer,0,sizeof(row),&row) != OK) { return false; }
        params.region_override_buffer = overrides.get(); ++params.frame_serial;
        const RID texture = tile->render(rd, params);
        return read_texture_pixels(rd,texture,pixels) && pixels.size() == 64*32*4;
    };
    // Warm the canonical resources before HLOD scratch admission.
    Vector<uint8_t> warm;
    if (!render(warm)) { FAIL("C R1 canonical warmup"); return; }
    params.hlod_relative = true; params.hlod_draw_entry_buffer = sidecars;
    params.hlod_draw_list_buffer = draws; params.hlod_page_owner_buffer = owners; params.chunk_meta_buffer = chunks;
    params.hlod_source_generation = 1; params.hlod_content_generation = 1;
    if (!tile->prepare_hlod_scratch(params,64u*1024u)) { FAIL("C R1 HLOD admission"); return; }
    for (uint32_t level : {0u,2u}) {
        draw.level = level; row.lod[0] = level;
        // Distinct payload footprints as well as distinct draw levels.
        for (auto &gaussian : gaussians) { for (float &scale : gaussian.scale) { scale = level == 0 ? .16f : .24f; } }
        if (rd->buffer_update(atlas,0,sizeof(gaussians),gaussians) != OK) { FAIL("C R1 LOD payload upload"); return; }
        if (rd->buffer_update(draws,0,sizeof(draw),&draw) != OK) { FAIL("C R1 draw level"); return; }
        ++params.hlod_content_generation;
        for (bool address_control : {false,true}) {
            row.ids[1] = address_control ? GS_INSTANCE_TEST_OVERRIDE_BY_ADDRESS : 0;
            for (auto &entry : entries) { entry = GSRegionOverrideBuffer::neutral(); }
            Vector<uint8_t> before, after;
            if (!render(before)) { FAIL("C R1 baseline pixels"); return; }
            entries[1].tint[0] = 0; entries[1].tint[1] = 1; entries[1].tint[2] = 0; entries[1].tint[3] = 1;
            if (!render(after)) { FAIL("C R1 tinted pixels"); return; }
            int region_pixels = 0, tinted = 0, foreign_changes = 0;
            for (int pixel = 0; pixel < 64*32; ++pixel) {
                const int x = pixel % 64, at = pixel*4;
                const bool covered = before[at] != 0 || before[at+1] != 0 || before[at+2] != 0;
                const bool changed = before[at] != after[at] || before[at+1] != after[at+1] || before[at+2] != after[at+2];
                if (x < 32 && covered) { ++region_pixels; if (changed && after[at+1] > after[at] && after[at+1] > after[at+2]) { ++tinted; } }
                if (x >= 32 && changed) { ++foreign_changes; }
            }
            CHECK(region_pixels > 0);
            if (!address_control) { CHECK(tinted == region_pixels); CHECK(foreign_changes == 0); }
            else { CHECK(tinted != region_pixels); CHECK(foreign_changes > 0); }
        }
    }
}

#include "../renderer/sh_config.h"

// #1678: the amortized SH cache gate compared the reference limit with the configured band, so
// SH3 content at bands 4 (the default) never used the cache. It now compares with the band the
// Gaussian is evaluated at. Mixed degrees share the per-Gaussian cache: SH3 and SH1 references
// at their own degree use it; an SH4 Gaussian referenced at 3 still bypasses its entry.
TEST_CASE("[GaussianSplatting][Sort][SHCache][RequiresGPU] Amortized SH cache serves content stored below the configured band") {
    RenderingDevice *rd = RenderingDevice::get_singleton();
    if (!rd) { FAIL("SH cache test requires a rendering device"); return; }
    ScopedTileCaptureManagerDevice manager_device(rd);
    struct Restore {
        SHBandLevel bands;
        ~Restore() { g_sh_config.sh_bands = bands; }
    } restore{g_sh_config.sh_bands};
    g_sh_config.sh_bands = SH_BAND_4;
    struct Owned {
        RenderingDevice *rd; LocalVector<RID> rids;
        ~Owned() { for (uint32_t i = rids.size(); i-- > 0;) { rd->free(rids[i]); } }
        RID upload(const void *data, uint32_t size) {
            Vector<uint8_t> bytes; if (bytes.resize(size) != OK) { return RID(); }
            memcpy(bytes.ptrw(), data, size); RID value = rd->storage_buffer_create(size, bytes);
            if (value.is_valid()) { rids.push_back(value); } return value;
        }
    } owned{rd, {}};
    Ref<TileRenderer> tile; tile.instantiate();
    if (tile->initialize(rd, Vector2i(64, 32), 16) != OK) { FAIL("SH cache tile init"); return; }
    struct InstanceOwner {
        RenderingDevice *rd; InstancePipelineTestInputs data;
        ~InstanceOwner() { data.free(rd); }
    } instances{rd, create_instance_pipeline_test_inputs(rd, 3)};
    if (!instances.data.is_valid()) { FAIL("SH cache instance buffers"); return; }
    // Stored degree / reference limit: SH3 at 3 (cached), SH4 at 3 (reduced: bypass), SH1 at 1 (cached).
    const uint32_t stored_high[3] = { 12u, 21u, 0u };
    const uint32_t ref_limit[3] = { 3u, 3u, 1u };
    PackedGaussian gaussians[3] = {};
    Vector3 high[21];
    for (int c = 0; c < 21; ++c) { high[c] = Vector3(0.05f * ((c % 3) - 1), 0.04f, -0.03f); }
    for (int i = 0; i < 3; ++i) {
        Gaussian g = {}; g.position = Vector3(-1.5f + 1.5f * i, 0, -5);
        g.scale = Vector3(.16, .16, .16); g.rotation = Quaternion(); g.opacity = .9;
        g.sh_dc = Color(.4, .5, .6); g.normal = Vector3(0,0,1); g.brush_axes = Vector2(1,1);
        for (int k = 0; k < 3; ++k) { g.sh_1[k] = Vector3(0.1f, -0.05f, 0.08f); }
        SHCompressionMetrics metrics;
        pack_gaussian(g, gaussians[i], metrics, high, 3u, stored_high[i], 24u);
    }
    const uint32_t order[3] = {0,1,2};
    const RID atlas = owned.upload(gaussians, sizeof(gaussians));
    const RID indices = owned.upload(order, sizeof(order));
    if (!atlas.is_valid() || !indices.is_valid()) { FAIL("SH cache fixture buffers"); return; }
    SplatRefGPU refs[3];
    for (uint32_t i = 0; i < 3; ++i) { refs[i] = { 0u, gs_splat_ref::gs_pack_splat_ref_atlas_index(i, ref_limit[i]) }; }
    if (rd->buffer_update(instances.data.splat_ref_buffer,0,sizeof(refs),refs) != OK) { FAIL("SH cache references"); return; }
    InstanceDataGPU row = {};
    row.rotation[3] = row.inv_rotation[3] = row.translation_scale[3] = 1;
    row.params[0] = 1;
    if (rd->buffer_update(instances.data.instance_buffer,0,sizeof(row),&row) != OK) { FAIL("SH cache instance row"); return; }
    auto params = make_render_params(atlas, indices, 3, 64,32,16);
    bind_instance_pipeline_inputs(params, instances.data, 3);
    params.debug_show_performance_hud = false; params.enable_direct_lighting = false;
    params.distance_cull_enabled = false; params.wind_enabled = false;
    params.compute_raster_policy = GaussianSplatting::ComputeRasterPolicy::ForceOff;
    params.request_sh_amortization = true; params.sh_amortization_divisor = 4u;
    auto render = [&]() {
        ++params.frame_serial;
        const RID texture = tile->render(rd, params);
        Vector<uint8_t> pixels;
        return read_texture_pixels(rd, texture, pixels) && pixels.size() == 64*32*4;
    };
    auto cache = [&](uint32_t r_words[3]) {
        const RID buffer = tile->_test_sh_color_cache();
        if (!buffer.is_valid() || tile->_test_sh_color_cache_size() < 3u * sizeof(uint32_t)) { return false; }
        const Vector<uint8_t> bytes = rd->buffer_get_data(buffer, 0, 3u * sizeof(uint32_t));
        if (bytes.size() != 3 * int(sizeof(uint32_t))) { return false; }
        memcpy(r_words, bytes.ptr(), 3u * sizeof(uint32_t));
        return true;
    };
    // The first amortized frame evaluates every Gaussian (forced) and writes the entries it may use.
    if (!render()) { FAIL("SH cache first frame"); return; }
    REQUIRE(tile->test_sh_frame.valid);
    REQUIRE(tile->test_sh_frame.bands == 4u);
    REQUIRE(tile->test_sh_frame.divisor == 4u);
    CHECK(tile->test_sh_frame.force);
    uint32_t words[3] = {};
    if (!cache(words)) { FAIL("SH cache readback"); return; }
    CHECK(words[0] != 0u); // SH3 at bands 4: the defect left this 0.
    CHECK(words[1] == 0u); // SH4 referenced at 3 evaluates fewer bands than its entry would hold.
    CHECK(words[2] != 0u); // SH1 at bands 4.
    // Read path: an entry off its phase keeps whatever the cache holds, a planted marker here;
    // on its phase it is evaluated again. Four frames cover every phase of divisor 4.
    const uint32_t marker = 0x00012345u;
    uint32_t kept = 0, refreshed = 0;
    for (int frame = 0; frame < 4; ++frame) {
        const uint32_t plant[3] = { marker, 0u, marker };
        if (rd->buffer_update(tile->_test_sh_color_cache(), 0, sizeof(plant), plant) != OK) { FAIL("SH cache marker"); return; }
        if (!render() || !cache(words)) { FAIL("SH cache amortized frame"); return; }
        if (tile->test_sh_frame.force) { continue; }
        const uint32_t phase = tile->test_sh_frame.phase;
        for (uint32_t i : {0u, 2u}) {
            const bool due = (i + phase) % 4u == 0u;
            CHECK((words[i] == marker) == !due);
            (due ? refreshed : kept) += 1u;
        }
        CHECK(words[1] == 0u);
    }
    CHECK(kept > 0u);
    CHECK(refreshed > 0u);
}

// #1678, GS-GAME-1 W1 run 48914156538: a cache hit draws the stored R11G11B10 colour, but the
// update frame drew the unrounded evaluation. At a static camera every frame redrew another
// 1/divisor of the Gaussians at the other precision, so the image repeated with the divisor's
// period (~150k pixels per frame at divisor 8). Graded colour makes the rounding reach the
// pixels (an identity transform would re-pack to the same payload either way). Every frame of
// two full phase cycles must equal the forced first frame byte for byte.
TEST_CASE("[GaussianSplatting][Sort][SHCache][RequiresGPU] Amortized SH cache hit and update draw the same colour at a static camera") {
    RenderingDevice *rd = RenderingDevice::get_singleton();
    if (!rd) { FAIL("SH cache test requires a rendering device"); return; }
    ScopedTileCaptureManagerDevice manager_device(rd);
    struct Restore {
        SHBandLevel bands;
        ~Restore() { g_sh_config.sh_bands = bands; }
    } restore{g_sh_config.sh_bands};
    g_sh_config.sh_bands = SH_BAND_4;
    struct Owned {
        RenderingDevice *rd; LocalVector<RID> rids;
        ~Owned() { for (uint32_t i = rids.size(); i-- > 0;) { rd->free(rids[i]); } }
        RID upload(const void *data, uint32_t size) {
            Vector<uint8_t> bytes; if (bytes.resize(size) != OK) { return RID(); }
            memcpy(bytes.ptrw(), data, size); RID value = rd->storage_buffer_create(size, bytes);
            if (value.is_valid()) { rids.push_back(value); } return value;
        }
    } owned{rd, {}};
    Ref<TileRenderer> tile; tile.instantiate();
    if (tile->initialize(rd, Vector2i(64, 32), 16) != OK) { FAIL("SH cache tile init"); return; }
    constexpr uint32_t count = 4;
    struct InstanceOwner {
        RenderingDevice *rd; InstancePipelineTestInputs data;
        ~InstanceOwner() { data.free(rd); }
    } instances{rd, create_instance_pipeline_test_inputs(rd, count)};
    if (!instances.data.is_valid()) { FAIL("SH cache instance buffers"); return; }
    // SH1 content referenced at band 1: cached at bands 4 (see the case above). Separate
    // footprints, so no pixel depends on the blend order of two Gaussians.
    PackedGaussian gaussians[count] = {};
    Vector3 high[21] = {};
    const Color dc[count] = { Color(.41, .53, .67), Color(.73, .29, .37), Color(.23, .61, .47), Color(.57, .43, .19) };
    for (uint32_t i = 0; i < count; ++i) {
        Gaussian g = {}; g.position = Vector3(-1.8f + 1.2f * i, 0, -5);
        g.scale = Vector3(.16, .16, .16); g.rotation = Quaternion(); g.opacity = .9;
        g.sh_dc = dc[i]; g.normal = Vector3(0,0,1); g.brush_axes = Vector2(1,1);
        for (int k = 0; k < 3; ++k) { g.sh_1[k] = Vector3(0.07f * (k + 1), -0.05f, 0.08f); }
        SHCompressionMetrics metrics;
        pack_gaussian(g, gaussians[i], metrics, high, 3u, 0u, 24u);
    }
    const uint32_t order[count] = {0, 1, 2, 3};
    const RID atlas = owned.upload(gaussians, sizeof(gaussians));
    const RID indices = owned.upload(order, sizeof(order));
    if (!atlas.is_valid() || !indices.is_valid()) { FAIL("SH cache fixture buffers"); return; }
    SplatRefGPU refs[count];
    for (uint32_t i = 0; i < count; ++i) { refs[i] = { 0u, gs_splat_ref::gs_pack_splat_ref_atlas_index(i, 1u) }; }
    if (rd->buffer_update(instances.data.splat_ref_buffer, 0, sizeof(refs), refs) != OK) { FAIL("SH cache references"); return; }
    InstanceDataGPU row = {};
    row.rotation[3] = row.inv_rotation[3] = row.translation_scale[3] = 1;
    row.params[0] = 1;
    if (rd->buffer_update(instances.data.instance_buffer, 0, sizeof(row), &row) != OK) { FAIL("SH cache instance row"); return; }
    // Enabled grading: exposure +0.7 EV, contrast and saturation 1, no temperature, tint or hue.
    InstanceGradingGPU grading = {};
    grading.primary[0] = 1.0f; grading.primary[1] = 0.7f; grading.primary[2] = 1.0f; grading.primary[3] = 1.0f;
    if (rd->buffer_update(instances.data.instance_grading_buffer, 0, sizeof(grading), &grading) != OK) { FAIL("SH cache grading"); return; }
    auto params = make_render_params(atlas, indices, count, 64, 32, 16);
    bind_instance_pipeline_inputs(params, instances.data, count);
    params.debug_show_performance_hud = false; params.enable_direct_lighting = false;
    params.distance_cull_enabled = false; params.wind_enabled = false;
    params.compute_raster_policy = GaussianSplatting::ComputeRasterPolicy::ForceOff;
    params.request_sh_amortization = true; params.sh_amortization_divisor = 4u;
    auto render = [&](Vector<uint8_t> &r_pixels) {
        ++params.frame_serial;
        const RID texture = tile->render(rd, params);
        return read_texture_pixels(rd, texture, r_pixels) && r_pixels.size() == 64 * 32 * 4;
    };
    // The first amortized frame evaluates every Gaussian (forced refresh).
    Vector<uint8_t> first;
    if (!render(first)) { FAIL("SH cache first frame"); return; }
    if (!tile->test_sh_frame.valid || tile->test_sh_frame.divisor != 4u || !tile->test_sh_frame.force) {
        FAIL("SH cache first frame did not run the forced amortized refresh");
        return;
    }
    CHECK(compute_texture_metrics(first).non_zero_pixels > 0u);
    {
        const RID buffer = tile->_test_sh_color_cache();
        if (!buffer.is_valid() || tile->_test_sh_color_cache_size() < count * sizeof(uint32_t)) { FAIL("SH cache absent"); return; }
        const Vector<uint8_t> bytes = rd->buffer_get_data(buffer, 0, count * sizeof(uint32_t));
        if (bytes.size() != int(count * sizeof(uint32_t))) { FAIL("SH cache readback"); return; }
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t word = 0;
            memcpy(&word, bytes.ptr() + i * sizeof(uint32_t), sizeof(uint32_t));
            CHECK_MESSAGE(word != 0u, "Gaussian ", i, " not cached: the case would not exercise a hit");
        }
    }
    // Two full cycles of divisor 4: every phase draws some Gaussians from hits and one from an update.
    bool phases[4] = {};
    uint32_t differing = 0;
    for (int frame = 0; frame < 8; ++frame) {
        Vector<uint8_t> pixels;
        if (!render(pixels)) { FAIL("SH cache amortized frame"); return; }
        if (!tile->test_sh_frame.valid || tile->test_sh_frame.force || tile->test_sh_frame.divisor != 4u) {
            FAIL("SH cache frame ", frame, " was not an unforced amortized frame");
            return;
        }
        phases[tile->test_sh_frame.phase % 4u] = true;
        differing += pixels == first ? 0u : 1u;
    }
    for (uint32_t phase = 0; phase < 4; ++phase) { CHECK_MESSAGE(phases[phase], "phase ", phase, " never ran"); }
    CHECK_MESSAGE(differing == 0u, differing, " of 8 static frames differ from the forced first frame");
}

// #1737: a splat below one pixel must not cover more than its own footprint. The integral of alpha * exp(-r^2 / 2v) over
// the image is 2 pi alpha v. The raster draws v + l (l = 0.3 px^2) and cuts at tau = GS_RASTER_ALPHA_THRESHOLD, so a splat
// with peak alpha' leaves 2 pi (alpha' - tau) (v + l). For sigma = 0.5 px, alpha = 0.9, tau = 1/255:
//   the splat itself                      2 pi 0.9 0.25            = 1.4137 px
//   compensated, alpha' = 0.9 v / (v + l)  2 pi (0.4091 - tau) 0.55 = 1.4002 px
//   not compensated, alpha' = 0.9         2 pi (0.9 - tau) 0.55    = 3.0966 px
// The row's flag comes from the host rule and the project mode, as for a scan without recorded training.
TEST_CASE("[GaussianSplatting][Sort][LowPass][RequiresGPU] A scan's sub-pixel splats keep their energy by default, and the off mode draws them as before") {
    RenderingDevice *rd = RenderingDevice::get_singleton();
    ProjectSettings *ps = ProjectSettings::get_singleton();
    if (!rd || !ps) { FAIL("low-pass energy test requires a rendering device and project settings"); return; }
    ScopedTileCaptureManagerDevice manager_device(rd);
    const StringName key("rendering/gaussian_splatting/rasterization/antialiasing_compensation");
    struct RestoreSetting {
        ProjectSettings *ps; StringName key; Variant saved;
        ~RestoreSetting() { ps->set_setting(key, saved); }
    } restore{ps, key, ps->get_setting(key)};
    struct Owned {
        RenderingDevice *rd; LocalVector<RID> rids;
        ~Owned() { for (uint32_t i = rids.size(); i-- > 0;) { rd->free(rids[i]); } }
        RID upload(const void *data, uint32_t size) {
            Vector<uint8_t> bytes; if (bytes.resize(size) != OK) { return RID(); }
            memcpy(bytes.ptrw(), data, size); RID value = rd->storage_buffer_create(size, bytes);
            if (value.is_valid()) { rids.push_back(value); } return value;
        }
    } owned{rd, {}};
    // Large, so that the splats stay within 8 degrees of the axis: farther out a sphere projects to a larger ellipse, and
    // the sums above hold for a circle.
    constexpr int width = 512, height = 512;
    constexpr uint32_t count = 9; // 16 px apart, each at another sub-pixel phase.
    Ref<TileRenderer> tile; tile.instantiate();
    if (tile->initialize(rd, Vector2i(width, height), 16) != OK) { FAIL("low-pass energy tile init"); return; }
    struct InstanceOwner {
        RenderingDevice *rd; InstancePipelineTestInputs data;
        ~InstanceOwner() { data.free(rd); }
    } instances{rd, create_instance_pipeline_test_inputs(rd, count)};
    if (!instances.data.is_valid()) { FAIL("low-pass energy instance buffers"); return; }
    const float depth = 5.0f;
    const float unit = depth * std::tan(Math::deg_to_rad(30.0f)) / (0.5f * height); // World size of one pixel (60 degrees).
    PackedGaussian gaussians[count] = {};
    uint32_t order[count] = {};
    const Vector3 no_sh[21] = {};
    for (uint32_t i = 0; i < count; ++i) {
        order[i] = i;
        Gaussian g = {};
        g.position = Vector3((-64.0f + 16.0f * i + (i % 3) / 3.0f) * unit, ((i / 3) / 3.0f) * unit, -depth);
        g.scale = Vector3(0.5f, 0.5f, 0.5f) * unit; g.rotation = Quaternion(); g.opacity = 0.9f;
        g.sh_dc = Color(.5, .5, .5); g.normal = Vector3(0, 0, 1); g.brush_axes = Vector2(1, 1);
        SHCompressionMetrics metrics;
        pack_gaussian(g, gaussians[i], metrics, no_sh, 0u, 0u, 0u);
    }
    const RID atlas = owned.upload(gaussians, sizeof(gaussians));
    const RID indices = owned.upload(order, sizeof(order));
    if (!atlas.is_valid() || !indices.is_valid()) { FAIL("low-pass energy fixture buffers"); return; }
    auto params = make_render_params(atlas, indices, count, width, height, 16);
    bind_instance_pipeline_inputs(params, instances.data, count);
    params.debug_show_performance_hud = false; params.enable_direct_lighting = false;
    params.distance_cull_enabled = false; params.wind_enabled = false;
    params.compute_raster_policy = GaussianSplatting::ComputeRasterPolicy::ForceOff;
    auto energy = [&](const Variant &p_mode) {
        ps->set_setting(key, p_mode);
        InstanceDataGPU row = {};
        row.rotation[3] = row.inv_rotation[3] = row.translation_scale[3] = 1;
        row.params[0] = 1;
        row.ids[1] = gs_low_pass::compensates(gs::settings::get_antialiasing_compensation_mode(ps), gs_low_pass::TRAINING_UNRECORDED, false)
                ? GS_INSTANCE_FLAG_ANTIALIASED : 0u;
        if (rd->buffer_update(instances.data.instance_buffer, 0, sizeof(row), &row) != OK) { return -1.0; }
        ++params.frame_serial;
        Vector<uint8_t> pixels;
        if (!read_texture_pixels(rd, tile->render(rd, params), pixels) || pixels.size() != width * height * 4) { return -1.0; }
        double sum = 0.0;
        for (int i = 3; i < pixels.size(); i += 4) { sum += pixels[i] / 255.0; }
        return sum / count;
    };
    const double compensated = energy(false); // The default, as an old project file stores it.
    const double off = energy(2);
    MESSAGE("energy per splat, px: compensated ", compensated, ", off ", off);
    CHECK(std::abs(compensated - 1.4002) < 0.07);
    CHECK(std::abs(off - 3.0966) < 0.16);
}
#endif


#ifdef TESTS_ENABLED
#include "gs_hlod_page_store_test_fixture.h"
#include "../core/gaussian_splat_scene_director.h"
#include "../nodes/gaussian_splat_world_3d.h"
#include "../renderer/gaussian_splat_renderer.h"
#include "gs_test_pump.h"
#include "../renderer/hlod_node_streamer.h"

TEST_CASE("[GaussianSplatting][HLOD][Sort][RequiresGPU][C][SceneTree] R2 same-frame tint survives far eviction near with deferred-upload control") {
    RenderingDevice *rd = RenderingDevice::get_singleton();
    if (!rd || !WorkerThreadPool::get_singleton()) { FAIL("C R2 needs GpuSorting device and workers"); return; }
    ScopedTileCaptureManagerDevice manager_device(rd);
    TestHlodPageStore::Fixture source;
    if (!source.build(false,2,1,0) || source.snapshot.is_null()) { FAIL("C R2 production V4 fixture"); return; }
    struct Runtime {
        RenderingDevice *rd; HlodNodeStreamer streamer; HlodNodeStreamer::Buffers buffers; LocalVector<RID> owned;
        ~Runtime() { streamer.shutdown(); for (uint32_t i=owned.size();i-- > 0;) { rd->free(owned[i]); } }
        RID upload(uint32_t size, const void *data=nullptr, uint8_t fill=0) {
            Vector<uint8_t> bytes; if (bytes.resize(size) != OK) { return RID(); }
            if (data) { memcpy(bytes.ptrw(),data,size); } else { memset(bytes.ptrw(),fill,size); }
            RID rid=rd->storage_buffer_create(size,bytes); if (rid.is_valid()) { owned.push_back(rid); } return rid;
        }
    } runtime{rd,{}, {},{}};
    HlodNodeStreamer::Config config; config.atlas_pages=source.node_count;
    if (!runtime.streamer.init(source.snapshot,config,uint64_t(source.snapshot->get_instance_id()),rd->get_device_instance_id())) { FAIL("C R2 streamer init"); return; }
    runtime.buffers.atlas=runtime.upload(uint32_t(runtime.streamer.atlas_bytes_capacity()));
    runtime.buffers.chunk_meta=runtime.upload(source.node_count*sizeof(ChunkMetaGPU));
    runtime.buffers.page_table=runtime.upload(source.node_count*runtime.streamer.get_residency().max_pages_per_node()*sizeof(uint32_t),nullptr,255);
    runtime.buffers.page_owner=runtime.upload(config.atlas_pages*sizeof(uint32_t),nullptr,255);
    if (!runtime.buffers.atlas.is_valid() || !runtime.buffers.chunk_meta.is_valid() || !runtime.buffers.page_table.is_valid() || !runtime.buffers.page_owner.is_valid()) { FAIL("C R2 streamer buffers"); return; }
    uint32_t leaf=UINT32_MAX;
    for (uint32_t node=1;node<source.node_count;++node) { if (source.snapshot->nodes[node].topology.child_count==0) { leaf=node; break; } }
    if (leaf==UINT32_MAX) { FAIL("C R2 nonroot leaf required"); return; }
    auto demand = [&](uint32_t node) {
        runtime.streamer.begin_frame(rd,&runtime.buffers);
        gs_hlod_runtime::DesiredRecord desired; desired.node=node;
        runtime.streamer.update(rd,runtime.buffers,&desired,1,nullptr,0);
        return runtime.streamer.resident_mask()[node] != 0;
    };
    const auto near_ready=TestGaussianSplatting::gs_pump_until([&]() { return demand(leaf); });
    if (!near_ready.ready()) { FAIL("C R2 near leaf did not become resident before deadline"); return; }
    ChunkMetaGPU chunk;
    auto read_chunk = [&]() {
        const auto bytes=rd->buffer_get_data(runtime.buffers.chunk_meta,leaf*sizeof(chunk),sizeof(chunk));
        if (bytes.size()!=sizeof(chunk)) { return false; } memcpy(&chunk,bytes.ptr(),sizeof(chunk)); return chunk.splat_count==1;
    };
    if (!read_chunk()) { FAIL("C R2 real resident metadata"); return; }
    Ref<TileRenderer> tile; tile.instantiate();
    if (tile->initialize(rd,Vector2i(32,32),16)!=OK) { FAIL("C R2 tile init"); return; }
    struct Instances { RenderingDevice *rd; InstancePipelineTestInputs inputs; ~Instances() { inputs.free(rd); } } instances{rd,create_instance_pipeline_test_inputs(rd,1)};
    if (!instances.inputs.is_valid()) { FAIL("C R2 instance inputs"); return; }
    const uint32_t order=0, sidecar=0;
    DrawnNodeGPU draw={0,leaf,1,0,{0,0,-5,0}};
    const RID indices=runtime.upload(sizeof(order),&order), draws=runtime.upload(sizeof(draw),&draw), sidecars=runtime.upload(sizeof(sidecar),&sidecar);
    if (!indices.is_valid() || !draws.is_valid() || !sidecars.is_valid()) { FAIL("C R2 draw inputs"); return; }
    InstanceDataGPU row={}; row.rotation[3]=row.inv_rotation[3]=row.translation_scale[3]=row.params[0]=1;
    row.lod[1]=0; row.placement_pad[0]=1;
    if (rd->buffer_update(instances.inputs.instance_buffer,0,sizeof(row),&row)!=OK) { FAIL("C R2 row"); return; }
    auto params=make_render_params(runtime.buffers.atlas,indices,1,32,32,16);
    params.total_gaussians=uint32_t(runtime.streamer.atlas_bytes_capacity()/sizeof(PackedGaussian));
    bind_instance_pipeline_inputs(params,instances.inputs,1);
    params.debug_show_performance_hud=false; params.enable_direct_lighting=false; params.distance_cull_enabled=false;
    params.wind_enabled=false; params.request_sh_amortization=true;
    params.compute_raster_policy=GaussianSplatting::ComputeRasterPolicy::ForceOff;
    // Use the real node setter -> director record -> renderer upload path. The
    // synthetic streamer supplies residency; no authored state is uploaded here.
    struct SubmissionScope {
        GaussianSplatSceneDirector *director = nullptr;
        bool owns_director = false;
        Ref<World3D> space;
        GaussianSplatWorld3D *node = nullptr;
        Ref<GaussianSplatRenderer> renderer;
        ~SubmissionScope() {
            if (node && director) { director->release_world_submission(node->get_instance_id()); }
            renderer.unref();
            if (node) { memdelete(node); }
            if (director && space.is_valid()) { director->teardown_world_for_scenario(space->get_scenario()); }
            if (owns_director) { memdelete(director); }
        }
    } submission_scope;
    submission_scope.node=memnew(GaussianSplatWorld3D);
    // Parent red must stop at the missing API before World3D's constructor,
    // which requires RenderingServer. REQUIRE would not abort this build.
    if (!submission_scope.node->has_method("set_tint") || !submission_scope.node->has_method("clear_all_region_overrides")) { FAIL("C R2 requires the bound region API"); return; }
    if (!RenderingServer::get_singleton()) { FAIL("C R2 requires SceneTree RenderingServer before creating World3D"); return; }
    submission_scope.director=GaussianSplatSceneDirector::get_singleton();
    if (!submission_scope.director) { submission_scope.director=memnew(GaussianSplatSceneDirector); submission_scope.owns_director=true; }
    submission_scope.space.instantiate();
    submission_scope.node->set_world(source.world);
    GaussianSplatSceneDirector::WorldSubmission submission;
    submission.owner_id=submission_scope.node->get_instance_id(); submission.scenario=submission_scope.space->get_scenario();
    source.world->capture_render_input(submission.gaussian_data,submission.payload_source,submission.static_chunks,submission.bounds,submission.metadata);
    submission.hlod_snapshot=source.snapshot; submission.hlod_world_key=uint64_t(source.world->get_instance_id());
    if (!submission_scope.director->submit_world_submission(submission)) { FAIL("C R2 real director submission"); return; }
    submission_scope.renderer=submission_scope.director->get_shared_renderer(submission_scope.space.ptr());
    if (submission_scope.renderer.is_null() || submission_scope.renderer->get_device_state().rd!=rd) { FAIL("C R2 real renderer must use harness device"); return; }
    submission_scope.node->call("clear_all_region_overrides");
    auto render = [&](Vector<uint8_t> &pixels) {
        SplatRefGPU ref={0,chunk.atlas_base};
        if (rd->buffer_update(instances.inputs.splat_ref_buffer,0,sizeof(ref),&ref)!=OK) { return false; }
        submission_scope.renderer->test_begin_region_override_frame();
        if (!submission_scope.renderer->sync_region_overrides()) { return false; }
        params.region_override_buffer=submission_scope.renderer->get_region_override_buffer(); ++params.frame_serial;
        return read_texture_pixels(rd,tile->render(rd,params),pixels) && pixels.size()==32*32*4;
    };
    Vector<uint8_t> warm;
    // The canonical warm-up uses the same streamed Gaussian in front of the camera.
    row.translation_scale[2]=-5;
    if (rd->buffer_update(instances.inputs.instance_buffer,0,sizeof(row),&row)!=OK || !render(warm)) { FAIL("C R2 canonical warmup"); return; }
    row.translation_scale[2]=0;
    if (rd->buffer_update(instances.inputs.instance_buffer,0,sizeof(row),&row)!=OK) { FAIL("C R2 relative row"); return; }
    params.hlod_relative=true; params.hlod_draw_entry_buffer=sidecars; params.hlod_draw_list_buffer=draws;
    params.hlod_page_owner_buffer=runtime.buffers.page_owner; params.chunk_meta_buffer=runtime.buffers.chunk_meta;
    params.hlod_source_generation=1; params.hlod_content_generation=1;
    if (!tile->prepare_hlod_scratch(params,64u*1024u)) { FAIL("C R2 HLOD admission"); return; }
    auto green = [](const Vector<uint8_t> &pixels) {
        int visible=0;
        for (int i=0;i<pixels.size();i+=4) {
            if (pixels[i] || pixels[i+1] || pixels[i+2]) { ++visible; if (!(pixels[i+1]>pixels[i] && pixels[i+1]>pixels[i+2])) { return false; } }
        }
        return visible>0;
    };
    for (bool deferred : {false,true}) {
        submission_scope.renderer->test_defer_region_override_upload(false);
        submission_scope.node->call("set_tint",Color(0,1,0),0.0f);
        Vector<uint8_t> before, first, second;
        if (!render(before)) { FAIL("C R2 baseline"); return; }
        CHECK(!green(before));
        submission_scope.renderer->test_defer_region_override_upload(deferred);
        CHECK(submission_scope.renderer->test_region_override_upload_is_deferred()==deferred);
        submission_scope.node->call("set_tint",Color(0,1,0),1.0f);
        if (!render(first)) { FAIL("C R2 setter frame"); return; }
        if (!deferred) { CHECK(green(first)); } else { CHECK(first==before); CHECK(!green(first)); }
        if (!render(second)) { FAIL("C R2 next frame"); return; }
        CHECK(green(second));
    }
    submission_scope.renderer->test_defer_region_override_upload(false);
    // Far uses the real coarser node, then evicts the actual nonroot page run.
    const auto far_ready=TestGaussianSplatting::gs_pump_until([&]() { return demand(0); });
    if (!far_ready.ready()) { FAIL("C R2 far root residency deadline"); return; }
    const auto evicted=TestGaussianSplatting::gs_pump_until([&]() { demand(0); return runtime.streamer._test_evict_node(leaf)==OK; });
    if (!evicted.ready()) { FAIL("C R2 leaf never became evictable"); return; }
    CHECK(runtime.streamer.resident_mask()[leaf]==0);
    const auto readmitted=TestGaussianSplatting::gs_pump_until([&]() { return demand(leaf); });
    if (!readmitted.ready() || !read_chunk()) { FAIL("C R2 readmission deadline or metadata"); return; }
    ++params.hlod_content_generation;
    Vector<uint8_t> after_eviction;
    if (!render(after_eviction)) { FAIL("C R2 pixels after eviction"); return; }
    CHECK(green(after_eviction));
}
#endif
