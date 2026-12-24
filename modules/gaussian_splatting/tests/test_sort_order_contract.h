#pragma once

// #1544 (ADR instanced HLOD §9.3, A2b-1): sort stability is a refusing contract, and the remaining
// dependence of the raster order on the depth stage's atomicAdd slots is visible.
//
// - Each sorter reports whether it is stable (IGPUSorter::is_stable_sort()); the depth sort and the overlap
//   sort record the report of the sorter that actually ran. evaluate_sort_order_contract() turns the two
//   reports into instanced_sort_not_stable / withheld_order_contract (sort_order_contract.h).
// - The depth-sort order audit (compute/depth_sort_order_audit.glsl) counts adjacent depth-sort keys equal
//   in all 64 bits (depth_sort_equal_key_pairs): the only place where the depth slots still decide order.
//
// The GPU cases reuse the #1570 fixture (test_tile_overlap_total_order.h): 2 x 65536 splats on one
// fronto-parallel plane, so every view depth is bitwise equal and only the identity tie separates the
// depth keys. Production must show 0 equal depth-key pairs on it; the tie-zero control must show > 0.
//
// Controls (each one flips a production predicate, checked through the same predicate function):
//   (u) GSSortOrderTestControl::force_radix_reports_unstable: the contract must report not_stable.
//   (z) GSSortOrderTestControl::force_depth_tie_zero: the audit must count equal depth-key pairs.
//   (a) GSSortOrderTestControl::disable_depth_order_audit: no audit pass runs; the missing audits are
//       counted and the production predicate "every depth sort was audited" goes red.
//
// PR-11a-2c (one-route ADR section 12.7): the fixture is drawn by the one route, as a node scene (case C1, the
// objects-only bundle) on a present target (gs_test_route_render.h), not by a bare renderer's path (b). Every
// measured frame is drawn by the active route, and path (b) is not entered after the warm-up.

// #1180: the 64-bit HLOD frame has no depth pre-sort, so this fixture's production frame reports the stage as
// "omitted". The pre-sort still runs on chunk and 32-bit frames; its contract and the controls are tested on the same
// fixture with the pre-sort forced on (GSSortOrderTestControl::force_hlod_presort).

#include "gs_test_pump.h"
#include "test_macros.h"
#include "test_tile_overlap_total_order.h"

#include "../interfaces/gpu_sorting_pipeline.h"
#include "../renderer/gaussian_splat_renderer.h"
#include "../renderer/gpu_sorter.h"
#include "../renderer/sort_order_contract.h"
#include "../renderer/tile_renderer.h"

namespace TestSortOrderContract {

using GaussianSplatting::SortStabilityState;
using GaussianSplatting::SortStageReport;

static constexpr int FRAMES = 4;

struct RunResult {
	bool ok = false;
	String why;
	uint32_t audit_passes = 0; // depth-sort order audit dispatches over the run
	uint32_t depth_equal_key_pairs = 0; // depth_sort_equal_key_pairs over the run
	uint64_t audit_missing_sorts = 0;
	uint64_t depth_sorts = 0;
	uint64_t depth_omissions = 0;
	uint64_t depth_not_stable_sorts = 0;
	uint64_t overlap_sorts = 0;
	uint64_t overlap_not_stable_sorts = 0;
	int frames_rendered = 0;
	int frames_differing = 0; // informational: frames whose pixels differ from frame 0
	Dictionary stats; // get_render_stats() after the run
	SortingMetrics tile_sort; // the tile renderer's overlap sorter after the run
	SortingMetrics pipeline_sort; // the sorting pipeline's sorter (depth pre-sort) after the run
};

// The overlap_sort_* render stats, and the same fields of a sorter's metrics, as one comparable string.
static String _overlap_sort_stats(const Dictionary &p_stats) {
	return vformat("key %d radix %d passes %d block %s pending %s indirect %s count %d known %s", int64_t(p_stats.get("overlap_sort_key_bits", -1)),
			int64_t(p_stats.get("overlap_sort_radix_bits", -1)), int64_t(p_stats.get("overlap_sort_pass_count", -1)),
			String(p_stats.get("overlap_sort_block_path", "absent")), String(p_stats.get("overlap_sort_block_probe_pending", "absent")),
			String(p_stats.get("overlap_sort_indirect", "absent")),
			int64_t(p_stats.get("overlap_sort_element_count", -1)), String(p_stats.get("overlap_sort_element_count_known", "absent")));
}

static String _sorter_metrics(const SortingMetrics &p_metrics) {
	return vformat("key %d radix %d passes %d block %s pending %s indirect %s count %d known %s", int64_t(p_metrics.last_key_bits),
			int64_t(p_metrics.last_radix_bits), int64_t(p_metrics.last_pass_count), String(Variant(p_metrics.last_sort_block_path)),
			String(Variant(p_metrics.last_sort_block_probe_pending)), String(Variant(p_metrics.last_sort_indirect)), int64_t(p_metrics.last_element_count),
			String(Variant(p_metrics.last_element_count_known)));
}

// Renders FRAMES static-camera frames of the #1570 fixture under the current GSSortOrderTestControl
// settings and returns the counter deltas over those frames.
static RunResult _run(RenderingDevice *p_rd, const String &p_label, bool p_presort = true) {
	using namespace TestTileOverlapTotalOrder;
	RunResult result;
	GSSortOrderTestControl::force_hlod_presort.store(p_presort); // The callers reset() the controls after every run.
	Ref<::GaussianData> data = _make_fixture(p_presort ? Order::PRESORTED : Order::IDENTITY);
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
	GaussianSplatRenderer::FrameStateProvider provider(renderer.ptr());
	GPUSortingPipeline *pipeline = provider.get_sorting_pipeline();
	Ref<TileRenderer> tile = renderer->get_tile_renderer();
	if (pipeline == nullptr || tile.is_null()) {
		result.why = "no sorting pipeline or no tile renderer";
		return result;
	}
	RID target = _create_readback_texture(p_rd);
	if (!target.is_valid()) {
		result.why = "readback texture creation failed";
		return result;
	}
	GaussianSplatting::DepthSortOrderStatsGPU audit_before;
	const bool audit_readable = pipeline->test_read_depth_order_audit_stats(audit_before);
	const SortStageReport depth_before = pipeline->get_depth_sort_report();
	const SortStageReport overlap_before = tile->get_overlap_sort_report();
	const uint64_t missing_before = pipeline->get_depth_order_audit_missing_sorts();
	Vector<uint8_t> frame0;
	for (int frame = 0; frame < FRAMES; frame++) {
		route.render_frame();
		if (!route.route_drew()) {
			result.why = vformat("frame %d was not drawn by the active route (reason %s)", frame, renderer->get_resource_state().hlod_reason);
			break;
		}
		result.frames_rendered++;
		if (!renderer->copy_final_texture_to_target(target, RESOLUTION)) {
			result.why = vformat("frame %d: copy_final_texture_to_target failed", frame);
			break;
		}
		const Vector<uint8_t> pixels = p_rd->texture_get_data(target, 0);
		if (frame == 0) {
			frame0 = pixels;
		} else if (pixels != frame0) {
			result.frames_differing++;
		}
	}
	GaussianSplatting::DepthSortOrderStatsGPU audit_after;
	if (result.why.is_empty()) {
		if (!pipeline->test_read_depth_order_audit_stats(audit_after)) {
			// Only acceptable when no audit ever existed (the audit-disabled control); the caller decides.
			audit_after = audit_readable ? audit_before : GaussianSplatting::DepthSortOrderStatsGPU();
		} else if (!audit_readable) {
			audit_before = GaussianSplatting::DepthSortOrderStatsGPU();
		}
		result.audit_passes = audit_after.passes - audit_before.passes;
		result.depth_equal_key_pairs = audit_after.equal_key_pairs - audit_before.equal_key_pairs;
		result.audit_missing_sorts = pipeline->get_depth_order_audit_missing_sorts() - missing_before;
		const SortStageReport &depth_after = pipeline->get_depth_sort_report();
		const SortStageReport &overlap_after = tile->get_overlap_sort_report();
		result.depth_sorts = depth_after.sorts - depth_before.sorts;
		result.depth_omissions = depth_after.omissions - depth_before.omissions;
		result.depth_not_stable_sorts = depth_after.not_stable_sorts - depth_before.not_stable_sorts;
		result.overlap_sorts = overlap_after.sorts - overlap_before.sorts;
		result.overlap_not_stable_sorts = overlap_after.not_stable_sorts - overlap_before.not_stable_sorts;
		result.tile_sort = tile->get_sorter_metrics();
		result.pipeline_sort = pipeline->get_metrics();
		result.stats = renderer->get_render_stats();
		result.ok = true;
	}
	p_rd->free(target);
	route.check_no_path_b();
	MESSAGE(vformat("%s: frames %d, depth sorts %d (not stable %d), overlap sorts %d (not stable %d), audit passes %d, missing audits %d, depth_sort_equal_key_pairs %d, frames!=frame0 %d, contract %s",
			p_label, result.frames_rendered, int(result.depth_sorts), int(result.depth_not_stable_sorts), int(result.overlap_sorts),
			int(result.overlap_not_stable_sorts), result.audit_passes, int(result.audit_missing_sorts), result.depth_equal_key_pairs,
			result.frames_differing, String(result.stats.get("sort_order_contract", "absent"))));
	return result;
}

// The production predicates, as failure messages (empty: all hold). Controls assert that the predicate
// they target fails, so a control that stops flipping it is visible.
struct Verdict {
	bool sorts_ran = true;
	bool every_depth_sort_audited = true;
	bool no_equal_depth_keys = true;
	bool contract_stable = true;
	bool stats_report_contract = true;
	String why;
};

static Verdict _production_verdict(const RunResult &p_run) {
	Verdict v;
	auto fail = [&](bool &r_flag, const String &p_message) {
		r_flag = false;
		v.why += p_message + "; ";
	};
	if (p_run.depth_sorts == 0u || p_run.overlap_sorts == 0u) {
		fail(v.sorts_ran, vformat("a sort stage never ran (depth %d, overlap %d)", int(p_run.depth_sorts), int(p_run.overlap_sorts)));
	}
	if (p_run.audit_passes == 0u || p_run.audit_missing_sorts != 0u || uint64_t(p_run.audit_passes) < p_run.depth_sorts) {
		fail(v.every_depth_sort_audited, vformat("depth sorts %d, audit passes %d, missing audits %d", int(p_run.depth_sorts),
				p_run.audit_passes, int(p_run.audit_missing_sorts)));
	}
	if (p_run.depth_equal_key_pairs != 0u) {
		fail(v.no_equal_depth_keys, vformat("depth_sort_equal_key_pairs %d on a fixture with unique identity ties", p_run.depth_equal_key_pairs));
	}
	if (p_run.depth_not_stable_sorts != 0u || p_run.overlap_not_stable_sorts != 0u) {
		fail(v.contract_stable, "a sort stage reported an unstable sorter");
	}
	const Dictionary &s = p_run.stats;
	if (String(s.get("sort_order_contract", "")) != "stable" || bool(s.get("instanced_sort_not_stable", true)) ||
			int64_t(s.get("withheld_order_contract", -1)) != 0 || String(s.get("depth_sort_stability", "")) != "stable" ||
			String(s.get("overlap_sort_stability", "")) != "stable" || String(s.get("depth_sort_algorithm_ran", "")).is_empty() ||
			!s.has("tile_order_key_overflow") || !s.has("depth_sort_equal_key_pairs") ||
			!s.has("depth_sort_order_audit_missing_sorts")) {
		fail(v.stats_report_contract, vformat("get_render_stats(): sort_order_contract=%s instanced_sort_not_stable=%s withheld_order_contract=%s depth=%s overlap=%s",
				String(s.get("sort_order_contract", "absent")), String(s.get("instanced_sort_not_stable", "absent")),
				String(s.get("withheld_order_contract", "absent")), String(s.get("depth_sort_stability", "absent")),
				String(s.get("overlap_sort_stability", "absent"))));
	}
	return v;
}

} // namespace TestSortOrderContract

TEST_CASE("[GaussianSplatting][SceneTree] Sort order contract: an unstable stage refuses, an unmeasured stage is never stable (#1544)") {
	using namespace GaussianSplatting;
	SortStageReport none;
	SortStageReport stable;
	stable.record(true, "Radix Sort");
	SortStageReport unstable;
	unstable.record(false, "Bitonic Sort");
	CHECK(unstable.not_stable_sorts == 1u);
	CHECK(unstable.algorithm == "Bitonic Sort");

	const SortOrderContractVerdict nothing = evaluate_sort_order_contract(none, none, 7u);
	CHECK(nothing.state == SortStabilityState::NOT_MEASURED);
	CHECK_FALSE(nothing.instanced_sort_not_stable);
	CHECK(nothing.withheld_order_contract == 0u);

	const SortOrderContractVerdict both_stable = evaluate_sort_order_contract(stable, stable, 7u);
	CHECK(both_stable.state == SortStabilityState::STABLE);
	CHECK_FALSE(both_stable.instanced_sort_not_stable);
	CHECK(both_stable.withheld_order_contract == 0u);

	// Either stage unstable refuses every placement in the cut; the other stage cannot vouch for it.
	const SortOrderContractVerdict depth_bad = evaluate_sort_order_contract(unstable, stable, 7u);
	const SortOrderContractVerdict overlap_bad = evaluate_sort_order_contract(stable, unstable, 7u);
	const SortOrderContractVerdict overlap_bad_depth_unmeasured = evaluate_sort_order_contract(none, unstable, 7u);
	for (const SortOrderContractVerdict &v : { depth_bad, overlap_bad, overlap_bad_depth_unmeasured }) {
		CHECK(v.state == SortStabilityState::NOT_STABLE);
		CHECK(v.instanced_sort_not_stable);
		CHECK(v.withheld_order_contract == 7u);
	}
	// A stable stage after an unstable one makes the stage stable again (the report is of the last sort).
	SortStageReport recovered = unstable;
	recovered.record(true, "Radix Sort");
	CHECK(recovered.state == SortStabilityState::STABLE);
	CHECK(recovered.not_stable_sorts == 1u);
	// Before instancing there are no placements: the refusal withholds nothing and the base world draws.
	CHECK(evaluate_sort_order_contract(unstable, unstable, kPlacementsInCutBeforeInstancing).withheld_order_contract == 0u);
	CHECK(evaluate_sort_order_contract(unstable, unstable, kPlacementsInCutBeforeInstancing).instanced_sort_not_stable);
}

TEST_CASE("[GaussianSplatting][SceneTree] Sort order contract: sorters report their own stability; the forcing switch reaches the radix report (#1544)") {
	GSSortOrderTestControl::reset();
	Ref<RadixSort> radix;
	radix.instantiate();
	Ref<BitonicSort> bitonic;
	bitonic.instantiate();
	Ref<OneSweepSort> onesweep;
	onesweep.instantiate();
	CHECK(radix->is_stable_sort());
	CHECK_FALSE(bitonic->is_stable_sort());
	CHECK_FALSE(onesweep->is_stable_sort());
	GSSortOrderTestControl::force_radix_reports_unstable.store(true);
	CHECK_FALSE(radix->is_stable_sort());
	GSSortOrderTestControl::reset();
	CHECK(radix->is_stable_sort());
}

TEST_CASE("[GaussianSplatting][SceneTree][RequiresGPU] Sort order contract: production sorts are stable, every depth sort is audited, the fixture has no equal depth keys (#1544)") {
	using namespace TestSortOrderContract;
	RenderingDevice *rd = TestTileOverlapTotalOrder::_device();
	if (rd == nullptr) {
		return;
	}
	// Production: the pre-sort is omitted in every frame, says so, and the overlap sort alone carries the contract.
	GSSortOrderTestControl::reset();
	const RunResult omitted = _run(rd, "production, pre-sort omitted", false);
	GSSortOrderTestControl::reset();
	if (!omitted.ok) {
		FAIL("production, pre-sort omitted: ", omitted.why);
		return;
	}
	CHECK(omitted.depth_sorts == 0u);
	CHECK(omitted.depth_omissions == uint64_t(FRAMES));
	CHECK(omitted.overlap_sorts >= uint64_t(FRAMES));
	CHECK(omitted.overlap_not_stable_sorts == 0u);
	CHECK(omitted.audit_missing_sorts == 0u);
	CHECK(omitted.frames_differing == 0);
	CHECK(String(omitted.stats.get("sort_order_contract", "")) == "stable");
	CHECK(String(omitted.stats.get("depth_sort_stability", "")) == "omitted");
	CHECK(String(omitted.stats.get("overlap_sort_stability", "")) == "stable");
	CHECK_FALSE(bool(omitted.stats.get("instanced_sort_not_stable", true)));
	CHECK(int64_t(omitted.stats.get("withheld_order_contract", -1)) == 0);
	CHECK(int64_t(omitted.stats.get("tile_order_pass_missing_frames", -1)) == 0);
	// #1814 review, A: overlap_sort_* describe the tile renderer's overlap sort (64-bit keys here), whose digits match its
	// path: 8 bits / 8 passes on the block path, else the legacy digits over the 64-bit key.
	auto check_overlap_sort_stats = [](const Dictionary &p_stats) {
		const int64_t radix = int64_t(p_stats.get("overlap_sort_radix_bits", -1));
		const int64_t passes = int64_t(p_stats.get("overlap_sort_pass_count", -1));
		const bool block = bool(p_stats.get("overlap_sort_block_path", false));
		CHECK(int64_t(p_stats.get("overlap_sort_key_bits", -1)) == 64);
		if (block) {
			CHECK(radix == 8);
			CHECK(passes == 8);
		} else {
			CHECK(radix > 0);
			CHECK(passes == (radix > 0 ? 64 / radix : -1));
		}
	};
	MESSAGE("pre-sort omitted: overlap_sort ", _overlap_sort_stats(omitted.stats), "; tile sorter ", _sorter_metrics(omitted.tile_sort),
			"; pipeline sorter ", _sorter_metrics(omitted.pipeline_sort));
	check_overlap_sort_stats(omitted.stats);
	CHECK(omitted.tile_sort.last_pass_count > 0u);
	CHECK(_overlap_sort_stats(omitted.stats) == _sorter_metrics(omitted.tile_sort));

	// The stage itself, forced on.
	const RunResult run = _run(rd, "pre-sort forced on");
	GSSortOrderTestControl::reset();
	if (!run.ok) {
		FAIL("pre-sort forced on: ", run.why);
		return;
	}
	// The depth pre-sort ran in these frames; overlap_sort_* still describe the overlap sort, not the pre-sort.
	MESSAGE("pre-sort forced on: overlap_sort ", _overlap_sort_stats(run.stats), "; tile sorter ", _sorter_metrics(run.tile_sort),
			"; pipeline sorter ", _sorter_metrics(run.pipeline_sort));
	CHECK(run.depth_sorts > 0u);
	check_overlap_sort_stats(run.stats);
	CHECK(run.tile_sort.last_pass_count > 0u);
	CHECK(_overlap_sort_stats(run.stats) == _sorter_metrics(run.tile_sort));
	// Premise: the pre-sort's sorter reports something the overlap sort does not, so the check above can tell the sources
	// apart (asking the pipeline first fails it).
	CHECK(run.pipeline_sort.last_pass_count > 0u);
	CHECK_MESSAGE(_sorter_metrics(run.pipeline_sort) != _sorter_metrics(run.tile_sort),
			"premise: the depth pre-sort and the overlap sort report the same metrics, so this run cannot tell them apart");
	const Verdict v = _production_verdict(run);
	CHECK_MESSAGE(v.sorts_ran, v.why);
	CHECK_MESSAGE(v.every_depth_sort_audited, v.why);
	CHECK_MESSAGE(v.no_equal_depth_keys, v.why);
	CHECK_MESSAGE(v.contract_stable, v.why);
	CHECK_MESSAGE(v.stats_report_contract, v.why);
	// The overlap sort's total-order counters are in get_render_stats() as well (point 3).
	CHECK(run.stats.has("tile_order_pass_missing_frames"));
	CHECK(int64_t(run.stats.get("tile_order_pass_missing_frames", -1)) == 0);
}

TEST_CASE("[GaussianSplatting][SceneTree][RequiresGPU] Sort order contract: controls flip the production predicates (#1544)") {
	using namespace TestSortOrderContract;
	RenderingDevice *rd = TestTileOverlapTotalOrder::_device();
	if (rd == nullptr) {
		return;
	}

	// (u) Forced unstable sorter report: the contract must refuse; the frame still renders (base world).
	GSSortOrderTestControl::reset();
	GSSortOrderTestControl::force_radix_reports_unstable.store(true);
	const RunResult unstable = _run(rd, "control (u) radix reports unstable");
	GSSortOrderTestControl::reset();
	if (unstable.ok) {
		const Verdict v = _production_verdict(unstable);
		CHECK_MESSAGE(unstable.depth_not_stable_sorts > 0u, "applied-proof missing: no depth sort ran on the forced report");
		CHECK_MESSAGE(unstable.overlap_not_stable_sorts > 0u, "applied-proof missing: no overlap sort ran on the forced report");
		CHECK_MESSAGE(!v.contract_stable, "control (u) did not flip the stability predicate");
		CHECK_MESSAGE(!v.stats_report_contract, "control (u) did not reach get_render_stats()");
		CHECK(String(unstable.stats.get("sort_order_contract", "")) == "not_stable");
		CHECK(bool(unstable.stats.get("instanced_sort_not_stable", false)));
		CHECK(int64_t(unstable.stats.get("withheld_order_contract", -1)) == 0); // no placements exist yet
		CHECK_MESSAGE(unstable.frames_rendered == FRAMES, "the base world must keep drawing under the contract");
	} else {
		FAIL("control (u): ", unstable.why);
	}

	// (z) Forced tie word 0 in the depth stage: equal depth now means an equal 64-bit key; the audit must
	// see it. frames!=frame0 is reported, not asserted: it measures whether the slot order showed.
	GSSortOrderTestControl::reset();
	GSSortOrderTestControl::force_depth_tie_zero.store(true);
	const RunResult tie_zero = _run(rd, "control (z) depth tie word 0");
	GSSortOrderTestControl::reset();
	if (tie_zero.ok) {
		const Verdict v = _production_verdict(tie_zero);
		CHECK_MESSAGE(tie_zero.audit_passes > 0u, "control (z): the audit did not run, so it proves nothing");
		CHECK_MESSAGE(!v.no_equal_depth_keys, "control (z) did not flip the equal-depth-key predicate");
		// The stats value is the last async sample (it may lag the synchronous read); its presence is checked.
		CHECK(tie_zero.stats.has("depth_sort_equal_key_pairs"));
		MESSAGE(vformat("control (z): %d of %d frames differ from frame 0 with slot-ordered depth ties (measurement)",
				tie_zero.frames_differing, FRAMES - 1));
	} else {
		FAIL("control (z): ", tie_zero.why);
	}

	// (a) Audit disabled, with the tie-zero forcing on: the equal-pair signal must vanish and the missing
	// audits must be counted, so "every depth sort audited" goes red instead of passing on silence.
	GSSortOrderTestControl::reset();
	GSSortOrderTestControl::force_depth_tie_zero.store(true);
	GSSortOrderTestControl::disable_depth_order_audit.store(true);
	const RunResult no_audit = _run(rd, "control (a) audit disabled");
	GSSortOrderTestControl::reset();
	if (no_audit.ok) {
		const Verdict v = _production_verdict(no_audit);
		CHECK_MESSAGE(no_audit.audit_passes == 0u, "applied-proof missing: an audit pass ran although disabled");
		CHECK_MESSAGE(no_audit.audit_missing_sorts > 0u, "depth sorts without the audit were not counted");
		CHECK_MESSAGE(!v.every_depth_sort_audited, "control (a) did not flip the audited predicate");
		CHECK_MESSAGE(no_audit.depth_equal_key_pairs == 0u, "control (a): equal pairs counted without an audit");
	} else {
		FAIL("control (a): ", no_audit.why);
	}
}
