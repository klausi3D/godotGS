#pragma once

// #1544: the overlap (tile) sort has no total order on base.
//
// The overlap sort key is (tile, depth, tie) and the tie holds only the low GS_SORT_TIE_BITS (16 here)
// bits of global_idx (tile_binning.glsl gs_pack_sort_key). EMIT takes each record's slot from
// atomicAdd, so two records of one tile with equal full keys reach the (stable) radix sort in emit
// order and leave it in that order. Their blend order then follows the GPU's atomic scheduling and can
// change from frame to frame under a static camera.
//
// #1180: the HLOD route with 64-bit tile keys has no depth pre-sort; there the tie is the splat's identity with the
// high half of an instance key folded in (gs_identity_tile_tie). Every case below runs on both orders, each with the
// fixture whose co-located pair has equal keys on that order: Order::IDENTITY (production HLOD64) and
// Order::PRESORTED (the pre-sort forced on, as chunk and 32-bit frames run it).
//
// INST-T style fixture (ADR instanced HLOD, P18): 2 x 65536 splats on one fronto-parallel plane, so
// every view depth is bitwise equal. Splat i and splat i + 65536 sit at the same position with
// different colours. Equal depth sorts the depth pre-sort by its identity tie, so the pair's
// global_idx values differ by exactly 2^16 and their 16-bit tile ties are equal: every pair is a run of
// equal overlap keys. A test-only hook (GSTileOrderTestControl::permute_emit_order) reverses each
// tile's atomicAdd slots on odd frames, so the emit order is permuted by force rather than left to
// chance.
//
// Oracle: frames whose pixels differ from frame 0 must be 0. The preconditions are measured on the
// GPU by the total-order pass (tile_prefix_scan.glsl pass 4) and must be > 0, so the case cannot pass
// vacuously: sort_equal_key_adjacent_pairs (equal full keys next to each other in the sorted array),
// tile_equal_depth_adjacent_pairs (equal tile and depth), and runs_reordered (runs the sort did not
// leave in global_idx order: the applied-proof that the permutation reached the sort).
//
// PR-11a-2c (one-route ADR section 12.7): the fixture is drawn by the one route, as a node scene (case C1, the
// objects-only bundle) on a present target (gs_test_route_render.h), not by a bare renderer's path (b). Every
// measured frame is drawn by the active route, and path (b) is not entered after the warm-up. The pairing the
// oracle needs (global_idx values 2^16 apart) is measured by the preconditions above, so a bundle that broke it
// would fail them rather than pass.

#include "gs_test_pump.h"
#include "gs_test_route_render.h"
#include "test_macros.h"

#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_manager.h"
#include "../renderer/gaussian_splat_renderer.h"
#include "../renderer/sort_order_contract.h"
#include "../renderer/splat_identity_test_control.h"
#include "../renderer/tile_order_contract.h"
#include "../renderer/tile_renderer.h"

#include "core/math/projection.h"
#include "core/math/transform_3d.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering_server.h"

namespace TestTileOverlapTotalOrder {

static constexpr int PAIRS = 65536; // 2^GS_SORT_TIE_BITS: a pair's global_idx values differ by exactly this
static constexpr int GRID = 256; // 256 x 256 = PAIRS positions
static constexpr int FRAMES = 8;
static const Vector2i RESOLUTION(640, 360);
static constexpr TestGaussianSplatting::GsRouteCase ROUTE_CASE = TestGaussianSplatting::GsRouteCase::C1_NODE;

enum class Order { IDENTITY, PRESORTED };
static const char *_order_name(Order p_order) {
	return p_order == Order::IDENTITY ? "no pre-sort" : "pre-sort forced";
}

static Projection _projection() {
	Projection projection;
	projection.set_perspective(60.0f, float(RESOLUTION.x) / float(RESOLUTION.y), 0.1f, 100.0f);
	return projection;
}

struct FrameStats {
	uint32_t passes = 0;
	uint32_t runs_resolved = 0;
	uint32_t runs_reordered = 0;
	uint32_t key_overflow = 0;
	uint32_t equal_key_pairs = 0;
	uint32_t equal_depth_pairs = 0;
	uint32_t truncated_tie_equal = 0;
};

struct RunResult {
	bool ok = false;
	String why;
	int frames_differing = 0; // frames != frame 0
	int frames_reordered = 0; // frames whose sort left at least one run out of global_idx order
	FrameStats total; // summed over FRAMES
	uint32_t min_frame_passes = UINT32_MAX;
	uint64_t missing_pass_frames = 0;
};

// The second member of a pair sits PAIRS splats later. On the pre-sorted order its rank has the same low 16 bits as the
// first member's. On the identity order the keys of splats i and PAIRS + (i ^ fold) agree, with fold the difference of
// the two folded high halves: one instance has rank 1 above 17 asset bits (gs_splat_identity::instance_layout), and bit 16
// of the asset bits tells the members apart. A wrong premise fails the equal-key precondition.
static Ref<::GaussianData> _make_fixture(Order p_order = Order::PRESORTED) {
	const uint32_t fold = p_order == Order::PRESORTED ? 0u
			: (GSSplatIdentityTestControl::hash(0x8002u) ^ GSSplatIdentityTestControl::hash(0x8003u)) & 0xFFFFu;
	Vector<Gaussian> gaussians;
	if (gaussians.resize(2 * PAIRS) != OK) {
		return Ref<::GaussianData>();
	}
	Gaussian *w = gaussians.ptrw();
	for (int i = 0; i < PAIRS; i++) {
		const float x = -9.0f + 18.0f * (float(i % GRID) + 0.5f) / float(GRID);
		const float y = -5.0f + 10.0f * (float(i / GRID) + 0.5f) / float(GRID);
		for (int member = 0; member < 2; member++) {
			Gaussian g = Gaussian{};
			// z is exact, the view is the identity: every splat's view depth is bitwise 10.
			g.position = Vector3(x, y, -10.0f);
			g.scale = Vector3(0.08f, 0.08f, 0.08f);
			g.rotation = Quaternion();
			g.opacity = 0.6f;
			g.sh_dc = member == 0 ? Color(1.2f, -1.2f, -1.2f) : Color(-1.2f, -1.2f, 1.2f);
			w[member == 0 ? uint32_t(i) : uint32_t(PAIRS) + (uint32_t(i) ^ fold)] = g;
		}
	}
	Ref<::GaussianData> data;
	data.instantiate();
	data->set_gaussians(gaussians);
	return data;
}

static RID _create_readback_texture(RenderingDevice *p_rd) {
	RD::TextureFormat format;
	format.format = RD::DATA_FORMAT_R8G8B8A8_UNORM;
	format.width = RESOLUTION.x;
	format.height = RESOLUTION.y;
	format.depth = 1;
	format.array_layers = 1;
	format.mipmaps = 1;
	format.samples = RD::TEXTURE_SAMPLES_1;
	format.usage_bits = RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT |
			RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT;
	return p_rd->texture_create(format, RD::TextureView());
}

static FrameStats _delta(const GaussianSplatting::TileOrderStatsGPU &p_after, const GaussianSplatting::TileOrderStatsGPU &p_before) {
	FrameStats d;
	d.passes = p_after.passes - p_before.passes;
	d.runs_resolved = p_after.runs_resolved - p_before.runs_resolved;
	d.runs_reordered = p_after.runs_reordered - p_before.runs_reordered;
	d.key_overflow = p_after.key_overflow - p_before.key_overflow;
	d.equal_key_pairs = p_after.equal_key_pairs - p_before.equal_key_pairs;
	d.equal_depth_pairs = p_after.equal_depth_pairs - p_before.equal_depth_pairs;
	d.truncated_tie_equal = p_after.truncated_tie_equal - p_before.truncated_tie_equal;
	return d;
}

// Renders FRAMES frames of the fixture under a static camera with the current GSTileOrderTestControl
// settings and compares each frame's pixels with frame 0.
static RunResult _run(RenderingDevice *p_rd, const String &p_label, Order p_order) {
	RunResult result;
	struct PresortGuard {
		PresortGuard(bool p_force) { GSSortOrderTestControl::force_hlod_presort.store(p_force); }
		~PresortGuard() { GSSortOrderTestControl::force_hlod_presort.store(false); }
	} presort_guard(p_order == Order::PRESORTED);
	Ref<::GaussianData> data = _make_fixture(p_order);
	if (data.is_null()) {
		result.why = "fixture allocation failed";
		return result;
	}
	// Identity camera: it sits at the origin and looks down -Z.
	TestGaussianSplatting::GsTestRouteRender route(ROUTE_CASE, data, RESOLUTION, Transform3D(), _projection(), p_label);
	if (!route.warm_up(20000000)) {
		result.why = route.get_failure();
		return result;
	}
	const Ref<GaussianSplatRenderer> &renderer = route.get_renderer();
	if (renderer->get_device_state().rd != p_rd) {
		result.why = "premise: the route's renderer draws on another device than the readback";
		return result;
	}
	Ref<TileRenderer> tile = renderer->get_tile_renderer();
	if (tile.is_null()) {
		result.why = "no tile renderer";
		return result;
	}
	RID target = _create_readback_texture(p_rd);
	if (!target.is_valid()) {
		result.why = "readback texture creation failed";
		return result;
	}
	const uint64_t missing_before = tile->get_tile_order_pass_missing_frames();
	Vector<uint8_t> frame0;
	for (int frame = 0; frame < FRAMES; frame++) {
		GaussianSplatting::TileOrderStatsGPU before, after;
		if (!tile->test_read_tile_order_stats(before)) {
			result.why = "tile order stats unreadable";
			break;
		}
		route.render_frame();
		if (!route.route_drew()) {
			result.why = vformat("frame %d was not drawn by the active route (reason %s)", frame, renderer->get_resource_state().hlod_reason);
			break;
		}
		if (!renderer->copy_final_texture_to_target(target, RESOLUTION)) {
			result.why = vformat("frame %d: copy_final_texture_to_target failed", frame);
			break;
		}
		const Vector<uint8_t> pixels = p_rd->texture_get_data(target, 0);
		if (pixels.size() != RESOLUTION.x * RESOLUTION.y * 4) {
			result.why = vformat("frame %d: readback returned %d bytes", frame, pixels.size());
			break;
		}
		if (!tile->test_read_tile_order_stats(after)) {
			result.why = "tile order stats unreadable";
			break;
		}
		const FrameStats d = _delta(after, before);
		result.total.passes += d.passes;
		result.total.runs_resolved += d.runs_resolved;
		result.total.runs_reordered += d.runs_reordered;
		result.total.key_overflow += d.key_overflow;
		result.total.equal_key_pairs += d.equal_key_pairs;
		result.total.equal_depth_pairs += d.equal_depth_pairs;
		result.total.truncated_tie_equal += d.truncated_tie_equal;
		result.min_frame_passes = MIN(result.min_frame_passes, d.passes);
		if (d.runs_reordered > 0) {
			result.frames_reordered++;
		}
		if (frame == 0) {
			frame0 = pixels;
		} else if (pixels != frame0) {
			result.frames_differing++;
		}
		MESSAGE(vformat("%s frame %d: passes=%d equal_key_pairs=%d equal_depth_pairs=%d runs_resolved=%d runs_reordered=%d key_overflow=%d truncated_tie_equal=%d differs_from_frame0=%s",
				p_label, frame, d.passes, d.equal_key_pairs, d.equal_depth_pairs, d.runs_resolved, d.runs_reordered,
				d.key_overflow, d.truncated_tie_equal, frame > 0 && pixels != frame0 ? "yes" : "no"));
	}
	result.missing_pass_frames = tile->get_tile_order_pass_missing_frames() - missing_before;
	p_rd->free(target);
	route.check_no_path_b();
	if (result.why.is_empty()) {
		result.ok = true;
	}
	MESSAGE(vformat("%s: frames!=frame0 %d of %d, equal_key_pairs %d, equal_depth_pairs %d, runs_resolved %d, runs_reordered %d (frames with reordered runs %d), key_overflow %d, truncated_tie_equal %d, missing pass frames %d",
			p_label, result.frames_differing, FRAMES - 1, result.total.equal_key_pairs, result.total.equal_depth_pairs,
			result.total.runs_resolved, result.total.runs_reordered, result.frames_reordered, result.total.key_overflow,
			result.total.truncated_tie_equal, int(result.missing_pass_frames)));
	return result;
}

static RenderingDevice *_device() {
	if (RenderingServer::get_singleton() == nullptr) {
		FAIL("RenderingServer unavailable in a [SceneTree][RequiresGPU] case - the harness is required to provide one");
		return nullptr;
	}
	GaussianSplatManager *manager = GaussianSplatManager::get_singleton();
	if (manager == nullptr) {
		FAIL("GaussianSplatManager unavailable - module registration always provides one");
		return nullptr;
	}
	RenderingDevice *rd = manager->get_primary_rendering_device();
	if (rd == nullptr) {
		FAIL("RenderingDevice unavailable in a [RequiresGPU] case");
	}
	return rd;
}

// Preconditions every run must produce, or its verdict says nothing.
static bool _preconditions(const RunResult &p_run, const String &p_label) {
	if (!p_run.ok) {
		FAIL(p_label, ": ", p_run.why);
		return false;
	}
	bool ok = true;
	if (p_run.min_frame_passes == 0u || p_run.min_frame_passes == UINT32_MAX) {
		FAIL(p_label, ": a frame ran no total-order pass (min passes per frame ", p_run.min_frame_passes, ")");
		ok = false;
	}
	if (p_run.total.equal_key_pairs == 0u) {
		FAIL(p_label, ": precondition sort_equal_key_adjacent_pairs > 0 not produced");
		ok = false;
	}
	if (p_run.total.equal_depth_pairs == 0u) {
		FAIL(p_label, ": precondition tile_equal_depth_adjacent_pairs > 0 not produced");
		ok = false;
	}
	CHECK_MESSAGE(p_run.missing_pass_frames == 0u, p_label, ": sorted frames without the total-order pass");
	return ok;
}

} // namespace TestTileOverlapTotalOrder

TEST_CASE("[GaussianSplatting][SceneTree][RequiresGPU] Overlap sort: equal-key records blend in one order every frame under a static camera (#1544)") {
	using namespace TestTileOverlapTotalOrder;
	RenderingDevice *rd = _device();
	if (rd == nullptr) {
		return;
	}
	for (const Order order : { Order::IDENTITY, Order::PRESORTED }) {
		const String label = vformat("permuted emit order, %s", _order_name(order));
		GSTileOrderTestControl::reset();
		GSTileOrderTestControl::permute_emit_order.store(true);
		const RunResult run = _run(rd, label, order);
		GSTileOrderTestControl::reset();
		if (!_preconditions(run, label)) {
			continue;
		}
		// Applied-proof of the forced permutation: on the reversed frames the sort leaves runs out of
		// order (runs_reordered is counted before the total-order pass reorders them).
		CHECK_MESSAGE(run.frames_reordered > 0, label, ": the emit-order permutation never reached the sort output");
		CHECK_MESSAGE(run.total.key_overflow == 0u, label, ": a run exceeded the total-order pass cap");
		CHECK_MESSAGE(run.frames_differing == 0,
				vformat("%s: %d of %d frames differ from frame 0 under a static camera", label, run.frames_differing, FRAMES - 1));
	}
}

TEST_CASE("[GaussianSplatting][SceneTree][RequiresGPU] Overlap sort total order: controls flip the static-frame predicate, overflow is counted (#1544)") {
	using namespace TestTileOverlapTotalOrder;
	RenderingDevice *rd = _device();
	if (rd == nullptr) {
		return;
	}
	struct Control {
		const char *name;
		uint32_t mode;
		uint32_t run_cap;
	};
	// (a') total-order pass disabled: the base behaviour (emit-order ties). Applied-proof: runs_resolved == 0.
	// (c) runs ordered by the 16-bit truncated tie only. Applied-proof: truncated_tie_equal > 0.
	// (o) run cap 1: every run refused. Applied-proof: key_overflow > 0 (tile_order_key_overflow).
	const Control controls[] = {
		{ "control (a') pass disabled", GaussianSplatting::TILE_ORDER_TEST_MODE_PASS_DISABLED, 0u },
		{ "control (c) tie truncated to 16 bits", GaussianSplatting::TILE_ORDER_TEST_MODE_TIE_TRUNCATED_16, 0u },
		{ "control (o) run cap 1", GaussianSplatting::TILE_ORDER_TEST_MODE_PRODUCTION, 1u },
	};
	for (const Order order : { Order::IDENTITY, Order::PRESORTED }) {
	for (const Control &control : controls) {
		const String label = vformat("%s, %s", control.name, _order_name(order));
		GSTileOrderTestControl::reset();
		GSTileOrderTestControl::permute_emit_order.store(true);
		GSTileOrderTestControl::order_test_mode.store(control.mode);
		GSTileOrderTestControl::run_cap_override.store(control.run_cap);
		const RunResult run = _run(rd, label, order);
		GSTileOrderTestControl::reset();
		if (!_preconditions(run, label)) {
			continue;
		}
		bool applied = false;
		if (control.mode == GaussianSplatting::TILE_ORDER_TEST_MODE_PASS_DISABLED) {
			applied = run.total.runs_resolved == 0u;
		} else if (control.mode == GaussianSplatting::TILE_ORDER_TEST_MODE_TIE_TRUNCATED_16) {
			applied = run.total.truncated_tie_equal > 0u;
		} else {
			applied = run.total.key_overflow > 0u && run.total.runs_resolved == 0u;
		}
		const char *outcome = !applied ? "MISSING_CONTROL" : (run.frames_differing > 0 ? "DEMONSTRATED_FAILURE" : "INEFFECTIVE_MUTATION");
		MESSAGE(vformat("%s: %s (frames!=frame0 %d)", label, outcome, run.frames_differing));
		CHECK_MESSAGE(applied, label, ": applied-proof missing");
		CHECK_MESSAGE(run.frames_differing > 0, label, ": the mutation did not flip the static-frame predicate");
	}
	// Legal route: production order, no forced permutation.
	GSTileOrderTestControl::reset();
	const String label = vformat("production, emit order not permuted, %s", _order_name(order));
	const RunResult plain = _run(rd, label, order);
	if (_preconditions(plain, label)) {
		CHECK(plain.total.key_overflow == 0u);
		CHECK(plain.frames_differing == 0);
	}
	}
}

// Codex P1 on #1570: the total-order counters buffer is required. If its allocation fails, the
// renderer must not present frames without the order pass, and the allocation must be retried.
// The hook refuses the allocation while a resize forces the tile renderer to recreate its buffers.
// #1619: drawn by the one route (gs_test_route_render.h, C1) on a present target; the resize is a second, smaller
// present target. Before the fix the route kept the refused grid and refused the view with
// tile_capacity_warmup_or_memory_limit on every later frame, so the allocation was never retried and the world stayed
// blank. Path (b) is not entered after the warm-up.
TEST_CASE("[GaussianSplatting][SceneTree][RequiresGPU] Overlap sort total order: a failed counters allocation refuses frames and is retried (#1544)") {
	using namespace TestTileOverlapTotalOrder;
	RenderingDevice *rd = _device();
	if (rd == nullptr) {
		return;
	}
	GSTileOrderTestControl::reset();
	Ref<::GaussianData> data = _make_fixture();
	if (data.is_null()) {
		FAIL("fixture allocation failed");
		return;
	}
	// A new size makes _ensure_resources() recreate its buffers; the hook refuses this one. Declared before the route
	// helper, so it outlives the renderer.
	const Vector2i resized(RESOLUTION.x - 64, RESOLUTION.y - 32);
	TestGaussianSplatting::GsTestPresentTarget resized_target(resized);
	if (!resized_target.is_valid()) {
		FAIL("resized present target: ", resized_target.get_failure());
		return;
	}
	const String label = "counters allocation";
	TestGaussianSplatting::GsTestRouteRender route(ROUTE_CASE, data, RESOLUTION, Transform3D(), _projection(), label);
	if (!route.warm_up(20000000)) {
		FAIL(route.get_failure());
		return;
	}
	const Ref<GaussianSplatRenderer> &renderer = route.get_renderer();
	if (renderer->get_device_state().rd != rd) {
		FAIL("premise: the route's renderer draws on another device than the GPU harness");
		return;
	}
	Ref<TileRenderer> tile = renderer->get_tile_renderer();
	if (tile.is_null() || !tile->test_tile_order_stats_buffer_valid()) {
		FAIL("premise: the counters buffer exists before the forced failure");
		return;
	}
	const uint32_t refusals_before = GSTileOrderTestControl::refused_stats_allocations.load();
	const uint64_t missing_before = tile->get_tile_order_pass_missing_frames();
	GSTileOrderTestControl::refuse_stats_allocation.store(true);
	int presented_while_refused = 0;
	String reasons_while_refused;
	for (int frame = 0; frame < 4; frame++) {
		route.render_frame_on(resized_target);
		if (route.route_drew()) {
			presented_while_refused++;
		}
		reasons_while_refused += (frame ? ", " : "") + renderer->get_resource_state().hlod_reason;
	}
	GSTileOrderTestControl::refuse_stats_allocation.store(false);
	const uint32_t refusals = GSTileOrderTestControl::refused_stats_allocations.load() - refusals_before;
	const uint64_t missing_while_refused = tile->get_tile_order_pass_missing_frames() - missing_before;
	MESSAGE(vformat("while refused: allocations refused %d, frames presented %d of 4, tile_order_pass_missing_frames +%d, buffer valid %s, route reasons [%s]",
			refusals, presented_while_refused, int(missing_while_refused), tile->test_tile_order_stats_buffer_valid() ? "yes" : "no",
			reasons_while_refused));
	if (refusals == 0u) {
		FAIL("applied-proof missing: the hook never refused the allocation (no buffer recreation happened)");
		return;
	}
	// Refused: no frame may be presented without the order pass, and the frames that could not run it are counted.
	CHECK_MESSAGE(presented_while_refused == 0, "frames were presented without the total-order pass");
	CHECK_MESSAGE(missing_while_refused > 0u, "frames that could not run the total-order pass were not counted");
	// Retried: with the hook cleared, the route allocates the buffer again, draws, and the pass runs.
	const TestGaussianSplatting::GSPumpOutcome again = TestGaussianSplatting::gs_pump_until([&]() {
		route.render_frame_on(resized_target);
		return route.route_drew() && tile->test_tile_order_stats_buffer_valid();
	}, 20000000, 1);
	GSTileOrderTestControl::reset();
	if (!again.ready()) {
		FAIL("the counters buffer was never allocated again (buffer valid ", String(tile->test_tile_order_stats_buffer_valid() ? "yes" : "no"),
				", rendered content ", String(renderer->has_rendered_content() ? "yes" : "no"), ", route reason ",
				renderer->get_resource_state().hlod_reason, "): ", again.describe());
		return;
	}
	MESSAGE(vformat("retried: the route drew again after %d frame(s)", again.frames));
	// Every step of the recovered-pass proof must run; an unreadable counter is a failure, never a skip.
	GaussianSplatting::TileOrderStatsGPU before, after;
	if (!tile->test_read_tile_order_stats(before)) {
		FAIL("after the retry the tile order counters are unreadable (baseline read), so the recovered pass cannot be proven");
		return;
	}
	route.render_frame_on(resized_target);
	if (!route.route_drew()) {
		FAIL("the frame after the retry was not drawn by the active route (reason ", renderer->get_resource_state().hlod_reason, ")");
		return;
	}
	if (!tile->test_read_tile_order_stats(after)) {
		FAIL("after the retry the tile order counters are unreadable (post-frame read), so the recovered pass cannot be proven");
		return;
	}
	CHECK_MESSAGE(after.passes > before.passes, "the total-order pass did not run after the retry");
	route.check_no_path_b();
}
