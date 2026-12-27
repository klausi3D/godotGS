// Contracts of code every route shares, moved here from the chunk streaming route's test files (deletion plan 2026-12-23,
// package A3) so that they survive that route:
//   - GaussianData::capture_chunk_snapshot() under a concurrent writer (was test_gpu_streaming.cpp);
//   - the file handles of StagedFileChunkPayloadSource over reader restarts, #1179 (was
//     test_gaussian_streaming_lifecycle.cpp);
//   - the instance content generation of the one route, #1630 (was test_gpu_streaming.cpp);
//   - the owner mismatch rules of ResourceOwnerMismatchContract (was test_gpu_streaming.cpp);
// and, new, the route's own proof of the depth pass's per-splat frustum, size and distance tests on a placed object. "Instance
// depth Stage-B applies frustum/screen/distance culling" (test_renderer_pipeline.h) drives them through the resident direct
// publisher and stays until that publisher is deleted.
#include "test_macros.h"
#include "gs_test_pump.h"
#include "gs_test_route_render.h"
#include "../core/gaussian_data.h"
#include "../core/streaming_chunk_payload_source.h"
#include "../interfaces/gpu_sorting_pipeline.h"
#include "../renderer/gaussian_splat_renderer.h"
#include "../renderer/resource_owner_mismatch_contract.h"
#include "../renderer/tile_renderer.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/os/os.h"
#include "core/os/semaphore.h"
#include "core/os/thread.h"
#include <atomic>
#include <cstring>

extern "C" int test_shared_route_contracts_cpp_force_link() { return 0; }

namespace {

Ref<::GaussianData> _row_of_splats(uint32_t p_count) {
    LocalVector<Gaussian> gaussians;
    gaussians.resize(p_count);
    for (uint32_t i = 0; i < p_count; i++) {
        Gaussian &g = gaussians[i];
        g.position = Vector3(i * 0.1f, i * 0.2f, i * 0.3f);
        g.scale = Vector3(0.5f, 0.5f, 0.5f);
        g.rotation = Quaternion();
        g.opacity = 0.9f;
        g.sh_dc = Color(1.0f, 0.5f, 0.2f, 0.9f);
    }
    Ref<::GaussianData> data;
    data.instantiate();
    data->set_gaussians(gaussians);
    return data;
}

Ref<::GaussianData> _cluster_of_splats(uint32_t p_count, const Vector3 &p_center) {
    LocalVector<Gaussian> gaussians;
    gaussians.resize(p_count);
    for (uint32_t i = 0; i < p_count; i++) {
        Gaussian &g = gaussians[i];
        g.position = p_center + Vector3(float(i % 16) * 0.01f, float((i / 16) % 16) * 0.01f, float(i / 256) * 0.01f);
        g.scale = Vector3(0.05f, 0.05f, 0.05f);
        g.rotation = Quaternion();
        g.opacity = 0.95f;
        g.sh_dc = Color(0.8f, 0.7f, 0.6f, 0.95f);
    }
    Ref<::GaussianData> data;
    data.instantiate();
    data->set_gaussians(gaussians);
    return data;
}

bool _is_equal_approx_vec3(const Vector3 &p_a, const Vector3 &p_b) {
    return Math::is_equal_approx(p_a.x, p_b.x) &&
            Math::is_equal_approx(p_a.y, p_b.y) &&
            Math::is_equal_approx(p_a.z, p_b.z);
}

bool _is_equal_approx_color(const Color &p_a, const Color &p_b) {
    return Math::is_equal_approx(p_a.r, p_b.r) &&
            Math::is_equal_approx(p_a.g, p_b.g) &&
            Math::is_equal_approx(p_a.b, p_b.b) &&
            Math::is_equal_approx(p_a.a, p_b.a);
}

struct SnapshotPositionStressContext {
    Ref<::GaussianData> data;
    const PackedVector3Array *pattern_a = nullptr;
    const PackedVector3Array *pattern_b = nullptr;
    uint32_t splat_count = 0;

    std::atomic<bool> stop{false};
    std::atomic<bool> writer_failed{false};
    std::atomic<bool> reader_failed{false};

    Semaphore writer_begin;
    Semaphore writer_done;
    Semaphore reader_begin;
    Semaphore reader_done;
};

bool _snapshot_matches_position_pattern(const LocalVector<Gaussian> &p_snapshot, const PackedVector3Array &p_pattern) {
    if ((int)p_snapshot.size() != p_pattern.size()) {
        return false;
    }
    for (uint32_t i = 0; i < p_snapshot.size(); i++) {
        if (!_is_equal_approx_vec3(p_snapshot[i].position, p_pattern[i])) {
            return false;
        }
    }
    return true;
}

void _snapshot_position_writer_thread(void *p_userdata) {
    SnapshotPositionStressContext *ctx = static_cast<SnapshotPositionStressContext *>(p_userdata);
    if (!ctx || !ctx->data.is_valid() || !ctx->pattern_a || !ctx->pattern_b) {
        return;
    }

    uint32_t iteration = 0;
    while (true) {
        ctx->writer_begin.wait();
        if (ctx->stop.load(std::memory_order_acquire)) {
            break;
        }

        const PackedVector3Array &pattern = (iteration % 2 == 0) ? *ctx->pattern_a : *ctx->pattern_b;
        if (pattern.size() != int(ctx->splat_count)) {
            ctx->writer_failed.store(true, std::memory_order_release);
            ctx->writer_done.post();
            continue;
        }

        ctx->data->set_positions(pattern);
        iteration++;
        ctx->writer_done.post();
    }
}

void _snapshot_position_reader_thread(void *p_userdata) {
    SnapshotPositionStressContext *ctx = static_cast<SnapshotPositionStressContext *>(p_userdata);
    if (!ctx || !ctx->data.is_valid() || !ctx->pattern_a || !ctx->pattern_b) {
        return;
    }

    while (true) {
        ctx->reader_begin.wait();
        if (ctx->stop.load(std::memory_order_acquire)) {
            break;
        }

        LocalVector<Gaussian> gaussians_snapshot;
        LocalVector<Vector3> sh_snapshot;
        uint32_t sh_first = 0;
        uint32_t sh_high = 0;
        const bool capture_ok = ctx->data->capture_chunk_snapshot(0, ctx->splat_count,
                gaussians_snapshot, sh_snapshot, sh_first, sh_high);
        if (!capture_ok) {
            ctx->reader_failed.store(true, std::memory_order_release);
            ctx->reader_done.post();
            continue;
        }

        const bool matches_a = _snapshot_matches_position_pattern(gaussians_snapshot, *ctx->pattern_a);
        const bool matches_b = _snapshot_matches_position_pattern(gaussians_snapshot, *ctx->pattern_b);
        if (!matches_a && !matches_b) {
            ctx->reader_failed.store(true, std::memory_order_release);
        }

        ctx->reader_done.post();
    }
}

struct SnapshotSHStressContext {
    Ref<::GaussianData> data;
    const PackedFloat32Array *dc_only_data = nullptr;
    const PackedFloat32Array *full_data = nullptr;
    uint32_t splat_count = 0;

    std::atomic<bool> stop{false};
    std::atomic<bool> writer_failed{false};
    std::atomic<bool> reader_failed{false};

    Semaphore writer_begin;
    Semaphore writer_done;
    Semaphore reader_begin;
    Semaphore reader_done;
};

Color _dc_only_color_for_index(uint32_t p_index) {
    const float base = float(p_index) * 0.0001f;
    return Color(0.1f + base, 0.2f + base, 0.3f + base, 1.0f);
}

Color _full_color_for_index(uint32_t p_index) {
    const float base = float(p_index) * 0.0001f;
    return Color(0.4f + base, 0.5f + base, 0.6f + base, 1.0f);
}

Vector3 _full_first_order_for_index(uint32_t p_index, uint32_t p_term) {
    const float base = float(p_index) * 0.0002f;
    return Vector3(1.0f + float(p_term) + base,
            2.0f + float(p_term) + base,
            3.0f + float(p_term) + base);
}

Vector3 _full_high_order_for_index(uint32_t p_index, uint32_t p_term) {
    const float base = float(p_index) * 0.0003f;
    if (p_term == 0) {
        return Vector3(7.0f + base, 8.0f + base, 9.0f + base);
    }
    return Vector3(10.0f + base, 11.0f + base, 12.0f + base);
}

void _snapshot_sh_writer_thread(void *p_userdata) {
    SnapshotSHStressContext *ctx = static_cast<SnapshotSHStressContext *>(p_userdata);
    if (!ctx || !ctx->data.is_valid() || !ctx->dc_only_data || !ctx->full_data) {
        return;
    }

    uint32_t iteration = 0;
    while (true) {
        ctx->writer_begin.wait();
        if (ctx->stop.load(std::memory_order_acquire)) {
            break;
        }

        const PackedFloat32Array &sh_data = (iteration % 2 == 0) ? *ctx->dc_only_data : *ctx->full_data;
        ctx->data->set_spherical_harmonics(sh_data);
        iteration++;
        ctx->writer_done.post();
    }
}

void _snapshot_sh_reader_thread(void *p_userdata) {
    SnapshotSHStressContext *ctx = static_cast<SnapshotSHStressContext *>(p_userdata);
    if (!ctx || !ctx->data.is_valid()) {
        return;
    }

    while (true) {
        ctx->reader_begin.wait();
        if (ctx->stop.load(std::memory_order_acquire)) {
            break;
        }

        LocalVector<Gaussian> gaussians_snapshot;
        LocalVector<Vector3> sh_snapshot;
        uint32_t sh_first = 0;
        uint32_t sh_high = 0;
        const bool capture_ok = ctx->data->capture_chunk_snapshot(0, ctx->splat_count,
                gaussians_snapshot, sh_snapshot, sh_first, sh_high);
        if (!capture_ok || gaussians_snapshot.size() != int(ctx->splat_count)) {
            ctx->reader_failed.store(true, std::memory_order_release);
            ctx->reader_done.post();
            continue;
        }

        bool snapshot_valid = true;
        if (sh_high == 0) {
            snapshot_valid = sh_first == 0 && sh_snapshot.is_empty();
            for (uint32_t i = 0; snapshot_valid && i < ctx->splat_count; i++) {
                const Gaussian &g = gaussians_snapshot[i];
                if (!_is_equal_approx_color(g.sh_dc, _dc_only_color_for_index(i))) {
                    snapshot_valid = false;
                    break;
                }
                for (uint32_t j = 0; j < 3; j++) {
                    if (!_is_equal_approx_vec3(g.sh_1[j], Vector3())) {
                        snapshot_valid = false;
                        break;
                    }
                }
            }
        } else if (sh_high == 2) {
            snapshot_valid = sh_first == 3 && sh_snapshot.size() == int(ctx->splat_count * 2);
            for (uint32_t i = 0; snapshot_valid && i < ctx->splat_count; i++) {
                const Gaussian &g = gaussians_snapshot[i];
                if (!_is_equal_approx_color(g.sh_dc, _full_color_for_index(i))) {
                    snapshot_valid = false;
                    break;
                }
                for (uint32_t j = 0; j < 3; j++) {
                    if (!_is_equal_approx_vec3(g.sh_1[j], _full_first_order_for_index(i, j))) {
                        snapshot_valid = false;
                        break;
                    }
                }
                const uint32_t base = i * 2;
                if (!_is_equal_approx_vec3(sh_snapshot[base + 0], _full_high_order_for_index(i, 0)) ||
                        !_is_equal_approx_vec3(sh_snapshot[base + 1], _full_high_order_for_index(i, 1))) {
                    snapshot_valid = false;
                    break;
                }
            }
        } else {
            snapshot_valid = false;
        }

        if (!snapshot_valid) {
            ctx->reader_failed.store(true, std::memory_order_release);
        }

        ctx->reader_done.post();
    }
}

} // namespace

TEST_CASE("[GaussianSplatting][DataAuthority] Chunk snapshot stays coherent under concurrent position mutations") {
#ifndef THREADS_ENABLED
    FAIL("THREADS_ENABLED is not enabled in this build");
    return;
#endif

    const uint32_t splat_count = 65536;
    Ref<::GaussianData> data = _row_of_splats(splat_count);

    PackedVector3Array pattern_a;
    PackedVector3Array pattern_b;
    pattern_a.resize(splat_count);
    pattern_b.resize(splat_count);
    Vector3 *pattern_a_write = pattern_a.ptrw();
    Vector3 *pattern_b_write = pattern_b.ptrw();
    for (uint32_t i = 0; i < splat_count; i++) {
        pattern_a_write[i] = Vector3(11.0f, float(i), -3.0f);
        pattern_b_write[i] = Vector3(-7.0f, float(i) + 0.25f, 5.0f);
    }
    data->set_positions(pattern_a);

    SnapshotPositionStressContext ctx;
    ctx.data = data;
    ctx.pattern_a = &pattern_a;
    ctx.pattern_b = &pattern_b;
    ctx.splat_count = splat_count;

    Thread writer_thread;
    Thread reader_thread;
    writer_thread.start(_snapshot_position_writer_thread, &ctx);
    reader_thread.start(_snapshot_position_reader_thread, &ctx);

    constexpr uint32_t iterations = 96;
    for (uint32_t i = 0; i < iterations; i++) {
        if ((i % 2) == 0) {
            ctx.writer_begin.post();
            Thread::yield();
            ctx.reader_begin.post();
        } else {
            ctx.reader_begin.post();
            Thread::yield();
            ctx.writer_begin.post();
        }
        ctx.writer_done.wait();
        ctx.reader_done.wait();
    }

    ctx.stop.store(true, std::memory_order_release);
    ctx.writer_begin.post();
    ctx.reader_begin.post();
    writer_thread.wait_to_finish();
    reader_thread.wait_to_finish();

    CHECK_FALSE(ctx.writer_failed.load(std::memory_order_acquire));
    CHECK_FALSE(ctx.reader_failed.load(std::memory_order_acquire));
}

TEST_CASE("[GaussianSplatting][DataAuthority] Chunk snapshot stays coherent under concurrent SH mutations") {
#ifndef THREADS_ENABLED
    FAIL("THREADS_ENABLED is not enabled in this build");
    return;
#endif

    const uint32_t splat_count = 8192;
    Ref<::GaussianData> data = _row_of_splats(splat_count);

    PackedFloat32Array dc_only_data;
    dc_only_data.resize(splat_count * 3);
    float *dc_write = dc_only_data.ptrw();

    constexpr uint32_t full_sh_high_order = 2;
    constexpr uint32_t full_sh_first_order = 3;
    constexpr uint32_t full_floats_per_gaussian = (1 + full_sh_first_order + full_sh_high_order) * 3;
    PackedFloat32Array full_data;
    full_data.resize(splat_count * full_floats_per_gaussian);
    float *full_write = full_data.ptrw();

    for (uint32_t i = 0; i < splat_count; i++) {
        const Color dc_only_color = _dc_only_color_for_index(i);
        const uint32_t dc_base = i * 3;
        dc_write[dc_base + 0] = dc_only_color.r;
        dc_write[dc_base + 1] = dc_only_color.g;
        dc_write[dc_base + 2] = dc_only_color.b;

        const uint32_t full_base = i * full_floats_per_gaussian;
        const Color full_color = _full_color_for_index(i);
        full_write[full_base + 0] = full_color.r;
        full_write[full_base + 1] = full_color.g;
        full_write[full_base + 2] = full_color.b;
        for (uint32_t j = 0; j < full_sh_first_order; j++) {
            const Vector3 coeff = _full_first_order_for_index(i, j);
            const uint32_t coeff_base = full_base + 3 + (j * 3);
            full_write[coeff_base + 0] = coeff.x;
            full_write[coeff_base + 1] = coeff.y;
            full_write[coeff_base + 2] = coeff.z;
        }
        for (uint32_t j = 0; j < full_sh_high_order; j++) {
            const Vector3 coeff = _full_high_order_for_index(i, j);
            const uint32_t coeff_base = full_base + 3 + (full_sh_first_order * 3) + (j * 3);
            full_write[coeff_base + 0] = coeff.x;
            full_write[coeff_base + 1] = coeff.y;
            full_write[coeff_base + 2] = coeff.z;
        }
    }

    data->set_spherical_harmonics(dc_only_data);

    SnapshotSHStressContext ctx;
    ctx.data = data;
    ctx.dc_only_data = &dc_only_data;
    ctx.full_data = &full_data;
    ctx.splat_count = splat_count;

    Thread writer_thread;
    Thread reader_thread;
    writer_thread.start(_snapshot_sh_writer_thread, &ctx);
    reader_thread.start(_snapshot_sh_reader_thread, &ctx);

    constexpr uint32_t iterations = 72;
    for (uint32_t i = 0; i < iterations; i++) {
        if ((i % 2) == 0) {
            ctx.writer_begin.post();
            Thread::yield();
            ctx.reader_begin.post();
        } else {
            ctx.reader_begin.post();
            Thread::yield();
            ctx.writer_begin.post();
        }
        ctx.writer_done.wait();
        ctx.reader_done.wait();
    }

    ctx.stop.store(true, std::memory_order_release);
    ctx.writer_begin.post();
    ctx.reader_begin.post();
    writer_thread.wait_to_finish();
    reader_thread.wait_to_finish();

    CHECK_FALSE(ctx.writer_failed.load(std::memory_order_acquire));
    CHECK_FALSE(ctx.reader_failed.load(std::memory_order_acquire));
}

TEST_CASE("[GaussianSplatting][DataAuthority] Owner mismatch contract encodes remediation paths deterministically") {
    ResourceOwnerMismatchContract::Inputs invalid_rid_inputs;
    invalid_rid_inputs.rid_valid = false;
    const ResourceOwnerMismatchContract::Decision invalid_rid_decision =
            ResourceOwnerMismatchContract::evaluate(invalid_rid_inputs);
    CHECK_FALSE(invalid_rid_decision.mismatch_detected);
    CHECK(ResourceOwnerMismatchContract::validate(invalid_rid_inputs, invalid_rid_decision));

    ResourceOwnerMismatchContract::Inputs matched_owner_inputs;
    matched_owner_inputs.rid_valid = true;
    matched_owner_inputs.has_owner = true;
    matched_owner_inputs.owner_instance_id = 42;
    matched_owner_inputs.active_instance_id = 42;
    const ResourceOwnerMismatchContract::Decision matched_owner_decision =
            ResourceOwnerMismatchContract::evaluate(matched_owner_inputs);
    CHECK_FALSE(matched_owner_decision.mismatch_detected);
    CHECK(ResourceOwnerMismatchContract::validate(matched_owner_inputs, matched_owner_decision));

    ResourceOwnerMismatchContract::Inputs foreign_owner_inputs;
    foreign_owner_inputs.rid_valid = true;
    foreign_owner_inputs.has_owner = true;
    foreign_owner_inputs.owner_instance_id = 100;
    foreign_owner_inputs.active_instance_id = 200;
    const ResourceOwnerMismatchContract::Decision foreign_owner_decision =
            ResourceOwnerMismatchContract::evaluate(foreign_owner_inputs);
    CHECK(foreign_owner_decision.mismatch_detected);
    CHECK(foreign_owner_decision.should_attempt_release);
    CHECK_FALSE(foreign_owner_decision.should_force_invalidate_after_release);
    CHECK(ResourceOwnerMismatchContract::validate(foreign_owner_inputs, foreign_owner_decision));

    ResourceOwnerMismatchContract::Inputs missing_owner_inputs;
    missing_owner_inputs.rid_valid = true;
    missing_owner_inputs.has_owner = false;
    missing_owner_inputs.owner_instance_id = 0;
    missing_owner_inputs.active_instance_id = 300;
    const ResourceOwnerMismatchContract::Decision missing_owner_decision =
            ResourceOwnerMismatchContract::evaluate(missing_owner_inputs);
    CHECK(missing_owner_decision.mismatch_detected);
    CHECK(missing_owner_decision.should_attempt_release);
    CHECK(missing_owner_decision.should_force_invalidate_after_release);
    CHECK(ResourceOwnerMismatchContract::validate(missing_owner_inputs, missing_owner_decision));
}

// #1179: StagedFileChunkPayloadSource cached one FileAccess per Thread::ID and never evicted ids of exited threads, so every
// restart of its readers left open handles on the world file behind. Handles now come from a pool bounded by the captures
// that run at the same time.
TEST_CASE("[GaussianSplatting][WorldIO] Restarted reader threads do not leak payload file handles (#1179)") {
    const uint32_t splat_count = 128;
    LocalVector<Gaussian> gaussians;
    gaussians.resize(splat_count);
    for (uint32_t i = 0; i < splat_count; i++) {
        Gaussian &g = gaussians[i];
        g.position = Vector3(float(i) * 0.05f, 0.0f, -2.0f);
        g.scale = Vector3(0.05f, 0.05f, 0.05f);
        g.rotation = Quaternion();
        g.opacity = 1.0f;
        g.sh_dc = Color(1.0f, 0.85f, 0.7f, 1.0f);
    }
    const String path = OS::get_singleton()->get_temp_path().path_join(
            vformat("godotgs_handles_1179_%d.gsplatpayload", int64_t(OS::get_singleton()->get_ticks_usec())));
    {
        Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
        if (f.is_null()) {
            FAIL("could not open the temporary payload file for writing");
            return;
        }
        f->store_buffer(reinterpret_cast<const uint8_t *>(gaussians.ptr()), uint64_t(splat_count) * sizeof(Gaussian));
    }
    Ref<StagedFileChunkPayloadSource> source;
    source.instantiate();
    source->configure(path, 0, 0, splat_count, 0, 0, 0, AABB());

    constexpr uint32_t READERS = 3;
    // More restarts than the bound, so a handle kept per exited thread would exceed it.
    constexpr uint32_t RESTARTS = READERS + 3;
    struct Reader {
        Ref<StagedFileChunkPayloadSource> source;
        bool ok = false;
        static void run(void *p_userdata) {
            Reader *self = static_cast<Reader *>(p_userdata);
            LocalVector<Gaussian> read;
            LocalVector<Vector3> sh;
            uint32_t first_order = 0, high_order = 0;
            self->ok = self->source->capture_chunk_snapshot(0, 128, read, sh, first_order, high_order) && read.size() == 128u;
        }
    };
    uint32_t reads = 0;
    for (uint32_t round = 0; round < RESTARTS; round++) {
        Reader readers[READERS];
        Thread threads[READERS];
        for (uint32_t i = 0; i < READERS; i++) {
            readers[i].source = source;
            threads[i].start(Reader::run, &readers[i]);
        }
        for (uint32_t i = 0; i < READERS; i++) {
            threads[i].wait_to_finish();
            reads += readers[i].ok ? 1u : 0u;
        }
    }
    const uint64_t file_opens = source->get_file_open_count();
    const uint64_t bytes_read = source->get_bytes_read();
    source.unref();
    DirAccess::remove_absolute(path);

    if (reads != RESTARTS * READERS) {
        FAIL("fixture precondition: every reader must read the chunk (", reads, " of ", RESTARTS * READERS, ")");
        return;
    }
    // Every read really went through the file...
    CHECK(bytes_read == uint64_t(reads) * splat_count * sizeof(Gaussian));
    CHECK(file_opens >= 1);
    // ...and the open handles stay bounded by what can read at the same time, not by how many threads ever existed.
    CHECK(file_opens <= uint64_t(READERS));
}

// #1630: on the HLOD route (C1, the objects-only bundle of a GaussianSplatNode3D, on a present target), no longer on path (b).
// The predicate is the path (b) one: the generation settles on a static scene, and a budget change moves it.
TEST_CASE("[GaussianSplatting][RoutePipeline][SceneTree][RequiresGPU] Instance content generation tracks instance pipeline budget changes") {
    const uint32_t total_gaussians = 16384;
    Ref<GaussianData> data = _cluster_of_splats(total_gaussians, Vector3(-0.08f, -0.08f, -10.0f));
    Projection projection;
    projection.set_perspective(60.0f, 1.0f, 0.1f, 5000.0f);
    TestGaussianSplatting::GsTestRouteRender route(TestGaussianSplatting::GsRouteCase::C1_NODE, data, Size2i(512, 512),
            Transform3D(), projection, "#1630 budget change");
    route.use_real_frames();
    if (!route.warm_up()) {
        FAIL(route.get_failure());
        return;
    }
    const Ref<GaussianSplatRenderer> &renderer = route.get_renderer();

    uint64_t stable_generation_prev = 0;
    uint64_t stable_generation_curr = 0;
    bool rendered_stable_frame = false;
    const auto stable_generation = TestGaussianSplatting::gs_pump_until([&]() {
        route.render_frame();
        rendered_stable_frame = route.route_drew();
        if (!rendered_stable_frame) {
            return false;
        }
        if (renderer->has_rendered_content()) {
            stable_generation_prev = stable_generation_curr;
            stable_generation_curr = renderer->get_instance_pipeline_content_generation();
        }
        return stable_generation_prev != 0 && stable_generation_prev == stable_generation_curr;
    });

    if (!stable_generation.ready()) {
        FAIL("Instance pipeline content generation did not stabilize on the route (last two samples ", stable_generation_prev,
                ", ", stable_generation_curr, ") ", stable_generation.describe());
        return;
    }
    CHECK(rendered_stable_frame);

    const uint64_t generation_before_budget_change = stable_generation_curr;
    const int previous_max_splats = renderer->get_max_splats();
    renderer->set_max_splats(MAX(1024, previous_max_splats / 2));
    renderer->clear_instance_pipeline_buffers();

    uint64_t generation_after_budget_change = generation_before_budget_change;
    bool rendered_changed_frame = false;
    const auto changed_generation = TestGaussianSplatting::gs_pump_until([&]() {
        route.render_frame();
        rendered_changed_frame = route.route_drew();
        if (!rendered_changed_frame) {
            return false;
        }
        generation_after_budget_change = renderer->get_instance_pipeline_content_generation();
        return generation_after_budget_change != generation_before_budget_change;
    });
    if (!changed_generation.ready()) {
        FAIL("Instance pipeline budget change did not advance content generation on the route ", changed_generation.describe());
        renderer->set_max_splats(previous_max_splats);
        return;
    }

    CHECK(rendered_changed_frame);
    CHECK(generation_after_budget_change != generation_before_budget_change);
    route.check_no_path_b();
    renderer->set_max_splats(previous_max_splats);
}

// #1630: a static scene on the route keeps its content generation over many frames while the bundle is still published
// every frame (route entry, view, restore). Before the fix every publication bumped it: +4 per frame, so the tile stage's
// descriptor caches were invalidated every frame. The publication count is checked too, so a stable generation cannot come
// from frames that published nothing.
TEST_CASE("[GaussianSplatting][RoutePipeline][SceneTree][RequiresGPU] Instance content generation stays stable on a static route scene (#1630)") {
    const uint32_t total_gaussians = 16384;
    Ref<GaussianData> data = _cluster_of_splats(total_gaussians, Vector3(-0.08f, -0.08f, -10.0f));
    Projection projection;
    projection.set_perspective(60.0f, 1.0f, 0.1f, 5000.0f);
    TestGaussianSplatting::GsTestRouteRender route(TestGaussianSplatting::GsRouteCase::C1_NODE, data, Size2i(512, 512),
            Transform3D(), projection, "#1630 static scene");
    route.use_real_frames();
    if (!route.warm_up()) {
        FAIL(route.get_failure());
        return;
    }
    const Ref<GaussianSplatRenderer> &renderer = route.get_renderer();
    Ref<TileRenderer> tile = renderer->get_tile_renderer();
    if (tile.is_null()) {
        FAIL("the route's renderer has no tile renderer");
        return;
    }

    // Settle first (the first route frames may still change the content), with a deadline.
    uint64_t previous = 0;
    uint64_t current = 0;
    const auto settled = TestGaussianSplatting::gs_pump_until([&]() {
        route.render_frame();
        if (!route.route_drew()) {
            return false;
        }
        previous = current;
        current = renderer->get_instance_pipeline_content_generation();
        return previous != 0 && previous == current;
    });
    // Not fatal: the frames below then measure what the unsettled generation costs (publications, descriptor invalidations).
    CHECK_MESSAGE(settled.ready(), "the route's content generation never settled on a static scene (last two samples ",
            previous, ", ", current, ") ", settled.describe());

    constexpr uint32_t FRAMES = 32;
    const uint64_t generation = renderer->get_instance_pipeline_content_generation();
    const uint64_t bundle_generation = renderer->get_instance_pipeline_buffers().hlod_content_generation;
    const uint64_t publications_before = renderer->get_resource_state().hlod_content_serial;
    const uint64_t descriptors_before = tile->_test_descriptor_cache_snapshot().generation;
    uint32_t route_frames = 0;
    uint32_t changed_frames = 0;
    uint64_t first_changed = 0;
    for (uint32_t frame = 0; frame < FRAMES; ++frame) {
        route.render_frame();
        route_frames += route.route_drew() ? 1u : 0u;
        const uint64_t now = renderer->get_instance_pipeline_content_generation();
        if (now != generation || renderer->get_instance_pipeline_buffers().hlod_content_generation != bundle_generation) {
            if (changed_frames++ == 0) {
                first_changed = now;
            }
        }
    }
    const uint64_t publications = renderer->get_resource_state().hlod_content_serial - publications_before;
    const uint64_t descriptor_invalidations = tile->_test_descriptor_cache_snapshot().generation - descriptors_before;
    MESSAGE("#1630 static scene over ", FRAMES, " frames: publications ", publications, ", content generation changes ",
            changed_frames, ", tile descriptor invalidations ", descriptor_invalidations);
    CHECK_MESSAGE(route_frames == FRAMES, "the route drew ", route_frames, " of ", FRAMES, " frames");
    CHECK_MESSAGE(publications >= FRAMES, "the bundle was published ", publications, " times in ", FRAMES,
            " frames: a stable generation without publications proves nothing");
    CHECK_MESSAGE(changed_frames == 0u, "the content generation changed on ", changed_frames, " of ", FRAMES,
            " frames of a static scene (", generation, " -> ", first_changed, ")");
    route.check_no_path_b();
}

// The depth pass's own count of accepted splats, as the clamp pass after it stored it (IndirectDispatchLayout::unclamped_total).
static int64_t _depth_pass_accepted(const Ref<GaussianSplatRenderer> &p_renderer) {
    RenderingDevice *rd = p_renderer->get_device_state().rd;
    const RID count = p_renderer->get_instance_pipeline_buffers().instance_count_buffer;
    GaussianSplatting::IndirectDispatchLayout layout = {};
    if (!rd || !count.is_valid()) { return -1; }
    const Vector<uint8_t> bytes = rd->buffer_get_data(count, 0, sizeof(layout));
    if (bytes.size() != int(sizeof(layout))) { return -1; }
    memcpy(&layout, bytes.ptr(), sizeof(layout));
    return int64_t(layout.unclamped_total);
}

// The depth pass (depth_compute.glsl) tests every splat of a placed object against the frustum, the tiny-splat radius and the
// draw distance. Half of the splats lie in view and half 30 m to the side; in each half every second splat is small.
TEST_CASE("[GaussianSplatting][RoutePipeline][SceneTree][RequiresGPU] Depth pass culls the splats of a placed object by frustum, size and distance") {
    constexpr uint32_t COUNT = 8192;
    LocalVector<Gaussian> gaussians;
    gaussians.resize(COUNT);
    for (uint32_t i = 0; i < COUNT; i++) {
        Gaussian &g = gaussians[i];
        g = Gaussian{};
        g.position = Vector3((i < COUNT / 2 ? -0.8f : 30.0f) + float(i % 64) * 0.025f, (float((i / 64) % 64) - 32.0f) * 0.03f, -10.0f);
        const float radius = (i % 2) == 0 ? 1.0f : 0.06f; // At 10 m in 512 px: above and below the 64 px radius used here.
        g.scale = Vector3(radius, radius, radius);
        g.rotation = Quaternion();
        g.opacity = 1.0f;
        g.sh_dc = Color(1.0f, 1.0f, 1.0f, 1.0f);
    }
    Ref<::GaussianData> data;
    data.instantiate();
    data->set_gaussians(gaussians);
    Projection projection;
    projection.set_perspective(60.0f, 1.0f, 0.1f, 200.0f);
    TestGaussianSplatting::GsTestRouteRender route(TestGaussianSplatting::GsRouteCase::C1_NODE, data, Size2i(512, 512), Transform3D(), projection,
            "per-splat culling");
    route.use_real_frames();
    if (!route.warm_up()) {
        FAIL(route.get_failure());
        return;
    }
    const Ref<GaussianSplatRenderer> &renderer = route.get_renderer();
    struct Filters {
        const char *name;
        bool frustum;
        float tiny_radius;
        float max_distance;
        int64_t expected;
    };
    // Every filter alone, from the same baseline and back to it, so no count can come from the filter before.
    const Filters cases[] = {
        { "no filter", false, 0.0f, 0.0f, COUNT },
        { "frustum", true, 0.0f, 0.0f, COUNT / 2 },
        { "no filter again", false, 0.0f, 0.0f, COUNT },
        { "tiny splats", false, 64.0f, 0.0f, COUNT / 2 },
        { "no filter after tiny", false, 0.0f, 0.0f, COUNT },
        { "distance", false, 0.0f, 15.0f, COUNT / 2 },
    };
    renderer->set_lod_enabled(true);
    renderer->set_lod_bias(1.0f);
    renderer->set_lod_min_screen_size(0.0f);
    for (const Filters &filters : cases) {
        renderer->set_frustum_culling(filters.frustum);
        renderer->set_tiny_splat_screen_radius(filters.tiny_radius);
        renderer->set_lod_max_distance(filters.max_distance);
        int64_t accepted = -1;
        const auto drawn = TestGaussianSplatting::gs_pump_until([&]() {
            route.render_frame();
            accepted = _depth_pass_accepted(renderer);
            return route.route_drew() && accepted == filters.expected;
        }, 3ULL * 1000ULL * 1000ULL);
        CHECK_MESSAGE(drawn.ready(), String(filters.name), ": the depth pass kept ", accepted, " of ", COUNT, " splats, expected ", filters.expected, " (",
                renderer->get_resource_state().hlod_reason, ") ", drawn.describe());
    }
    route.check_no_path_b();
}
