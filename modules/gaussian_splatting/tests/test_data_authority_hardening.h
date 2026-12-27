/**************************************************************************/
/*  test_data_authority_hardening.h                                       */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/

#pragma once

// Tests pinning the Wave 2 data authority hardening rules:
//   - GaussianData is the only mutable runtime truth.
//   - Its bulk mutators invalidate derived state (octree, animation cache).
//   - apply_animation_at_time() is gone; animation stays a non-destructive
//     view through the get_animated_*() accessors.
//   - GaussianSplatAsset packed setters are not a runtime mutation path.
//     Once the asset has handed out a GaussianData the payload is sealed.
//   - Raw storage accessors document their thread contract and fire a
//     dev-build diagnostic for obvious misuse.

#include "../animation/animation_state_machine.h"
#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_asset.h"
#include "../core/gaussian_splat_merge_utils.h"
#include "../core/streaming_quantization.h"
#include "../renderer/gaussian_gpu_layout.h"
#include "core/io/resource.h"
#include "core/os/semaphore.h"
#include "core/os/thread.h"
#include "core/templates/local_vector.h"
#include "tests/test_macros.h"

#include <atomic>
#include <cstring>
#include <limits>
#include <type_traits>
#include <utility>

namespace TestGaussianSplatting {

// Namespace-scope SFINAE probe used to pin apply_animation_at_time() as
// permanently removed. MSVC disallows template members inside a local
// struct, so the detector lives at namespace scope.
template <typename T, typename = void>
struct _HasApplyAnimationAtTime : std::false_type {};

template <typename T>
struct _HasApplyAnimationAtTime<T,
        decltype((void)std::declval<T *>()->apply_animation_at_time(0.0f))>
        : std::true_type {};

namespace {

Gaussian _make_authority_test_splat(const Vector3 &p_position,
        const Color &p_color = Color(1, 1, 1, 1),
        const Vector3 &p_scale = Vector3(1, 1, 1)) {
    Gaussian g;
    g.position = p_position;
    g.scale = p_scale;
    g.rotation = Quaternion();
    g.opacity = p_color.a;
    g.sh_dc = p_color;
    g.normal = Vector3(0, 1, 0);
    g.area = 1.0f;
    g.brush_axes = Vector2(1.0f, 1.0f);
    g.stroke_age = 0.0f;
    g.painterly_meta = 0;
    g.render_meta = 0;
    return g;
}

LocalVector<Gaussian> _make_authority_test_cloud() {
    LocalVector<Gaussian> splats;
    splats.resize(4);
    splats[0] = _make_authority_test_splat(Vector3(-2, 0, 0), Color(1, 0, 0, 1));
    splats[1] = _make_authority_test_splat(Vector3(2, 0, 0), Color(0, 1, 0, 1));
    splats[2] = _make_authority_test_splat(Vector3(0, -2, 0), Color(0, 0, 1, 1));
    splats[3] = _make_authority_test_splat(Vector3(0, 2, 0), Color(1, 1, 0, 1));
    return splats;
}

#ifdef THREADS_ENABLED
struct _AnimatedAccessorRaceContext {
    Ref<::GaussianData> data;
    uint32_t splat_count = 0;
    std::atomic<bool> stop{ false };
    std::atomic<int> invalid_samples{ 0 };
};

static bool _is_finite_color(const Color &p_color) {
    return Math::is_finite(p_color.r) &&
            Math::is_finite(p_color.g) &&
            Math::is_finite(p_color.b) &&
            Math::is_finite(p_color.a);
}

static void _animated_accessor_reader_thread(void *p_userdata) {
    _AnimatedAccessorRaceContext *ctx = static_cast<_AnimatedAccessorRaceContext *>(p_userdata);
    if (!ctx || !ctx->data.is_valid()) {
        return;
    }

    while (!ctx->stop.load(std::memory_order_acquire)) {
        for (uint32_t i = 0; i < ctx->splat_count; i++) {
            const int index = static_cast<int>(i);
            const Vector3 position = ctx->data->get_animated_position(index, -1.0f);
            const Color color = ctx->data->get_animated_color(index, -1.0f);
            const float opacity = ctx->data->get_animated_opacity(index, -1.0f);
            const Vector3 scale = ctx->data->get_animated_scale(index, -1.0f);
            const Quaternion rotation = ctx->data->get_animated_rotation(index, -1.0f);
            if (!position.is_finite() || !_is_finite_color(color) ||
                    !Math::is_finite(opacity) || !scale.is_finite() ||
                    !rotation.is_finite()) {
                ctx->invalid_samples.fetch_add(1, std::memory_order_relaxed);
            }
        }

        if (ctx->data->get_animated_position(-1, 0.0f) != Vector3() ||
                ctx->data->get_animated_color(-1, 0.0f) != Color() ||
                ctx->data->get_animated_opacity(-1, 0.0f) != 1.0f ||
                ctx->data->get_animated_scale(-1, 0.0f) != Vector3(1, 1, 1) ||
                ctx->data->get_animated_rotation(-1, 0.0f) != Quaternion()) {
            ctx->invalid_samples.fetch_add(1, std::memory_order_relaxed);
        }

        Thread::yield();
    }
}
#endif

static Ref<GaussianSplatAsset> _make_asset_snapshot_pattern(float p_marker, const Color &p_color) {
    Ref<GaussianSplatAsset> asset;
    asset.instantiate();

    constexpr int splat_count = 8;
    asset->set_splat_count(splat_count);

    PackedFloat32Array positions;
    positions.resize(splat_count * 3);
    PackedColorArray colors;
    colors.resize(splat_count);
    PackedFloat32Array scales;
    scales.resize(splat_count * 3);
    PackedFloat32Array rotations;
    rotations.resize(splat_count * 4);
    PackedFloat32Array opacity_logits;
    opacity_logits.resize(splat_count);
    PackedInt32Array palette_ids;
    palette_ids.resize(splat_count);
    PackedInt32Array painterly_flags;
    painterly_flags.resize(splat_count);
    PackedFloat32Array normals;
    normals.resize(splat_count * 3);
    PackedFloat32Array brush_axes;
    brush_axes.resize(splat_count * 2);
    PackedFloat32Array stroke_ages;
    stroke_ages.resize(splat_count);

    for (int i = 0; i < splat_count; i++) {
        positions.set(i * 3 + 0, p_marker);
        positions.set(i * 3 + 1, p_marker + float(i));
        positions.set(i * 3 + 2, -p_marker);
        colors.set(i, p_color);
        scales.set(i * 3 + 0, Math::abs(p_marker) + 1.0f);
        scales.set(i * 3 + 1, Math::abs(p_marker) + 2.0f);
        scales.set(i * 3 + 2, Math::abs(p_marker) + 3.0f);
        rotations.set(i * 4 + 0, 1.0f);
        rotations.set(i * 4 + 1, 0.0f);
        rotations.set(i * 4 + 2, 0.0f);
        rotations.set(i * 4 + 3, 0.0f);
        opacity_logits.set(i, p_marker);
        palette_ids.set(i, int(p_marker) & 0xffff);
        painterly_flags.set(i, (int(p_marker) + 7) & 0xffff);
        normals.set(i * 3 + 0, 0.0f);
        normals.set(i * 3 + 1, p_marker > 0.0f ? 1.0f : -1.0f);
        normals.set(i * 3 + 2, 0.0f);
        brush_axes.set(i * 2 + 0, p_marker);
        brush_axes.set(i * 2 + 1, p_marker + 0.5f);
        stroke_ages.set(i, p_marker + float(i) * 0.25f);
    }

    asset->set_positions(positions);
    asset->set_colors(colors);
    asset->set_scales(scales);
    asset->set_rotations(rotations);
    asset->set_opacity_logits(opacity_logits);
    asset->set_palette_ids(palette_ids);
    asset->set_painterly_flags(painterly_flags);
    asset->set_normals(normals);
    asset->set_brush_axes(brush_axes);
    asset->set_stroke_ages(stroke_ages);
    asset->set_source_path(vformat("res://snapshot_pattern_%s.ply", p_marker > 0.0f ? "a" : "b"));
    return asset;
}

static bool _snapshot_has_expected_core_sizes(const GaussianSplatAsset::PayloadSnapshot &p_snapshot, int p_splat_count) {
    if (p_snapshot.splat_count != uint32_t(p_splat_count)) {
        return false;
    }
    if (p_snapshot.positions.size() != p_splat_count * 3 || p_snapshot.colors.size() != p_splat_count) {
        return false;
    }
    if (p_snapshot.scales.size() != p_splat_count * 3 || p_snapshot.rotations.size() != p_splat_count * 4) {
        return false;
    }
    return p_snapshot.opacity_logits.size() == p_splat_count;
}

static bool _snapshot_has_expected_painterly_sizes(const GaussianSplatAsset::PayloadSnapshot &p_snapshot, int p_splat_count) {
    if (p_snapshot.palette_ids.size() != p_splat_count || p_snapshot.painterly_flags.size() != p_splat_count) {
        return false;
    }
    if (p_snapshot.normals.size() != p_splat_count * 3 || p_snapshot.brush_axes.size() != p_splat_count * 2) {
        return false;
    }
    return p_snapshot.stroke_ages.size() == p_splat_count;
}

static bool _snapshot_entry_core_matches(const GaussianSplatAsset::PayloadSnapshot &p_snapshot, int p_index, float p_marker, const Color &p_color) {
    if (!Math::is_equal_approx(p_snapshot.positions[p_index * 3 + 0], p_marker)) {
        return false;
    }
    if (!Math::is_equal_approx(p_snapshot.positions[p_index * 3 + 1], p_marker + float(p_index))) {
        return false;
    }
    if (!Math::is_equal_approx(p_snapshot.positions[p_index * 3 + 2], -p_marker)) {
        return false;
    }
    if (p_snapshot.colors[p_index] != p_color) {
        return false;
    }
    return Math::is_equal_approx(p_snapshot.scales[p_index * 3 + 0], Math::abs(p_marker) + 1.0f);
}

static bool _snapshot_entry_metadata_matches(const GaussianSplatAsset::PayloadSnapshot &p_snapshot, int p_index, float p_marker) {
    if (!Math::is_equal_approx(p_snapshot.opacity_logits[p_index], p_marker)) {
        return false;
    }
    if (p_snapshot.palette_ids[p_index] != (int(p_marker) & 0xffff)) {
        return false;
    }
    return p_snapshot.painterly_flags[p_index] == ((int(p_marker) + 7) & 0xffff);
}

static bool _snapshot_entry_painterly_matches(const GaussianSplatAsset::PayloadSnapshot &p_snapshot, int p_index, float p_marker) {
    const float expected_normal_y = p_marker > 0.0f ? 1.0f : -1.0f;
    if (!Math::is_equal_approx(p_snapshot.normals[p_index * 3 + 1], expected_normal_y)) {
        return false;
    }
    if (!Math::is_equal_approx(p_snapshot.brush_axes[p_index * 2 + 0], p_marker)) {
        return false;
    }
    return Math::is_equal_approx(p_snapshot.stroke_ages[p_index], p_marker + float(p_index) * 0.25f);
}

static bool _snapshot_entry_matches_pattern(const GaussianSplatAsset::PayloadSnapshot &p_snapshot, int p_index, float p_marker, const Color &p_color) {
    return _snapshot_entry_core_matches(p_snapshot, p_index, p_marker, p_color) &&
            _snapshot_entry_metadata_matches(p_snapshot, p_index, p_marker) &&
            _snapshot_entry_painterly_matches(p_snapshot, p_index, p_marker);
}

static bool _snapshot_matches_pattern(const GaussianSplatAsset::PayloadSnapshot &p_snapshot, float p_marker, const Color &p_color) {
    constexpr int splat_count = 8;
    if (!_snapshot_has_expected_core_sizes(p_snapshot, splat_count)) {
        return false;
    }
    if (!_snapshot_has_expected_painterly_sizes(p_snapshot, splat_count)) {
        return false;
    }

    for (int i = 0; i < splat_count; i++) {
        if (!_snapshot_entry_matches_pattern(p_snapshot, i, p_marker, p_color)) {
            return false;
        }
    }
    return true;
}

#ifdef THREADS_ENABLED
struct _AssetSnapshotCopyRaceContext {
    Ref<GaussianSplatAsset> target;
    Ref<GaussianSplatAsset> asset_a;
    Ref<GaussianSplatAsset> asset_b;
    std::atomic<bool> stop{ false };
    std::atomic<int> invalid_snapshots{ 0 };
    Semaphore writer_begin;
    Semaphore writer_done;
    Semaphore reader_begin;
    Semaphore reader_done;
};

static void _asset_snapshot_writer_thread(void *p_userdata) {
    _AssetSnapshotCopyRaceContext *ctx = static_cast<_AssetSnapshotCopyRaceContext *>(p_userdata);
    if (!ctx || ctx->target.is_null() || ctx->asset_a.is_null() || ctx->asset_b.is_null()) {
        return;
    }

    int iteration = 0;
    while (true) {
        ctx->writer_begin.wait();
        if (ctx->stop.load(std::memory_order_acquire)) {
            break;
        }

        Ref<Resource> source = (iteration % 2) == 0 ? ctx->asset_a : ctx->asset_b;
        ctx->target->copy_from(source);
        iteration++;
        ctx->writer_done.post();
    }
}

static void _asset_snapshot_reader_thread(void *p_userdata) {
    _AssetSnapshotCopyRaceContext *ctx = static_cast<_AssetSnapshotCopyRaceContext *>(p_userdata);
    if (!ctx || ctx->target.is_null()) {
        return;
    }

    while (true) {
        ctx->reader_begin.wait();
        if (ctx->stop.load(std::memory_order_acquire)) {
            break;
        }

        const GaussianSplatAsset::PayloadSnapshot snapshot = ctx->target->capture_payload_snapshot();
        const bool matches_a = _snapshot_matches_pattern(snapshot, 11.0f, Color(1, 0, 0, 1));
        const bool matches_b = _snapshot_matches_pattern(snapshot, -23.0f, Color(0, 1, 0, 1));
        if (!matches_a && !matches_b) {
            ctx->invalid_snapshots.fetch_add(1, std::memory_order_relaxed);
        }
        ctx->reader_done.post();
    }
}
#endif

} // namespace

TEST_CASE("[GaussianSplatting][DataAuthority] Bulk setters invalidate octree and animation caches") {
    Ref<::GaussianData> data;
    data.instantiate();
    data->set_gaussians(_make_authority_test_cloud());

    // Build an octree anchored to the initial positions and query a cell that
    // matches splat[0] at (-2, 0, 0). Query should return at least one hit.
    data->build_octree();
    TypedArray<int> hits_before = data->query_octree(AABB(Vector3(-3, -1, -1), Vector3(2, 2, 2)));
    CHECK_MESSAGE(hits_before.size() > 0, "Octree should index splat 0 at (-2,0,0) prior to bulk mutation.");

    // Move every splat far away. Under the pre-fix behavior this did not
    // invalidate the octree, so query_octree() would still report hits near
    // the old positions. The hardening flushes the octree on bulk set_positions.
    PackedVector3Array far_positions;
    far_positions.resize(4);
    far_positions.set(0, Vector3(500, 500, 500));
    far_positions.set(1, Vector3(501, 500, 500));
    far_positions.set(2, Vector3(500, 501, 500));
    far_positions.set(3, Vector3(500, 500, 501));
    data->set_positions(far_positions);

    TypedArray<int> hits_after_move = data->query_octree(AABB(Vector3(-3, -1, -1), Vector3(2, 2, 2)));
    CHECK_MESSAGE(hits_after_move.size() == 0,
            "set_positions() must invalidate the octree so old positions do not leak.");

    // Rebuild octree at the new location; the new query should now find splats.
    data->build_octree();
    TypedArray<int> hits_new = data->query_octree(AABB(Vector3(499, 499, 499), Vector3(3, 3, 3)));
    CHECK(hits_new.size() > 0);

    // set_scales/set_rotations/set_opacities all feed derived bounds+caches
    // too; verify they at least bump the content revision so dependent
    // consumers re-read the payload.
    const uint64_t revision_before_scales = data->get_content_revision();
    PackedVector3Array scales;
    scales.resize(4);
    for (int i = 0; i < 4; i++) {
        scales.set(i, Vector3(2.0f, 2.0f, 2.0f));
    }
    data->set_scales(scales);
    CHECK(data->get_content_revision() > revision_before_scales);

    const uint64_t revision_before_opacities = data->get_content_revision();
    PackedFloat32Array opacities;
    opacities.resize(4);
    for (int i = 0; i < 4; i++) {
        opacities.set(i, 0.25f);
    }
    data->set_opacities(opacities);
    CHECK(data->get_content_revision() > revision_before_opacities);

    const uint64_t revision_before_rotations = data->get_content_revision();
    TypedArray<Quaternion> rotations;
    rotations.resize(4);
    for (int i = 0; i < 4; i++) {
        rotations[i] = Quaternion(Vector3(0, 1, 0), Math::deg_to_rad(45.0f));
    }
    data->set_rotations(rotations);
    CHECK(data->get_content_revision() > revision_before_rotations);
}

TEST_CASE("[GaussianSplatting][DataAuthority] Animation sampling is non-destructive") {
    Ref<::GaussianData> data;
    data.instantiate();
    data->set_gaussians(_make_authority_test_cloud());

    // Snapshot the base positions so we can verify they never shift under us.
    Vector<Vector3> baseline_positions;
    {
        const Gaussian *g = data->get_gaussians();
        REQUIRE(g != nullptr);
        baseline_positions.resize(data->get_count());
        for (int i = 0; i < data->get_count(); i++) {
            baseline_positions.write[i] = g[i].position;
        }
    }

    Ref<GaussianSplatting::GaussianAnimationStateMachine> anim;
    anim.instantiate();
    anim->set_splat_count(data->get_count());
    data->set_animation_state_machine(anim);

    // With no animated tracks, get_animated_position() is a pass-through.
    for (int i = 0; i < data->get_count(); i++) {
        const Vector3 sampled = data->get_animated_position(i, 0.5f);
        CHECK(sampled.is_equal_approx(baseline_positions[i]));
    }

    // Core invariant: calling get_animated_* must NOT mutate the base payload.
    const Gaussian *after_sample = data->get_gaussians();
    REQUIRE(after_sample != nullptr);
    for (int i = 0; i < data->get_count(); i++) {
        CHECK_MESSAGE(after_sample[i].position.is_equal_approx(baseline_positions[i]),
                "Sampling animation must leave the base GaussianData position untouched.");
    }

    // apply_animation_at_time() has been removed from the public API entirely.
    // This compile-time check pins that removal in place: if a future change
    // adds the symbol back, this static_assert stops being well-formed.
    static_assert(!_HasApplyAnimationAtTime<::GaussianData>::value,
            "GaussianData::apply_animation_at_time() must stay removed -- animation is a non-destructive view.");
}

TEST_CASE("[GaussianSplatting][DataAuthority] duplicate() of splat data has the splats, and edits of the copy stay there") {
    LocalVector<Gaussian> splats;
    splats.resize(8);
    LocalVector<Vector3> high_order;
    high_order.resize(8 * 5);
    for (uint32_t i = 0; i < 8; i++) {
        splats[i] = _make_authority_test_splat(Vector3(float(i), 1.0f, 2.0f), Color(0.5f, 0.25f, 0.75f, 0.8f), Vector3(1.0f, 1.0f, 1.0f));
        for (uint32_t k = 0; k < 5; k++) {
            high_order[i * 5 + k] = Vector3(float(i), float(k), 0.5f);
        }
    }
    Ref<::GaussianData> data;
    data.instantiate();
    data->set_gaussian_payload(splats, high_order, 3, 5, true, true);
    data->set_meta("project", 7);
    data->set_runtime_position(2, Vector3(9.0f, 9.0f, 9.0f)); // not committed
    for (bool deep : { false, true }) {
        const Ref<::GaussianData> copy = data->duplicate(deep);
        if (copy.is_null() || copy->get_count() != 8) {
            FAIL("the copy has no splats, deep ", deep);
            continue;
        }
        LocalVector<Gaussian> copied;
        LocalVector<Vector3> copied_high;
        uint32_t first = 0, high = 0;
        CHECK(copy->capture_chunk_snapshot(0, 8, copied, copied_high, first, high));
        CHECK((first == 3 && high == 5 && copied_high.size() == high_order.size()));
        CHECK(std::memcmp(copied.ptr(), splats.ptr(), 8 * sizeof(Gaussian)) == 0);
        CHECK(std::memcmp(copied_high.ptr(), high_order.ptr(), high_order.size() * sizeof(Vector3)) == 0);
        CHECK(copy->get_sh_degree() == data->get_sh_degree());
        CHECK((copy->get_2d_mode() && copy->get_antialiased()));
        CHECK(int(copy->get_meta("project", 0)) == 7);
        CHECK(copy->has_modifications());
        copy->commit_runtime_changes();
        CHECK(copy->get_gaussian(2).position == Vector3(9.0f, 9.0f, 9.0f));
        CHECK(data->get_gaussian(2).position == Vector3(2.0f, 1.0f, 2.0f));
        CHECK(data->has_modifications());
        // The other way round, and the other arrays.
        PackedFloat32Array opacities;
        opacities.resize(8);
        opacities.fill(0.25f);
        data->set_opacities(opacities);
        CHECK(copy->get_gaussian(5).opacity == splats[5].opacity);
        CHECK(splats[5].opacity != 0.25f);
        data->set_gaussian_payload(splats, high_order, 3, 5, true, true);
        data->set_runtime_position(2, Vector3(9.0f, 9.0f, 9.0f));
        copy->resize(3);
        CHECK(data->get_count() == 8);
        CHECK(copy->capture_chunk_snapshot(0, 3, copied, copied_high, first, high));
        CHECK(data->capture_chunk_snapshot(0, 8, copied, copied_high, first, high));
        CHECK(std::memcmp(copied_high.ptr(), high_order.ptr(), high_order.size() * sizeof(Vector3)) == 0);
    }
}

#ifdef THREADS_ENABLED
TEST_CASE("[GaussianSplatting][DataAuthority] The bounding box is that of one state while another thread moves the splats") {
    constexpr uint32_t splat_count = 200000; // so that a box takes longer to compute than a write waits
    LocalVector<Gaussian> splats;
    splats.resize(splat_count);
    for (uint32_t i = 0; i < splat_count; i++) {
        splats[i] = _make_authority_test_splat(Vector3(), Color(0.5f, 0.25f, 0.75f, 0.8f), Vector3(1.0f, 1.0f, 1.0f));
    }
    Ref<::GaussianData> data;
    data.instantiate();
    data->set_gaussians(splats);
    PackedVector3Array near_positions, far_positions;
    near_positions.resize_initialized(splat_count);
    far_positions.resize_initialized(splat_count);
    for (uint32_t i = 0; i < splat_count; i++) {
        far_positions.set(int(i), Vector3(1000.0f, 0.0f, 0.0f));
    }
    data->set_positions(far_positions);
    const AABB far_box = data->get_aabb();
    data->set_positions(near_positions);
    const AABB near_box = data->get_aabb();
    CHECK(near_box != far_box);
    std::atomic<bool> stop{ false };
    std::atomic<uint32_t> writes{ 0 };
    std::thread writer([&]() {
        for (bool far_next = true; !stop.load(); far_next = !far_next) {
            data->set_positions(far_next ? far_positions : near_positions);
            ++writes;
        }
    });
    uint32_t mixed = 0, seen_near = 0, seen_far = 0;
    for (int i = 0; i < 400 || (writes.load() < 50 && i < 20000); i++) {
        const AABB box = data->get_aabb();
        seen_near += box == near_box ? 1 : 0;
        seen_far += box == far_box ? 1 : 0;
        mixed += box != near_box && box != far_box ? 1 : 0;
    }
    stop.store(true);
    writer.join();
    CHECK(writes.load() >= 50); // or nothing was written meanwhile
    CHECK((seen_near > 0 && seen_far > 0));
    CHECK_MESSAGE(mixed == 0, mixed, " boxes span both states");
}
#endif

TEST_CASE("[GaussianSplatting][DataAuthority] Animated accessors tolerate concurrent payload mutation") {
#ifndef THREADS_ENABLED
    MESSAGE("Skipping - THREADS_ENABLED is not enabled in this build");
    return;
#else
    constexpr uint32_t splat_count = 64;
    LocalVector<Gaussian> splats;
    splats.resize(splat_count);
    for (uint32_t i = 0; i < splat_count; i++) {
        splats[i] = _make_authority_test_splat(Vector3(float(i), 0.0f, 0.0f),
                Color(float(i % 7) / 6.0f, 0.25f, 0.75f, 0.8f),
                Vector3(1.0f, 1.0f, 1.0f));
    }

    Ref<::GaussianData> data;
    data.instantiate();
    data->set_gaussians(splats);

    Ref<GaussianSplatting::GaussianAnimationStateMachine> animation;
    animation.instantiate();
    animation->set_splat_count(splat_count);
    data->set_animation_state_machine(animation);

    PackedVector3Array positions_a;
    PackedVector3Array positions_b;
    PackedVector3Array scales_a;
    PackedVector3Array scales_b;
    PackedFloat32Array opacities_a;
    PackedFloat32Array opacities_b;
    TypedArray<Quaternion> rotations_a;
    TypedArray<Quaternion> rotations_b;
    positions_a.resize(splat_count);
    positions_b.resize(splat_count);
    scales_a.resize(splat_count);
    scales_b.resize(splat_count);
    opacities_a.resize(splat_count);
    opacities_b.resize(splat_count);
    rotations_a.resize(splat_count);
    rotations_b.resize(splat_count);
    for (uint32_t i = 0; i < splat_count; i++) {
        const int index = static_cast<int>(i);
        positions_a.set(index, Vector3(float(i), 1.0f, 2.0f));
        positions_b.set(index, Vector3(-float(i), 3.0f, 4.0f));
        scales_a.set(index, Vector3(1.0f, 1.5f, 2.0f));
        scales_b.set(index, Vector3(2.0f, 1.0f, 0.5f));
        opacities_a.set(index, 0.25f);
        opacities_b.set(index, 0.85f);
        rotations_a[index] = Quaternion();
        rotations_b[index] = Quaternion(Vector3(0.0f, 1.0f, 0.0f), Math::deg_to_rad(30.0f));
    }

    _AnimatedAccessorRaceContext ctx;
    ctx.data = data;
    ctx.splat_count = splat_count;

    Thread reader_thread;
    const Thread::ID reader_id = reader_thread.start(_animated_accessor_reader_thread, &ctx);
    REQUIRE(reader_id != Thread::UNASSIGNED_ID);

    for (uint32_t iteration = 0; iteration < 96; iteration++) {
        const bool use_a = (iteration % 2) == 0;
        data->set_animation_enabled(use_a);
        data->set_animation_state_machine((iteration % 8) == 0 ? Ref<GaussianSplatting::GaussianAnimationStateMachine>() : animation);
        data->set_positions(use_a ? positions_a : positions_b);
        data->set_scales(use_a ? scales_a : scales_b);
        data->set_opacities(use_a ? opacities_a : opacities_b);
        data->set_rotations(use_a ? rotations_a : rotations_b);
        CHECK(data->get_gaussian(0).position.is_finite());
        Thread::yield();
    }

    ctx.stop.store(true, std::memory_order_release);
    reader_thread.wait_to_finish();

    CHECK(ctx.invalid_samples.load(std::memory_order_relaxed) == 0);
#endif
}

TEST_CASE("[GaussianSplatting][DataAuthority] GaussianSplatAsset packed setters are sealed at runtime") {
    Ref<GaussianSplatAsset> asset;
    asset.instantiate();

    // Fresh assets still populate through the public property surface used by
    // import/deserialization before first runtime promotion.
    PackedFloat32Array bootstrap_positions;
    bootstrap_positions.resize(12);
    for (int i = 0; i < bootstrap_positions.size(); i++) {
        bootstrap_positions.set(i, float(i));
    }
    asset->set_splat_count(4);
    asset->set_positions(bootstrap_positions);
    CHECK(asset->get_positions().size() == bootstrap_positions.size());

    // Populate the asset through the legitimate persistence boundary.
    Ref<::GaussianData> data;
    data.instantiate();
    data->set_gaussians(_make_authority_test_cloud());
    const int splat_count = data->get_count();
    REQUIRE(splat_count > 0);
    REQUIRE(asset->populate_from_gaussian_data(data) == OK);
    CHECK(asset->get_splat_count() == (uint32_t)splat_count);

    // Asset is now sealed: handing out the runtime GaussianData keeps the seal.
    Ref<::GaussianData> runtime = asset->get_gaussian_data();
    REQUIRE(runtime.is_valid());
    CHECK(runtime->get_count() == splat_count);

    // Capture the asset positions buffer before attempting a sealed mutation.
    PackedFloat32Array before_positions = asset->get_positions();

    // Attempting an asset packed setter while sealed must NOT change the
    // underlying payload. We accept either a hard-fail or a silent no-op --
    // the required outcome is that the asset does not treat itself as a live
    // mutable runtime authority.
    PackedFloat32Array mutated;
    mutated.resize(before_positions.size());
    for (int i = 0; i < mutated.size(); i++) {
        mutated.set(i, 999.0f);
    }
    {
        // Suppress the expected ERR_PRINT so the test log stays clean.
        ERR_PRINT_OFF;
        asset->set_positions(mutated);
        ERR_PRINT_ON;
    }
    PackedFloat32Array after_positions = asset->get_positions();
    REQUIRE(after_positions.size() == before_positions.size());
    bool positions_unchanged = true;
    for (int i = 0; i < after_positions.size(); i++) {
        if (!Math::is_equal_approx(after_positions[i], before_positions[i])) {
            positions_unchanged = false;
            break;
        }
    }
    CHECK_MESSAGE(positions_unchanged,
            "Sealed GaussianSplatAsset must reject runtime set_positions() writes.");

    // Public same-count "reseat" must stay rejected once runtime authority
    // has been handed out. Reopening the setters here would recreate split
    // authority between the asset arrays and the live GaussianData.
    {
        ERR_PRINT_OFF;
        asset->set_splat_count(splat_count);
        asset->set_positions(mutated);
        ERR_PRINT_ON;
    }
    PackedFloat32Array after_rejected_reseat = asset->get_positions();
    REQUIRE(after_rejected_reseat.size() == before_positions.size());
    bool reseat_rejected = true;
    for (int i = 0; i < after_rejected_reseat.size(); i++) {
        if (!Math::is_equal_approx(after_rejected_reseat[i], before_positions[i])) {
            reseat_rejected = false;
            break;
        }
    }
    CHECK_MESSAGE(reseat_rejected,
            "Sealed GaussianSplatAsset must reject same-count set_splat_count() reopen attempts.");

    const Gaussian *runtime_ptr = runtime->get_gaussians();
    REQUIRE(runtime_ptr != nullptr);
    CHECK(runtime_ptr[0].position.is_equal_approx(Vector3(-2, 0, 0)));

    // populate_from_gaussian_data() is the legitimate override path and must
    // work regardless of prior seal state.
    Ref<::GaussianData> rewrite_data;
    rewrite_data.instantiate();
    rewrite_data->set_gaussians(_make_authority_test_cloud());
    REQUIRE(asset->populate_from_gaussian_data(rewrite_data) == OK);
}

TEST_CASE("[GaussianSplatting][DataAuthority] GaussianSplatAsset payload snapshots stay coherent across copy_from reloads") {
#ifndef THREADS_ENABLED
    MESSAGE("Skipping - THREADS_ENABLED is not enabled in this build");
    return;
#else
    Ref<GaussianSplatAsset> asset_a = _make_asset_snapshot_pattern(11.0f, Color(1, 0, 0, 1));
    Ref<GaussianSplatAsset> asset_b = _make_asset_snapshot_pattern(-23.0f, Color(0, 1, 0, 1));
    Ref<GaussianSplatAsset> target = _make_asset_snapshot_pattern(11.0f, Color(1, 0, 0, 1));

    // Seal the target first so copy_from() also proves the hot-reload unseal
    // path is serialized against snapshot reads.
    Ref<::GaussianData> runtime = target->get_gaussian_data();
    REQUIRE(runtime.is_valid());

    _AssetSnapshotCopyRaceContext ctx;
    ctx.target = target;
    ctx.asset_a = asset_a;
    ctx.asset_b = asset_b;

    Thread writer_thread;
    Thread reader_thread;
    writer_thread.start(_asset_snapshot_writer_thread, &ctx);
    reader_thread.start(_asset_snapshot_reader_thread, &ctx);

    constexpr uint32_t iterations = 128;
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

    CHECK_MESSAGE(ctx.invalid_snapshots.load(std::memory_order_acquire) == 0,
            "Payload snapshots must observe one complete asset generation, never mixed arrays/metadata during copy_from().");
#endif
}

namespace {

// Records payload_version at the moment `changed` fires. That instant is the one that
// matters: GaussianSplatNode3D::_on_asset_changed() re-registers with the scene
// director synchronously, and InstanceStore::refresh_asset() keeps the cached
// GaussianData whenever the version it reads then has not moved.
class GS1174PayloadVersionProbe : public Object {
public:
    GaussianSplatAsset *asset = nullptr;
    int emissions = 0;
    uint32_t version_at_emit = 0;
    void on_changed() {
        emissions++;
        version_at_emit = asset->get_payload_version();
    }
};

} // namespace

// #1174: GaussianSplatNode3D::reload_asset() loads with CACHE_MODE_REPLACE, which applies
// Resource::copy_from() to the SAME asset object. The packed setters it runs never bumped
// payload_version, so the director's AssetRecord kept rendering the pre-reload GaussianData.
TEST_CASE("[GaussianSplatting][DataAuthority] A copy_from hot reload bumps payload_version before it announces the change (#1174)") {
    Ref<GaussianSplatAsset> target = _make_asset_snapshot_pattern(11.0f, Color(1, 0, 0, 1));
    Ref<GaussianSplatAsset> reloaded_source = _make_asset_snapshot_pattern(-23.0f, Color(0, 1, 0, 1));

    // Materialise (and seal) the target the way registration does, so the reload has a
    // cached payload to invalidate and has to take the unseal path.
    Ref<::GaussianData> before_reload = target->get_gaussian_data();
    REQUIRE(before_reload.is_valid());
    const uint32_t version_before = target->get_payload_version();

    GS1174PayloadVersionProbe *probe = memnew(GS1174PayloadVersionProbe);
    probe->asset = target.ptr();
    const Callable on_changed = callable_mp(probe, &GS1174PayloadVersionProbe::on_changed);
    target->connect(SNAME("changed"), on_changed);

    REQUIRE(target->copy_from(reloaded_source) == OK);

    // The reload really replaced the lanes (otherwise a version check proves nothing).
    const PackedFloat32Array reloaded_positions = target->get_positions();
    if (reloaded_positions.is_empty()) {
        target->disconnect(SNAME("changed"), on_changed);
        memdelete(probe);
        FAIL("copy_from() must leave the reloaded positions in place");
        return;
    }
    CHECK(reloaded_positions[0] == doctest::Approx(-23.0f));
    CHECK(target->get_payload_version() != version_before);
    CHECK_MESSAGE(probe->emissions >= 1,
            "copy_from() must announce the reload; without an emission the next check is vacuous");
    CHECK_MESSAGE(probe->version_at_emit != version_before,
            "payload_version must already have moved when `changed` fires, or the director's "
            "synchronous refresh keeps the stale GaussianData");

    // The asset's own materialised payload is rebuilt from the reloaded lanes.
    Ref<::GaussianData> after_reload = target->get_gaussian_data();
    REQUIRE(after_reload.is_valid());
    CHECK(after_reload != before_reload);

    // A rejected copy (null source) changes nothing and must not announce a new payload.
    const uint32_t version_after = target->get_payload_version();
    Error rejected;
    {
        ERR_PRINT_OFF;
        rejected = target->copy_from(Ref<Resource>());
        ERR_PRINT_ON;
    }
    CHECK(rejected != OK);
    CHECK(target->get_payload_version() == version_after);

    target->disconnect(SNAME("changed"), on_changed);
    memdelete(probe);
}

namespace {

inline Gaussian gs1175_make_splat(const Vector3 &p_position, float p_opacity) {
    Gaussian g;
    g.position = p_position;
    g.opacity = p_opacity;
    g.scale = Vector3(0.1f, 0.2f, 0.3f);
    g.rotation = Quaternion();
    g.sh_dc = Color(0.4f, 0.5f, 0.6f, 1.0f);
    g.normal = Vector3(0.0f, 0.0f, 1.0f);
    return g;
}

inline bool gs1175_packed_all_finite(const PackedGaussian &p_packed) {
    const float lanes[] = {
        p_packed.position[0], p_packed.position[1], p_packed.position[2], p_packed.opacity,
        p_packed.scale[0], p_packed.scale[1], p_packed.scale[2],
        p_packed.rotation[0], p_packed.rotation[1], p_packed.rotation[2], p_packed.rotation[3],
        p_packed.sh.dc[0], p_packed.sh.dc[1], p_packed.sh.dc[2], p_packed.sh.dc[3],
        p_packed.normal[0], p_packed.normal[1], p_packed.normal[2],
    };
    for (float lane : lanes) {
        if (!Math::is_finite(lane)) {
            return false;
        }
    }
    return true;
}

} // namespace

// #1175: the finite validator ran on the file-load paths only. Every route a
// GaussianSplatNode3D actually takes to the GPU -- the resident atlas publisher, the
// buffer manager, the memory stream and the streaming upload -- packs
// get_gaussian_storage() through pack_gaussians_range*(), and the non-quantized packer
// copied position/opacity/scale/rotation verbatim, so a NaN installed through
// set_splat_data() / set_gaussian_data() / a .gsplatworld payload reached cov3d and the
// sort keys. The gate now lives in the packers, once for every route: the bad splat is
// uploaded finite and fully transparent, the others byte-identical, and it is counted.
TEST_CASE("[GaussianSplatting][DataAuthority] A NaN splat installed in a GaussianData is rejected at the GPU pack boundary and counted (#1175)") {
    LocalVector<Gaussian> splats;
    splats.push_back(gs1175_make_splat(Vector3(1.0f, 2.0f, 3.0f), 0.8f));
    splats.push_back(gs1175_make_splat(Vector3(std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f), 0.9f));
    splats.push_back(gs1175_make_splat(Vector3(-4.0f, 5.0f, -6.0f), 0.7f));

    // Installed the way set_splat_data() / set_gaussian_data() install a payload.
    Ref<::GaussianData> data;
    data.instantiate();
    data->set_gaussians(splats);
    int first_bad = -1;
    REQUIRE_FALSE(data->all_render_fields_finite(&first_bad));
    REQUIRE(first_bad == 1);

    const LocalVector<Gaussian> &storage = data->get_gaussian_storage();
    // REQUIRE does not abort in this build, and both packers below index fixed
    // three-record destinations by storage.size(): guard the cardinality explicitly.
    if (storage.size() != 3u) {
        FAIL("set_gaussians() must store one record per input splat, got ", storage.size());
        return;
    }
    const uint64_t global_before = gs_get_non_finite_pack_rejection_count();

    // Control: a clean payload packs with zero rejections, so the count below is not
    // something every pack reports.
    {
        LocalVector<Gaussian> clean;
        clean.push_back(splats[0]);
        clean.push_back(splats[2]);
        Vector<PackedGaussian> clean_packed;
        SHCompressionMetrics clean_metrics;
        REQUIRE(pack_gaussians_range(clean, 0, clean.size(), clean_packed, clean_metrics));
        CHECK(clean_metrics.non_finite_rejected == 0u);
    }

    // Non-quantized packer: the route resident_instance_contract_publisher.cpp and
    // streaming_upload_pipeline.cpp take.
    Vector<PackedGaussian> packed;
    SHCompressionMetrics metrics;
    {
        ERR_PRINT_OFF;
        REQUIRE(pack_gaussians_range(storage, 0, storage.size(), packed, metrics));
        ERR_PRINT_ON;
    }
    if (packed.size() != 3) {
        FAIL("pack_gaussians_range must emit one record per splat, got ", packed.size());
        return;
    }
    CHECK(metrics.non_finite_rejected == 1u);
    CHECK(gs_get_non_finite_pack_rejection_count() - global_before >= 1u);
    CHECK(gs1175_packed_all_finite(packed[1]));
    CHECK(packed[1].opacity == 0.0f);
    // The other splats are untouched: byte-identical to packing them on their own.
    for (int i : { 0, 2 }) {
        PackedGaussian reference;
        SHCompressionMetrics reference_metrics;
        pack_gaussian(splats[i], reference, reference_metrics);
        CHECK(std::memcmp(&packed[i], &reference, sizeof(PackedGaussian)) == 0);
        CHECK(packed[i].opacity == splats[i].opacity);
    }

    // Quantized packer (the resident publisher's quantized branch and streaming chunk
    // loads): it floored the NaN to the chunk's min corner and drew it there.
    ChunkQuantizationInfo chunk;
    chunk.position_min = Vector3(-10.0f, -10.0f, -10.0f);
    chunk.position_max = Vector3(10.0f, 10.0f, 10.0f);
    chunk.position_range = chunk.position_max - chunk.position_min;
    chunk.scale_min = Vector3(0.01f, 0.01f, 0.01f);
    chunk.scale_max = Vector3(1.0f, 1.0f, 1.0f);
    chunk.scale_range = chunk.scale_max - chunk.scale_min;
    chunk.position_bits = 16;
    chunk.scale_bits = 12;
    chunk.scales_quantized = true;
    PackedGaussianQuantized quantized[3];
    SHCompressionMetrics quantized_metrics;
    {
        ERR_PRINT_OFF;
        pack_gaussians_range_quantized(storage, 0, storage.size(), chunk, 0, quantized, quantized_metrics);
        ERR_PRINT_ON;
    }
    CHECK(quantized_metrics.non_finite_rejected == 1u);
    CHECK(quantized[1].opacity == 0.0f);
    CHECK(quantized[0].opacity == splats[0].opacity);
    CHECK(quantized[2].opacity == splats[2].opacity);
}

// #1175 (Codex review): the pack gate checked only the Gaussian struct. A NaN in a
// splat's sidecar higher-order SH block was zeroed by the SNORM10 encoder and the splat
// stayed opaque and uncounted, although the file-load validator
// (GaussianData::all_render_fields_finite) rejects the same payload.
TEST_CASE("[GaussianSplatting][DataAuthority] A NaN in a splat's higher-order SH sidecar rejects that splat at the GPU pack boundary (#1175)") {
    LocalVector<Gaussian> splats;
    splats.push_back(gs1175_make_splat(Vector3(1.0f, 2.0f, 3.0f), 0.8f));
    splats.push_back(gs1175_make_splat(Vector3(0.0f, 1.0f, 0.0f), 0.9f));
    splats.push_back(gs1175_make_splat(Vector3(-4.0f, 5.0f, -6.0f), 0.7f));
    constexpr uint32_t HIGH_PER_SPLAT = 5; // degree 2
    Vector3 high[3 * HIGH_PER_SPLAT];
    for (uint32_t i = 0; i < 3 * HIGH_PER_SPLAT; i++) {
        high[i] = Vector3(0.01f * float(i + 1), -0.02f, 0.005f);
    }
    high[1 * HIGH_PER_SPLAT + 3].y = std::numeric_limits<float>::quiet_NaN(); // splat 1 only

    Vector<PackedGaussian> packed;
    SHCompressionMetrics metrics;
    {
        ERR_PRINT_OFF;
        const bool ok = pack_gaussians_range(splats, 0, splats.size(), packed, metrics, high, 3, HIGH_PER_SPLAT);
        ERR_PRINT_ON;
        CHECK(ok);
    }
    if (packed.size() != 3) {
        FAIL("pack_gaussians_range must emit one record per splat, got ", packed.size());
        return;
    }
    CHECK(metrics.non_finite_rejected == 1u);
    CHECK(packed[1].opacity == 0.0f);
    CHECK(gs1175_packed_all_finite(packed[1]));
    CHECK(packed[0].opacity == splats[0].opacity);
    CHECK(packed[2].opacity == splats[2].opacity);

    ChunkQuantizationInfo chunk;
    chunk.position_min = Vector3(-10.0f, -10.0f, -10.0f);
    chunk.position_max = Vector3(10.0f, 10.0f, 10.0f);
    chunk.position_range = chunk.position_max - chunk.position_min;
    chunk.scale_min = Vector3(0.01f, 0.01f, 0.01f);
    chunk.scale_max = Vector3(1.0f, 1.0f, 1.0f);
    chunk.scale_range = chunk.scale_max - chunk.scale_min;
    chunk.position_bits = 16;
    chunk.scale_bits = 12;
    chunk.scales_quantized = true;
    PackedGaussianQuantized quantized[3];
    SHCompressionMetrics quantized_metrics;
    {
        ERR_PRINT_OFF;
        pack_gaussians_range_quantized(splats, 0, splats.size(), chunk, 0, quantized, quantized_metrics,
                high, 3, HIGH_PER_SPLAT);
        ERR_PRINT_ON;
    }
    CHECK(quantized_metrics.non_finite_rejected == 1u);
    CHECK(quantized[1].opacity == 0.0f);
    CHECK(quantized[0].opacity == splats[0].opacity);
    CHECK(quantized[2].opacity == splats[2].opacity);
}

TEST_CASE("[GaussianSplatting][DataAuthority] Raw storage accessors compile-survivable and main-thread safe") {
    // This test merely exercises the accessor to confirm the debug diagnostic
    // is a no-op on the main thread (fires at most once off-main-thread in
    // dev builds). The important outcome is that legitimate main-thread
    // consumers keep working after the hardening.
    Ref<::GaussianData> data;
    data.instantiate();
    data->set_gaussians(_make_authority_test_cloud());

    const LocalVector<Gaussian> &storage = data->get_gaussian_storage();
    CHECK(storage.size() == 4u);

    const Gaussian *ptr = data->get_gaussians();
    REQUIRE(ptr != nullptr);
    CHECK(ptr[0].position.is_equal_approx(Vector3(-2, 0, 0)));
}

// ---------------------------------------------------------------------------
// #798 review round 2 -- failure-path contracts.
//
// Both cases below sit on branches that are reachable ONLY when an allocation
// fails, so they are written as CONTRACTS with two arms rather than as tests
// that assert a failure they cannot provoke. Each arm carries a real assertion,
// so neither is vacuous: the success arm verifies the normal payload, and the
// failure arm verifies the fail-closed state. The failure arm is what a narrow
// mutation (forcing the corresponding allocation to fail) exercises, exactly as
// #799 mutation-proved build_hierarchy().
//
// NOTE: guard-and-return, never REQUIRE-then-use. disable_exceptions=True means
// DOCTEST_CONFIG_NO_EXCEPTIONS, so REQUIRE does NOT abort the case; #799 hit
// 602 CrashHandlerExceptions that way.
// ---------------------------------------------------------------------------

namespace {

// Distinct from _make_authority_test_splat(): the normal is (1,0,0), NOT the
// (0,0,0) that gaussian_splat_merge_sources() substitutes when a source's
// normal lane is short. That difference is the whole point -- it is what makes
// "the merge silently defaulted this lane" observable instead of invisible.
LocalVector<Gaussian> _make_failure_contract_cloud(int p_count) {
    LocalVector<Gaussian> splats;
    splats.resize(p_count);
    for (int i = 0; i < p_count; i++) {
        Gaussian g;
        g.position = Vector3(float(i), 0, 0);
        g.scale = Vector3(1, 1, 1);
        g.rotation = Quaternion();
        g.opacity = 1.0f;
        g.sh_dc = Color(1, 1, 1, 1);
        g.normal = Vector3(1, 0, 0);
        g.area = 1.0f;
        g.brush_axes = Vector2(1.0f, 1.0f);
        g.stroke_age = 0.0f;
        g.painterly_meta = 0;
        g.render_meta = 0;
        splats[i] = g;
    }
    return splats;
}

} // namespace

TEST_CASE("[GaussianSplatting][DataAuthority] A failed populate_from_gaussian_data resets coherently AND announces the reset") {
    // #798 review round 3. The previous revision of this case asserted its failure
    // contract inside an `if (err != OK)` arm that NOTHING could enter: a 6-splat
    // rewrite never runs out of memory, so every failure assertion below was dead
    // code and the case passed without executing a single line of the branch it
    // claims to guard. GaussianSplatAsset::_test_force_next_populate_lane_failure()
    // now reproduces the exact buffer shape a failed Vector::resize() leaves behind,
    // so the branch runs for real and `err == ERR_OUT_OF_MEMORY` proves it did.
    Ref<GaussianSplatAsset> asset;
    asset.instantiate();

    // Seed a payload first, so a failed REWRITE has a previous state it could
    // leak. This is the case that matters: populate_from_gaussian_data() has
    // already replaced splat_count and the SH term counts and re-run
    // _ensure_buffer_sizes() over every lane before the lane pointers are taken.
    Ref<::GaussianData> seed;
    seed.instantiate();
    seed->set_gaussians(_make_failure_contract_cloud(4));
    if (asset->populate_from_gaussian_data(seed) != OK) {
        FAIL("seed populate_from_gaussian_data() must succeed");
        return;
    }
    if (asset->get_splat_count() != 4u) {
        FAIL("seed populate must yield 4 splats");
        return;
    }
    const uint32_t seeded_version = asset->get_payload_version();

    // Premise for the round-4 bounds assertions in the failure subcases below: the
    // seed must leave a CLEAN, non-degenerate cached AABB, because that is exactly the
    // state GaussianSplatNodeHelpers::update_asset() short-circuits on. Snapshot the
    // AABB by value -- get_import_metadata() hands back a Dictionary that shares the
    // asset's storage, so a held handle would silently track the reset.
    {
        const Dictionary seeded_metadata = asset->get_import_metadata();
        if (!seeded_metadata.has(StringName("bounds"))) {
            FAIL("seed populate must cache a bounds AABB (premise for the bounds assertions)");
            return;
        }
        if ((bool)seeded_metadata.get(StringName("bounds_dirty"), true)) {
            FAIL("seed populate must leave bounds_dirty == false (premise for the bounds assertions)");
            return;
        }
        const Variant seeded_bounds = seeded_metadata[StringName("bounds")];
        if (seeded_bounds.get_type() != Variant::AABB || ((AABB)seeded_bounds).size == Vector3()) {
            // A degenerate AABB is ignored by update_asset(), which would make the
            // "stale bounds survive" defect unobservable and the assertions vacuous.
            FAIL("the seeded bounds AABB must be non-degenerate (premise for the bounds assertions)");
            return;
        }
    }

    // Rewrite with a DIFFERENT count, so a surviving "new count + unwritten
    // lanes" mixed state is distinguishable from both the old and the new one.
    Ref<::GaussianData> rewrite;
    rewrite.instantiate();
    rewrite->set_gaussians(_make_failure_contract_cloud(6));

    SUBCASE("an unforced rewrite still succeeds") {
        // Keeps the injection honest: with nothing armed, the very same call must
        // take the success path. A hook that failed unconditionally would make the
        // failure subcases below vacuous in the opposite direction.
        const Error err = asset->populate_from_gaussian_data(rewrite);
        CHECK(err == OK);
        CHECK(asset->get_splat_count() == 6u);
        CHECK(asset->get_positions().size() == 6 * 3);
        CHECK(asset->get_opacities().size() == 6);
        CHECK(asset->get_payload_version() != seeded_version);
    }

    SUBCASE("a lane whose fresh allocation failed (empty) resets the asset and bumps the version") {
        SIGNAL_WATCH(asset.ptr(), "changed");
        SIGNAL_DISCARD("changed");
        asset->_test_force_next_populate_lane_failure(GaussianSplatAsset::TEST_LANE_FAILURE_EMPTY);

        Error err;
        {
            ERR_PRINT_OFF;
            err = asset->populate_from_gaussian_data(rewrite);
            ERR_PRINT_ON;
        }

        // Proves the guarded branch actually ran. Without this the assertions below
        // would also be satisfied by a populate that never failed at all.
        CHECK_MESSAGE(err == ERR_OUT_OF_MEMORY,
                "the forced lane failure must reach the ERR_OUT_OF_MEMORY branch");

        // Round-2 contract: coherently EMPTY, never mixed.
        CHECK_MESSAGE(asset->get_splat_count() == 0u,
                "A failed populate_from_gaussian_data() must reset to an empty asset, not leave a mixed one.");
        CHECK(asset->get_positions().is_empty());
        CHECK(asset->get_opacities().is_empty());
        CHECK(asset->get_spherical_harmonics_buffer().is_empty());

        // Round-3 contract: the reset is a payload change and must be announced, or
        // InstanceStore::refresh_asset() short-circuits on the unchanged version and
        // the renderer keeps drawing the geometry this asset no longer has.
        CHECK_MESSAGE(asset->get_payload_version() != seeded_version,
                "A failed populate must bump payload_version so version-gated consumers rebuild.");

        // Round-4 contract: the reset must invalidate the DERIVED bounds too, not just
        // the lanes. GaussianSplatNodeHelpers::update_asset()
        // (gaussian_splat_node_helpers.cpp) branches on exactly this pair: a false
        // "bounds_dirty" plus a non-degenerate cached "bounds" sets
        // used_cached_bounds = true and SKIPS the recompute from `positions` -- which
        // the reset just emptied -- so the node and the editor gizmo keep reporting the
        // PRE-reset extents for a zero-splat asset.
        {
            const Dictionary reset_metadata = asset->get_import_metadata();
            CHECK_MESSAGE((bool)reset_metadata.get(StringName("bounds_dirty"), false),
                    "A failed populate must mark bounds dirty, or consumers keep the pre-reset AABB.");
            CHECK_MESSAGE(!reset_metadata.has(StringName("bounds")),
                    "A failed populate must drop the stale cached bounds AABB.");
        }

        Array expected_changed;
        expected_changed.push_back(Array());
        SIGNAL_CHECK("changed", expected_changed);
        SIGNAL_UNWATCH(asset.ptr(), "changed");
    }

    SUBCASE("a lane whose grow failed (short, non-empty) resets the asset and bumps the version") {
        // The nastier of the two shapes: the lane is live and non-empty, just too
        // short, so an is_empty()-only guard would wave it through and the write
        // loop would run off the end of a real allocation.
        SIGNAL_WATCH(asset.ptr(), "changed");
        SIGNAL_DISCARD("changed");
        asset->_test_force_next_populate_lane_failure(GaussianSplatAsset::TEST_LANE_FAILURE_SHORT);

        Error err;
        {
            ERR_PRINT_OFF;
            err = asset->populate_from_gaussian_data(rewrite);
            ERR_PRINT_ON;
        }

        CHECK_MESSAGE(err == ERR_OUT_OF_MEMORY,
                "the forced short lane must reach the ERR_OUT_OF_MEMORY branch");
        CHECK(asset->get_splat_count() == 0u);
        CHECK(asset->get_positions().is_empty());
        CHECK_MESSAGE(asset->get_payload_version() != seeded_version,
                "A failed populate must bump payload_version so version-gated consumers rebuild.");
        {
            // Round-4 contract, same as the empty-lane subcase above.
            const Dictionary reset_metadata = asset->get_import_metadata();
            CHECK_MESSAGE((bool)reset_metadata.get(StringName("bounds_dirty"), false),
                    "A failed populate must mark bounds dirty, or consumers keep the pre-reset AABB.");
            CHECK_MESSAGE(!reset_metadata.has(StringName("bounds")),
                    "A failed populate must drop the stale cached bounds AABB.");
        }
        Array expected_changed;
        expected_changed.push_back(Array());
        SIGNAL_CHECK("changed", expected_changed);
        SIGNAL_UNWATCH(asset.ptr(), "changed");
    }
}

TEST_CASE("[GaussianSplatting][DataAuthority] Merge either preserves every source lane or refuses the merge") {
    // #798 review round 3: as above, the refusal arm of this case used to be
    // unreachable -- a 3-splat getter never OOMs -- so the round-2 widening of the
    // merge guard beyond positions/scales was asserted but never exercised.
    // _test_force_next_getter_failure() makes get_normal_vectors() return the exact
    // empty array its gs_resize_or_fail() failure path returns.
    Vector<GaussianSplatMergeSource> sources;
    Vector<Ref<GaussianSplatAsset>> source_assets;
    for (int s = 0; s < 2; s++) {
        Ref<GaussianSplatAsset> asset;
        asset.instantiate();
        Ref<::GaussianData> data;
        data.instantiate();
        data->set_gaussians(_make_failure_contract_cloud(3));
        if (asset->populate_from_gaussian_data(data) != OK) {
            FAIL("merge source populate_from_gaussian_data() must succeed");
            return;
        }
        GaussianSplatMergeSource src;
        src.asset = asset;
        src.transform = Transform3D(); // identity: world normal == local normal
        sources.push_back(src);
        source_assets.push_back(asset);
    }
    if (source_assets.size() != 2) {
        FAIL("test setup must build 2 merge sources");
        return;
    }

    SUBCASE("an intact merge carries every source lane through") {
        GaussianSplatMergeResult out;
        const bool merged = gaussian_splat_merge_sources(sources, 10.0f, out);
        if (!merged) {
            FAIL("a merge over intact sources must succeed");
            return;
        }
        if (out.data.is_null()) {
            FAIL("a successful merge must produce GaussianData");
            return;
        }
        if (out.data->get_count() != 6) {
            FAIL("a successful merge of 2x3 splats must produce 6 splats");
            return;
        }
        const Gaussian *merged_splats = out.data->get_gaussians();
        if (merged_splats == nullptr) {
            FAIL("a successful merge must expose splat storage");
            return;
        }
        bool normals_preserved = true;
        for (int i = 0; i < 6; i++) {
            if (!merged_splats[i].normal.is_equal_approx(Vector3(1, 0, 0))) {
                normals_preserved = false;
                break;
            }
        }
        CHECK_MESSAGE(normals_preserved,
                "A merge reporting success must carry each source's normals through, "
                "not substitute the (0,0,0) default for a lane whose allocation failed.");
    }

    SUBCASE("a source whose normals getter OOMs is refused, not defaulted") {
        // normals is the discriminating lane: the pre-round-2 guard checked only
        // positions and scales, so this exact input produced a "successful" merge
        // whose every splat carried the (0,0,0) fallback instead of (1,0,0).
        source_assets.write[0]->_test_force_next_getter_failure(GaussianSplatAsset::TEST_GETTER_FAILURE_NORMALS);

        GaussianSplatMergeResult out;
        bool merged;
        {
            ERR_PRINT_OFF;
            merged = gaussian_splat_merge_sources(sources, 10.0f, out);
            ERR_PRINT_ON;
        }

        CHECK_MESSAGE(!merged,
                "A source whose normals allocation failed must be refused, not merged with defaults.");
        // Extra parens are load-bearing: a top-level || inside CHECK trips doctest's
        // expression decomposition ("Expression Too Complex", doctest.h:1545).
        CHECK_MESSAGE((out.data.is_null() || out.data->get_count() == 0),
                "A refused merge must not hand back partially-defaulted geometry.");
    }
}

TEST_CASE("[GaussianSplatting][DataAuthority] A splat without a normal has a zero one in GaussianData, the asset and a merge (#1862)") {
    // Zero is what the renderer takes for "no normal". Any other default lights all splats as if they faced one way.
    Ref<::GaussianData> data;
    data.instantiate();
    data->resize(2);
    CHECK(data->get_gaussian(0).normal == Vector3());

    // An asset whose normals are shorter than its splats.
    Ref<GaussianSplatAsset> short_asset;
    short_asset.instantiate();
    short_asset->set_splat_count(2);
    PackedFloat32Array one_normal;
    one_normal.push_back(1.0f);
    one_normal.push_back(0.0f);
    one_normal.push_back(0.0f);
    short_asset->set_normals(one_normal);
    const PackedVector3Array padded = short_asset->get_normal_vectors();
    if (padded.size() == 2) {
        CHECK(padded[0] == Vector3(1, 0, 0));
        CHECK(padded[1] == Vector3());
    } else {
        FAIL("get_normal_vectors() must return one normal per splat");
    }

    // A merge turns and normalizes the normals. A zero one must stay exactly zero, the one beside it must turn.
    PackedVector3Array normals;
    normals.push_back(Vector3());
    normals.push_back(Vector3(1, 0, 0));
    data->set_normals(normals);
    Ref<GaussianSplatAsset> asset;
    asset.instantiate();
    if (asset->populate_from_gaussian_data(data) != OK) {
        FAIL("populate_from_gaussian_data() must succeed");
        return;
    }
    GaussianSplatMergeSource source;
    source.asset = asset;
    source.transform = Transform3D(Basis(Vector3(0, 1, 0), Math::PI / 2).scaled(Vector3(2, 3, 4)), Vector3(1, 2, 3));
    Vector<GaussianSplatMergeSource> sources;
    sources.push_back(source);
    GaussianSplatMergeResult out;
    if (!gaussian_splat_merge_sources(sources, 10.0f, out) || out.data.is_null() || out.data->get_count() != 2) {
        FAIL("the merge must produce two splats");
        return;
    }
    int zeros = 0;
    for (int i = 0; i < 2; i++) { // The merge may order the splats anew.
        const Vector3 normal = out.data->get_gaussian(i).normal;
        CHECK(normal.is_finite());
        zeros += normal == Vector3() ? 1 : 0;
        CHECK_MESSAGE((normal == Vector3() || normal.is_equal_approx(Vector3(0, 0, -1))), vformat("merged normal %s", normal));
    }
    CHECK_EQ(zeros, 1);
}

TEST_CASE("[GaussianSplatting][DataAuthority] A failed lane SHRINK that leaves the lane oversized fails closed") {
    // #798 review round 5. The two existing injection shapes (EMPTY, SHORT) are both
    // "lane too small". A resize can also fail while SHRINKING: CowData::_fork_allocate()
    // takes its in-place branch, calls _realloc() with the smaller alloc size, and on
    // failure returns BEFORE `*_get_size() = p_size` ("Out of memory; the current array is
    // still valid though", core/templates/cowdata.h) -- so the lane survives at its old,
    // LARGER length. populate_from_gaussian_data() is the asset REWRITE path, so shrinking
    // an existing asset to fewer splats is an ordinary thing for it to do.
    //
    // On sh_high_order_coefficients that shape was worse than a stale length, because the
    // length is not just data -- _ensure_buffer_sizes() ends in
    // _recalculate_sh_component_counts(), which DERIVES sh_high_order_terms from
    // `lane.size() / (splat_count * 3)`. An oversized lane therefore INFLATES the term
    // count, the inflated count reproduces the oversized length exactly as "the required
    // length", and the write loop then uses it as the stride into the SOURCE GaussianData's
    // high-order array -- which is correctly sized, i.e. shorter. Out-of-bounds READ, on the
    // way to sealing and version-bumping a corrupted asset.
    //
    // Numbers below are chosen so the pre-fix `size() < required` test is provably blind:
    //   seed    4 splats x 2 terms -> lane 4*2*3 = 24 floats
    //   rewrite 2 splats x 2 terms -> lane must become 2*2*3 = 12 floats
    //   failed shrink leaves 24 -> derived terms = 24 / (2*3) = 4 -> "required" = 2*4*3 = 24
    // 24 < 24 is false, so the lane was accepted, and the loop then strode the source's
    // 2*2 = 4 Vector3s with a stride of 4, reading up to index 8.
    Ref<GaussianSplatAsset> asset;
    asset.instantiate();

    LocalVector<Vector3> seed_high_order;
    seed_high_order.resize(4 * 2);
    for (uint32_t i = 0; i < seed_high_order.size(); i++) {
        seed_high_order[i] = Vector3(float(i), float(i), float(i));
    }
    Ref<::GaussianData> seed;
    seed.instantiate();
    seed->set_gaussian_payload(_make_failure_contract_cloud(4), seed_high_order, 0, 2, false, false);
    if (seed->get_sh_high_order_count() != 2u) {
        // set_gaussian_payload() silently drops a mismatched SH block; without high-order
        // SH the whole term-count derivation this case guards is unreachable.
        FAIL("seed GaussianData must carry 2 high-order SH terms per splat");
        return;
    }
    if (asset->populate_from_gaussian_data(seed) != OK) {
        FAIL("seed populate_from_gaussian_data() must succeed");
        return;
    }
    if (asset->get_splat_count() != 4u) {
        FAIL("seed populate must yield 4 splats");
        return;
    }
    if (asset->get_sh_high_order_coefficients().size() != 4 * 2 * 3) {
        FAIL("seed populate must leave a 24-float high-order lane (premise for the shrink)");
        return;
    }
    const uint32_t seeded_version = asset->get_payload_version();

    // The rewrite: same term count, FEWER splats, so every lane must shrink.
    LocalVector<Vector3> rewrite_high_order;
    rewrite_high_order.resize(2 * 2);
    for (uint32_t i = 0; i < rewrite_high_order.size(); i++) {
        rewrite_high_order[i] = Vector3(float(i) + 100.0f, 0, 0);
    }
    Ref<::GaussianData> rewrite;
    rewrite.instantiate();
    rewrite->set_gaussian_payload(_make_failure_contract_cloud(2), rewrite_high_order, 0, 2, false, false);
    if (rewrite->get_count() != 2 || rewrite->get_sh_high_order_count() != 2u) {
        FAIL("rewrite GaussianData must be 2 splats x 2 high-order terms");
        return;
    }

    SUBCASE("an unforced shrink still succeeds") {
        // Keeps the injection honest in the other direction: the identical call with
        // nothing armed must take the success path and land on the SHRUNK lengths, so the
        // exact-equality requirement is not just rejecting every shrink.
        const Error err = asset->populate_from_gaussian_data(rewrite);
        CHECK(err == OK);
        CHECK(asset->get_splat_count() == 2u);
        CHECK(asset->get_positions().size() == 2 * 3);
        CHECK_MESSAGE(asset->get_sh_high_order_coefficients().size() == 2 * 2 * 3,
                "A successful shrink must leave the high-order lane at exactly count * terms * 3.");
        CHECK(asset->get_payload_version() != seeded_version);
    }

    SUBCASE("a failed shrink that leaves the lane OVERSIZED resets the asset instead of striding the source out of bounds") {
        // Premises, asserted BEFORE arming so they hold on a pre-fix binary too: the lane
        // really is longer than the rewrite needs, which is the whole precondition for the
        // inflated-term-count read.
        if (asset->get_sh_high_order_coefficients().size() != 24) {
            FAIL("premise: the armed rewrite must start from a 24-float high-order lane");
            return;
        }
        if (rewrite->get_count() * int(rewrite->get_sh_high_order_count()) * 3 != 12) {
            FAIL("premise: the rewrite must need exactly 12 high-order floats");
            return;
        }

        asset->_test_force_next_populate_lane_failure(GaussianSplatAsset::TEST_LANE_FAILURE_OVERSIZED);

        Error err;
        {
            ERR_PRINT_OFF;
            err = asset->populate_from_gaussian_data(rewrite);
            ERR_PRINT_ON;
        }

        CHECK_MESSAGE(err == ERR_OUT_OF_MEMORY,
                "An oversized lane left by a failed shrink must reach the ERR_OUT_OF_MEMORY branch, "
                "not be accepted because it merely holds 'enough' elements.");
        CHECK_MESSAGE(asset->get_splat_count() == 0u,
                "A failed populate must reset to an empty asset, not seal the oversized payload.");
        CHECK_MESSAGE(asset->get_sh_high_order_coefficients().is_empty(),
                "The oversized high-order lane must not survive the failed populate.");
        CHECK(asset->get_positions().is_empty());
        CHECK_MESSAGE(asset->get_payload_version() != seeded_version,
                "A failed populate must bump payload_version so version-gated consumers rebuild.");
        {
            const Dictionary reset_metadata = asset->get_import_metadata();
            CHECK_MESSAGE((bool)reset_metadata.get(StringName("bounds_dirty"), false),
                    "A failed populate must mark bounds dirty, or consumers keep the pre-reset AABB.");
            CHECK_MESSAGE(!reset_metadata.has(StringName("bounds")),
                    "A failed populate must drop the stale cached bounds AABB.");
        }
    }
}

// ---------------------------------------------------------------------------
// #798 review round 6 -- the MATERIALIZATION path's failure contract.
//
// Rounds 2-5 closed this defect shape on the merge path and on the asset REWRITE
// path. populate_gaussian_data() -- the read path that get_gaussian_data() caches
// and that the scene director's DYNAMIC branch installs -- had the same hole: the
// structured getters report an allocation failure by returning the EMPTY array,
// every GaussianData setter that consumes them is `void` and rejects a size
// mismatch with a bare ERR_FAIL_COND, and the function returned true regardless.
// ---------------------------------------------------------------------------

namespace {

// sh_dc is deliberately NOT the Color(1, 1, 1, 1) that GaussianData::resize()
// writes into a fresh gaussian. That difference is the whole point: it is what
// makes "materialization reported success but the SH lane never landed" observable
// instead of invisible. Same role the (1,0,0) normal plays for the merge case.
LocalVector<Gaussian> _make_materialization_probe_cloud(int p_count) {
    LocalVector<Gaussian> splats;
    splats.resize(p_count);
    for (int i = 0; i < p_count; i++) {
        Gaussian g;
        g.position = Vector3(float(i), 1.0f, 2.0f);
        g.scale = Vector3(1, 1, 1);
        g.rotation = Quaternion();
        g.opacity = 0.75f;
        g.sh_dc = Color(0.25f, 0.5f, 0.75f, 1.0f);
        g.normal = Vector3(1, 0, 0);
        g.area = 1.0f;
        g.brush_axes = Vector2(1.0f, 1.0f);
        g.stroke_age = 0.0f;
        g.painterly_meta = 0;
        g.render_meta = 0;
        splats[i] = g;
    }
    return splats;
}

} // namespace

TEST_CASE("[GaussianSplatting][DataAuthority] A failed getter allocation refuses materialization instead of caching a defaulted payload") {
    Ref<GaussianSplatAsset> asset;
    asset.instantiate();

    Ref<::GaussianData> seed;
    seed.instantiate();
    seed->set_gaussians(_make_materialization_probe_cloud(4));
    if (asset->populate_from_gaussian_data(seed) != OK) {
        FAIL("seed populate_from_gaussian_data() must succeed");
        return;
    }
    if (asset->get_splat_count() != 4u) {
        FAIL("seed populate must yield 4 splats");
        return;
    }

    // Premise 1: the asset's SH buffer really is splat_count * (1 DC term) * 3 floats
    // and really carries the probe DC, so a payload built from it is distinguishable
    // from one left at GaussianData::resize()'s Color(1, 1, 1, 1) default. Asserted
    // BEFORE anything is armed, so it holds on a pre-fix binary too.
    {
        const PackedFloat32Array intact_sh = asset->get_spherical_harmonics_buffer();
        if (intact_sh.size() != 4 * 3) {
            FAIL("premise: the intact SH buffer must hold splat_count * 1 term * 3 floats");
            return;
        }
        if (!Math::is_equal_approx(intact_sh[0], 0.25f)) {
            FAIL("premise: the probe DC must reach the SH buffer, or nothing below can discriminate");
            return;
        }
    }

    // Premise 2: the injection reproduces the getter's real allocation-failure result
    // -- the empty array -- and it is arm-once, so the assertions in the subcases below
    // are about ONE forced failure and not about a permanently broken getter.
    asset->_test_force_next_getter_failure(GaussianSplatAsset::TEST_GETTER_FAILURE_SPHERICAL_HARMONICS);
    if (!asset->get_spherical_harmonics_buffer().is_empty()) {
        FAIL("premise: the armed getter must return the empty allocation-failure result");
        return;
    }
    if (asset->get_spherical_harmonics_buffer().size() != 4 * 3) {
        FAIL("premise: the injection must be arm-once, so the next call rebuilds the full buffer");
        return;
    }

    SUBCASE("an unarmed materialization still succeeds and carries the DC through") {
        // Keeps the injection honest in the other direction: with nothing armed the very
        // same call must take the success path, so the refusals below are not just a
        // populate that fails unconditionally.
        Ref<::GaussianData> data;
        const bool ok = asset->populate_gaussian_data(data);
        CHECK(ok);
        if (data.is_null()) {
            FAIL("a successful materialization must produce GaussianData");
            return;
        }
        CHECK(data->get_count() == 4);
        CHECK_MESSAGE(Math::is_equal_approx(data->get_gaussian(0).sh_dc.r, 0.25f),
                "A successful materialization must install the asset's DC, not the resize() default.");
        CHECK(Math::is_equal_approx(data->get_gaussian(0).sh_dc.g, 0.5f));
    }

    SUBCASE("a failed SH allocation refuses to materialize rather than reporting success") {
        asset->_test_force_next_getter_failure(GaussianSplatAsset::TEST_GETTER_FAILURE_SPHERICAL_HARMONICS);

        Ref<::GaussianData> data;
        bool ok;
        {
            ERR_PRINT_OFF;
            ok = asset->populate_gaussian_data(data);
            ERR_PRINT_ON;
        }

        CHECK_MESSAGE(!ok,
                "populate_gaussian_data() must report the failed SH allocation instead of returning true.");
        // The discriminating assertion is the PAYLOAD, not the return code: pre-fix this
        // handed back a full 4-splat GaussianData whose every sh_dc had silently fallen
        // back to resize()'s (1, 1, 1, 1), because set_spherical_harmonics() is void and
        // just ERR_FAIL_CONDs out on the empty input.
        CHECK_MESSAGE(data.is_null(),
                "A refused materialization must not hand back a payload at all.");
        if (data.is_valid()) {
            CHECK_MESSAGE(data->get_count() == 0,
                    "A refused materialization must not leave partially default-initialized gaussians behind.");
            CHECK_MESSAGE(!Math::is_equal_approx(data->get_gaussian(0).sh_dc.r, 1.0f),
                    "The returned payload carries the default DC, i.e. the SH lane never landed.");
        }
    }

    SUBCASE("a failed SH allocation is not memoized by get_gaussian_data()") {
        asset->_test_force_next_getter_failure(GaussianSplatAsset::TEST_GETTER_FAILURE_SPHERICAL_HARMONICS);

        Ref<::GaussianData> first;
        {
            ERR_PRINT_OFF;
            first = asset->get_gaussian_data();
            ERR_PRINT_ON;
        }

        CHECK_MESSAGE(first.is_null(),
                "get_gaussian_data() must return nothing when the build failed.");
        CHECK_MESSAGE(!asset->has_gaussian_data_cached(),
                "A failed build must not be cached -- gaussian_data_cache is returned unconditionally "
                "by every later call, so a cached defaulted payload is permanent.");

        // The consequence that matters, and the one a fix that only stopped the population
        // would still get wrong: the NEXT call has to rebuild the real payload. Pre-fix the
        // cache held a 4-splat payload whose SH lane never landed, so this returned the
        // (1, 1, 1, 1) default forever, with no further chance to retry.
        Ref<::GaussianData> retried = asset->get_gaussian_data();
        if (retried.is_null()) {
            FAIL("the retry after a failed build must materialize the asset");
            return;
        }
        CHECK(retried->get_count() == 4);
        CHECK_MESSAGE(Math::is_equal_approx(retried->get_gaussian(0).sh_dc.r, 0.25f),
                "The retry must return the asset's own DC; the default means the failed build was cached.");
        CHECK(Math::is_equal_approx(retried->get_gaussian(0).sh_dc.g, 0.5f));
    }
}

// ---------------------------------------------------------------------------
// #798 review round 7 -- the materialization failure must be TRANSACTIONAL, not
// merely reported.
//
// Round 6 (the case above) proved populate_gaussian_data() REPORTS a failed getter
// allocation. It did not prove the failure is free of side effects. The lanes are
// materialized in sequence, so set_positions()/set_scales()/set_rotations() land
// BEFORE the SH getter is validated, and the destination used to be the caller's own
// object (the out-param is an in/out Ref, and a non-null one was reused in place).
// Clearing r_data on the failure path drops only the callee's reference: anything
// else still holding a Ref to that payload keeps observing it resized to the asset's
// splat count and rewritten with three asset lanes over GaussianData::resize()'s
// defaults for the other seven -- a half-built payload delivered by a call that
// returned false.
//
// The observer here is a SECOND Ref. Asserting only `ok == false` would pass with and
// without the fix and prove nothing; every discriminating assertion below is made on
// the alias, not on the out-param.
// ---------------------------------------------------------------------------

namespace {

// Deliberately unlike BOTH of the things that could overwrite it, so "untouched" is
// distinguishable from either kind of damage: position (-7,-7,-7) is neither the
// asset's splat-0 position (0,1,2) that set_positions() would write nor the (0,0,0)
// GaussianData::resize() defaults to; sh_dc 0.125 is neither the asset's 0.25 nor
// resize()'s (1,1,1,1); scale (3,3,3) is neither the asset's (1,1,1) nor resize()'s
// (1,1,1). The count (2) differs from the asset's splat_count (4) as well, so a bare
// resize() with no lane writes at all is caught too.
LocalVector<Gaussian> _make_alias_probe_cloud() {
    LocalVector<Gaussian> splats;
    splats.resize(2);
    for (int i = 0; i < 2; i++) {
        Gaussian g;
        g.position = Vector3(-7.0f, -7.0f, -7.0f);
        g.scale = Vector3(3.0f, 3.0f, 3.0f);
        g.rotation = Quaternion();
        g.opacity = 0.5f;
        g.sh_dc = Color(0.125f, 0.375f, 0.625f, 1.0f);
        g.normal = Vector3(0, 0, 1);
        g.area = 1.0f;
        g.brush_axes = Vector2(1.0f, 1.0f);
        g.stroke_age = 0.0f;
        g.painterly_meta = 0;
        g.render_meta = 0;
        splats[i] = g;
    }
    return splats;
}

} // namespace

TEST_CASE("[GaussianSplatting][DataAuthority] A refused materialization leaves an aliased caller payload untouched") {
    Ref<GaussianSplatAsset> asset;
    asset.instantiate();

    Ref<::GaussianData> seed;
    seed.instantiate();
    seed->set_gaussians(_make_materialization_probe_cloud(4));
    if (asset->populate_from_gaussian_data(seed) != OK) {
        FAIL("seed populate_from_gaussian_data() must succeed");
        return;
    }
    if (asset->get_splat_count() != 4u) {
        FAIL("seed populate must yield 4 splats");
        return;
    }

    // The caller's pre-existing payload, plus a SECOND live Ref to the very same object.
    // The alias is the observer: it survives whatever the callee does to its own out-param
    // reference, which is precisely the reference that a `r_data = Ref()` clear releases.
    Ref<::GaussianData> caller_payload;
    caller_payload.instantiate();
    caller_payload->set_gaussians(_make_alias_probe_cloud());
    Ref<::GaussianData> alias = caller_payload;

    // Premise 1: the alias really does observe the same object, and that object really does
    // carry the probe. Asserted before anything is armed, so it holds on a pre-fix binary.
    if (alias.ptr() != caller_payload.ptr()) {
        FAIL("premise: the alias must reference the caller's payload, or it observes nothing");
        return;
    }
    if (alias->get_count() != 2) {
        FAIL("premise: the caller's payload must start at 2 splats, distinct from the asset's 4");
        return;
    }
    if (!alias->get_gaussian(0).position.is_equal_approx(Vector3(-7.0f, -7.0f, -7.0f))) {
        FAIL("premise: the probe position must be readable through the alias");
        return;
    }

    // Premise 2: the injection reproduces the getter's real allocation-failure result and is
    // arm-once, so what follows is about ONE forced failure.
    asset->_test_force_next_getter_failure(GaussianSplatAsset::TEST_GETTER_FAILURE_SPHERICAL_HARMONICS);
    if (!asset->get_spherical_harmonics_buffer().is_empty()) {
        FAIL("premise: the armed getter must return the empty allocation-failure result");
        return;
    }
    if (asset->get_spherical_harmonics_buffer().size() != 4 * 3) {
        FAIL("premise: the injection must be arm-once, so the next call rebuilds the full buffer");
        return;
    }

    SUBCASE("the failed lane must not have been written through the caller's Ref") {
        asset->_test_force_next_getter_failure(GaussianSplatAsset::TEST_GETTER_FAILURE_SPHERICAL_HARMONICS);

        bool ok;
        {
            ERR_PRINT_OFF;
            ok = asset->populate_gaussian_data(caller_payload);
            ERR_PRINT_ON;
        }
        CHECK_MESSAGE(!ok, "populate_gaussian_data() must still report the failed SH allocation.");

        // THE discriminating assertions. Pre-fix every one of these fails: resize(4) had
        // already run on the caller's object and three asset lanes had already been written
        // into it when the SH getter was validated, and the clear that followed released only
        // the callee's reference.
        CHECK_MESSAGE(alias->get_count() == 2,
                "A refused materialization resized the caller's payload to the asset's splat "
                "count. The alias observes a payload that was never successfully built.");
        if (alias->get_count() >= 1) {
            CHECK_MESSAGE(alias->get_gaussian(0).position.is_equal_approx(Vector3(-7.0f, -7.0f, -7.0f)),
                    "set_positions() ran on the caller's payload before the SH getter was "
                    "validated, so the alias sees the asset's positions over a payload whose "
                    "SH, opacity, normal and brush lanes never landed.");
            CHECK_MESSAGE(alias->get_gaussian(0).scale.is_equal_approx(Vector3(3.0f, 3.0f, 3.0f)),
                    "set_scales() ran on the caller's payload before the failure.");
            CHECK_MESSAGE(Math::is_equal_approx(alias->get_gaussian(0).sh_dc.r, 0.125f),
                    "The alias' DC was reset -- either by resize()'s (1,1,1,1) default or by a "
                    "partial SH write.");
        }

        // The caller's own reference is left alone too: with nothing half-written to hide,
        // clearing it would be the one mutation the failure path still performed.
        CHECK_MESSAGE(caller_payload.ptr() == alias.ptr(),
                "A failure must leave the out-param exactly as the caller passed it.");
    }

    SUBCASE("a successful materialization still delivers the asset's payload through the out-param") {
        // The non-failure path is unchanged where it is observable: the out-param comes back
        // holding a complete payload built from the asset. What it does NOT do any more is
        // rewrite a caller-supplied payload in place -- it replaces it -- so the alias keeps
        // the object it was given. No in-tree caller passes a non-null payload, so this is a
        // contract statement, not a behaviour change at any call site.
        Ref<::GaussianData> out = caller_payload;
        const bool ok = asset->populate_gaussian_data(out);
        CHECK(ok);
        if (out.is_null()) {
            FAIL("a successful materialization must produce GaussianData");
            return;
        }
        CHECK(out->get_count() == 4);
        CHECK_MESSAGE(Math::is_equal_approx(out->get_gaussian(0).sh_dc.r, 0.25f),
                "A successful materialization must install the asset's DC, not the resize() default.");
        CHECK_MESSAGE(alias->get_count() == 2,
                "The caller-supplied payload is replaced, not rewritten in place.");
        CHECK(alias->get_gaussian(0).position.is_equal_approx(Vector3(-7.0f, -7.0f, -7.0f)));
    }
}

// #1300: the non-quantized packer runs once per splat on the streaming pack workers. Its
// "first gaussian" debug trace used to evaluate the data-logging project setting (several
// ProjectSettings/StringName lookups, each behind an engine-wide lock) for EVERY splat while
// logging was off, stretching one 65536-splat chunk pack from tens of milliseconds to ~1 s on
// the Linux GPU runner and starving the 250k streaming tier. The number of reads must not
// scale with the splat count.
TEST_CASE("[GaussianSplatting][DataAuthority] Packing N splats calls the packer's data-log wrapper O(1) times, not O(N) (#1300)") {
    constexpr uint32_t SPLAT_COUNT = 4096;
    LocalVector<Gaussian> splats;
    for (uint32_t i = 0; i < SPLAT_COUNT; i++) {
        splats.push_back(gs1175_make_splat(Vector3(float(i), 0.0f, 1.0f), 0.5f));
    }

    // Warm-up: the first pack may legitimately resolve the setting once.
    {
        Vector<PackedGaussian> warm;
        SHCompressionMetrics warm_metrics;
        REQUIRE(pack_gaussians_range(splats, 0, 8, warm, warm_metrics));
    }

    const uint64_t before = gs_get_pack_data_log_probe_count();
    Vector<PackedGaussian> packed;
    SHCompressionMetrics metrics;
    REQUIRE(pack_gaussians_range(splats, 0, SPLAT_COUNT, packed, metrics));
    const uint64_t probes = gs_get_pack_data_log_probe_count() - before;

    if (packed.size() != int(SPLAT_COUNT)) {
        FAIL("pack_gaussians_range must emit one record per splat, got ", packed.size());
        return;
    }
    CHECK_MESSAGE(probes == 0u,
            "Packing ", SPLAT_COUNT, " splats made ", probes,
            " ProjectSettings reads of the data-log setting; the per-splat debug trace must not consult it per splat.");
}

// #1300: the packers' debug-trace latch must stay shut once exhausted. The old `static int`
// counter wrapped negative after 2^31 splats and re-opened `++n <= 5` for another 2^31 splats,
// each paying two ProjectSettings reads in debug_trace_record_pack_*().
TEST_CASE("[GaussianSplatting][DataAuthority] The pack debug-trace latch never re-enters once exhausted (#1300)") {
    LocalVector<Gaussian> splats;
    for (uint32_t i = 0; i < 64; i++) {
        splats.push_back(gs1175_make_splat(Vector3(float(i), 0.0f, 1.0f), 0.5f));
    }
    // 0x80000000 is where the old signed counter sat after wrapping; UINT32_MAX is the extreme.
    for (uint32_t forced : { 0x80000000u, 0xFFFFFFFFu, 5u }) {
        gs_set_pack_trace_counters_for_test(forced, forced);
        const uint64_t before = gs_get_pack_trace_slots_taken();
        Vector<PackedGaussian> packed;
        SHCompressionMetrics metrics;
        REQUIRE(pack_gaussians_range(splats, 0, splats.size(), packed, metrics));
        CHECK_MESSAGE(gs_get_pack_trace_slots_taken() == before,
                "With the latch counters forced to ", forced, " packing must not take a debug-trace slot.");
    }
    // Control: a fresh latch lets exactly 5 splat samples + 1 range sample through, then closes.
    gs_set_pack_trace_counters_for_test(0u, 0u);
    const uint64_t fresh_before = gs_get_pack_trace_slots_taken();
    Vector<PackedGaussian> packed;
    SHCompressionMetrics metrics;
    REQUIRE(pack_gaussians_range(splats, 0, splats.size(), packed, metrics));
    CHECK(gs_get_pack_trace_slots_taken() - fresh_before == 6u);
    gs_set_pack_trace_counters_for_test(0xFFFFFFFFu, 0xFFFFFFFFu);
}

} // namespace TestGaussianSplatting
