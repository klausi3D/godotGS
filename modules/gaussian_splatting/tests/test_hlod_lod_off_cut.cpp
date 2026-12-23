extern "C" int test_hlod_lod_off_cut_cpp_force_link() { return 0; }
#include "test_macros.h"
#include "../lod/hlod_runtime_selection.h"
#include "../renderer/hlod_lod_off_cut.h"

#include <cstring>

// One-route PR-7 (OD-3): LOD off is a leaves cut on the relative path; over the view's caps it is NOT_ADMITTED, never a
// thinner cut. These cases drive the production selector (CutHistory::select) with the publisher's own policy and verdict
// (renderer/hlod_lod_off_cut.h). The target-backed route (stats, GPU sort count) is the native runtime scenario
// "Resident HLOD Main View" (tests/runtime/test_hlod_resident_main_view.gd).
namespace TestHlodLodOffCut {

#define LOD_OFF_NEED(cond) \
	do { \
		if (!(cond)) { \
			FAIL("requirement failed: ", #cond); \
			return; \
		} \
	} while (0)

// Root (2 splats) -> two interiors (2 each) -> four leaves (4 each, 16 in all), far from the camera, so the default
// threshold keeps the root alone: the LOD-on cut is one parent.
static void far_tree(GaussianSplatHlodRuntimeData &r_data) {
	r_data.nodes.resize(7);
	for (int i = 0; i < 7; ++i) {
		auto &n = r_data.nodes.write[i];
		n.bounds_center = Vector3(0, 0, -1000);
		n.topology.payload_count = i < 3 ? 2 : 4;
		n.topology.geometric_error = i == 0 ? 4.0f : (i < 3 ? 2.0f : 0.0f);
		if (i < 3) {
			n.topology.first_child = i * 2 + 1;
			n.topology.child_count = 2;
		}
	}
	r_data.prepare_placement_reserve();
}

static gs_hlod_runtime::CutRequest lod_on_request() {
	gs_hlod_runtime::CutRequest r;
	r.frustum_enabled = false;
	r.focal_pixels = 100;
	r.tau_pixels = 1;
	r.record_budget = 100000;
	r.splat_budget = 100;
	r.node_budget = 7;
	r.crossfade = true;
	r.fade_frames = gs_hlod_runtime::kDefaultFadeFrames;
	return r;
}

static uint64_t leaf_splats(const GaussianSplatHlodRuntimeData &p_data) {
	uint64_t total = 0;
	for (int i = 0; i < p_data.nodes.size(); ++i) {
		if (p_data.nodes[i].topology.is_leaf()) { total += p_data.nodes[i].topology.payload_count; }
	}
	return total;
}

// The publisher's verdict path (prepare_hlod_frame): the final cut's facts under the request's caps.
static gs_hlod_lod_off::Verdict verdict(const GaussianSplatHlodRuntimeData &p_data, const gs_hlod_runtime::CutHistory &p_history,
		const gs_hlod_runtime::CutHistory::Result &p_cut, const gs_hlod_runtime::CutRequest &p_request) {
	const gs_hlod_lod_off::CutFacts facts = gs_hlod_lod_off::final_cut_facts(p_cut, p_request.splat_budget, p_request.node_budget,
			p_request.record_budget);
	return gs_hlod_lod_off::classify(p_data, p_cut.selected_count, [&](uint32_t i) { return p_history.selected_node(i); },
			[&](uint32_t p_node) { return gs_hlod_lod_off::miss_demanded(p_history, p_node); }, facts);
}

TEST_CASE("[GaussianSplatting][HLOD][LodOff] LOD off under the caps selects the complete leaves cut at full detail") {
	GaussianSplatHlodRuntimeData data;
	far_tree(data);
	gs_hlod_runtime::CutHistory history;
	LOD_OFF_NEED(history.reserve(7));
	gs_hlod_runtime::CutRequest r = lod_on_request();
	gs_hlod_lod_off::apply_leaves_policy(r);
	for (int repeat = 0; repeat < 3; ++repeat) { // A parked camera keeps the same cut (no fade, no history drift).
		const auto cut = history.select(data, r);
		CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
		CHECK_FALSE(cut.budget_bound);
		CHECK(cut.first_cap_refused_node == -1);
		CHECK(cut.fade_groups == 0u);
		CHECK(cut.fade_pairs == 0u);
		CHECK(cut.selected_count == 4u);
		uint64_t drawn = 0;
		for (uint32_t i = 0; i < cut.selected_count; ++i) {
			const uint32_t node = history.selected_node(i);
			CHECK_MESSAGE(data.nodes[node].topology.is_leaf(), "drawn node ", node, " is not a leaf");
			CHECK(history.selected_fade(i) == 1.0f);
			drawn += data.nodes[node].topology.payload_count;
		}
		CHECK(drawn == leaf_splats(data)); // The full detail level: every leaf splat.
		CHECK(cut.selected_splats == 16u);
		CHECK(verdict(data, history, cut, r) == gs_hlod_lod_off::Verdict::LEAVES);
		CHECK(gs_hlod_lod_off::hlod_lod_off_refusal_reason(verdict(data, history, cut, r)) == nullptr);
	}
}

// #1450: a main view does not refine into splats it cannot resolve. LOD off drops that limit too: every leaf, however small.
TEST_CASE("[GaussianSplatting][HLOD][LodOff] LOD off reaches the leaves although their splats are below the resolution limit (#1450)") {
	GaussianSplatHlodRuntimeData data;
	far_tree(data);
	for (int i = 0; i < 7; ++i) { data.nodes.write[i].footprint = 1.0e-4 * double(data.nodes[i].topology.payload_count); } // 1 cm splats.
	gs_hlod_runtime::CutRequest r = lod_on_request();
	r.resolvable_pixels = gs_hlod_runtime::kResolvableSplatPixels;
	r.focal_pixels = 100000; // Geometric errors of 400 and 200 px; a splat is 1 px wide.
	gs_hlod_runtime::CutHistory on_history, off_history;
	LOD_OFF_NEED(on_history.reserve(7) && off_history.reserve(7));
	CHECK(on_history.select(data, r).selected_count == 1u); // The premise: LOD on stops at the root.
	gs_hlod_lod_off::apply_leaves_policy(r);
	const auto cut = off_history.select(data, r);
	CHECK(cut.selected_count == 4u);
	CHECK(verdict(data, off_history, cut, r) == gs_hlod_lod_off::Verdict::LEAVES);
}

// Codex review of #1583 (P2): the selector sets budget_bound when the ROOT alone is over a cap and keeps it after the
// bootstrap refined to a frontier that fits. The heavy-root shape of test_hlod_runtime_selection.cpp (root 100 splats,
// interiors 40, leaves 4) under a 90-splat cap: the final cut is the four leaves (16 splats, far below every cap), so LOD
// off must draw it. A verdict read from budget_bound refuses it.
static void heavy_root_far_tree(GaussianSplatHlodRuntimeData &r_data) {
	far_tree(r_data);
	for (int i = 0; i < 7; ++i) {
		r_data.nodes.write[i].topology.payload_count = i == 0 ? 100 : (i < 3 ? 40 : 4);
	}
	r_data.prepare_placement_reserve();
}

TEST_CASE("[GaussianSplatting][HLOD][LodOff] a heavy root over the cap does not refuse a leaves cut that fits (bootstrap is not a refusal)") {
	GaussianSplatHlodRuntimeData data;
	heavy_root_far_tree(data);
	gs_hlod_runtime::CutHistory history;
	LOD_OFF_NEED(history.reserve(7));
	gs_hlod_runtime::CutRequest r = lod_on_request();
	gs_hlod_lod_off::apply_leaves_policy(r);
	r.splat_budget = 90; // The root (100) alone is over it; the leaves cut (16) fits.
	const auto cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(cut.selected_count == 4u);
	CHECK(cut.selected_splats == 16u);
	for (uint32_t i = 0; i < cut.selected_count; ++i) {
		CHECK(data.nodes[history.selected_node(i)].topology.is_leaf());
	}
	CHECK(cut.bootstrapped); // The intermediate state the verdict must not read as a refusal.
	CHECK(verdict(data, history, cut, r) == gs_hlod_lod_off::Verdict::LEAVES);
	// Discrimination: the same shape under a cap below the leaves cut (15 < 16) is refused.
	gs_hlod_runtime::CutHistory capped_history;
	LOD_OFF_NEED(capped_history.reserve(7));
	r.splat_budget = 15;
	const auto capped = capped_history.select(data, r);
	CHECK(verdict(data, capped_history, capped, r) == gs_hlod_lod_off::Verdict::NOT_ADMITTED);
}

TEST_CASE("[GaussianSplatting][HLOD][LodOff] LOD off over a cap is NOT_ADMITTED with its key, never a thinner cut") {
	GaussianSplatHlodRuntimeData data;
	far_tree(data);
	struct Cap {
		const char *what;
		uint64_t splats;
		uint32_t nodes;
		double records;
	};
	// Each cap alone one step below the leaves cut (16 splats, 4 nodes, 16 records at 80 percent admission).
	const Cap caps[] = { { "splat cap", 15, 7, 100000 }, { "node cap", 100, 3, 100000 }, { "record cap", 100, 7, 19.0 } };
	for (const Cap &cap : caps) {
		gs_hlod_runtime::CutHistory history;
		LOD_OFF_NEED(history.reserve(7));
		gs_hlod_runtime::CutRequest r = lod_on_request();
		gs_hlod_lod_off::apply_leaves_policy(r);
		r.splat_budget = cap.splats;
		r.node_budget = cap.nodes;
		r.record_budget = cap.records;
		const auto cut = history.select(data, r);
		// The selector holds part of the tree coarse under the cap; that cut is what LOD off must never draw.
		CHECK_MESSAGE(cut.selected_splats < 16u, cap.what);
		const gs_hlod_lod_off::Verdict v = verdict(data, history, cut, r);
		CHECK_MESSAGE(v == gs_hlod_lod_off::Verdict::NOT_ADMITTED, cap.what);
		const char *key = gs_hlod_lod_off::hlod_lod_off_refusal_reason(v);
		CHECK_MESSAGE((key != nullptr && strcmp(key, "hlod_lod_off_leaves_not_admitted") == 0), cap.what);
	}
	// Discrimination: the same caps one step up admit the leaves cut.
	for (const Cap &cap : { Cap{ "splat cap", 16, 7, 100000 }, Cap{ "node cap", 100, 4, 100000 }, Cap{ "record cap", 100, 7, 20.0 } }) {
		gs_hlod_runtime::CutHistory history;
		LOD_OFF_NEED(history.reserve(7));
		gs_hlod_runtime::CutRequest r = lod_on_request();
		gs_hlod_lod_off::apply_leaves_policy(r);
		r.splat_budget = cap.splats;
		r.node_budget = cap.nodes;
		r.record_budget = cap.records;
		const auto cut = history.select(data, r);
		CHECK_MESSAGE(verdict(data, history, cut, r) == gs_hlod_lod_off::Verdict::LEAVES, cap.what);
		CHECK_MESSAGE(cut.selected_splats == 16u, cap.what);
	}
}

// Codex review of #1583 (second P2): a residency miss the caps block is not loading. select_cut() counts the miss but,
// when the missing group's transition does not fit a cap, demands nothing (lod/hlod_runtime_selection.cpp, the
// `other_caps_fit` branch), so the leaves never arrive and LOADING would last for ever without the loud refusal. A ready
// group a cap refuses stops the walk, so interiors after it are not even visited. Each selector intermediate state below
// names its expected verdict; only a miss whose group the selector actually demanded may wait.
TEST_CASE("[GaussianSplatting][HLOD][LodOff] selector intermediate states: only a demanded miss is loading, a cap-blocked miss is NOT_ADMITTED") {
	GaussianSplatHlodRuntimeData data;
	far_tree(data);
	struct Case {
		const char *what;
		uint8_t resident[7];
		uint64_t splats;
		uint32_t nodes;
		uint32_t page_splats;
		uint64_t page_budget;
		gs_hlod_lod_off::Verdict expected;
	};
	using V = gs_hlod_lod_off::Verdict;
	const Case cases[] = {
		// Leaves 5 and 6 missing; refining node 2 would give 16 splats over a 12-splat cap: counted miss, nothing demanded.
		{ "splat cap blocks the missing group", { 1, 1, 1, 1, 1, 0, 0 }, 12, 7, 0, 0, V::NOT_ADMITTED },
		// The same under a 3-node cap (the leaves cut needs 4).
		{ "node cap blocks the missing group", { 1, 1, 1, 1, 1, 0, 0 }, 100, 3, 0, 0, V::NOT_ADMITTED },
		// Pages of 4 splats (one per node): the closure of the leaves cut is 7 pages; 6 leave 5 for admission.
		{ "page cap blocks the missing group", { 1, 1, 1, 1, 1, 0, 1 }, 100, 7, 4, 6, V::NOT_ADMITTED },
		// Node 1's missing group is demanded first; node 2's ready group is then refused by the pages, stopping the walk.
		{ "a demanded miss beside a page-refused ready group", { 1, 1, 1, 0, 1, 1, 1 }, 100, 7, 4, 6, V::NOT_ADMITTED },
		// Partly resident, every cap fits: the group is demanded and the leaves are on their way.
		{ "partly resident, demanded", { 1, 1, 1, 1, 1, 0, 1 }, 100, 7, 0, 0, V::LOADING },
		{ "partly resident, demanded, pages fit", { 1, 1, 1, 1, 1, 0, 1 }, 100, 7, 4, 64, V::LOADING },
		// At seven pages the page plan refuses the missing group (measured: one page-refused group, no demand), yet the
		// miss is counted: the case the red commit expected as loading.
		{ "partly resident, the page plan refuses the group", { 1, 1, 1, 1, 1, 0, 1 }, 100, 7, 4, 7, V::NOT_ADMITTED },
		// The root over the splat cap and its children missing: the bootstrap reports missing residency, no complete cut.
		{ "bootstrap missing residency", { 1, 0, 0, 1, 1, 1, 1 }, 1, 7, 0, 0, V::NOT_ADMITTED },
		// Every leaf resident and every cap fits: the leaves cut.
		{ "resident, fits", { 1, 1, 1, 1, 1, 1, 1 }, 100, 7, 4, 64, V::LEAVES },
	};
	for (const Case &c : cases) {
		gs_hlod_runtime::CutHistory history;
		LOD_OFF_NEED(history.reserve(7));
		gs_hlod_runtime::CutRequest r = lod_on_request();
		gs_hlod_lod_off::apply_leaves_policy(r);
		uint8_t resident[7];
		memcpy(resident, c.resident, sizeof(resident));
		r.resident = resident;
		r.resident_count = 7;
		r.splat_budget = c.splats;
		r.node_budget = c.nodes;
		r.page_splats = c.page_splats;
		r.page_budget = c.page_budget;
		const auto cut = history.select(data, r);
		const gs_hlod_lod_off::Verdict v = verdict(data, history, cut, r);
		CHECK_MESSAGE(v == c.expected, String(c.what), ": verdict ", int(v), ", status ", int(cut.status), ", selected ", cut.selected_count,
				", misses ", cut.residency_missed_count, ", demand ", history.demand_count(), ", page refusals ", cut.page_refused_groups,
				", first refused ", cut.first_cap_refused_node);
	}
}

TEST_CASE("[GaussianSplatting][HLOD][LodOff] a streamed leaves cut waits for missing leaves and fails closed on an interior node") {
	GaussianSplatHlodRuntimeData data;
	far_tree(data);
	gs_hlod_runtime::CutHistory history;
	LOD_OFF_NEED(history.reserve(7));
	gs_hlod_runtime::CutRequest r = lod_on_request();
	gs_hlod_lod_off::apply_leaves_policy(r);
	uint8_t resident[7] = { 1, 1, 1, 1, 1, 0, 1 }; // Leaf 5 is still loading.
	r.resident = resident;
	r.resident_count = 7;
	const auto loading = history.select(data, r);
	CHECK(loading.residency_missed_count > 0u);
	CHECK(verdict(data, history, loading, r) == gs_hlod_lod_off::Verdict::LOADING);
	CHECK(gs_hlod_lod_off::hlod_lod_off_refusal_reason(gs_hlod_lod_off::Verdict::LOADING) == nullptr);
	resident[5] = 1;
	const auto loaded = history.select(data, r);
	CHECK(verdict(data, history, loaded, r) == gs_hlod_lod_off::Verdict::LEAVES);
	// Fail closed: no diagnostics, an interior node without a cause, an out-of-range node, a count or splat sum that does
	// not match the facts, or a final cut over any cap is refused, never drawn as a leaves cut.
	gs_hlod_lod_off::CutFacts leaf;
	leaf.diagnostics = true;
	leaf.selected_nodes = 1;
	leaf.selected_splats = 4;
	leaf.splat_cap = 4;
	leaf.node_cap = 1;
	leaf.estimated_records = 4.0;
	leaf.record_budget = 5.0; // 80 percent admits exactly 4.
	auto leaf3 = [](uint32_t) { return 3u; };
	auto demanded_all = [](uint32_t) { return true; };
	auto demanded_none = [](uint32_t) { return false; };
	CHECK(gs_hlod_lod_off::classify(data, 1u, leaf3, demanded_all, leaf) == gs_hlod_lod_off::Verdict::LEAVES); // The legal route.
	gs_hlod_lod_off::CutFacts f = leaf;
	f.diagnostics = false;
	CHECK(gs_hlod_lod_off::classify(data, 1u, leaf3, demanded_all, f) == gs_hlod_lod_off::Verdict::NOT_ADMITTED);
	CHECK(gs_hlod_lod_off::classify(data, 1u, [](uint32_t) { return 1u; }, demanded_none, leaf) == gs_hlod_lod_off::Verdict::NOT_ADMITTED);
	CHECK(gs_hlod_lod_off::classify(data, 1u, [](uint32_t) { return 99u; }, demanded_all, leaf) == gs_hlod_lod_off::Verdict::NOT_ADMITTED);
	CHECK(gs_hlod_lod_off::classify(data, 2u, leaf3, demanded_all, leaf) == gs_hlod_lod_off::Verdict::NOT_ADMITTED); // Count mismatch.
	f = leaf;
	f.selected_splats = 5;
	CHECK(gs_hlod_lod_off::classify(data, 1u, leaf3, demanded_all, f) == gs_hlod_lod_off::Verdict::NOT_ADMITTED); // Splat sum mismatch.
	f = leaf;
	f.splat_cap = 3;
	CHECK(gs_hlod_lod_off::classify(data, 1u, leaf3, demanded_all, f) == gs_hlod_lod_off::Verdict::NOT_ADMITTED);
	f = leaf;
	f.node_cap = 0;
	CHECK(gs_hlod_lod_off::classify(data, 1u, leaf3, demanded_all, f) == gs_hlod_lod_off::Verdict::NOT_ADMITTED);
	f = leaf;
	f.record_budget = 4.9;
	CHECK(gs_hlod_lod_off::classify(data, 1u, leaf3, demanded_all, f) == gs_hlod_lod_off::Verdict::NOT_ADMITTED);
	// An interior node waits only when its miss was demanded and no demand was dropped.
	auto interior1 = [](uint32_t) { return 1u; };
	f = leaf;
	f.selected_splats = 2;
	CHECK(gs_hlod_lod_off::classify(data, 1u, interior1, demanded_all, f) == gs_hlod_lod_off::Verdict::LOADING);
	CHECK(gs_hlod_lod_off::classify(data, 1u, interior1, demanded_none, f) == gs_hlod_lod_off::Verdict::NOT_ADMITTED);
	f.demand_truncated = true;
	CHECK(gs_hlod_lod_off::classify(data, 1u, interior1, demanded_all, f) == gs_hlod_lod_off::Verdict::NOT_ADMITTED);
}

TEST_CASE("[GaussianSplatting][HLOD][LodOff] LOD on is unchanged: the policy touches only a LOD-off request") {
	GaussianSplatHlodRuntimeData data;
	far_tree(data);
	// The LOD-on request selects exactly what it selected before PR-7: the root alone (one parent, 2 splats).
	gs_hlod_runtime::CutHistory history;
	LOD_OFF_NEED(history.reserve(7));
	const gs_hlod_runtime::CutRequest on = lod_on_request();
	const auto cut = history.select(data, on);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(cut.selected_count == 1u);
	CHECK(cut.selected_splats == 2u);
	if (cut.selected_count == 1u) { CHECK(history.selected_node(0) == 0u); }
	// The policy changes the threshold and the fades only; every cap and the view stay as they were.
	gs_hlod_runtime::CutRequest off = on;
	gs_hlod_lod_off::apply_leaves_policy(off);
	CHECK(off.tau_pixels > 0.0);
	CHECK(off.tau_pixels < on.tau_pixels);
	CHECK_FALSE(off.crossfade);
	CHECK(off.fade_frames == 0u);
	CHECK(off.splat_budget == on.splat_budget);
	CHECK(off.node_budget == on.node_budget);
	CHECK(off.record_budget == on.record_budget);
	CHECK(off.focal_pixels == on.focal_pixels);
	CHECK(off.frustum_enabled == on.frustum_enabled);
	CHECK(off.page_budget == on.page_budget);
}

} // namespace TestHlodLodOffCut
