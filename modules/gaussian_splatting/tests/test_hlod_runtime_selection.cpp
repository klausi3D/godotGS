extern "C" int test_hlod_runtime_selection_cpp_force_link() { return 0; }
#include "test_macros.h"
#include "../lod/hlod_runtime_selection.h"
#include "../renderer/hlod_cut_telemetry.h"
#include "../core/gs_vector_alloc.h"
#include <algorithm>
#include <limits>
#include <vector>

namespace TestHlodRuntimeSelection {
static void tree(GaussianSplatHlodRuntimeData &r_data) {
	r_data.nodes.resize(7); // Fixed synthetic topology, no payload allocation.
	for (int i = 0; i < 7; ++i) {
		auto &n = r_data.nodes.write[i];
		n.bounds_center = Vector3(0, 0, -10);
		n.topology.payload_count = i < 3 ? 2 : 4;
		n.topology.geometric_error = i == 0 ? 4.0f : (i < 3 ? 2.0f : 0.0f);
		if (i < 3) { n.topology.first_child = i * 2 + 1; n.topology.child_count = 2; }
	}
	r_data.prepare_placement_reserve();
}
static gs_hlod_runtime::CutRequest request() {
	gs_hlod_runtime::CutRequest r;
	r.frustum_enabled = false;
	r.focal_pixels = 100;
	r.tau_pixels = 1;
	r.record_budget = 100000;
	r.splat_budget = 100;
	r.node_budget = 7;
	return r;
}
TEST_CASE("[GaussianSplatting][HLOD] runtime cut covers leaves with deterministic first-refusal and fixed-point history") {
	GaussianSplatHlodRuntimeData data;
	tree(data);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	for (int repeat = 0; repeat < 3; ++repeat) {
		auto full = history.select(data, r);
		CHECK(full.status == gs_hlod_runtime::CutHistory::COMPLETE);
		CHECK(full.selected_count == 4);
		CHECK(full.selected_splats == 16);
		if (full.selected_count != 4) { return; }
		for (uint32_t i = 0; i < 4; ++i) { CHECK(history.selected_node(i) == i + 3); }
	}
	history.invalidate();
	r.splat_budget = 10;
	auto capped = history.select(data, r);
	CHECK(capped.budget_bound);
	CHECK(capped.selected_splats == 10);
	CHECK(capped.selected_count == 3);
	if (capped.selected_count != 3) { return; }
	CHECK(history.selected_node(0) == 2); // Stable tie chooses node 1 before node 2.
	CHECK(history.selected_node(1) == 3);
	CHECK(history.selected_node(2) == 4);
	const uint64_t bytes = history.allocated_bytes();
	auto again = history.select(data, r);
	CHECK(again.selected_splats == capped.selected_splats);
	CHECK(again.selected_count == capped.selected_count);
	CHECK(history.allocated_bytes() == bytes);
	r.splat_budget = 1;
	auto dropped = history.select(data, r);
	CHECK(dropped.status == gs_hlod_runtime::CutHistory::BOOTSTRAP_INFEASIBLE); // Every frontier exceeds one splat.
	CHECK(dropped.selected_count == 0);
	CHECK(dropped.selected_splats == 0);
}
// `edited` is in the order of the nodes, and the splats of the leaves need not be.
TEST_CASE("[GaussianSplatting][HLOD] the splats of edited leaves are found when the nodes are in another order than their splats") {
	GaussianSplatHlodRuntimeData data;
	const uint64_t first[] = { 40, 0, 90, 20 };
	const uint32_t count[] = { 10, 5, 1, 20 };
	CHECK_FALSE(data.index_in_edited_leaf(0)); // Without edits.
	for (int i = 0; i < 4; ++i) {
		GaussianSplatHlodRuntimeData::EditedLeaf leaf;
		leaf.node = uint32_t(i);
		leaf.base_first = first[i];
		leaf.base_count = count[i];
		data.edited.push_back(leaf);
	}
	// Without the order nothing says that a splat is not edited.
	ERR_PRINT_OFF;
	CHECK(data.index_in_edited_leaf(5));
	ERR_PRINT_ON;
	CHECK(data.sort_edited_by_base());
	for (uint64_t index = 0; index < 100; ++index) {
		bool expected = false;
		for (int i = 0; i < 4; ++i) { expected |= index >= first[i] && index < first[i] + count[i]; }
		CHECK_MESSAGE(data.index_in_edited_leaf(index) == expected, "splat ", index);
	}
}
// ADR 14.5.2: ancestors of an edited leaf that still show the world before the edit.
TEST_CASE("[GaussianSplatting][HLOD] runtime cut refines outdated nodes first, within the same caps, and changes nothing without them") {
	using gs_hlod_runtime::CutHistory;
	struct Cut {
		CutHistory::Result result;
		std::vector<uint32_t> nodes, demand;
	};
	const auto select = [](const GaussianSplatHlodRuntimeData &p_data, const gs_hlod_runtime::CutRequest &p_request) {
		Cut cut;
		CutHistory history;
		if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return cut; }
		cut.result = history.select(p_data, p_request);
		for (uint32_t i = 0; i < cut.result.selected_count; ++i) { cut.nodes.push_back(history.selected_node(i)); }
		for (uint32_t i = 0; i < history.demand_count(); ++i) { cut.demand.push_back(history.demand_node(i)); }
		return cut;
	};
	const auto same = [](const Cut &a, const Cut &b) {
		return a.result.status == b.result.status && a.result.selected_splats == b.result.selected_splats &&
				a.result.estimated_records == b.result.estimated_records && a.result.budget_bound == b.result.budget_bound &&
				a.nodes == b.nodes && a.demand == b.demand;
	};
	GaussianSplatHlodRuntimeData clean, leaf_only, outdated;
	tree(clean);
	tree(leaf_only);
	tree(outdated);
	for (auto *data : { &leaf_only, &outdated }) {
		data->edit_revision = 1;
		data->edit_state.resize(7);
		data->edit_state.fill(GaussianSplatHlodRuntimeData::EDIT_CLEAN);
		data->edit_state.write[5] = GaussianSplatHlodRuntimeData::EDIT_LEAF; // A child of node 2.
	}
	outdated.edit_state.write[0] = outdated.edit_state.write[2] = GaussianSplatHlodRuntimeData::EDIT_OUTDATED;
	outdated.prepare_placement_reserve();
	CHECK(outdated.placement_node_pages == clean.placement_node_pages); // They have their pages like other nodes.

	// The budget admits one of the two groups. Without an edit the first in the order gets it, with one the edited.
	auto r = request();
	r.splat_budget = 10;
	CHECK(same(select(clean, r), select(outdated, r))); // Only a view that asks for it.
	r.outdated_first = true;
	CHECK(select(clean, r).nodes == std::vector<uint32_t>{ 2, 3, 4 });
	const Cut edited = select(outdated, r);
	CHECK(edited.nodes == std::vector<uint32_t>{ 1, 5, 6 });
	CHECK(edited.result.status == CutHistory::COMPLETE);
	CHECK(edited.result.selected_splats == 10);
	// The same for what is asked of the disk.
	uint8_t resident[7] = { 1, 1, 1, 0, 0, 0, 0 };
	auto missing = r;
	missing.resident = resident;
	missing.resident_count = 7;
	CHECK(select(clean, missing).demand == std::vector<uint32_t>{ 3, 4 });
	CHECK(select(outdated, missing).demand == std::vector<uint32_t>{ 5, 6 });
	// No room for the edited group: it stays coarse and is drawn, nothing is empty and no cap is passed.
	r.splat_budget = 4;
	const Cut coarse = select(outdated, r);
	CHECK(coarse.result.status == CutHistory::COMPLETE);
	CHECK(coarse.nodes == std::vector<uint32_t>{ 1, 2 });
	{
		// An edited group that does not fit is skipped. The next one gets the budget, as it does without the edit.
		GaussianSplatHlodRuntimeData large;
		tree(large);
		large.edit_revision = 1;
		large.edit_state = outdated.edit_state;
		large.nodes.write[5].topology.payload_count = large.nodes.write[6].topology.payload_count = 40;
		large.prepare_placement_reserve();
		auto small = request();
		small.outdated_first = true;
		small.splat_budget = 10;
		const Cut skipped = select(large, small);
		CHECK(skipped.nodes == std::vector<uint32_t>{ 2, 3, 4 });
		CHECK(skipped.result.budget_bound);
	}
	{
		// A parked view goes on drawing what it has while the edited group is loaded.
		uint8_t loaded[7] = { 1, 1, 1, 1, 1, 0, 0 };
		auto parked = request();
		parked.stationary_stream = true;
		parked.resident = loaded;
		parked.resident_count = 7;
		const Cut before = select(outdated, parked);
		parked.outdated_first = true;
		const Cut during = select(outdated, parked);
		CHECK(before.nodes == std::vector<uint32_t>{ 2, 3, 4 });
		CHECK(during.nodes == before.nodes);
		CHECK(during.demand == std::vector<uint32_t>{ 5, 6 });
	}
	// Fine enough as it is: an edit alone is no reason to refine.
	auto far_away = request();
	far_away.tau_pixels = 1000;
	CHECK(select(outdated, far_away).nodes == std::vector<uint32_t>{ 0 });

	// Over many caps, tolerances and loaded sets: a snapshot without outdated nodes gives the cut and the demand of today, and
	// where no cap decides the order, an outdated one does too.
	uint32_t compared = 0, reordered = 0;
	for (uint32_t loaded = 0; loaded < 128; ++loaded) {
		for (uint32_t splats : { 2u, 4u, 8u, 10u, 12u, 16u, 100u }) {
			for (double tau : { 0.5, 1.0, 15.0, 17.0, 25.0, 45.0 }) {
				for (bool fade : { false, true }) {
					uint8_t ready[7];
					for (int i = 0; i < 7; ++i) { ready[i] = uint8_t((loaded >> i) & 1u); }
					auto c = request();
					c.splat_budget = splats;
					c.tau_pixels = tau;
					c.crossfade = fade;
					c.resident = ready;
					c.resident_count = 7;
					const Cut today = select(clean, c), leaf = select(leaf_only, c);
					CHECK_MESSAGE(same(today, select(outdated, c)), "not asked for: loaded ", loaded, " splats ", splats, " tau ", tau);
					c.outdated_first = true;
					const Cut old = select(outdated, c);
					CHECK_MESSAGE(same(today, leaf), "loaded ", loaded, " splats ", splats, " tau ", tau);
					CHECK_MESSAGE(old.result.selected_splats <= splats, "loaded ", loaded, " splats ", splats, " tau ", tau);
					CHECK_MESSAGE((old.result.status == today.result.status || splats < 100), "loaded ", loaded, " splats ", splats, " tau ", tau);
					if (splats == 100) { CHECK_MESSAGE(old.nodes == today.nodes, "loaded ", loaded, " tau ", tau); }
					++compared;
					reordered += old.nodes != today.nodes ? 1u : 0u;
				}
			}
		}
	}
	MESSAGE("compared ", compared, " requests, the edit changed ", reordered);
	CHECK(reordered > 0);
	// The other caps hold as well: nodes, records and pages.
	const double all_records = select(clean, request()).result.estimated_records;
	uint32_t bound = 0;
	for (uint32_t node_budget = 1; node_budget <= 7; ++node_budget) {
		for (double share : { 0.3, 0.6, 0.9, 1.3, 10.0 }) {
			for (uint64_t pages : { uint64_t(0), uint64_t(3), uint64_t(6), uint64_t(8), uint64_t(12) }) {
				auto c = request();
				c.node_budget = node_budget;
				c.record_budget = MAX(1.0, all_records * share);
				c.page_splats = pages ? 2 : 0;
				c.page_budget = pages;
				const Cut today = select(clean, c);
				c.outdated_first = true;
				const Cut old = select(outdated, c);
				CHECK_MESSAGE(old.result.status == today.result.status, "nodes ", node_budget, " share ", share, " pages ", pages);
				CHECK_MESSAGE(old.result.selected_count <= node_budget, "nodes ", node_budget, " share ", share, " pages ", pages);
				if (old.result.status == CutHistory::COMPLETE) {
					CHECK_MESSAGE(old.result.estimated_records <= c.record_budget, "nodes ", node_budget, " share ", share, " pages ", pages);
				}
				CHECK_MESSAGE((pages == 0 || old.result.status != CutHistory::COMPLETE || old.result.demanded_closure_pages <= pages), "nodes ", node_budget, " share ", share, " pages ", pages);
				bound += old.nodes != std::vector<uint32_t>{ 3, 4, 5, 6 } ? 1u : 0u;
			}
		}
	}
	CHECK(bound > 0);
}
TEST_CASE("[GaussianSplatting][HLOD] runtime cut retains complete parent on unavailable child and rejects invalid arithmetic") {
	GaussianSplatHlodRuntimeData data;
	tree(data);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	uint8_t resident[7] = {1, 0, 1, 1, 1, 1, 1};
	r.resident = resident; r.resident_count = 7;
	auto cut = history.select(data, r);
	CHECK(cut.selected_count == 1);
	if (cut.selected_count != 1) { return; }
	CHECK(history.selected_node(0) == 0);
	r.resident = nullptr;
	r.tau_pixels = std::numeric_limits<double>::quiet_NaN();
	CHECK(history.select(data, r).status == gs_hlod_runtime::CutHistory::INVALID);
	r.tau_pixels = 1;
	r.record_budget = 2; // 80% is below the root's two complete records.
	CHECK(history.select(data, r).status == gs_hlod_runtime::CutHistory::BOOTSTRAP_INFEASIBLE);
	r.record_budget = 2.5; // Exactly one 80% admission factor.
	r.splat_budget = 2;
	CHECK(history.select(data, r).status == gs_hlod_runtime::CutHistory::COMPLETE);
	uint64_t bytes = 99;
	CHECK_FALSE(gs_hlod_runtime::allocation_bytes(UINT64_MAX, 8, bytes));
	CHECK_FALSE(gs_hlod_runtime::allocation_bytes(8, 8, bytes, 64));
	CHECK(gs_hlod_runtime::allocation_bytes(8, 8, bytes, 80));
	CHECK(bytes == 80);
}

TEST_CASE("[GaussianSplatting][HLOD] cut diagnostics distinguish history holds cap refusals and demanded residency misses") {
	GaussianSplatHlodRuntimeData data;
	tree(data);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	// Historical workspace plus the explicitly admitted parallel transition descriptors, and the S6 cross-fade state:
	// fade factors and drawn weights (float), drawn stamps, marks and the previous drawn set (uint32), and the fade
	// group and member lists, double-buffered (16 B and 8 B entries, at most kMaxFadeGroups / kMaxFadeMembers).
	uint64_t transitions = 0, floats = 0, words = 0, fade_groups = 0, fade_members = 0;
	CHECK(gs_hlod_runtime::allocation_bytes(7, sizeof(gs_hlod_runtime::TransitionGroup), transitions));
	CHECK(gs_hlod_runtime::allocation_bytes(7, sizeof(float), floats));
	CHECK(gs_hlod_runtime::allocation_bytes(7, sizeof(uint32_t), words));
	CHECK(gs_hlod_runtime::allocation_bytes(7, 16, fade_groups));
	CHECK(gs_hlod_runtime::allocation_bytes(7, 8, fade_members));
	const uint64_t fade_state = 2 * floats + 3 * words + 2 * fade_groups + 2 * fade_members;
	CHECK(gs_hlod_runtime::CutHistory::workspace_bytes(7) == 368 + transitions + fade_state);
	CHECK(history.allocated_bytes() == 392 + transitions + fade_state); // Includes the 24-byte diagnostic allocation.
	auto r = request();
	uint8_t resident[7] = {1, 0, 1, 1, 1, 1, 1};
	r.resident = resident; r.resident_count = 7;
	auto missing = history.select(data, r);
	CHECK(missing.residency_missed_count == 1);
	CHECK(history.diagnostic_flags(0) == (gs_hlod_runtime::CutHistory::RESIDENCY_MISSED | gs_hlod_runtime::CutHistory::MISS_DEMANDED));
	CHECK(missing.first_cap_refused_node == -1);
	CHECK(history.demand_count() == 1);
	r.page_splats = 1; r.page_budget = 2; // Root fits; the missing-child closure does not.
	auto undemanded = history.select(data, r);
	CHECK(undemanded.residency_missed_count == 1);
	CHECK(history.diagnostic_flags(0) == gs_hlod_runtime::CutHistory::RESIDENCY_MISSED);
	CHECK(undemanded.first_cap_refused_node == 0);
	CHECK(history.demand_count() == 0);
	r.resident = nullptr; r.page_splats = 0;
	r.splat_budget = 10;
	auto capped = history.select(data, r);
	CHECK(capped.budget_bound);
	CHECK(capped.first_cap_refused_node == 2);
	CHECK(capped.residency_missed_count == 0);
	CHECK(history.diagnostic_flags(0) == 0);
	r.splat_budget = 100;
	history.select(data, r); // Seed both interior refinements above the upper threshold.
	r.focal_pixels = 6.25; // e(interior) == 1.25 tau: retained only because of history.
	auto held = history.select(data, r);
	CHECK(held.hysteresis_held_count == 2);
	CHECK(history.diagnostic_flags(1) == gs_hlod_runtime::CutHistory::HYSTERESIS_HELD);
	CHECK(history.diagnostic_flags(2) == gs_hlod_runtime::CutHistory::HYSTERESIS_HELD);
	CHECK(held.selected_count == 4);
	const uint64_t bytes = history.allocated_bytes();
	r.focal_pixels = 5; // e == tau: history must no longer hold either refinement.
	auto released = history.select(data, r);
	CHECK(released.hysteresis_held_count == 0);
	CHECK(released.selected_count == 2);
	CHECK(history.diagnostic_flags(1) == 0);
	CHECK(history.allocated_bytes() == bytes);
	history.invalidate();
	r.focal_pixels = 6.25;
	CHECK(history.select(data, r).hysteresis_held_count == 0);
	r.tau_pixels = 0; // Invalid invocations must not leak previous diagnostic flags.
	CHECK(history.select(data, r).status == gs_hlod_runtime::CutHistory::INVALID);
	CHECK(history.diagnostic_flags(2) == 0);
}

TEST_CASE("[GaussianSplatting][HLOD] identical final pose and residency admit different history fixed points (#1455)") {
	GaussianSplatHlodRuntimeData data;
	tree(data);
	data.nodes.write[3].topology.payload_count = 3;
	data.nodes.write[4].topology.payload_count = 4;
	data.nodes.write[5].topology.payload_count = 4;
	data.nodes.write[6].topology.payload_count = 5;
	gs_hlod_runtime::CutHistory left, right;
	if (!left.reserve(7) || !right.reserve(7)) { FAIL("cut workspaces unavailable"); return; }
	auto r = request();
	r.splat_budget = 11; // Either child refinement fits; both together (16) do not.
	left.select(data, r); // Stable ties refine node 1; node 2 then hits the cap.
	uint8_t resident[7] = {1, 1, 1, 0, 1, 1, 1};
	r.resident = resident; r.resident_count = 7;
	right.select(data, r); // A miss at node 1 lets resident node 2 refine instead.
	r.resident = nullptr; // Both histories now see the exact same all-resident input.
	r.focal_pixels = 5.5; // Both interiors have tau < e=1.1 < 1.25 tau.
	for (int repeat = 0; repeat < 4; ++repeat) {
		const auto a = left.select(data, r);
		const auto b = right.select(data, r);
		CHECK(a.status == gs_hlod_runtime::CutHistory::COMPLETE);
		CHECK(b.status == gs_hlod_runtime::CutHistory::COMPLETE);
		CHECK(a.selected_count == 3);
		CHECK(b.selected_count == 3);
		CHECK(a.selected_splats == 9);
		CHECK(b.selected_splats == 11);
		CHECK(a.hysteresis_held_count == 1);
		CHECK(b.hysteresis_held_count == 1);
		CHECK(left.diagnostic_flags(1) == gs_hlod_runtime::CutHistory::HYSTERESIS_HELD);
		CHECK(right.diagnostic_flags(2) == gs_hlod_runtime::CutHistory::HYSTERESIS_HELD);
		CHECK(left.demand_count() == 0);
		CHECK(right.demand_count() == 0);
	}
}

TEST_CASE("[GaussianSplatting][HLOD] a stationary stream converges after opposite load orders and a rejected first group") {
	using namespace gs_hlod_runtime;
	GaussianSplatHlodRuntimeData data;
	tree(data);
	CutHistory left, right;
	if (!left.reserve(7)) { FAIL("Expected left.reserve(7)"); return; }
	if (!right.reserve(7)) { FAIL("Expected right.reserve(7)"); return; }
	auto r = request();
	uint8_t resident[7] = { 1, 1, 1, 0, 1, 1, 1 };
	r.page_splats = 4;
	r.page_budget = 20;
	r.splat_budget = 10;
	r.resident = resident;
	r.resident_count = 7;

	// Each first group fits alone. Only the right history starts with group 1 missing.
	resident[3] = 1;
	if (left.select(data, r).selected_count != 3) { FAIL("Expected left.select(data, r).selected_count == 3"); return; }
	resident[3] = 0;
	if (right.select(data, r).selected_count != 3) { FAIL("Expected right.select(data, r).selected_count == 3"); return; }
	CHECK(left.selected_node(0) == 2);
	CHECK(right.selected_node(0) == 1);
	resident[3] = 1;
	for (int step = 0; step < 3; ++step) {
		r.stationary_stream = true;
		if (left.select(data, r).selected_count != 3) { FAIL("Expected left.select(data, r).selected_count == 3"); return; }
		if (right.select(data, r).selected_count != 3) { FAIL("Expected right.select(data, r).selected_count == 3"); return; }
		for (uint32_t j = 0; j < 3; ++j) {
			CHECK(left.selected_node(j) == j + 2);
			CHECK(right.selected_node(j) == left.selected_node(j));
		}
		CHECK(left.demand_count() == 0);
		CHECK(right.demand_count() == 0);
	}

	// At rest the non-blended threshold band also has a single outcome.
	r.focal_pixels = 5.5;
	if (left.select(data, r).selected_count != 2) { FAIL("Expected left.select(data, r).selected_count == 2"); return; }
	if (right.select(data, r).selected_count != 2) { FAIL("Expected right.select(data, r).selected_count == 2"); return; }
	CHECK(left.selected_node(0) == 1);
	CHECK(right.selected_node(1) == 2);

	// Price the first group above the cap. A miss there cannot promote its
	// cheaper sibling, even if that whole sibling group is ready.
	r.focal_pixels = 100;
	r.splat_budget = 100;
	r.record_budget = 20;
	data.nodes.write[3].footprint = 50;
	auto hot = left.select(data, r);
	resident[3] = 0;
	auto cold = right.select(data, r);
	if (hot.selected_count != 2) { FAIL("Expected hot.selected_count == 2"); return; }
	CHECK(cold.selected_count == hot.selected_count);
	CHECK(hot.first_cap_refused_node == 1);
	CHECK(cold.first_cap_refused_node == hot.first_cap_refused_node);
	CHECK(cold.record_demand == hot.record_demand);
	CHECK(cold.record_demand > r.record_budget * kRecordAdmissionFactor);
	CHECK(right.demand_count() == 0);
}

TEST_CASE("[GaussianSplatting][HLOD] a stationary prefix never publishes a temporary record excess") {
	using namespace gs_hlod_runtime;
	GaussianSplatHlodRuntimeData data;
	tree(data);
	// The root costs 2. Its two children together cost >23, their four
	// leaves 16. The first replacement alone still exceeds 16.
	data.nodes.write[1].footprint = 25.0;
	data.nodes.write[2].footprint = 25.0;
	CutHistory history;
	if (!history.reserve(7)) { FAIL("Expected history.reserve(7)"); return; }
	auto r = request();
	uint8_t resident[7] = { 1, 1, 1, 0, 1, 1, 1 };
	r.stationary_stream = true;
	r.page_splats = 4;
	r.page_budget = 20;
	r.record_budget = 20;
	r.resident = resident;
	r.resident_count = 7;
	auto waiting = history.select(data, r);
	if (waiting.status != CutHistory::COMPLETE) { FAIL("Expected waiting.status == CutHistory::COMPLETE"); return; }
	if (waiting.selected_count != 1) { FAIL("Expected waiting.selected_count == 1"); return; }
	CHECK(history.selected_node(0) == 0);
	CHECK(waiting.estimated_records <= r.record_budget * kRecordAdmissionFactor);
	CHECK(waiting.demanded_closure_pages == 7);
	if (history.demand_count() != 3) { FAIL("Expected history.demand_count() == 3"); return; }
	CHECK(history.demand_transition(0).parent == 0);
	CHECK(history.demand_node(1) == 3);
	CHECK(history.demand_transition(2).parent == 2);
	resident[3] = 1;
	auto fine = history.select(data, r);
	if (fine.status != CutHistory::COMPLETE) { FAIL("Expected fine.status == CutHistory::COMPLETE"); return; }
	if (fine.selected_count != 4) { FAIL("Expected fine.selected_count == 4"); return; }
	CHECK(fine.estimated_records == 16);
	CHECK(history.demand_count() == 0);
	for (uint32_t j = 0; j < 4; ++j) { CHECK(history.selected_node(j) == j + 3); }
	// Monotonicity across both the cheap final step and the expensive
	// intermediate one. Below 16 the root is the only affordable prefix.
	for (int cap = 12; cap <= 35; ++cap) {
		r.record_budget = cap;
		auto cut = history.select(data, r);
		if (cut.selected_count != (cap < 20 ? 1u : 4u)) { FAIL("Expected cut.selected_count == (cap < 20 ? 1u : 4u)"); return; }
		CHECK(cut.estimated_records <= cap * kRecordAdmissionFactor);
		CHECK(history.selected_node(0) == (cap < 20 ? 0u : 3u));
	}
	r.record_budget = 20;
	// Without room to reach the last step, the excess has no successor.
	auto check_refusal = [&]() {
		auto limited = history.select(data, r);
		CHECK(limited.selected_count == 1);
		CHECK(limited.first_cap_refused_node == 0);
		CHECK(history.demand_count() == 0);
	};
	r.node_budget = 3;
	check_refusal();
	r.node_budget = 7;
	r.splat_budget = 15;
	check_refusal();
	r.splat_budget = 16;
	r.page_budget = 6;
	check_refusal();
}

TEST_CASE("[GaussianSplatting][HLOD] cut telemetry hashes sorted IDs and replaces diagnostics between frames") {
	GaussianSplatHlodRuntimeData data;
	tree(data);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	r.splat_budget = 10;
	const auto cut = history.select(data, r);
	gs_hlod_runtime::DrawRecord records[3];
	records[0].node = 4; records[1].node = 2; records[2].node = 3;
	HlodCutTelemetry telemetry;
	telemetry.capture(history, cut, 7, records, 3);
	CHECK(telemetry.valid);
	CHECK(telemetry.budget_bound);
	CHECK(telemetry.first_cap_refused_node == 2);
	if (telemetry.drawn_ids.size() != 3) { FAIL("expected three drawn IDs"); return; }
	CHECK(telemetry.drawn_ids[0] == 2);
	CHECK(telemetry.drawn_ids[1] == 3);
	CHECK(telemetry.drawn_ids[2] == 4);
	const String digest = telemetry.drawn_digest;
	std::swap(records[0], records[1]);
	telemetry.capture(history, cut, 7, records, 3);
	CHECK(telemetry.drawn_digest == digest);
	// A blending record (fade != 1) changes the digest; the same IDs at fade 1 give the ID-only digest back.
	records[2].fade = 0.5f;
	telemetry.capture(history, cut, 7, records, 3);
	CHECK(telemetry.drawn_digest != digest);
	const String half = telemetry.drawn_digest;
	records[2].fade = 0.75f;
	telemetry.capture(history, cut, 7, records, 3);
	CHECK(telemetry.drawn_digest != half);
	CHECK(telemetry.drawn_digest != digest);
	records[2].fade = 1.0f;
	telemetry.capture(history, cut, 7, records, 3);
	CHECK(telemetry.drawn_digest == digest);
	records[0].node = 1;
	telemetry.capture(history, cut, 7, records, 3);
	CHECK(telemetry.drawn_digest != digest);
	uint8_t resident[7] = {1, 0, 1, 1, 1, 1, 1};
	r.resident = resident; r.resident_count = 7;
	const auto missing = history.select(data, r);
	telemetry.capture(history, missing, 7, nullptr, 0);
	CHECK(telemetry.drawn_ids.is_empty());
	CHECK(telemetry.drawn_digest == "cbf29ce484222325"); // FNV-1a empty input, never an absence sentinel.
	CHECK(telemetry.first_cap_refused_node == -1);
	if (telemetry.residency_missed.size() != 1 || telemetry.residency_missed_demanded.size() != 1) {
		FAIL("expected one demanded parent"); return;
	}
	CHECK(telemetry.residency_missed[0] == 0);
	CHECK(bool(telemetry.residency_missed_demanded[0]));
	Dictionary saved;
	telemetry.append_stats(saved, true);
	r.page_splats = 1; r.page_budget = 2;
	const auto undemanded = history.select(data, r);
	telemetry.capture(history, undemanded, 7, records, 3);
	Dictionary next;
	telemetry.append_stats(next, true);
	const Array saved_demanded = saved["hlod_cut_residency_missed_demanded"];
	const Array next_demanded = next["hlod_cut_residency_missed_demanded"];
	if (saved_demanded.size() != 1 || next_demanded.size() != 1) { FAIL("missing snapshot demand status"); return; }
	CHECK(bool(saved_demanded[0]));
	CHECK_FALSE(bool(next_demanded[0]));
	const PackedInt32Array saved_ids = saved["hlod_drawn_node_ids"];
	CHECK(saved_ids.is_empty());
	telemetry.valid = false;
	telemetry.append_stats(next, true);
	CHECK(next["hlod_drawn_node_ids"].get_type() == Variant::NIL);
	CHECK(next["hlod_cut_residency_missed"].get_type() == Variant::NIL);
}
// Binary tree of 7 nodes: a huge root payload that never fits, interiors 40 and leaves 4 splats.
static void heavy_root_tree(GaussianSplatHlodRuntimeData &r_data) {
	tree(r_data);
	for (int i = 0; i < 7; ++i) {
		auto &n = r_data.nodes.write[i];
		n.topology.payload_count = i == 0 ? 100 : (i < 3 ? 40 : 4);
		n.topology.radius = i == 0 ? 50.0f : 5.0f; // Camera at (0,0,0) is inside the root bounds.
	}
	r_data.prepare_placement_reserve();
}
static bool covers_without_overlap(const gs_hlod_runtime::CutHistory &p_history, uint32_t p_count, uint32_t p_nodes) {
	// Complete binary heap layout: every leaf must have exactly one selected ancestor-or-self.
	for (uint32_t leaf = p_nodes / 2; leaf < p_nodes; ++leaf) {
		uint32_t hits = 0;
		for (uint32_t i = 0; i < p_count; ++i) {
			for (uint32_t a = leaf;; a = (a - 1) / 2) {
				if (a == p_history.selected_node(i)) { ++hits; break; }
				if (a == 0) { break; }
			}
		}
		if (hits != 1) { return false; }
	}
	return true;
}
TEST_CASE("[GaussianSplatting][HLOD] runtime cut bootstraps a complete child frontier inside a root that exceeds a cap") {
	GaussianSplatHlodRuntimeData data;
	heavy_root_tree(data);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	r.camera = Vector3(0, 0, 0);
	r.tau_pixels = 1e9; // No refinement: isolate the bootstrap frontier.
	r.splat_budget = 90; // Root (100) is over the splat cap; the two interiors (80) fit.
	const uint64_t bytes = history.allocated_bytes();
	for (int repeat = 0; repeat < 3; ++repeat) {
		auto cut = history.select(data, r);
		CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
		CHECK(cut.selected_count == 2);
		CHECK(cut.selected_splats == 80);
		CHECK(cut.bootstrapped);
		if (cut.selected_count != 2) { return; }
		CHECK(history.selected_node(0) == 1);
		CHECK(history.selected_node(1) == 2);
		CHECK(covers_without_overlap(history, cut.selected_count, 7));
		CHECK(cut.visited_nodes <= 1 + 7 * gs_hlod::kMaxChildren);
	}
	CHECK(history.allocated_bytes() == bytes);
	// Record cap alone (root cost 100 > 80 percent of 100): same frontier.
	r.splat_budget = 1000;
	r.record_budget = 100;
	auto by_records = history.select(data, r);
	CHECK(by_records.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(by_records.selected_count == 2);
	// Once the frontier fits, the first-refusal refinement walk continues from it.
	r.record_budget = 100000;
	r.tau_pixels = 1;
	r.splat_budget = 90;
	history.invalidate();
	auto refined = history.select(data, r);
	CHECK(refined.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(refined.selected_count == 4);
	CHECK(refined.selected_splats == 16);
	CHECK(covers_without_overlap(history, refined.selected_count, 7));
}
TEST_CASE("[GaussianSplatting][HLOD] runtime cut bootstrap reports distinct explicit failures and never a partial cut") {
	GaussianSplatHlodRuntimeData data;
	heavy_root_tree(data);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	r.camera = Vector3(0, 0, 0);
	r.tau_pixels = 1e9;
	r.splat_budget = 90;
	// Missing residency: a visible child needed by the only expansion is not resident.
	uint8_t resident[7] = {1, 1, 0, 1, 1, 1, 1};
	r.resident = resident; r.resident_count = 7;
	auto missing = history.select(data, r);
	CHECK(missing.status == gs_hlod_runtime::CutHistory::BOOTSTRAP_MISSING_RESIDENCY);
	CHECK(missing.selected_count == 0);
	CHECK(missing.selected_splats == 0);
	r.resident = nullptr;
	r.resident_count = 0;
	// Genuinely infeasible: even the leaf frontier (16 splats) exceeds the cap.
	r.splat_budget = 10;
	auto infeasible = history.select(data, r);
	CHECK(infeasible.status == gs_hlod_runtime::CutHistory::BOOTSTRAP_INFEASIBLE);
	CHECK(infeasible.selected_count == 0);
	// The node cap refuses the only frontier that fits the splat cap.
	r.splat_budget = 90;
	r.node_budget = 1;
	CHECK(history.select(data, r).status == gs_hlod_runtime::CutHistory::BOOTSTRAP_INFEASIBLE);
	// Arithmetic invalidity: a child cost is not finite.
	r.node_budget = 7;
	data.nodes.write[1].footprint = std::numeric_limits<float>::infinity();
	auto arithmetic = history.select(data, r);
	CHECK(arithmetic.status == gs_hlod_runtime::CutHistory::BOOTSTRAP_ARITHMETIC);
	CHECK(arithmetic.selected_count == 0);
	data.nodes.write[1].footprint = 0.0f;
	CHECK(history.select(data, r).status == gs_hlod_runtime::CutHistory::COMPLETE);
}
TEST_CASE("[GaussianSplatting][HLOD] runtime cut bootstrap search work is bounded and exhaustion is distinct from infeasibility") {
	const uint32_t node_budget = 2;
	const uint32_t depth = 1 + node_budget * gs_hlod::kMaxChildren + 8; // One child per expansion: one visit each.
	GaussianSplatHlodRuntimeData data;
	data.nodes.resize(depth);
	for (uint32_t i = 0; i < depth; ++i) {
		auto &n = data.nodes.write[i];
		n.bounds_center = Vector3(0, 0, -10);
		n.topology.payload_count = i + 1 == depth ? 1 : 100;
		if (i + 1 < depth) { n.topology.first_child = i + 1; n.topology.child_count = 1; }
	}
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(depth)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	r.tau_pixels = 1e9;
	r.splat_budget = 50;
	r.node_budget = node_budget;
	auto exhausted = history.select(data, r);
	CHECK(exhausted.status == gs_hlod_runtime::CutHistory::BOOTSTRAP_EXHAUSTED);
	CHECK(exhausted.selected_count == 0);
	CHECK(exhausted.visited_nodes <= 2 + node_budget * gs_hlod::kMaxChildren);
	r.node_budget = depth; // A larger configured bound reaches the fitting leaf.
	auto found = history.select(data, r);
	CHECK(found.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(found.selected_count == 1);
	if (found.selected_count == 1) { CHECK(history.selected_node(0) == depth - 1); }
}
TEST_CASE("[GaussianSplatting][HLOD] runtime cut budget sweep stays monotone across bootstrap transitions") {
	GaussianSplatHlodRuntimeData data;
	heavy_root_tree(data);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	r.camera = Vector3(0, 0, 0);
	// tau 1: the LOD wants full refinement, so more budget never coarsens any leaf's covering node.
	// tau 1e9: the LOD wants the root; the forced bootstrap frontier only gets coarser (stops earlier) with budget.
	for (const double tau : { 1.0, 1e9 }) {
		r.tau_pixels = tau;
		const bool wants_refinement = tau < 1000.0;
		uint32_t previous_depth[4] = { 0, 0, 0, 0 };
		bool have_previous = false;
		uint32_t distinct_depth_vectors = 0;
		for (uint64_t budget = 1; budget <= 200; ++budget) {
			history.invalidate(); // Compare cold selections per budget.
			r.splat_budget = budget;
			auto cut = history.select(data, r);
			if (cut.status != gs_hlod_runtime::CutHistory::COMPLETE) {
				CHECK(cut.selected_count == 0);
				CHECK_FALSE(have_previous); // Once feasible, raising a budget never loses the cut.
				continue;
			}
			CHECK(covers_without_overlap(history, cut.selected_count, 7));
			uint32_t depth_of_leaf[4] = { 0, 0, 0, 0 };
			for (uint32_t i = 0; i < cut.selected_count; ++i) {
				const uint32_t node = history.selected_node(i);
				const uint32_t d = node == 0 ? 0 : (node < 3 ? 1 : 2);
				for (uint32_t leaf = 0; leaf < 4; ++leaf) {
					uint32_t a = leaf + 3;
					while (a > node) { a = (a - 1) / 2; }
					if (a == node) { depth_of_leaf[leaf] = d; }
				}
			}
			if (have_previous) {
				for (uint32_t leaf = 0; leaf < 4; ++leaf) {
					CHECK(wants_refinement ? depth_of_leaf[leaf] >= previous_depth[leaf] : depth_of_leaf[leaf] <= previous_depth[leaf]);
				}
				distinct_depth_vectors += memcmp(previous_depth, depth_of_leaf, sizeof(depth_of_leaf)) != 0 ? 1u : 0u;
			}
			memcpy(previous_depth, depth_of_leaf, sizeof(depth_of_leaf));
			have_previous = true;
		}
		CHECK(have_previous);
		CHECK(distinct_depth_vectors == (wants_refinement ? 0u : 3u)); // Bootstrap transitions leaves -> {2,3,4} -> {1,2} -> root.
	}
}
TEST_CASE("[GaussianSplatting][HLOD] runtime cut keeps refinement hysteresis for a bootstrap-expanded parent") {
	GaussianSplatHlodRuntimeData data;
	heavy_root_tree(data);
	for (int i = 0; i < 7; ++i) { data.nodes.write[i].topology.radius = 1.0f; }
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	r.camera = Vector3(0, 0, 0);
	r.tau_pixels = 40; // Root error 44.4 lies in the (tau, 1.25 tau] hysteresis band; interiors (22.2) stay put.
	r.splat_budget = 90; // Root payload 100 is over the cap: bootstrap expands it.
	auto first = history.select(data, r);
	CHECK(first.bootstrapped);
	CHECK(first.selected_count == 2);
	r.splat_budget = 1000; // Root now fits; only the previous-frame stamp keeps it refined.
	auto second = history.select(data, r);
	CHECK(second.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK_FALSE(second.bootstrapped);
	CHECK(second.selected_count == 2);
	history.invalidate();
	CHECK(history.select(data, r).selected_count == 1); // Cold start in the band: no hysteresis, root stays.
}
// The record estimate (estimate_overlap_records): tile coverage n + 1.25 sqrt(n q) + q with q = footprint x f^2 x w x <1 / d^2> / tile
// area (w: the view angle factor, 1 in this fixture, which has no frustum), the mean taken over the node's bounding ball. A camera inside the ball must get a finite estimate: an unbounded one admits no
// frontier, so a world with no canonical route (V4 paged, streamed) draws nothing for good (#1734 is the milder form: estimates 10
// to 17 times the measured records stopped the cut at 7 nodes). Expected values are hard-coded from a numeric integration of
// 1 / d^2 over the ball, independent of the closed form, so a changed formula or factor is caught.
// Fixture: footprint 1 m2, focal 100 px, tile area 256 -> q = 39.0625 x <1 / d^2>; payload 2 (interior) or 4 (leaf).
static void sphere_tree(GaussianSplatHlodRuntimeData &r_data, float p_root, float p_interior, float p_leaf) {
	tree(r_data);
	for (int i = 0; i < 7; ++i) {
		auto &n = r_data.nodes.write[i];
		n.topology.radius = i == 0 ? p_root : (i < 3 ? p_interior : p_leaf);
		n.footprint = 1.0;
	}
}
static gs_hlod_runtime::CutRequest sphere_request() {
	auto r = request();
	r.tile_area = 256.0;
	return r;
}
TEST_CASE("[GaussianSplatting][HLOD] runtime cut admits a frontier when the camera is inside every node sphere") {
	GaussianSplatHlodRuntimeData data;
	sphere_tree(data, 5.0f, 5.0f, 5.0f);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = sphere_request();
	r.camera = Vector3(0, 0, -10); // The node centre.
	r.record_budget = 100000; // 80 percent = 80000 records.
	auto cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(cut.selected_count == 4); // The leaves: the quality rule refines everything at distance 0.
	CHECK(cut.estimated_records == doctest::Approx(56.400635)); // <1 / d^2> = 3 / 25: each leaf is 14.100159.
	// A genuinely over-budget view stays refused: 80 percent of 13 = 10.4 is below every node (10.514828, 10.514828, 14.100159).
	r.record_budget = 13;
	CHECK(history.select(data, r).status == gs_hlod_runtime::CutHistory::BOOTSTRAP_INFEASIBLE);
}
TEST_CASE("[GaussianSplatting][HLOD] runtime cut record estimate is finite, monotone towards a node, and exact outside, on the surface and inside") {
	GaussianSplatHlodRuntimeData data;
	sphere_tree(data, 5.0f, 5.0f, 5.0f);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = sphere_request();
	r.tau_pixels = 1e30; // No refinement: the estimate is the root node's own cost (payload 2).
	r.record_budget = 1e30;
	r.splat_budget = 1000000;
	auto root_estimate = [&](float p_distance) {
		r.camera = Vector3(0, 0, -10.0f + p_distance); // p_distance from the node centre; the radius is 5.
		auto cut = history.select(data, r);
		CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
		return cut.estimated_records;
	};
	double previous = 0.0;
	for (int i = 0; i <= 80; ++i) { // From 40 m away to the centre.
		const double e = root_estimate(40.0f - 0.5f * i);
		CHECK(std::isfinite(e));
		CHECK(e > previous); // Strictly: there is no floor any more, inside the ball included.
		previous = e;
	}
	CHECK(root_estimate(30.0f) == doctest::Approx(2.412966)); // Far outside.
	CHECK(root_estimate(6.5f) == doctest::Approx(4.911229));
	CHECK(root_estimate(6.25f) == doctest::Approx(5.109454));
	CHECK(root_estimate(6.0f) == doctest::Approx(5.339333));
	CHECK(root_estimate(5.5f) == doctest::Approx(5.942033)); // Just outside.
	CHECK(root_estimate(5.0f) == doctest::Approx(7.050079)); // On the surface.
	CHECK(root_estimate(4.0f) == doctest::Approx(8.810786)); // Strictly inside.
	CHECK(root_estimate(0.0f) == doctest::Approx(10.514828)); // Centre.
}
TEST_CASE("[GaussianSplatting][HLOD] runtime cut record estimate follows each node's own radius when children are smaller than their parent") {
	GaussianSplatHlodRuntimeData data;
	sphere_tree(data, 8.0f, 4.0f, 2.0f);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = sphere_request();
	r.camera = Vector3(0, 0, -10);
	r.record_budget = 1000; // 80 percent = 800.
	auto cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(cut.selected_count == 4);
	// Leaf 46.828522 (<1 / d^2> = 3 / 4); four leaves 187.314088. (Interior 14.108378, root 6.223135.)
	CHECK(cut.estimated_records == doctest::Approx(187.314088));
	r.record_budget = 35; // 80 percent = 28: only the root (6.223135) fits; the interiors (28.216757 together) are refused.
	auto root_only = history.select(data, r);
	CHECK(root_only.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(root_only.selected_count == 1);
	CHECK(root_only.estimated_records == doctest::Approx(6.223135));
	r.record_budget = 36; // 80 percent = 28.8: the two interiors (28.216757) fit; the leaves (187.314088) do not.
	auto coarse = history.select(data, r);
	CHECK(coarse.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(coarse.selected_count == 2);
	CHECK(coarse.estimated_records == doctest::Approx(28.216757));
}
// The mean of 1 / d^2 over a ball, integrated without the closed form: in spherical coordinates around the camera the
// 1 / d^2 cancels the volume element, so the mean is 3 / (2 r^3) x the integral over theta of sin(theta) x the length of the
// ray inside the ball. It has no singularity, inside or outside.
static double integrated_mean_inverse_square(double p_distance, double p_radius) {
	constexpr int STEPS = 200000;
	const double h = 3.14159265358979323846 / STEPS;
	double sum = 0.0;
	for (int i = 0; i < STEPS; ++i) {
		const double theta = (i + 0.5) * h;
		const double side = p_distance * std::sin(theta), along = p_distance * std::cos(theta);
		const double half_squared = p_radius * p_radius - side * side;
		if (half_squared <= 0.0) { continue; }
		const double half = std::sqrt(half_squared);
		sum += std::sin(theta) * (MAX(0.0, along + half) - MAX(0.0, along - half));
	}
	return 1.5 / (p_radius * p_radius * p_radius) * sum * h;
}
TEST_CASE("[GaussianSplatting][HLOD] the mean inverse square distance of a ball agrees with a numeric integration inside, on and outside it (#1734)") {
	using gs_hlod_runtime::mean_inverse_square_distance;
	for (const double radius : { 0.25, 1.0, 6.8 }) {
		for (const double x : { 0.0, 1.0e-6, 0.1, 0.5, 0.9, 0.999, 1.0, 1.001, 1.1, 1.25, 2.0, 5.0, 31.0, 33.0, 60.0 }) {
			INFO("radius ", radius, " distance / radius ", x);
			CHECK(mean_inverse_square_distance(x * radius, radius) == doctest::Approx(integrated_mean_inverse_square(x * radius, radius)).epsilon(1.0e-4));
		}
	}
	CHECK(mean_inverse_square_distance(0.0, 2.0) == doctest::Approx(0.75).epsilon(1.0e-12)); // 3 / r^2.
	CHECK(mean_inverse_square_distance(2.0, 2.0) == doctest::Approx(0.375).epsilon(1.0e-12)); // 1.5 / r^2.
	CHECK(mean_inverse_square_distance(1.0e5, 2.0) == doctest::Approx(1.0e-10).epsilon(1.0e-9)); // A point far away.
}
TEST_CASE("[GaussianSplatting][HLOD] the record estimate is finite, continuous and falls with the distance for every radius, 0 included (#1734)") {
	using gs_hlod_runtime::mean_inverse_square_distance;
	for (const double radius : { 1.0e-3, 1.0, 50.0, 5000.0 }) {
		double previous = std::numeric_limits<double>::infinity();
		for (int i = 0; i <= 4000; ++i) { // 0 to 40 radii: across the surface (i = 100) and the series switch (i = 3200).
			const double m = mean_inverse_square_distance(0.01 * i * radius, radius);
			if (!std::isfinite(m) || !(m > 0.0) || !(m < previous)) {
				FAIL("not finite, positive and falling at radius ", radius, " step ", i, ": ", m, " after ", previous);
				return;
			}
			previous = m;
		}
		// Neighbouring distances at the centre, the surface and both formula switches give neighbouring values.
		for (const double x : { 1.0e-8, 1.0, 32.0 }) {
			const double at = mean_inverse_square_distance(x * radius, radius);
			for (const double step : { -1.0e-12, 1.0e-12 }) {
				INFO("radius ", radius, " x ", x, " step ", step);
				CHECK(mean_inverse_square_distance(x * (1.0 + step) * radius, radius) == doctest::Approx(at).epsilon(1.0e-9));
			}
		}
		CHECK(mean_inverse_square_distance(0.0, radius) == doctest::Approx(mean_inverse_square_distance(1.0e-9 * radius, radius)).epsilon(1.0e-9));
	}
	// Radius 0: a point. 1 / D^2 away from it, finite with the camera on it.
	CHECK(mean_inverse_square_distance(4.0, 0.0) == doctest::Approx(0.0625).epsilon(1.0e-12));
	CHECK(std::isfinite(mean_inverse_square_distance(0.0, 0.0)));
	CHECK(mean_inverse_square_distance(0.0, 0.0) > mean_inverse_square_distance(1.0e-6, 0.0));
	CHECK(std::isfinite(gs_hlod_runtime::estimate_overlap_records(1.0, 1.0, 0.0, 0.0, 1000.0, 256.0, 3.0)));
}
TEST_CASE("[GaussianSplatting][HLOD] the record estimate is the tile coverage n + 1.25 sqrt(n q) + q, never below one record per splat (#1734)") {
	using namespace gs_hlod_runtime;
	CHECK(tile_coverage_records(100.0, 400.0) == doctest::Approx(750.0)); // 100 + 250 + 400: edge factor 1.25.
	CHECK(tile_coverage_records(100.0, 0.0) == 100.0); // Splats without extent: one record each.
	// Far away: q = 2 x 1000^2 / (256 x 100^2) = 0.78125 for 50 splats, plus the edge term 1.25 sqrt(39.0625) = 7.8125.
	CHECK(estimate_overlap_records(50.0, 2.0, 100.0, 0.0, 1000.0, 256.0, 1.0) == doctest::Approx(58.59375));
	// The view angle factor scales the area: 4 x 0.78125, edge 1.25 sqrt(4 x 39.0625) = 15.625.
	CHECK(estimate_overlap_records(50.0, 2.0, 100.0, 0.0, 1000.0, 256.0, 4.0) == doctest::Approx(68.75));
	// Orthographic: 10 px per metre, q = 64 x 100 / 256 = 25 for 100 splats, edge 62.5; no distance in it.
	CHECK(estimate_overlap_records_orthographic(100.0, 64.0, 10.0, 256.0) == doctest::Approx(187.5));
	// A displacement margin enlarges the ball and must never lower the estimate; in the centre it leaves it unchanged.
	for (const double rest : { 0.0, 0.1, 3.0 }) {
		for (const double margin : { 0.0, 0.01, 2.0 }) {
			const double scale = inflated_radius_footprint_scale(rest, rest + margin);
			for (int i = 0; i <= 400; ++i) {
				const double d = 0.05 * i;
				const double before = estimate_overlap_records(10.0, 1.0, d, rest, 100.0, 256.0, 2.0);
				const double after = estimate_overlap_records(10.0, scale, d, rest + margin, 100.0, 256.0, 2.0);
				if (!(after >= before * (1.0 - 1.0e-9))) { FAIL("margin ", margin, " on radius ", rest, " lowers the estimate at ", d); return; }
			}
			CHECK(estimate_overlap_records(10.0, scale, 0.0, rest + margin, 100.0, 256.0, 2.0) ==
					doctest::Approx(estimate_overlap_records(10.0, 1.0, 0.0, rest, 100.0, 256.0, 2.0)).epsilon(1.0e-9));
		}
	}
}
// w by its definition, without the closed form: the mean of 1 / cos^3 t over the solid angle is the image area on the plane at
// distance 1 over the integral of cos^3 t over that image. Left, right, bottom, top are signed coordinates on it.
static double integrated_view_angle_factor(double p_left, double p_right, double p_bottom, double p_top) {
	constexpr int STEPS = 400;
	double sum = 0.0;
	for (int i = 0; i < STEPS; ++i) {
		const double x = p_left + (i + 0.5) / STEPS * (p_right - p_left);
		for (int j = 0; j < STEPS; ++j) {
			const double y = p_bottom + (j + 0.5) / STEPS * (p_top - p_bottom);
			sum += std::pow(1.0 + x * x + y * y, -1.5);
		}
	}
	return double(STEPS) * STEPS / sum;
}
static double angle_factor_of(const Projection &p_projection, const Transform3D &p_camera = Transform3D()) {
	const Vector<Plane> planes = p_projection.get_projection_planes(p_camera);
	if (planes.size() != 6) { return -1.0; }
	return gs_hlod_runtime::view_angle_factor(planes.ptr());
}
TEST_CASE("[GaussianSplatting][HLOD] the view angle factor is the mean of 1 / cos^3 over the view, for centred, portrait and off-centre frusta (#1734)") {
	Projection p;
	for (const real_t fov : { 40.0f, 60.0f, 75.0f, 90.0f, 110.0f, 140.0f }) {
		for (const real_t aspect : { 9.0f / 16.0f, 1.0f, 16.0f / 9.0f, 21.0f / 9.0f }) {
			INFO("fov ", fov, " aspect ", aspect);
			p.set_perspective(fov, aspect, 0.05f, 400.0f);
			const double t = std::tan(double(fov) * 0.5 * 3.14159265358979323846 / 180.0);
			const double w = angle_factor_of(p);
			CHECK(w == doctest::Approx(integrated_view_angle_factor(-t * aspect, t * aspect, -t, t)).epsilon(1.0e-3));
			// The camera's place and direction do not matter.
			const Transform3D camera(Basis::from_euler(Vector3(0.7f, -2.1f, 0.3f)), Vector3(40, -7, 3));
			CHECK(angle_factor_of(p, camera) == doctest::Approx(w).epsilon(1.0e-4));
		}
	}
	// Hard values: 16:9 at 60, 75 and 100 degrees.
	p.set_perspective(60.0f, 16.0f / 9.0f, 0.05f, 400.0f);
	CHECK(angle_factor_of(p) == doctest::Approx(1.617941).epsilon(1.0e-4));
	p.set_perspective(75.0f, 16.0f / 9.0f, 0.05f, 400.0f);
	CHECK(angle_factor_of(p) == doctest::Approx(2.039615).epsilon(1.0e-4));
	p.set_perspective(100.0f, 16.0f / 9.0f, 0.05f, 400.0f);
	CHECK(angle_factor_of(p) == doctest::Approx(3.299262).epsilon(1.0e-4));
	// Off centre (a headset's eye, a tiled image): wide on one side, and wholly on one side of the axis.
	struct Rect { double l, r, b, t; };
	for (const Rect &c : { Rect{ -1.4, 0.6, -0.9, 1.1 }, Rect{ 0.2, 1.5, -0.5, 0.7 }, Rect{ 0.5, 2.0, 0.4, 1.2 } }) {
		INFO("left ", c.l);
		p.set_frustum(c.l * 0.05, c.r * 0.05, c.b * 0.05, c.t * 0.05, 0.05, 400.0);
		CHECK(angle_factor_of(p) == doctest::Approx(integrated_view_angle_factor(c.l, c.r, c.b, c.t)).epsilon(1.0e-3));
	}
}
TEST_CASE("[GaussianSplatting][HLOD] the view angle factor is finite and continuous over field of view and aspect, down to a parallel view (#1734)") {
	Projection p;
	auto sweep = [&](double p_from, double p_to, int p_steps, const char *p_what, auto p_set) {
		double previous = 0.0;
		for (int i = 0; i <= p_steps; ++i) {
			p_set(p_from + (p_to - p_from) * i / p_steps);
			const double w = angle_factor_of(p);
			// Rising, and no step larger than 2 percent.
			if (!std::isfinite(w) || w < 1.0 || (i > 0 && (w < previous * (1.0 - 1.0e-5) || w > previous * 1.02))) {
				FAIL(p_what, " step ", i, ": ", w, " after ", previous);
				return;
			}
			previous = w;
		}
	};
	for (const real_t aspect : { 9.0f / 16.0f, 16.0f / 9.0f, 21.0f / 9.0f }) {
		sweep(0.5, 130.0, 2590, "fov", [&](double v) { p.set_perspective(real_t(v), aspect, 0.05f, 400.0f); });
	}
	for (const real_t fov : { 40.0f, 75.0f, 110.0f }) {
		sweep(0.2, 4.0, 1900, "aspect", [&](double v) { p.set_perspective(fov, real_t(v), 0.05f, 400.0f); });
	}
	p.set_perspective(0.5f, 1.0f, 0.05f, 400.0f);
	CHECK(angle_factor_of(p) == doctest::Approx(1.0).epsilon(1.0e-3));
	p.set_orthogonal(10.0f, 1.5f, 0.05f, 400.0f);
	CHECK(angle_factor_of(p) == 1.0);
	const Plane unset[6];
	CHECK(gs_hlod_runtime::view_angle_factor(unset) == 1.0);
	// A perspective view moved away with its focal length becomes the orthographic one: the two estimates meet.
	p.set_perspective(0.5f, 1.0f, 0.05f, 400.0f);
	CHECK(gs_hlod_runtime::estimate_overlap_records(100.0, 64.0, 1.0e5, 2.0, 1.0e6, 256.0, angle_factor_of(p)) ==
			doctest::Approx(gs_hlod_runtime::estimate_overlap_records_orthographic(100.0, 64.0, 10.0, 256.0)).epsilon(1.0e-3));
}
TEST_CASE("[GaussianSplatting][HLOD] the cut prices a wide view with its angle, with culling on or off; an orthographic one without (#1734)") {
	GaussianSplatHlodRuntimeData data;
	sphere_tree(data, 5.0f, 5.0f, 5.0f);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = sphere_request();
	r.camera = Vector3(0, 0, -10); // The node centre: q = 39.0625 x 3 / 25 = 4.6875 per node.
	r.tau_pixels = 1e30; // The root: payload 2.
	r.record_budget = 1e30;
	Projection p;
	p.set_perspective(100.0f, 16.0f / 9.0f, 0.05f, 400.0f);
	const Vector<Plane> planes = p.get_projection_planes(Transform3D(Basis(), r.camera));
	if (planes.size() != 6) { FAIL("planes missing"); return; }
	for (int i = 0; i < 6; ++i) { r.frustum[i] = planes[i]; }
	for (const bool culling : { true, false }) {
		r.frustum_enabled = culling;
		// q x 3.299262 = 15.465290: 2 + 1.25 sqrt(30.930580) + 15.465290.
		CHECK(history.select(data, r).estimated_records == doctest::Approx(24.417199).epsilon(1.0e-4));
	}
	r.orthographic = true; // Here 100 is pixels per metre: q = 39.0625, no distance and no angle.
	CHECK(history.select(data, r).estimated_records == doctest::Approx(2.0 + 1.25 * std::sqrt(78.125) + 39.0625));
}
// #1734: the groups a camera stands in must not use up the record cap on paper. The old near-surface estimate priced each
// interior here at 2 + 100 x 39.0625 = 3908 records and stopped at the root, with room for every leaf.
TEST_CASE("[GaussianSplatting][HLOD] a camera inside large nodes still refines within the record cap (#1734)") {
	GaussianSplatHlodRuntimeData data;
	sphere_tree(data, 8.0f, 4.0f, 2.0f);
	data.nodes.write[0].footprint = data.nodes.write[1].footprint = data.nodes.write[2].footprint = 100.0;
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = sphere_request();
	r.camera = Vector3(0, 0, -10);
	r.record_budget = 2500; // 80 percent = 2000: root 209.0, interiors 1564.5 together, leaves 187.3.
	const auto cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(cut.selected_count == 4);
	CHECK_FALSE(cut.budget_bound);
	CHECK(cut.estimated_records == doctest::Approx(187.314088));
}

static std::vector<uint32_t> demand_of(const gs_hlod_runtime::CutHistory &p_history) {
	std::vector<uint32_t> out;
	for (uint32_t i = 0; i < p_history.demand_count(); ++i) { out.push_back(p_history.demand_node(i)); }
	return out;
}
static std::vector<uint32_t> selected_of(const gs_hlod_runtime::CutHistory &p_history, const gs_hlod_runtime::CutHistory::Result &p_cut) {
	std::vector<uint32_t> out;
	for (uint32_t i = 0; i < p_cut.selected_count; ++i) { out.push_back(p_history.selected_node(i)); }
	return out;
}
static uint64_t binary_cut_and_demand_pages(const GaussianSplatHlodRuntimeData &p_data,
		const gs_hlod_runtime::CutHistory &p_history, const gs_hlod_runtime::CutHistory::Result &p_cut, uint32_t p_page_splats) {
	// Independent oracle for these seven-node binary fixtures: union the cut and ancestors, then ALL siblings
	// of each demanded child. This includes resident siblings and parent/child overlap, never telemetry totals.
	if (p_data.nodes.size() != 7 || p_page_splats == 0 || p_cut.selected_count > 7 || p_history.demand_count() > 7) {
		FAIL("page oracle requires the admitted seven-node binary fixture"); return UINT64_MAX;
	}
	bool charged[7] = {};
	auto add_ancestors = [&](uint32_t p_node) {
		for (uint32_t node = p_node;; node = (node - 1) / 2) {
			charged[node] = true;
			if (node == 0) { break; }
		}
	};
	for (uint32_t i = 0; i < p_cut.selected_count; ++i) {
		const uint32_t node = p_history.selected_node(i);
		if (node >= 7) { FAIL("selected node outside page fixture"); return UINT64_MAX; }
		add_ancestors(node);
	}
	for (uint32_t i = 0; i < p_history.demand_count(); ++i) {
		const uint32_t node = p_history.demand_node(i);
		if (node >= 7) { FAIL("demanded node outside page fixture"); return UINT64_MAX; }
		if (node == 0) { add_ancestors(node); continue; }
		const uint32_t first_sibling = ((node - 1) / 2) * 2 + 1;
		add_ancestors(first_sibling);
		add_ancestors(first_sibling + 1);
	}
	uint64_t pages = 0;
	for (uint32_t node = 0; node < 7; ++node) {
		if (charged[node]) { pages += (uint64_t(p_data.nodes[node].topology.payload_count) + p_page_splats - 1) / p_page_splats; }
	}
	return pages;
}
TEST_CASE("[GaussianSplatting][HLOD] runtime cut reports Desired demand for missing nodes, as whole child groups only when the transition fits") {
	GaussianSplatHlodRuntimeData data;
	tree(data);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	const uint64_t bytes = history.allocated_bytes();
	auto r = request();
	// Root not resident: the root is the demand, nothing is selected.
	uint8_t none[7] = { 0, 0, 0, 0, 0, 0, 0 };
	r.resident = none; r.resident_count = 7;
	auto cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::UNAVAILABLE);
	CHECK(demand_of(history) == std::vector<uint32_t>{ 0 });
	// Root only: the whole child group is demanded, parent stays selected.
	uint8_t root[7] = { 1, 0, 0, 0, 0, 0, 0 };
	r.resident = root;
	cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(cut.selected_count == 1);
	CHECK(demand_of(history) == std::vector<uint32_t>{ 1, 2 });
	// One child resident: only the missing child is demanded and the cut still does not move.
	uint8_t half[7] = { 1, 1, 0, 0, 0, 0, 0 };
	r.resident = half;
	cut = history.select(data, r);
	CHECK(cut.selected_count == 1);
	CHECK(demand_of(history) == std::vector<uint32_t>{ 2 });
	// Demand is bounded by the budget: the children (4 splats) would be refused under a 3 splat cap, so no
	// bandwidth is spent on them.
	r.resident = root;
	r.splat_budget = 3;
	cut = history.select(data, r);
	CHECK(cut.selected_count == 1);
	CHECK(demand_of(history).empty());
	r.splat_budget = 100;
	// Everything resident: nothing to ask for, and a later call clears the previous call's demand.
	r.resident = nullptr;
	cut = history.select(data, r);
	CHECK(cut.selected_count == 4);
	CHECK(demand_of(history).empty());
	// The demand list is preallocated: selecting never grows the workspace.
	CHECK(history.allocated_bytes() == bytes);
}
TEST_CASE("[GaussianSplatting][HLOD] runtime cut demand is planned against the budget together with the higher-priority demand") {
	GaussianSplatHlodRuntimeData data;
	tree(data);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	uint8_t interiors[7] = { 1, 1, 1, 0, 0, 0, 0 };
	r.resident = interiors; r.resident_count = 7;
	// Cut {1, 2} = 4 splats. Refining node 1 adds 6 (10, fits a 10 splat cap); refining node 2 as well would
	// reach 16. Once node 1's children are resident the walk stops at node 2, so asking for node 2's children
	// now would only spend bandwidth and atlas pages on content the budget will refuse.
	r.splat_budget = 10;
	auto cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(cut.selected_count == 2);
	CHECK(demand_of(history) == std::vector<uint32_t>{ 3, 4 });
	// With room for both transitions, both groups are demanded in priority order.
	r.splat_budget = 16;
	cut = history.select(data, r);
	CHECK(demand_of(history) == std::vector<uint32_t>{ 3, 4, 5, 6 });
}
TEST_CASE("[GaussianSplatting][HLOD] runtime cut bootstrap demands every missing child of the expansion it needs") {
	GaussianSplatHlodRuntimeData data;
	heavy_root_tree(data);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	r.camera = Vector3(0, 0, 0);
	r.tau_pixels = 1e9;
	r.splat_budget = 90;
	uint8_t root[7] = { 1, 0, 0, 1, 1, 1, 1 };
	r.resident = root; r.resident_count = 7;
	auto cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::BOOTSTRAP_MISSING_RESIDENCY);
	CHECK(cut.selected_count == 0);
	CHECK(demand_of(history) == std::vector<uint32_t>{ 1, 2 });
	uint8_t frontier[7] = { 1, 1, 1, 1, 1, 1, 1 };
	r.resident = frontier;
	cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(demand_of(history).empty());
	CHECK(history.partial_frontier_count() == 0);
	// A frontier that needs a second expansion: 45 splats fits neither the root (100), {1, 2} (80) nor {2, 3, 4}
	// (48), so node 1 is expanded into {3, 4} and node 2's children {5, 6} are missing. The reached frontier {2, 3, 4} is
	// resident work the residency layer must keep while {5, 6} load; it is reported apart from the demand.
	r.splat_budget = 45;
	uint8_t partial[7] = { 1, 1, 1, 1, 1, 0, 0 };
	r.resident = partial;
	cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::BOOTSTRAP_MISSING_RESIDENCY);
	CHECK(cut.selected_count == 0);
	CHECK(demand_of(history) == std::vector<uint32_t>{ 5, 6 });
	std::vector<uint32_t> kept;
	for (uint32_t i = 0; i < history.partial_frontier_count(); ++i) { kept.push_back(history.partial_frontier_node(i)); }
	std::sort(kept.begin(), kept.end());
	CHECK(kept == std::vector<uint32_t>{ 2, 3, 4 });
	// Every other status clears it.
	r.resident = frontier;
	r.splat_budget = 90;
	history.select(data, r);
	CHECK(history.partial_frontier_count() == 0);
}
TEST_CASE("[GaussianSplatting][HLOD] runtime cut plans demand in atlas pages, ancestors of the cut included") {
	GaussianSplatHlodRuntimeData data;
	tree(data); // Every node holds fewer splats than a page, so each occupies exactly one page.
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	uint8_t interiors[7] = { 1, 1, 1, 0, 0, 0, 0 };
	r.resident = interiors; r.resident_count = 7;
	// Splats and records would admit every transition (cap 100 splats, 16 needed).
	r.page_splats = 1024;
	// Cut {1, 2} keeps three pages resident (root and both interiors). Each child group adds two pages.
	r.page_budget = 5 + 1; // Five closure pages plus the largest node's one-page reserve.
	auto cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(demand_of(history) == std::vector<uint32_t>{ 3, 4 }); // 3 + 2 = 5 fits, the second group (7) does not.
	r.page_budget = 7 + 1;
	history.select(data, r);
	CHECK(demand_of(history) == std::vector<uint32_t>{ 3, 4, 5, 6 });
	r.page_budget = 4 + 1; // Not even one group fits next to the ancestors and reserve.
	history.select(data, r);
	CHECK(demand_of(history).empty());
	// Pages round up: 2000 splats occupy two pages, so each leaf pair costs four pages (3 + 4 = 7 > 6).
	for (int i = 3; i < 7; ++i) { data.nodes.write[i].topology.payload_count = 2000; }
	data.prepare_placement_reserve();
	r.splat_budget = 100000;
	r.page_budget = 6 + 2; // The largest node now reserves two pages.
	history.select(data, r);
	CHECK(demand_of(history).empty());
	r.page_budget = 7 + 2;
	history.select(data, r);
	CHECK(demand_of(history) == std::vector<uint32_t>{ 3, 4 });
	// Without a page plan the selector behaves as before.
	r.page_splats = 0;
	history.select(data, r);
	CHECK(demand_of(history) == std::vector<uint32_t>{ 3, 4, 5, 6 });
}
TEST_CASE("[GaussianSplatting][HLOD] page-feasible resident refinement keeps a complete parent when children cannot fit (#1483)") {
	GaussianSplatHlodRuntimeData data;
	tree(data);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = request(); // Every node resident; splat, node and record caps are loose.
	r.page_splats = 1024;
	r.page_budget = 2; // Root costs one page; retaining it while adding its children would cost three.
	const auto cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(selected_of(history, cut) == std::vector<uint32_t>{ 0 });
	CHECK(covers_without_overlap(history, cut.selected_count, 7));
	CHECK(cut.closure_measured);
	CHECK(cut.demanded_closure_pages == 1);
	CHECK(binary_cut_and_demand_pages(data, history, cut, r.page_splats) <= r.page_budget);
	CHECK(cut.first_cap_refused_node == 0);
	CHECK(cut.page_refused_groups > 0); // Page-specific observation, separate from the renderer's budget-frame counter.
	CHECK_FALSE(cut.budget_bound); // Page-only binds do not broaden the comparator's existing counter.
	CHECK_FALSE(cut.resident_refinement_bypass_over_budget);
	CHECK(demand_of(history).empty());
}

TEST_CASE("[GaussianSplatting][HLOD] page-feasible bootstrap retains a complete affordable frontier for ready and missing children (#1483)") {
	GaussianSplatHlodRuntimeData data;
	heavy_root_tree(data);
	data.nodes.write[3].topology.payload_count = 24;
	data.nodes.write[4].topology.payload_count = 24;
	data.prepare_placement_reserve();
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	r.camera = Vector3();
	r.tau_pixels = 1e9; // Isolate forced bootstrap; no ordinary quality refinement follows it.
	r.splat_budget = 60;
	r.page_splats = 16;
	r.page_budget = 15 + 7; // Preserve a 15-page closure ceiling plus the 100-splat root's reserve.
	uint8_t resident[7] = { 1, 1, 1, 1, 1, 1, 1 };
	SUBCASE("ready children cannot push the bootstrap closure over the cap") {}
	SUBCASE("missing children cannot reserve an infeasible bootstrap transition") { resident[3] = resident[4] = 0; }
	r.resident = resident; r.resident_count = 7;
	// Root (100 splats) and {1,2} (80) fail the 60-splat cap. The base closure costs 7+3+3=13 pages.
	// Node 1's children need four more pages: 17 > 15. Node 2's children need only two: {1,5,6}
	// is a COMPLETE 48-splat frontier with a 15-page closure. Keeping root would violate the splat cap.
	const auto cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(selected_of(history, cut) == std::vector<uint32_t>{ 1, 5, 6 });
	CHECK(cut.selected_splats == 48);
	CHECK(cut.selected_splats <= r.splat_budget);
	CHECK(cut.estimated_records <= gs_hlod_runtime::kRecordAdmissionFactor * r.record_budget);
	CHECK(covers_without_overlap(history, cut.selected_count, 7));
	CHECK(cut.bootstrapped);
	CHECK(cut.budget_bound); // Bootstrap already binds the existing splat cap.
	CHECK(cut.first_cap_refused_node == 1);
	CHECK(cut.page_refused_groups > 0);
	CHECK(cut.demanded_closure_pages == 15);
	CHECK(binary_cut_and_demand_pages(data, history, cut, r.page_splats) == 15);
	CHECK_FALSE(cut.bootstrap_bypass_over_budget);
	CHECK(demand_of(history).empty());
}

TEST_CASE("[GaussianSplatting][HLOD] page-bound cuts stay deterministic inside the refinement hysteresis band (#1483)") {
	GaussianSplatHlodRuntimeData data;
	tree(data);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	r.page_splats = 1024;
	r.page_budget = 7 + 1;
	const auto seeded = history.select(data, r);
	if (seeded.status != gs_hlod_runtime::CutHistory::COMPLETE || seeded.selected_count != 4) {
		FAIL("hysteresis precondition requires both interiors previously refined"); return;
	}
	r.page_budget = 5 + 1; // Root + interiors + ONE leaf pair + reserve; never enough for both pairs.
	r.focal_pixels = 6.25; // e(interior) == 1.25 tau: an already refined interior is held by history.
	const uint64_t bytes = history.allocated_bytes();
	for (int repeat = 0; repeat < 16; ++repeat) { // Pure synchronous selection, not an asynchronous frame wait.
		const auto cut = history.select(data, r);
		CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
		CHECK(selected_of(history, cut) == std::vector<uint32_t>{ 2, 3, 4 });
		CHECK(covers_without_overlap(history, cut.selected_count, 7));
		CHECK(cut.hysteresis_held_count == 1);
		CHECK(cut.demanded_closure_pages == 5);
		CHECK(binary_cut_and_demand_pages(data, history, cut, r.page_splats) == 5);
		CHECK(demand_of(history).empty());
	}
	CHECK(history.allocated_bytes() == bytes);
}

TEST_CASE("[GaussianSplatting][HLOD] a generous page budget preserves the legal unbounded cut and demand (#1483)") {
	GaussianSplatHlodRuntimeData data;
	tree(data);
	gs_hlod_runtime::CutHistory unbounded, bounded;
	if (!unbounded.reserve(7) || !bounded.reserve(7)) { FAIL("cut workspaces unavailable"); return; }
	auto r = request();
	uint8_t resident[7] = { 1, 1, 1, 1, 1, 1, 1 };
	SUBCASE("all children resident") {}
	SUBCASE("both refinement groups missing") { resident[3] = resident[4] = resident[5] = resident[6] = 0; }
	r.resident = resident; r.resident_count = 7;
	const auto before = unbounded.select(data, r);
	if (before.status != gs_hlod_runtime::CutHistory::COMPLETE) { FAIL("legal reference cut must be complete"); return; }
	r.page_splats = 3;
	r.page_budget = 11 + 2; // Full 11-page closure plus the largest node's two-page reserve.
	const auto after = bounded.select(data, r);
	CHECK(after.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(selected_of(bounded, after) == selected_of(unbounded, before));
	CHECK(after.selected_splats == before.selected_splats);
	CHECK(after.estimated_records == before.estimated_records);
	CHECK(after.budget_bound == before.budget_bound);
	CHECK(demand_of(bounded) == demand_of(unbounded));
	CHECK(covers_without_overlap(bounded, after.selected_count, 7));
	CHECK(after.demanded_closure_pages == 11);
	CHECK(binary_cut_and_demand_pages(data, bounded, after, r.page_splats) == 11);
	CHECK(after.page_refused_groups == 0);
}

TEST_CASE("[GaussianSplatting][HLOD] resident refinement cannot spend page headroom promised to higher-priority demand (#1483)") {
	GaussianSplatHlodRuntimeData data;
	tree(data);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	uint8_t resident[7] = { 1, 1, 1, 0, 0, 1, 1 };
	r.resident = resident; r.resident_count = 7;
	r.page_splats = 1024;
	r.page_budget = 5 + 1;
	// Root+interiors cost 3. Higher-priority node 1 first promises 2 pages to missing {3,4}.
	// Resident {5,6} must then wait: accepting them would make cut+ancestors+promised children cost 7.
	const auto cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(selected_of(history, cut) == std::vector<uint32_t>{ 1, 2 });
	CHECK(demand_of(history) == std::vector<uint32_t>{ 3, 4 });
	CHECK(covers_without_overlap(history, cut.selected_count, 7));
	CHECK(cut.demanded_closure_pages == 5);
	CHECK(binary_cut_and_demand_pages(data, history, cut, r.page_splats) <= r.page_budget);
	CHECK(cut.first_cap_refused_node == 2);
	CHECK(cut.page_refused_groups > 0);
	CHECK_FALSE(cut.budget_bound);
}

TEST_CASE("[GaussianSplatting][HLOD] bootstrap demand reserves page headroom and is charged once when revisited (#1483)") {
	GaussianSplatHlodRuntimeData data;
	heavy_root_tree(data);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	r.splat_budget = 60;
	r.page_splats = 16;
	r.page_budget = 15 + 7; // 15-page closure ceiling plus the largest node's seven-page reserve.
	uint8_t resident[7] = { 1, 1, 1, 0, 0, 1, 1 };
	r.resident = resident; r.resident_count = 7;
	SUBCASE("pending bootstrap demand leaves no room for the other resident branch") {
		// Root+interiors cost 13; missing {3,4} reserve two. Resident {5,6} would need two more.
		const auto waiting = history.select(data, r);
		CHECK(waiting.status == gs_hlod_runtime::CutHistory::BOOTSTRAP_MISSING_RESIDENCY);
		CHECK(waiting.selected_count == 0); // No frontier satisfies both the page and splat caps yet.
		CHECK(demand_of(history) == std::vector<uint32_t>{ 3, 4 });
		CHECK(waiting.demanded_closure_pages == 15);
		CHECK(waiting.page_refused_groups == 1);
		std::vector<uint32_t> kept;
		for (uint32_t i = 0; i < history.partial_frontier_count(); ++i) { kept.push_back(history.partial_frontier_node(i)); }
		std::sort(kept.begin(), kept.end());
		CHECK(kept == std::vector<uint32_t>{ 1, 2 });
		resident[3] = resident[4] = 1;
		const auto ready = history.select(data, r);
		CHECK(ready.status == gs_hlod_runtime::CutHistory::COMPLETE);
		CHECK(selected_of(history, ready) == std::vector<uint32_t>{ 2, 3, 4 });
		CHECK(covers_without_overlap(history, ready.selected_count, 7));
		CHECK(binary_cut_and_demand_pages(data, history, ready, r.page_splats) == 15);
		CHECK(ready.budget_bound); // The page-only refusal must not clear the earlier bootstrap splat bind.
	}
	SUBCASE("ordinary refinement revisits an already reserved bootstrap group") {
		r.page_budget = 17 + 7;
		const auto cut = history.select(data, r);
		CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
		CHECK(selected_of(history, cut) == std::vector<uint32_t>{ 1, 5, 6 });
		CHECK(covers_without_overlap(history, cut.selected_count, 7));
		CHECK(demand_of(history) == std::vector<uint32_t>{ 3, 4, 3, 4 }); // Existing demand-list duplicate semantics.
		CHECK(cut.demanded_closure_pages == 17);
		CHECK(binary_cut_and_demand_pages(data, history, cut, r.page_splats) == 17);
		CHECK(cut.page_refused_groups == 0); // Revisited group needs zero additional pages, not another two.
	}
}

TEST_CASE("[GaussianSplatting][HLOD] an impossible root page closure is explicit and emits no unfulfillable demand (#1483)") {
	GaussianSplatHlodRuntimeData data;
	tree(data);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	r.page_splats = 1;
	r.page_budget = 1; // Root alone needs two pages, retained in every possible frontier's closure.
	uint8_t resident[7] = { 1, 1, 1, 1, 1, 1, 1 };
	SUBCASE("resident root") {}
	SUBCASE("missing root") { resident[0] = 0; }
	r.resident = resident; r.resident_count = 7;
	const auto cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::BOOTSTRAP_INFEASIBLE);
	CHECK(cut.selected_count == 0);
	CHECK(cut.first_cap_refused_node == 0);
	CHECK(cut.page_refused_groups == 1);
	CHECK_FALSE(cut.budget_bound);
	CHECK(demand_of(history).empty());
}

TEST_CASE("[GaussianSplatting][HLOD] pressure closure counts ancestors and complete transition overlap without changing demand") {
	GaussianSplatHlodRuntimeData data;
	tree(data);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	uint8_t resident[7] = { 1, 1, 1, 0, 0, 0, 0 };
	r.resident = resident; r.resident_count = 7;
	r.page_splats = 3;
	r.page_budget = 7 + 2; // Seven-page closure ceiling plus the two-page reserve.
	const uint64_t bytes = history.allocated_bytes();
	const auto cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(cut.closure_measured);
	// Root 1 + interiors 1+1 + demanded leaf pair 2+2 = 7, including the retained parent.
	CHECK(cut.demanded_closure_pages == 7);
	CHECK(cut.page_budget == 9);
	CHECK(cut.resident_refinement_bypass_pages == 2);
	CHECK_FALSE(cut.resident_refinement_bypass_over_budget);
	CHECK(cut.bootstrap_bypass_pages == 0);
	CHECK(cut.page_refused_groups == 1);
	CHECK(demand_of(history) == std::vector<uint32_t>{ 3, 4 });
	CHECK(cut.selected_count == 2);
	HlodCutTelemetry telemetry;
	telemetry.capture(history, cut, 7, nullptr, 0);
	Dictionary first;
	telemetry.append_stats(first, true);
	CHECK(bool(first["hlod_stream_closure_measured"]));
	CHECK(int64_t(first["hlod_stream_demanded_closure_pages"]) == 7);
	CHECK(int64_t(first["hlod_stream_page_refused_groups_total"]) == 1);
	r.page_budget = 11 + 2;
	const auto both = history.select(data, r);
	CHECK(both.demanded_closure_pages == 11);
	CHECK(both.page_refused_groups == 0);
	CHECK(demand_of(history) == std::vector<uint32_t>{ 3, 4, 5, 6 });
	telemetry.capture(history, both, 7, nullptr, 0);
	Dictionary second;
	telemetry.append_stats(second, true);
	CHECK(int64_t(second["hlod_stream_demanded_closure_pages"]) == 11);
	CHECK(int64_t(second["hlod_stream_page_refused_groups_total"]) == 1);
	CHECK(int64_t(first["hlod_stream_demanded_closure_pages"]) == 7); // Retained snapshot is immutable.
	CHECK(history.allocated_bytes() == bytes);

	// #1483: resident children obey the same page cap; only the root-to-interiors transition fits.
	for (uint8_t &value : resident) { value = 1; }
	r.page_budget = 3 + 2;
	const auto bypass = history.select(data, r);
	CHECK(selected_of(history, bypass) == std::vector<uint32_t>{ 1, 2 });
	CHECK(history.demand_count() == 0);
	CHECK(bypass.demanded_closure_pages == 3);
	CHECK(bypass.resident_refinement_bypass_pages == 2);
	CHECK_FALSE(bypass.resident_refinement_bypass_over_budget);
	CHECK(bypass.page_refused_groups > 0);
}

TEST_CASE("[GaussianSplatting][HLOD] pressure bootstrap charges resident siblings and missing children at the page cap") {
	GaussianSplatHlodRuntimeData data;
	heavy_root_tree(data);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	r.camera = Vector3();
	r.tau_pixels = 1e9;
	r.splat_budget = 90;
	r.page_splats = 16;
	r.page_budget = 13 + 7; // Root (7) and both interiors (3+3), plus the seven-page reserve.
	uint8_t resident[7] = { 1, 1, 0, 1, 1, 1, 1 };
	r.resident = resident; r.resident_count = 7;
	const auto missing = history.select(data, r);
	CHECK(missing.status == gs_hlod_runtime::CutHistory::BOOTSTRAP_MISSING_RESIDENCY);
	CHECK(demand_of(history) == std::vector<uint32_t>{ 2 });
	// ceil(100/16) + ceil(40/16) + ceil(40/16) = 7+3+3, despite only node 2 being missing.
	CHECK(missing.demanded_closure_pages == 13);
	CHECK(missing.bootstrap_bypass_pages == 6);
	CHECK_FALSE(missing.bootstrap_bypass_over_budget);
	CHECK(missing.resident_refinement_bypass_pages == 0);
	resident[2] = 1;
	const auto ready = history.select(data, r);
	CHECK(ready.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(ready.selected_count == 2);
	CHECK(ready.demanded_closure_pages == 13);
	CHECK(ready.bootstrap_bypass_pages == 6);
	CHECK_FALSE(ready.bootstrap_bypass_over_budget);
	CHECK(history.demand_count() == 0);
}

TEST_CASE("[GaussianSplatting][HLOD] pressure page telemetry distinguishes missing measurement from measured zero") {
	GaussianSplatHlodRuntimeData data;
	tree(data);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	HlodCutTelemetry telemetry;
	telemetry.capture(history, history.select(data, r), 7, nullptr, 0);
	Dictionary stats;
	telemetry.append_stats(stats, true);
	CHECK_FALSE(bool(stats["hlod_stream_closure_measured"]));
	CHECK(stats["hlod_stream_demanded_closure_pages"].get_type() == Variant::NIL);
	CHECK(stats["hlod_stream_page_refused_groups_total"].get_type() == Variant::NIL);
	r.page_splats = 1024; r.page_budget = 7 + 1;
	const auto measured = history.select(data, r);
	telemetry.capture(history, measured, 7, nullptr, 0);
	telemetry.append_stats(stats, true);
	CHECK(bool(stats["hlod_stream_closure_measured"]));
	CHECK(int64_t(stats["hlod_stream_page_refused_groups"]) == 0);
	telemetry.valid = false;
	telemetry.append_stats(stats, true);
	CHECK_FALSE(bool(stats["hlod_stream_closure_measured"]));
	CHECK(stats["hlod_stream_demanded_closure_pages"].get_type() == Variant::NIL);
}

// #1472: the record budget is the allocated overlap storage. A storage below the view's demand does not overflow, it
// holds the cut coarse, so the selector names the step the record cap ALONE refused and the route can grow the storage.
TEST_CASE("[GaussianSplatting][HLOD] runtime cut reports the record demand only the record cap refused (#1472)") {
	GaussianSplatHlodRuntimeData data;
	tree(data); // No footprint: a cut's record estimate is its splat count (2, 4, 10, 16 along the refinement).
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	auto cut = history.select(data, r);
	CHECK(cut.selected_splats == 16);
	CHECK_FALSE(cut.budget_bound);
	CHECK(cut.record_demand == 0.0); // Nothing was refused.
	// 80 percent of 12.5 admits 10 records: the cut {3, 4, 2}. Refining node 2 (16 records, 16 splats) is refused by
	// the record cap alone.
	history.invalidate();
	r.record_budget = 12.5;
	cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(cut.selected_splats == 10);
	CHECK(cut.budget_bound);
	CHECK(cut.record_demand == doctest::Approx(16.0));
	// The splat cap refuses the same step: more records would not admit it, so no record demand is reported.
	history.invalidate();
	r.record_budget = 100000;
	r.splat_budget = 10;
	cut = history.select(data, r);
	CHECK(cut.selected_splats == 10);
	CHECK(cut.budget_bound);
	CHECK(cut.record_demand == 0.0);
	r.record_budget = 12.5; // Both caps refuse it: still nothing more records alone would admit.
	history.invalidate();
	cut = history.select(data, r);
	CHECK(cut.selected_splats == 10);
	CHECK(cut.record_demand == 0.0);
	// A streamed world: only the interiors are resident. The cut {1, 2} cannot move, and the record cap keeps the second
	// child group from even being requested, which never shows as an overflow or as a refused refinement.
	history.invalidate();
	r.splat_budget = 100;
	uint8_t interiors[7] = { 1, 1, 1, 0, 0, 0, 0 };
	r.resident = interiors; r.resident_count = 7;
	cut = history.select(data, r);
	CHECK(cut.selected_count == 2);
	CHECK(demand_of(history) == std::vector<uint32_t>{ 3, 4 });
	CHECK(cut.record_demand == doctest::Approx(16.0));
	// The page budget refuses that group instead: no record demand.
	history.invalidate();
	r.record_budget = 100000;
	r.page_splats = 1024;
	r.page_budget = 5 + 1; // Page admission ceiling remains five after reserving one page.
	cut = history.select(data, r);
	CHECK(demand_of(history) == std::vector<uint32_t>{ 3, 4 });
	CHECK(cut.record_demand == 0.0);
	// A root that needs the bootstrap for its records alone reports its own estimate, also when no frontier fits.
	history.invalidate();
	r.resident = nullptr; r.resident_count = 0;
	r.page_splats = 0; r.page_budget = 0;
	r.record_budget = 2; // 80 percent is below the root's two records.
	cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::BOOTSTRAP_INFEASIBLE);
	CHECK(cut.record_demand == doctest::Approx(2.0));
	// A root over the splat cap, and below it frontiers whose splats and nodes fit but whose records do not ({1, 2} = 4,
	// then 10, then 16 against a cap of 3.2): no frontier fits, and only records are missing. The demand is the cheapest
	// such frontier, or a streamed world with a small storage would stay blank with nothing asking for growth.
	history.invalidate();
	data.nodes.write[0].topology.payload_count = 100;
	r.record_budget = 4;
	r.splat_budget = 16;
	cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::BOOTSTRAP_INFEASIBLE);
	CHECK(cut.record_demand == doctest::Approx(4.0));
	// With the storage that demand asks for (80 percent of 6.5 admits 4, then stops at 10) the same view draws.
	history.invalidate();
	r.record_budget = 6.5;
	cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(cut.selected_splats == 4);
	CHECK(cut.record_demand == doctest::Approx(10.0)); // Now the ordinary refinement names the next step.
	data.nodes.write[0].topology.payload_count = 2;
	// A root over the splat cap is not a record demand.
	history.invalidate();
	r.record_budget = 100000;
	r.splat_budget = 1;
	cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::BOOTSTRAP_INFEASIBLE);
	CHECK(cut.record_demand == 0.0);
}

TEST_CASE("[GaussianSplatting][HLOD] whole-tree atlas capacity admits the main-view wall closure without placement headroom (#1483)") {
	GaussianSplatHlodRuntimeData data;
	data.nodes.resize(3); // Main-view wall: one coarse payload and two leaves, no payload allocation here.
	const uint32_t payloads[3] = { 256, 12800, 12800 };
	for (uint32_t i = 0; i < 3; ++i) {
		data.nodes.write[i].bounds_center = Vector3(0, 0, -10);
		data.nodes.write[i].topology.payload_count = payloads[i];
	}
	data.nodes.write[0].topology.first_child = 1;
	data.nodes.write[0].topology.child_count = 2;
	data.nodes.write[0].topology.geometric_error = 4.0f;
	data.prepare_placement_reserve();
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(3)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	r.splat_budget = 40000;
	r.node_budget = 3;
	r.page_splats = 1024;
	uint8_t resident[3] = { 1, 1, 1 };
	SUBCASE("ready leaves") {}
	SUBCASE("missing leaves") { resident[1] = resident[2] = 0; }
	r.resident = resident; r.resident_count = 3;
	r.page_budget = 27; // 1 + 13 + 13: the atlas can retain every node, so no placement reserve is needed.
	const auto cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(cut.placement_reserve_state == gs_hlod_runtime::CutHistory::RESERVE_MEASURED);
	CHECK(cut.placement_reserve_measured);
	CHECK(cut.placement_reserve_pages == 0);
	CHECK(cut.placement_reason == gs_hlod_runtime::CutHistory::PLACEMENT_NONE);
	CHECK(cut.demanded_closure_pages == 27);
	CHECK(cut.page_budget == 27);
	CHECK(cut.page_refused_groups == 0);
	CHECK_FALSE(cut.budget_bound);
	if (resident[1]) {
		CHECK(selected_of(history, cut) == std::vector<uint32_t>{ 1, 2 });
		CHECK(cut.selected_splats == 25600);
		CHECK(demand_of(history).empty());
	} else {
		CHECK(selected_of(history, cut) == std::vector<uint32_t>{ 0 });
		CHECK(demand_of(history) == std::vector<uint32_t>{ 1, 2 });
	}
	CHECK(covers_without_overlap(history, cut.selected_count, 3));
	r.page_budget = 26; // One physical page short: the exception must stop here.
	const auto refused = history.select(data, r);
	CHECK(refused.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(refused.placement_reserve_pages == 13);
	CHECK(selected_of(history, refused) == std::vector<uint32_t>{ 0 });
	CHECK(demand_of(history).empty());
	CHECK(refused.page_refused_groups == 1);
	r.page_splats = 512;
	r.page_budget = 51; // 1 + 25 + 25, but the cached total was prepared for 1024/page.
	const auto different_geometry = history.select(data, r);
	CHECK(different_geometry.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(different_geometry.placement_reserve_pages == 25);
	CHECK(selected_of(history, different_geometry) == std::vector<uint32_t>{ 0 });
	CHECK(demand_of(history).empty());
	data.prepare_placement_reserve(512);
	CHECK(data.max_node_payload_count == 12800);
	CHECK(data.placement_page_splats == 512);
	CHECK(data.placement_node_pages == 51);
	const auto prepared_geometry = history.select(data, r);
	CHECK(prepared_geometry.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(prepared_geometry.placement_reserve_pages == 0);
	CHECK(prepared_geometry.demanded_closure_pages == 51);
	CHECK(prepared_geometry.page_refused_groups == 0);
	CHECK(selected_of(history, prepared_geometry) == (resident[1] ? std::vector<uint32_t>{ 1, 2 } : std::vector<uint32_t>{ 0 }));
	CHECK(demand_of(history) == (resident[1] ? std::vector<uint32_t>{} : std::vector<uint32_t>{ 1, 2 }));
}

// Placement reserve fixtures allocate no payload. A node, rather than a sibling group, is one contiguous run.
// 500/1500/2500 splats at 1024/page cost 1/2/3 pages: transition closure 6, reserve ceil(2500/1024) = 3.
// Four unrefined grandchildren keep the whole tree at 14 pages, above the budgets testing reserve pressure.
static void placement_reserve_tree(GaussianSplatHlodRuntimeData &r_data) {
	tree(r_data);
	const uint32_t payloads[7] = { 500, 1500, 2500, 2000, 2000, 2000, 2000 };
	for (uint32_t i = 0; i < 7; ++i) {
		auto &n = r_data.nodes.write[i];
		n.topology.payload_count = payloads[i];
		n.topology.geometric_error = i == 0 ? 4.0f : 0.0f;
	}
	r_data.prepare_placement_reserve();
}
static gs_hlod_runtime::CutRequest placement_reserve_request() {
	auto r = request();
	r.splat_budget = 10000;
	r.node_budget = 3;
	r.page_splats = 1024;
	return r;
}

TEST_CASE("[GaussianSplatting][HLOD] placement reserve refuses a physically exact-fit transition and keeps its complete parent (#1483)") {
	GaussianSplatHlodRuntimeData data;
	placement_reserve_tree(data);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = placement_reserve_request();
	r.page_budget = 6; // Closure fits the physical atlas exactly, but exceeds the admission ceiling of 3.
	const auto cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(selected_of(history, cut) == std::vector<uint32_t>{ 0 });
	CHECK(cut.selected_splats == 500);
	CHECK(cut.placement_reason == gs_hlod_runtime::CutHistory::RESERVE_ROOT_ONLY);
	CHECK(cut.placement_reserve_measured);
	CHECK(cut.placement_reserve_pages == 3);
	CHECK(covers_without_overlap(history, cut.selected_count, 7));
	CHECK(cut.demanded_closure_pages == 1);
	CHECK(cut.page_budget == 6); // Reserve is headroom; it does not rewrite the physical budget.
	CHECK(cut.page_refused_groups == 1);
	CHECK(cut.first_cap_refused_node == 0);
	CHECK_FALSE(cut.budget_bound);
	CHECK(demand_of(history).empty());
}

TEST_CASE("[GaussianSplatting][HLOD] placement reserve equals the rounded largest node run rather than the sibling sum (#1483)") {
	GaussianSplatHlodRuntimeData data;
	placement_reserve_tree(data);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = placement_reserve_request();
	uint64_t first_admitted_budget = 0;
	for (uint64_t pages = 6; pages <= 12; ++pages) {
		history.invalidate();
		r.page_budget = pages;
		const auto cut = history.select(data, r);
		CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
		if (selected_of(history, cut) == std::vector<uint32_t>{ 1, 2 }) {
			first_admitted_budget = pages;
			break;
		}
	}
	if (first_admitted_budget < 6) { FAIL("no complete transition admitted in the legal budget range"); return; }
	// Infer the actual headroom from existing public selection results, so this red test needs no new API.
	CHECK(first_admitted_budget == 9);
	CHECK(first_admitted_budget - 6 == 3); // M=2500; ceil(M/1024)=3, not child-group pages 2+3=5.
	CHECK(data.placement_reserve_prepared);
	CHECK(data.max_node_payload_count == 2500);
}

TEST_CASE("[GaussianSplatting][HLOD] placement reserve preserves the cut and demand with a generous page budget (#1483)") {
	GaussianSplatHlodRuntimeData data;
	placement_reserve_tree(data);
	gs_hlod_runtime::CutHistory bounded, unbounded;
	if (!bounded.reserve(7) || !unbounded.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = placement_reserve_request();
	uint8_t resident[7] = { 1, 1, 1 };
	SUBCASE("ready children") {}
	SUBCASE("missing children") { resident[1] = resident[2] = 0; }
	r.resident = resident; r.resident_count = 7;
	r.page_splats = 0;
	const auto before = unbounded.select(data, r);
	r.page_splats = 1024;
	r.page_budget = 64;
	const auto after = bounded.select(data, r);
	CHECK(before.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(after.status == before.status);
	CHECK(selected_of(bounded, after) == selected_of(unbounded, before));
	CHECK(demand_of(bounded) == demand_of(unbounded));
	CHECK(after.selected_splats == before.selected_splats);
	CHECK(after.estimated_records == before.estimated_records);
	CHECK(after.budget_bound == before.budget_bound);
	CHECK(after.demanded_closure_pages == 6);
	CHECK(after.page_refused_groups == 0);
}

TEST_CASE("[GaussianSplatting][HLOD] placement reserve boundary is deterministic and preserves admissible hysteresis (#1483)") {
	GaussianSplatHlodRuntimeData data;
	tree(data); // All seven nodes cost one page; reserve is one page.
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	r.page_splats = 1024;
	r.page_budget = 8; // Seven-page full closure plus the reserve.
	const auto seeded = history.select(data, r);
	if (seeded.status != gs_hlod_runtime::CutHistory::COMPLETE || seeded.selected_count != 4) {
		FAIL("hysteresis precondition requires both interiors previously refined"); return;
	}
	bool hold_one = false;
	SUBCASE("one page below the reserved transition boundary") { r.page_budget = 5; }
	SUBCASE("exact reserved transition boundary holds one historical refinement") { r.page_budget = 6; hold_one = true; }
	r.focal_pixels = 6.25; // Interior error == 1.25 tau: only history permits refinement here.
	const std::vector<uint32_t> expected = hold_one ? std::vector<uint32_t>{ 2, 3, 4 } : std::vector<uint32_t>{ 1, 2 };
	const uint64_t bytes = history.allocated_bytes();
	for (int repeat = 0; repeat < 8; ++repeat) { // Synchronous selection, never an async frame wait.
		const auto cut = history.select(data, r);
		CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
		CHECK(selected_of(history, cut) == expected);
		CHECK(cut.hysteresis_held_count == (hold_one ? 1u : 0u));
		CHECK(covers_without_overlap(history, cut.selected_count, 7));
		CHECK(binary_cut_and_demand_pages(data, history, cut, r.page_splats) <= r.page_budget - 1);
		CHECK_FALSE(cut.budget_bound);
		CHECK(demand_of(history).empty());
	}
	CHECK(history.allocated_bytes() == bytes);
}

TEST_CASE("[GaussianSplatting][HLOD] placement reserve larger than the atlas retains a physically admissible complete root (#1483)") {
	GaussianSplatHlodRuntimeData data;
	placement_reserve_tree(data); // Reserve 3 exceeds physical budget 2; the mandatory root needs only 1.
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = placement_reserve_request();
	r.page_budget = 2;
	const auto cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(selected_of(history, cut) == std::vector<uint32_t>{ 0 });
	CHECK(covers_without_overlap(history, cut.selected_count, 7));
	CHECK(cut.placement_reason == gs_hlod_runtime::CutHistory::RESERVE_ROOT_ONLY);
	CHECK(cut.demanded_closure_pages == 1);
	CHECK(cut.page_refused_groups > 0);
	CHECK_FALSE(cut.budget_bound);
	CHECK(demand_of(history).empty());
	// The mandatory root must still obey physical capacity and the existing selection caps.
	r.page_budget = 0;
	const auto no_space = history.select(data, r);
	CHECK(no_space.status == gs_hlod_runtime::CutHistory::BOOTSTRAP_INFEASIBLE);
	CHECK(no_space.selected_count == 0);
	CHECK(no_space.placement_reason == gs_hlod_runtime::CutHistory::PLACEMENT_NONE);
	r.page_budget = 2;
	r.splat_budget = 499;
	const auto over_splats = history.select(data, r);
	CHECK(over_splats.status == gs_hlod_runtime::CutHistory::BOOTSTRAP_INFEASIBLE);
	CHECK(over_splats.selected_count == 0);
	r.splat_budget = 10000;
	uint8_t absent[7] = { 0, 0, 0 };
	r.resident = absent; r.resident_count = 7;
	const auto loading = history.select(data, r);
	CHECK(loading.status == gs_hlod_runtime::CutHistory::UNAVAILABLE);
	CHECK(loading.selected_count == 0);
	CHECK(demand_of(history) == std::vector<uint32_t>{ 0 }); // Mandatory root demand uses physical capacity too.
	CHECK(loading.placement_reason == gs_hlod_runtime::CutHistory::PLACEMENT_NONE);
}

TEST_CASE("[GaussianSplatting][HLOD] placement reserve admits ready and demanded transitions at the same ceiling (#1483)") {
	GaussianSplatHlodRuntimeData data;
	placement_reserve_tree(data);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = placement_reserve_request();
	uint8_t resident[7] = { 1, 1, 1 };
	SUBCASE("ready group") {}
	SUBCASE("one missing sibling") { resident[2] = 0; }
	SUBCASE("both missing siblings") { resident[1] = resident[2] = 0; }
	r.resident = resident; r.resident_count = 7;
	r.page_budget = 8; // Six-page transition exceeds L=5 even though physical capacity is sufficient.
	const auto refused = history.select(data, r);
	CHECK(refused.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(selected_of(history, refused) == std::vector<uint32_t>{ 0 });
	CHECK(demand_of(history).empty());
	CHECK(refused.demanded_closure_pages == 1);
	CHECK(refused.page_refused_groups == 1);
	CHECK_FALSE(refused.budget_bound);
	r.page_budget = 9; // Six-page transition exactly meets L=6.
	const auto admitted = history.select(data, r);
	CHECK(admitted.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(admitted.demanded_closure_pages == 6);
	CHECK(admitted.page_refused_groups == 0);
	if (resident[1] && resident[2]) {
		CHECK(selected_of(history, admitted) == std::vector<uint32_t>{ 1, 2 });
		CHECK(demand_of(history).empty());
	} else {
		CHECK(selected_of(history, admitted) == std::vector<uint32_t>{ 0 });
		const std::vector<uint32_t> expected = resident[1] ? std::vector<uint32_t>{ 2 } : std::vector<uint32_t>{ 1, 2 };
		CHECK(demand_of(history) == expected);
	}
}

TEST_CASE("[GaussianSplatting][HLOD] placement reserve applies equally to ready and missing bootstrap expansions (#1483)") {
	GaussianSplatHlodRuntimeData data;
	placement_reserve_tree(data);
	data.nodes.write[0].topology.payload_count = 2500;
	data.nodes.write[1].topology.payload_count = 500;
	data.nodes.write[2].topology.payload_count = 1500;
	data.prepare_placement_reserve();
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = placement_reserve_request();
	r.splat_budget = 2000; // Root fails the splat cap; its complete child frontier fits it exactly.
	r.tau_pixels = 1e9; // Isolate forced bootstrap from ordinary quality refinement.
	uint8_t resident[7] = { 1, 1, 1 };
	SUBCASE("ready bootstrap children") {}
	SUBCASE("missing bootstrap children") { resident[1] = resident[2] = 0; }
	r.resident = resident; r.resident_count = 7;
	r.page_budget = 6; // Closure 3+1+2=6, reserve 3: transition must be refused.
	const auto refused = history.select(data, r);
	CHECK(refused.status == gs_hlod_runtime::CutHistory::BOOTSTRAP_INFEASIBLE);
	CHECK(refused.selected_count == 0); // Never retain a root that violates an existing hard cap.
	CHECK(demand_of(history).empty());
	CHECK(refused.page_refused_groups > 0);
	CHECK(refused.budget_bound);
	r.page_budget = 9;
	const auto admitted = history.select(data, r);
	if (resident[1] && resident[2]) {
		CHECK(admitted.status == gs_hlod_runtime::CutHistory::COMPLETE);
		CHECK(selected_of(history, admitted) == std::vector<uint32_t>{ 1, 2 });
		CHECK(admitted.selected_splats == 2000);
		CHECK(covers_without_overlap(history, admitted.selected_count, 7));
		CHECK(demand_of(history).empty());
	} else {
		CHECK(admitted.status == gs_hlod_runtime::CutHistory::BOOTSTRAP_MISSING_RESIDENCY);
		CHECK(admitted.selected_count == 0);
		CHECK(demand_of(history) == std::vector<uint32_t>{ 1, 2 });
	}
	CHECK(admitted.demanded_closure_pages == 6);
}

TEST_CASE("[GaussianSplatting][HLOD] direct cut telemetry preserves the streamer's placement reserve observation (#1483)") {
	GaussianSplatHlodRuntimeData data;
	placement_reserve_tree(data);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = placement_reserve_request();
	r.page_budget = 64;
	const auto cut = history.select(data, r);
	HlodCutTelemetry telemetry;
	telemetry.capture(history, cut, 7, nullptr, 0);
	Dictionary stats;
	const String key = "hlod_stream_placement_reserve_pages";
	telemetry.append_stats(stats, false);
	CHECK_FALSE(stats.has(key)); // Only streamer render-stats export may own this external key.
	for (const Variant &observation : { Variant(), Variant(int64_t(0)), Variant(int64_t(3)) }) {
		stats[key] = observation;
		telemetry.append_stats(stats, false);
		CHECK(stats[key] == observation);
		HlodCutTelemetry absent;
		absent.append_stats(stats, false);
		CHECK(stats[key] == observation); // An absent direct cut must not erase a streamer observation either.
	}
}

TEST_CASE("[GaussianSplatting][HLOD] placement reserve cache excludes stale nodes and unprepared snapshots still draw (#1483)") {
	GaussianSplatHlodRuntimeData data;
	placement_reserve_tree(data);
	data.nodes.write[0].topology.payload_count = 5000; // Larger than every live node, but stale after an edit.
	data.edit_revision = 1;
	data.edit_state.resize(7);
	data.edit_state.fill(GaussianSplatHlodRuntimeData::EDIT_CLEAN);
	data.edit_state.write[0] = GaussianSplatHlodRuntimeData::EDIT_STALE;
	data.prepare_placement_reserve();
	CHECK(data.max_node_payload_count == 2500);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = placement_reserve_request();
	r.page_budget = 8; // Live closure 2+3, plus three pages of reserve; no stale-root pages.
	const auto cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(selected_of(history, cut) == std::vector<uint32_t>{ 1, 2 });
	CHECK(cut.placement_reserve_measured);
	CHECK(cut.placement_reserve_pages == 3);
	CHECK(cut.demanded_closure_pages == 5);
	CHECK(cut.placement_reason == gs_hlod_runtime::CutHistory::PLACEMENT_NONE);
	data.placement_reserve_prepared = false;
	const auto unprepared = history.select(data, r);
	CHECK(unprepared.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(selected_of(history, unprepared) == std::vector<uint32_t>{ 1, 2 });
	CHECK(unprepared.placement_reserve_state == gs_hlod_runtime::CutHistory::RESERVE_UNPREPARED);
	CHECK_FALSE(unprepared.placement_reserve_measured);
	r.page_splats = 0;
	const auto disabled = history.select(data, r);
	CHECK(disabled.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK_FALSE(disabled.placement_reserve_measured);
	CHECK(disabled.placement_reserve_pages == 0);
	CHECK(disabled.placement_reserve_state == gs_hlod_runtime::CutHistory::RESERVE_ABSENT);
}

TEST_CASE("[GaussianSplatting][HLOD] unprepared reserve preserves option-1 cut demand and physical page admission (#1483)") {
	GaussianSplatHlodRuntimeData data;
	placement_reserve_tree(data);
	data.placement_reserve_prepared = false;
	data.max_node_payload_count = UINT32_MAX; // An unprepared cache must never influence admission.
	gs_hlod_runtime::CutHistory history, reference;
	if (!history.reserve(7) || !reference.reserve(7)) { FAIL("cut workspaces unavailable"); return; }
	auto r = placement_reserve_request();
	uint8_t resident[7] = { 1, 1, 1 };
	SUBCASE("ready children") {}
	SUBCASE("missing children") { resident[1] = resident[2] = 0; }
	r.resident = resident; r.resident_count = 7;
	r.page_budget = 6; // Option 1 admits this exact physical fit: root 1 + children 2+3 pages.
	const auto cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(cut.placement_reserve_state == gs_hlod_runtime::CutHistory::RESERVE_UNPREPARED);
	CHECK_FALSE(cut.placement_reserve_measured);
	CHECK(cut.placement_reserve_pages == 0);
	CHECK(cut.page_budget == 6);
	CHECK(cut.demanded_closure_pages == 6);
	CHECK(cut.page_refused_groups == 0);
	CHECK_FALSE(cut.budget_bound);
	CHECK(cut.placement_reason == gs_hlod_runtime::CutHistory::PLACEMENT_NONE);
	if (resident[1]) {
		CHECK(selected_of(history, cut) == std::vector<uint32_t>{ 1, 2 });
		CHECK(demand_of(history).empty());
	} else {
		CHECK(selected_of(history, cut) == std::vector<uint32_t>{ 0 });
		CHECK(demand_of(history) == std::vector<uint32_t>{ 1, 2 });
	}
	r.page_splats = 0; // The physical-fit option-1 frontier also equals the page-disabled reference here.
	const auto expected = reference.select(data, r);
	CHECK(selected_of(history, cut) == selected_of(reference, expected));
	CHECK(demand_of(history) == demand_of(reference));
	r.page_splats = 1024;
	r.page_budget = 5; // Fallback must still enforce pages; it is not disabled page admission.
	const auto refused = history.select(data, r);
	CHECK(refused.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(selected_of(history, refused) == std::vector<uint32_t>{ 0 });
	CHECK(demand_of(history).empty());
	CHECK(refused.demanded_closure_pages == 1);
	CHECK(refused.page_refused_groups == 1);
	CHECK(refused.placement_reserve_state == gs_hlod_runtime::CutHistory::RESERVE_UNPREPARED);
	CHECK(refused.placement_reason == gs_hlod_runtime::CutHistory::PLACEMENT_NONE);
}

TEST_CASE("[GaussianSplatting][HLOD] prepared zero placement reserve is measured and distinct from unprepared and absent (#1483)") {
	GaussianSplatHlodRuntimeData data;
	placement_reserve_tree(data);
	// Zero-payload synthetic nodes exercise the zero encoding without claiming a valid on-disk world.
	for (int64_t i = 0; i < data.nodes.size(); ++i) { data.nodes.write[i].topology.payload_count = 0; }
	data.prepare_placement_reserve();
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = placement_reserve_request();
	r.page_budget = 0;
	const auto measured = history.select(data, r);
	CHECK(measured.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(measured.placement_reserve_state == gs_hlod_runtime::CutHistory::RESERVE_MEASURED);
	CHECK(measured.placement_reserve_measured);
	CHECK(measured.placement_reserve_pages == 0);
	CHECK(selected_of(history, measured) == std::vector<uint32_t>{ 1, 2 });
	data.placement_reserve_prepared = false;
	const auto unprepared = history.select(data, r);
	CHECK(unprepared.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(unprepared.placement_reserve_state == gs_hlod_runtime::CutHistory::RESERVE_UNPREPARED);
	CHECK_FALSE(unprepared.placement_reserve_measured);
	CHECK(unprepared.placement_reserve_pages == 0);
	CHECK(selected_of(history, unprepared) == std::vector<uint32_t>{ 1, 2 });
	r.page_splats = 0;
	const auto absent = history.select(data, r);
	CHECK(absent.placement_reserve_state == gs_hlod_runtime::CutHistory::RESERVE_ABSENT);
	CHECK_FALSE(absent.placement_reserve_measured);
}

TEST_CASE("[GaussianSplatting][HLOD] transition descriptors retain visible resident siblings and exclude invisible children (#1483 B)") {
	using namespace gs_hlod_runtime;
	GaussianSplatHlodRuntimeData data;
	data.nodes.resize(4);
	for (uint32_t i = 0; i < 4; ++i) {
		auto &node = data.nodes.write[i];
		node.bounds_center = Vector3(i == 3 ? 100 : 0, 0, -10);
		node.topology.payload_count = 1;
		if (i != 0) { node.topology.parent = 0; }
	}
	data.nodes.write[0].topology.first_child = 1;
	data.nodes.write[0].topology.child_count = 3;
	data.nodes.write[0].topology.geometric_error = 4;
	CutHistory history;
	if (!history.reserve(4)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	r.node_budget = 4;
	r.frustum_enabled = true;
	for (Plane &plane : r.frustum) { plane = Plane(Vector3(1, 0, 0), 10); }
	uint8_t resident[4] = { 1, 1, 0, 1 };
	r.resident = resident;
	r.resident_count = 4;
	TransitionKind expected = TRANSITION_REFINEMENT;
	SUBCASE("ordinary refinement") {}
	SUBCASE("forced bootstrap captures visibility before skipping missing children") {
		data.nodes.write[0].topology.payload_count = 100;
		r.splat_budget = 2;
		expected = TRANSITION_BOOTSTRAP;
	}
	const auto cut = history.select(data, r);
	CHECK(cut.status == (expected == TRANSITION_BOOTSTRAP ? CutHistory::BOOTSTRAP_MISSING_RESIDENCY : CutHistory::COMPLETE));
	if (history.demand_count() != 1) { FAIL("expected one missing child, got ", history.demand_count()); return; }
	CHECK(history.demand_node(0) == 2);
	const auto &group = history.demand_transition(0);
	CHECK(group.parent == 0);
	CHECK(group.first_child == 1);
	CHECK(group.visible_mask == 3); // Child 1 is resident, child 2 is missing, child 3 is invisible.
	CHECK(group.kind == expected);
	CHECK(group.ordinal == 0);
}

TEST_CASE("[GaussianSplatting][HLOD] transition kinds and emission ordinals preserve root priority and duplicate ordering (#1483 B)") {
	using namespace gs_hlod_runtime;
	GaussianSplatHlodRuntimeData data;
	tree(data);
	CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	uint8_t resident[7] = { 0, 0, 0, 0, 0, 0, 0 };
	r.resident = resident;
	r.resident_count = 7;
	CHECK(history.select(data, r).status == CutHistory::UNAVAILABLE);
	if (history.demand_count() != 1) { FAIL("root demand missing"); return; }
	CHECK(history.demand_node(0) == 0);
	CHECK(history.demand_transition(0).kind == TRANSITION_ROOT);
	CHECK(history.demand_transition(0).parent == UINT32_MAX);
	CHECK(history.demand_transition(0).ordinal == 0);
	resident[0] = resident[1] = resident[2] = 1;
	CHECK(history.select(data, r).status == CutHistory::COMPLETE);
	if (history.demand_count() != 4) { FAIL("expected two complete leaf demands"); return; }
	for (uint32_t i = 0; i < 4; ++i) {
		CHECK(history.demand_node(i) == i + 3);
		CHECK(history.demand_transition(i).kind == TRANSITION_REFINEMENT);
		CHECK(history.demand_transition(i).parent == i / 2 + 1);
		CHECK(history.demand_transition(i).ordinal == (i / 2) * 2);
		CHECK(history.demand_transition(i).visible_mask == 3);
	}
	heavy_root_tree(data);
	history.invalidate();
	resident[5] = resident[6] = 1;
	r.splat_budget = 60;
	r.page_splats = 16;
	r.page_budget = 24;
	CHECK(history.select(data, r).status == CutHistory::COMPLETE);
	if (history.demand_count() != 4) { FAIL("expected bootstrap demand revisited by refinement"); return; }
	for (uint32_t i = 0; i < 4; ++i) {
		CHECK(history.demand_node(i) == 3 + i % 2);
		CHECK(history.demand_transition(i).kind == (i < 2 ? TRANSITION_BOOTSTRAP : TRANSITION_REFINEMENT));
		CHECK(history.demand_transition(i).ordinal == (i < 2 ? 0 : 2));
		CHECK(history.demand_transition(i).parent == 1);
	}
}

// S6 cross-fade (ADR 6.7). Draw weights of one selection: fade of every drawn node, 0 for the rest.
static void cut_weights(const gs_hlod_runtime::CutHistory &p_history, const gs_hlod_runtime::CutHistory::Result &p_cut, float r_w[7]) {
	for (int i = 0; i < 7; ++i) { r_w[i] = 0.0f; }
	for (uint32_t i = 0; i < p_cut.selected_count; ++i) { r_w[p_history.selected_node(i)] = p_history.selected_fade(i); }
}
// Root 0 -> {1, 2}, 1 -> {3, 4}, 2 -> {5, 6}. Per leaf, the ancestor-or-self weights. Without a blend every leaf is
// covered exactly once; a blend (fade_cover) covers it between once and twice, never less: no hole, no see-through dip.
static float leaf_coverage(const float p_w[7], int p_leaf) { return p_w[p_leaf] + p_w[(p_leaf - 1) / 2] + p_w[0]; }
static bool covered_once(const float p_w[7]) {
	for (int leaf = 3; leaf < 7; ++leaf) {
		if (std::abs(leaf_coverage(p_w, leaf) - 1.0f) > 1.0e-5f) { return false; }
	}
	return true;
}
static bool covered_once_to_twice(const float p_w[7], float p_tolerance = 1.0e-5f) {
	for (int leaf = 3; leaf < 7; ++leaf) {
		const float c = leaf_coverage(p_w, leaf);
		if (c < 1.0f - p_tolerance || c > 2.0f + p_tolerance) { return false; }
	}
	return true;
}
// A slow dolly in (1% error per step) over both refinement bands. Returns the largest per-step weight change of any node.
static float dolly_max_step(bool p_crossfade, uint32_t &r_fade_frames, bool &r_once, bool &r_once_to_twice) {
	GaussianSplatHlodRuntimeData data;
	tree(data);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { return -1.0f; }
	auto r = request();
	r.crossfade = p_crossfade;
	float prev[7], cur[7];
	float max_step = 0.0f;
	r_fade_frames = 0;
	r_once = true;
	r_once_to_twice = true;
	bool first = true;
	for (double f = 1.0; f < 20.0; f *= 1.01) { // Root band: 2.5 < f < 3.125; interior band: 5 < f < 6.25.
		r.focal_pixels = f;
		const auto cut = history.select(data, r);
		if (cut.status != gs_hlod_runtime::CutHistory::COMPLETE) { return -1.0f; }
		cut_weights(history, cut, cur);
		r_once = r_once && covered_once(cur);
		r_once_to_twice = r_once_to_twice && covered_once_to_twice(cur);
		r_fade_frames += cut.fade_pairs != 0 ? 1u : 0u;
		for (int i = 0; !first && i < 7; ++i) { max_step = MAX(max_step, std::abs(cur[i] - prev[i])); }
		for (int i = 0; i < 7; ++i) { prev[i] = cur[i]; }
		first = false;
	}
	return max_step;
}
TEST_CASE("[GaussianSplatting][HLOD] cross-fade turns the parent -> children switch of a dolly into a bounded blend (S6)") {
	uint32_t fade_frames = 0;
	bool once = false, once_to_twice = false;
	// Red reference: without the cross-fade a node's weight jumps 0 -> 1 in one step (the pop).
	const float hard = dolly_max_step(false, fade_frames, once, once_to_twice);
	CHECK(hard == doctest::Approx(1.0f));
	CHECK(fade_frames == 0);
	CHECK(once);
	const float blended = dolly_max_step(true, fade_frames, once, once_to_twice);
	CHECK(blended >= 0.0f);
	// 1% error change per step across a 25% band: t moves at most 0.05, fade_cover(t) at most 0.1. Never a jump.
	CHECK(blended <= 0.1f + 1.0e-5f);
	CHECK(fade_frames > 30); // Both bands are crossed inside the sweep.
	CHECK(once_to_twice); // Every leaf is covered at least once at every step: no see-through mid-blend.
	CHECK_FALSE(once); // The overlap is real: a plain t / 1 - t blend would cover exactly once (and dip in opacity).
}
TEST_CASE("[GaussianSplatting][HLOD] cross-fade weights follow the camera only: fixed pose, fixed blend, no history (S6)") {
	GaussianSplatHlodRuntimeData data;
	tree(data);
	gs_hlod_runtime::CutHistory warm, cold;
	if (!warm.reserve(7) || !cold.reserve(7)) { FAIL("cut workspaces unavailable"); return; }
	auto r = request();
	r.crossfade = true;
	r.focal_pixels = 15.0; // Warm history: everything refined.
	warm.select(data, r);
	r.focal_pixels = 2.8; // Root e = 1.12: inside its band, t = 0.48.
	float reference[7];
	const auto first = cold.select(data, r);
	cut_weights(cold, first, reference);
	CHECK(first.fade_pairs == 1);
	CHECK(reference[0] == doctest::Approx(1.0f)); // fade_cover(0.52): the parent keeps full weight until t = 0.5.
	CHECK(reference[1] == doctest::Approx(0.96f)); // fade_cover(0.48).
	CHECK(reference[2] == doctest::Approx(0.96f));
	for (int repeat = 0; repeat < 4; ++repeat) {
		float a[7], b[7];
		cut_weights(warm, warm.select(data, r), a); // A different history reaches the same blend at once.
		cut_weights(cold, cold.select(data, r), b);
		for (int i = 0; i < 7; ++i) {
			CHECK(a[i] == reference[i]); // Bit-identical: a parked camera draws identical frames.
			CHECK(b[i] == reference[i]);
		}
	}
}
TEST_CASE("[GaussianSplatting][HLOD] cross-fade pairs need complete children and fit every cap, else the parent is drawn alone (S6)") {
	GaussianSplatHlodRuntimeData data;
	tree(data);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	r.crossfade = true;
	r.focal_pixels = 2.8; // Root in its band.
	uint8_t resident[7] = { 1, 1, 0, 1, 1, 1, 1 };
	r.resident = resident;
	r.resident_count = 7;
	auto missing = history.select(data, r);
	CHECK(missing.fade_pairs == 0); // A fade starts only when the children are complete.
	CHECK(missing.selected_count == 1);
	CHECK(history.selected_fade(0) == 1.0f);
	CHECK(history.demand_count() == 1); // The band already asks for the missing child (prefetch before the switch).
	r.resident = nullptr;
	r.splat_budget = 5; // Root (2) + children (2 + 2) = 6 does not fit.
	auto refused = history.select(data, r);
	CHECK(refused.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(refused.fade_pairs == 0);
	CHECK(refused.fade_refused == 1);
	CHECK(refused.fade_refused_by_records == 0); // The splat budget did.
	CHECK(refused.budget_bound);
	CHECK(refused.selected_count == 1);
	CHECK(history.selected_fade(0) == 1.0f);
	r.splat_budget = 6; // Exactly the pair.
	auto fits = history.select(data, r);
	CHECK(fits.fade_pairs == 1);
	CHECK(fits.selected_splats == 6);
	CHECK(fits.selected_count == 3);
	CHECK(fits.fade_refused_by_records == 0);
	{
		auto short_of_records = r;
		short_of_records.record_budget = 0.99 * fits.estimated_records / gs_hlod_runtime::kRecordAdmissionFactor;
		auto by_records = history.select(data, short_of_records);
		CHECK(by_records.fade_pairs == 0);
		CHECK(by_records.fade_refused == 1);
		CHECK(by_records.fade_refused_by_records == 1); // Only the records are missing: more of them would admit the pair.
		short_of_records.splat_budget = 5;
		auto by_both = history.select(data, short_of_records);
		CHECK(by_both.fade_refused == 1);
		CHECK(by_both.fade_refused_by_records == 0); // More records alone would not.
		history.select(data, r);
	}
	// Without the cross-fade the same pose keeps the threshold hysteresis: a cold history draws the root alone.
	gs_hlod_runtime::CutHistory hard;
	if (!hard.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	r.crossfade = false;
	auto plain = hard.select(data, r);
	CHECK(plain.selected_count == 1);
	CHECK(plain.fade_pairs == 0);
}

// S6b temporal fade. The synthetic tree with its parent links (the selector itself never reads them).
static void parented_tree(GaussianSplatHlodRuntimeData &r_data) {
	tree(r_data);
	for (int i = 1; i < 7; ++i) { r_data.nodes.write[i].topology.parent = uint32_t((i - 1) / 2); }
}
struct FadeRun {
	float max_step = 0.0f;
	bool covered = true;
	uint32_t fade_frames = 0;
	uint32_t snapped = 0;
	float last[7] = {};
};
static bool fade_step(gs_hlod_runtime::CutHistory &p_history, const GaussianSplatHlodRuntimeData &p_data,
		const gs_hlod_runtime::CutRequest &p_request, FadeRun &r_run, bool p_first) {
	const auto cut = p_history.select(p_data, p_request);
	if (cut.status != gs_hlod_runtime::CutHistory::COMPLETE) { return false; }
	float cur[7];
	cut_weights(p_history, cut, cur);
	// No leaf is ever covered less than once (an old node whose remaining weight falls below kFadeMinWeight is dropped:
	// at most one per level on a path), and no node is drawn above full opacity. A band pair inside a fading region can
	// cover a leaf more than twice for a few selections; over-coverage only adds layers of the same content.
	for (int leaf = 3; leaf < 7; ++leaf) {
		r_run.covered = r_run.covered && leaf_coverage(cur, leaf) >= 1.0f - 3.0f * gs_hlod_runtime::kFadeMinWeight;
	}
	for (int i = 0; i < 7; ++i) { r_run.covered = r_run.covered && cur[i] >= 0.0f && cur[i] <= 1.0f; }
	r_run.fade_frames += cut.fade_groups != 0 ? 1u : 0u;
	r_run.snapped += cut.fade_snapped;
	for (int i = 0; i < 7; ++i) {
		if (!p_first) { r_run.max_step = MAX(r_run.max_step, std::abs(cur[i] - r_run.last[i])); }
		r_run.last[i] = cur[i];
	}
	return true;
}
TEST_CASE("[GaussianSplatting][HLOD] a refinement target preserves mandatory bootstrap but cannot fund extra fades") {
	GaussianSplatHlodRuntimeData data;
	parented_tree(data); // The root costs 2, the first split 4, the leaves 16.
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	r.stationary_stream = true;
	r.refinement_record_limit = 2;
	r.record_budget = 2; // The admitted 80% cannot fund even the root.
	auto cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::BOOTSTRAP_INFEASIBLE);
	CHECK(cut.selected_count == 0);
	CHECK(cut.record_demand == doctest::Approx(2.0));
	r.record_budget = 2.5;
	cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(cut.selected_splats == 2);
	CHECK(cut.estimated_records == doctest::Approx(2.0));
	// Even a full admission cannot use the extra space for ordinary
	// refinement or a temporal blend back from a more detailed cut.
	history.invalidate();
	r.record_budget = 100;
	r.refinement_record_limit = 0;
	r.fade_frames = 4;
	cut = history.select(data, r);
	CHECK(cut.selected_splats == 16);
	r.refinement_record_limit = 2;
	cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(cut.selected_splats == 2);
	CHECK(cut.first_cap_refused_node == 0);
	CHECK(cut.fade_extra_splats == 0);
	CHECK(cut.fade_snapped == 1);
	// A root over the splat cap needs its cheapest complete child frontier.
	history.invalidate();
	data.nodes.write[0].topology.payload_count = 100;
	r.splat_budget = 16;
	r.record_budget = 4;
	cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::BOOTSTRAP_INFEASIBLE);
	CHECK(cut.record_demand == doctest::Approx(4.0));
	r.record_budget = 5;
	cut = history.select(data, r);
	CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(cut.selected_splats == 4);
	CHECK(cut.selected_count == 2);
}

// The last missing leaf arrives after the parent has been shown on its own. The
// other branch is already complete. No change in camera or budget triggers it.
TEST_CASE("[GaussianSplatting][HLOD] delayed detail replaces an out-of-range proxy with bounded temporal steps") {
	using namespace gs_hlod_runtime;
	GaussianSplatHlodRuntimeData data;
	parented_tree(data);
	auto &proxy = data.nodes.write[1].topology;
	proxy.flags = gs_hlod::NODE_KIND_MERGED;
	proxy.radius = 2.0f;
	data.nodes.write[2].topology.radius = 3.0f; // Already refined before the stationary prefix reaches the miss.
	auto r = request();
	r.focal_pixels = 48.0; // 2 * 48 / (10 + 2) = 8 px even at the farthest point.
	r.crossfade = true;
	r.fade_frames = 16;
	r.stationary_stream = true;
	r.page_splats = 4;
	r.page_budget = 8; // Seven one-page nodes and the placement reserve.
	uint8_t resident[7] = { 1, 1, 1, 1, 0, 1, 1 };
	r.resident = resident;
	r.resident_count = 7;
	CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	float previous[7];
	for (int k = 0; k < 18; ++k) {
		auto cut = history.select(data, r);
		CHECK(cut.status == CutHistory::COMPLETE);
		CHECK(cut.selected_splats == 10);
		CHECK(cut.fade_groups == 0);
		CHECK((history.diagnostic_flags(1) & CutHistory::MISS_DEMANDED) != 0);
		cut_weights(history, cut, previous);
		CHECK(previous[1] == 1.0f);
		CHECK(previous[3] == 0.0f);
		CHECK(previous[4] == 0.0f);
		CHECK(previous[5] == 1.0f);
		CHECK(previous[6] == 1.0f);
	}
	resident[4] = 1;
	const float live[] = { 0.25f, 0.75f, 1.0f, 1.0f, 1.0f };
	const float old[] = { 1.0f, 1.0f, 0.75f, 0.25f, 0.0f };
	for (int step = 0; step < 18; ++step) {
		// Moving back inside the calibrated range cannot revive the old side.
		if (step == 1) { r.camera.z = 14; }
		if (step == 2) { r.camera.z = 0; }
		const auto cut = history.select(data, r);
		CHECK(cut.status == CutHistory::COMPLETE);
		CHECK(cut.fade_groups == (step < 4 ? 1u : 0u));
		CHECK(cut.fade_snapped == 0);
		CHECK(cut.fade_extra_splats == (step < 4 ? 2u : 0u));
		CHECK(cut.selected_splats == 16 + cut.fade_extra_splats);
		CHECK(cut.estimated_records == doctest::Approx(double(cut.selected_splats)));
		float w[7];
		cut_weights(history, cut, w);
		CHECK(covered_once_to_twice(w));
		CHECK(w[1] == old[MIN(step, 4)]);
		CHECK(w[3] == live[MIN(step, 4)]);
		CHECK(w[4] == w[3]);
		CHECK(MAX(w[1], w[3]) == 1.0f);
		CHECK(w[5] == 1.0f);
		CHECK(w[6] == 1.0f);
		CHECK(w[1] <= previous[1]);
		CHECK(w[3] >= previous[3]);
		for (int i = 0; i < 7; ++i) {
			CHECK(std::abs(w[i] - previous[i]) <= 0.5f);
			previous[i] = w[i];
		}
	}
	CutHistory cold;
	if (!cold.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	float final[7];
	cut_weights(cold, cold.select(data, r), final);
	for (int i = 0; i < 7; ++i) { CHECK(previous[i] == final[i]); }
}

TEST_CASE("[GaussianSplatting][HLOD] delayed detail uses the far edge and preserves normal transitions") {
	using namespace gs_hlod_runtime;
	GaussianSplatHlodRuntimeData data;
	parented_tree(data);
	data.nodes.write[0].topology.flags = gs_hlod::NODE_KIND_MERGED;
	data.nodes.write[1].topology.flags = gs_hlod::NODE_KIND_SELECTED;
	data.nodes.write[1].topology.radius = 2.0f;
	data.nodes.write[2].topology.radius = 3.0f; // Higher priority on the budget-only arm.
	CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto first = [&](double p_focal, double p_tau, uint32_t p_frames, bool p_budget, bool p_intermediate, bool p_tight) {
		history.invalidate();
		auto r = request();
		r.crossfade = true;
		r.fade_frames = p_frames;
		r.focal_pixels = p_focal;
		r.tau_pixels = p_tau;
		uint8_t resident[7] = { 1, 1, 1, 1, 1, 1, 1 };
		r.resident = resident;
		r.resident_count = 7;
		if (p_budget) { r.splat_budget = 10; }
		else { resident[p_intermediate ? 1 : 4] = 0; }
		if (p_intermediate) { resident[4] = 0; }
		auto cut = history.select(data, r);
		CHECK(cut.status == CutHistory::COMPLETE);
		CHECK(cut.fade_groups == 0);
		CHECK(cut.selected_splats == (p_intermediate ? 2u : 10u));
		float start[7];
		cut_weights(history, cut, start);
		CHECK(start[p_intermediate ? 0 : 1] == 1.0f);
		CHECK(start[3] == 0.0f);
		CHECK(start[4] == 0.0f);
		CHECK(start[5] == (p_intermediate ? 0.0f : 1.0f));
		CHECK(start[6] == (p_intermediate ? 0.0f : 1.0f));
		if (p_budget) { r.splat_budget = 100; }
		else { resident[p_intermediate ? 1 : 4] = 1; }
		if (p_tight) { r.splat_budget = 16; }
		cut = history.select(data, r);
		CHECK(cut.status == CutHistory::COMPLETE);
		CHECK(cut.fade_snapped == (p_tight ? 1u : 0u));
		CHECK(cut.fade_groups == (p_tight ? 0u : 1u));
		float w[7];
		cut_weights(history, cut, w);
		CHECK(covered_once_to_twice(w));
		if (p_intermediate) {
			CHECK(w[0] == 1.0f);
			CHECK(w[1] == 0.125f);
			resident[4] = 1;
			cut = history.select(data, r);
			cut_weights(history, cut, w);
			CHECK(cut.fade_groups == 1);
			CHECK(w[0] == 1.0f);
			CHECK(w[1] == 0.0f);
		}
		return w[3];
	};
	CHECK(first(23.99, 1, 16, false, false, false) == 0.125f);
	CHECK(first(24, 1, 16, false, false, false) == 0.125f); // Far edge exactly 4 px.
	CHECK(first(24.01, 1, 16, false, false, false) > 0.125f);
	CHECK(first(30, 4, 16, false, false, false) == 0.125f); // Far edge at the upper band limit.
	CHECK(first(48, 1, 16, false, false, false) == 0.25f);
	CHECK(first(48, 1, 16, true, false, false) == 0.125f); // Only the budget changed.
	CHECK(first(48, 1, 16, false, true, false) == 0.25f); // Still part of the ordinary root fade.
	CHECK(first(48, 1, 16, false, false, true) == 1.0f); // No headroom, real snap.
	CHECK(first(48, 1, 3, false, false, false) == doctest::Approx(2.0 / 3.0));
	data.nodes.write[1].topology.radius = 20.0f; // Camera inside the bounding sphere.
	CHECK(first(48, 1, 16, false, false, false) == 0.125f);
}

TEST_CASE("[GaussianSplatting][HLOD] delayed detail keeps cover through the last step near the maximum rate") {
	using namespace gs_hlod_runtime;
	GaussianSplatHlodRuntimeData data;
	parented_tree(data);
	data.nodes.write[1].topology.flags = gs_hlod::NODE_KIND_MERGED;
	data.nodes.write[1].topology.radius = 2.0f;
	CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	for (bool change_length : { false, true }) {
		history.invalidate();
		auto r = request();
		r.fade_frames = 16;
		// Rate ~3.99 would drop the fourth old weight without the sample delay. At 1.265625
		// a direct caller shortening the duration still has a live group at age two.
		r.focal_pixels = change_length ? 27.0 : 47.94;
		uint8_t resident[7] = { 1, 1, 1, 1, 0, 1, 1 };
		r.resident = resident;
		r.resident_count = 7;
		auto cut = history.select(data, r);
		float w[7];
		cut_weights(history, cut, w);
		CHECK(w[1] == 1.0f);
		CHECK(w[3] == 0.0f);
		resident[4] = 1;
		for (int step = 1; step <= 5; ++step) {
			if (change_length && step == 2) { r.fade_frames = 4; }
			const float old = w[1], fine = w[3];
			cut = history.select(data, r);
			cut_weights(history, cut, w);
			CHECK(covered_once_to_twice(w));
			CHECK(w[1] <= old);
			CHECK(w[3] >= fine);
			CHECK(w[4] == w[3]);
			CHECK(MAX(w[1], w[3]) == 1.0f);
			if (change_length && step == 2) {
				CHECK(cut.fade_groups == 1);
				CHECK(w[1] == 1.0f); // Four selections clamp the rate to one, with no delay.
				CHECK(w[3] == 1.0f);
			}
			if (!change_length) {
				if (step == 4) {
					CHECK(w[1] > 0.25f);
					CHECK(w[1] < 0.26f);
					CHECK(cut.fade_extra_splats == 2);
				}
				CHECK(old - w[1] <= 0.5f);
				CHECK(w[3] - fine <= 0.5f);
			}
		}
		CHECK(w[1] == 0.0f);
		CHECK(w[3] == 1.0f);
	}
}

TEST_CASE("[GaussianSplatting][HLOD] temporal fade blends a budget-driven switch over fade_frames selections (S6b)") {
	GaussianSplatHlodRuntimeData data;
	parented_tree(data);
	for (const bool fading : { false, true }) {
		gs_hlod_runtime::CutHistory history;
		if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
		auto r = request();
		r.focal_pixels = 15.0; // Every interior node wants refinement (e = 6 and 3); only the budget decides.
		r.crossfade = fading;
		r.fade_frames = fading ? 12u : 0u;
		r.splat_budget = 3; // Root (2) only: its children (4) do not fit.
		FadeRun run;
		bool ok = true;
		for (int frame = 0; frame < 3; ++frame) { ok = ok && fade_step(history, data, r, run, frame == 0); }
		CHECK(run.last[0] == 1.0f);
		r.splat_budget = 40; // The budget opens at a parked camera: the root -> leaves switch (two levels at once).
		run.max_step = 0.0f;
		for (int frame = 0; frame < 20; ++frame) { ok = ok && fade_step(history, data, r, run, false); }
		CHECK(ok);
		CHECK(run.covered); // Root and leaves overlap during the blend; no leaf is ever covered less than once.
		CHECK(run.last[0] == 0.0f);
		for (int leaf = 3; leaf < 7; ++leaf) { CHECK(run.last[leaf] == 1.0f); }
		if (fading) {
			CHECK(run.max_step <= 2.0f / 12.0f + 1.0e-6f); // One fade_cover step per selection, never a jump.
			CHECK(run.fade_frames == 11); // 11 blended selections, then the leaves alone.
			CHECK(run.snapped == 0);
		} else {
			CHECK(run.max_step == 1.0f); // Red reference: the hard switch.
		}
	}
}
TEST_CASE("[GaussianSplatting][HLOD] temporal fade never uncovers a leaf through nested changes, converges, and is identical once parked (S6b)") {
	GaussianSplatHlodRuntimeData data;
	parented_tree(data);
	gs_hlod_runtime::CutHistory a, b;
	if (!a.reserve(7) || !b.reserve(7)) { FAIL("cut workspaces unavailable"); return; }
	auto r = request();
	r.crossfade = true;
	r.fade_frames = 12;
	FadeRun ra, rb;
	bool ok = true;
	// History a: a dolly in and out (1.5% per selection) across both bands. A band lasts about 15 selections, so
	// changes nest inside fading regions, regions subsume fading ones, and merges follow refinements on the way out.
	r.splat_budget = 40;
	int frame = 0;
	for (double f = 1.0; f < 12.0; f *= 1.015, ++frame) {
		r.focal_pixels = f;
		ok = ok && fade_step(a, data, r, ra, frame == 0);
	}
	for (double f = 12.0; f > 1.0; f /= 1.015, ++frame) {
		r.focal_pixels = f;
		ok = ok && fade_step(a, data, r, ra, false);
	}
	CHECK(ok);
	CHECK(ra.covered);
	CHECK(ra.snapped == 0);
	CHECK(ra.fade_frames > 0);
	// A nested change inside a fading region joins its live side, which can still be partly drawn: bounded, well below
	// the full step of 1 a hard switch makes.
	CHECK(ra.max_step < 0.5f);
	// Park both histories at one pose (b never moved). After fade_frames selections they draw identical weights, and
	// every later selection repeats them bit for bit (the static-frame oracle).
	r.focal_pixels = 5.6;
	for (int k = 0; k < 13; ++k) {
		ok = ok && fade_step(a, data, r, ra, false);
		ok = ok && fade_step(b, data, r, rb, k == 0);
	}
	float parked[7];
	for (int i = 0; i < 7; ++i) {
		parked[i] = ra.last[i];
		CHECK(ra.last[i] == rb.last[i]);
	}
	for (int k = 0; k < 5; ++k) {
		ok = ok && fade_step(a, data, r, ra, false);
		for (int i = 0; i < 7; ++i) { CHECK(ra.last[i] == parked[i]); }
	}
	CHECK(ok);
}
TEST_CASE("[GaussianSplatting][HLOD] temporal fade never coarsens the cut, draws old nodes from its headroom and snaps what does not fit (S6b)") {
	GaussianSplatHlodRuntimeData data;
	parented_tree(data);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	r.focal_pixels = 15.0;
	r.fade_frames = 12;
	r.splat_budget = 3;
	history.select(data, r); // The root alone.
	// 40 splats: the cut refines to the four leaves (16), as without the fade. The old root (2) fits on top: a fade.
	r.splat_budget = 40;
	auto blended = history.select(data, r);
	CHECK(blended.fade_groups == 1);
	CHECK(blended.fade_snapped == 0);
	CHECK(blended.fade_extra_splats == 2);
	CHECK(blended.selected_splats == 18);
	for (int k = 0; k < 12; ++k) { history.select(data, r); } // The fade completes: the leaves alone.
	// 10 splats: the cut is {2, 3, 4} (10 splats, exactly the cap, and exactly the cut a history without the fade
	// selects). Merging leaves 5 and 6 back into node 2 would draw them (8) on top: 18 > 10, so that region switches at
	// once, counted, and only the cut is drawn.
	r.splat_budget = 10;
	auto snapped = history.select(data, r);
	gs_hlod_runtime::CutHistory plain;
	if (!plain.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto no_fade = r;
	no_fade.fade_frames = 0;
	const auto reference = plain.select(data, no_fade);
	CHECK(snapped.fade_snapped == 1);
	CHECK(snapped.fade_groups == 0);
	CHECK(snapped.fade_extra_splats == 0);
	CHECK(snapped.selected_splats == reference.selected_splats);
	CHECK(snapped.selected_count == reference.selected_count);
	CHECK(snapped.selected_count == 3);
	for (uint32_t i = 0; i < snapped.selected_count; ++i) {
		CHECK(history.selected_node(i) == plain.selected_node(i));
		CHECK(history.selected_fade(i) == 1.0f);
	}
}
// Thread 4677949866. A spread tree: root 0 at x = 0, interiors 1 and 2 at x = -3 and +3, leaves beside them. The plane
// x <= 0 sees the root and the left branch only; without it everything is visible.
static void spread_tree(GaussianSplatHlodRuntimeData &r_data) {
	parented_tree(r_data);
	const float x_of[7] = { 0.0f, -3.0f, 3.0f, -3.5f, -2.5f, 2.5f, 3.5f };
	for (int i = 0; i < 7; ++i) {
		auto &n = r_data.nodes.write[i];
		n.bounds_center = Vector3(x_of[i], 0, -10);
		n.topology.radius = i == 0 ? 4.0f : (i < 3 ? 1.0f : 0.5f);
	}
	r_data.prepare_placement_reserve();
}
static void left_half(gs_hlod_runtime::CutRequest &r_request, bool p_on) {
	r_request.frustum_enabled = p_on;
	r_request.frustum[0] = Plane(Vector3(1, 0, 0), 0);
	for (int p = 1; p < 6; ++p) { r_request.frustum[p] = Plane(Vector3(0, 1, 0), 1.0e6); }
}
TEST_CASE("[GaussianSplatting][HLOD] temporal merge from a frustum-filtered cut keeps a newly exposed branch fully opaque (S6b)") {
	GaussianSplatHlodRuntimeData data;
	spread_tree(data);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	r.fade_frames = 12;
	left_half(r, true);
	// Root error 4 x 4 / (10 - 4) = 2.7 > 1.25 x tau: refined. Node 1: 2 x 4 / (sqrt(109) - 1) = 0.77: not refined. Node 2
	// is outside the plane, so the drawn cut is {1} alone.
	r.focal_pixels = 4.0;
	for (int k = 0; k < 14; ++k) { history.select(data, r); }
	float w[7];
	auto parked = history.select(data, r);
	cut_weights(history, parked, w);
	CHECK(parked.selected_count == 1);
	CHECK(w[1] == 1.0f);
	// Dolly out: root error 4 x 1 / 6 = 0.67 < tau, it no longer refines. A merge to the root whose old configuration is {1}.
	r.focal_pixels = 1.0;
	auto merge = history.select(data, r);
	cut_weights(history, merge, w);
	CHECK(merge.fade_groups == 1);
	CHECK(w[1] == 1.0f); // The old child keeps full weight for the first half of the fade.
	CHECK(w[0] > 0.0f);
	CHECK(w[0] < 1.0f); // The visible region is covered by the old child, so the root fades in over it.
	// Pan: the right branch comes into view mid-fade. No old member covers it, so the root, the only node drawing it,
	// must be fully opaque there.
	left_half(r, false);
	auto pan = history.select(data, r);
	cut_weights(history, pan, w);
	CHECK(pan.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(w[0] == 1.0f);
	for (int leaf = 5; leaf < 7; ++leaf) { CHECK(leaf_coverage(w, leaf) >= 1.0f); }
	for (int leaf = 3; leaf < 5; ++leaf) { CHECK(leaf_coverage(w, leaf) >= 1.0f); }
	for (int i = 0; i < 7; ++i) { CHECK(w[i] <= 1.0f); }
	// The old left child still fades out over it: the region that was covered keeps blending, no pop.
	CHECK(w[1] > 0.0f);
	// Control: a pan that exposes nothing new keeps the root fading (the fix is not a blanket snap).
	gs_hlod_runtime::CutHistory control;
	if (!control.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	left_half(r, true);
	r.focal_pixels = 4.0;
	for (int k = 0; k < 15; ++k) { control.select(data, r); }
	r.focal_pixels = 1.0;
	control.select(data, r);
	auto still = control.select(data, r);
	cut_weights(control, still, w);
	CHECK(w[0] < 1.0f);
	CHECK(w[1] == 1.0f);
}

// One-route PR-9: the orthographic metric. focal_pixels is the view's pixels per metre (viewport height / ortho size), the
// screen error is geometric_error x focal_pixels whatever the distance, and the cut is monotone in the ortho size: a
// larger size shows fewer pixels per metre and never a finer cut.
TEST_CASE("[GaussianSplatting][HLOD] orthographic cut: error from pixels per metre, distance-free and monotone in the ortho size") {
	GaussianSplatHlodRuntimeData data;
	tree(data); // root error 4, interiors 2, leaves 0; every node at z = -10
	auto ortho_cut = [&](double p_ortho_size, const Vector3 &p_camera, uint32_t &r_count) {
		gs_hlod_runtime::CutHistory history;
		if (!history.reserve(7)) { return false; }
		auto r = request();
		r.orthographic = true;
		r.focal_pixels = 64.0 / p_ortho_size; // a 64 px high viewport
		r.camera = p_camera;
		const auto result = history.select(data, r);
		r_count = result.selected_count;
		return result.status == gs_hlod_runtime::CutHistory::COMPLETE;
	};
	// Exact thresholds (tau = 1): root error 4 x f, interior error 2 x f.
	uint32_t count = 0;
	CHECK((ortho_cut(64.0 / 0.2, Vector3(), count) && count == 1)); // f = 0.2: root 0.8 <= tau, the root alone
	CHECK((ortho_cut(64.0 / 0.4, Vector3(), count) && count == 2)); // f = 0.4: root 1.6 > tau, interiors 0.8: two nodes
	CHECK((ortho_cut(64.0 / 1.0, Vector3(), count) && count == 4)); // f = 1: interiors 2 > tau: the four leaves
	// Distance-free: the same cut 1 km further back along the view axis (perspective would show only the root there).
	CHECK((ortho_cut(64.0 / 0.4, Vector3(0, 0, 1000), count) && count == 2));
	{
		gs_hlod_runtime::CutHistory history;
		if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
		auto r = request();
		r.focal_pixels = 0.4;
		r.camera = Vector3(0, 0, 1000);
		CHECK(history.select(data, r).selected_count == 1); // the perspective metric falls with the distance
	}
	// Monotone in the ortho size, and the sweep discriminates (it sees more than one cut).
	uint32_t previous = UINT32_MAX;
	uint32_t distinct = 0;
	for (double size = 8.0; size <= 2048.0; size *= 2.0) {
		if (!ortho_cut(size, Vector3(), count)) { FAIL("no complete orthographic cut at size ", size); return; }
		CHECK_MESSAGE(count <= previous, "size ", size, ": ", count, " nodes after ", previous);
		distinct += count != previous ? 1u : 0u;
		previous = count;
	}
	CHECK(distinct >= 3);
}

// #1450: the resolution limit (CutRequest::resolvable_pixels). tree() at 10 m: interior splats 0.6 m wide (3 sigma
// diameter), leaf splats 0.3 m. Geometric errors are 4 and 2 m, so without the limit every focal length here takes the leaves.
static void sized_tree(GaussianSplatHlodRuntimeData &r_data) {
	tree(r_data);
	for (int i = 0; i < 7; ++i) {
		const double d = i < 3 ? 0.6 : 0.3;
		r_data.nodes.write[i].footprint = d * d * double(r_data.nodes[i].topology.payload_count);
	}
}
static double focal_for_leaf_pixels(double p_pixels) { return p_pixels * 10.0 / 0.3; }
TEST_CASE("[GaussianSplatting][HLOD] the cut does not refine into splats below the resolution limit, and takes them above it (#1450)") {
	using namespace gs_hlod_runtime;
	GaussianSplatHlodRuntimeData data;
	sized_tree(data);
	auto cut_size = [&](double p_leaf_pixels, double p_limit, bool p_crossfade = false) -> uint32_t {
		CutHistory history;
		if (!history.reserve(7)) { return 0; }
		auto r = request();
		r.resolvable_pixels = p_limit;
		r.crossfade = p_crossfade;
		r.focal_pixels = focal_for_leaf_pixels(p_leaf_pixels);
		const auto cut = history.select(data, r);
		return cut.status == CutHistory::COMPLETE && cut.fade_pairs == 0 ? cut.selected_count : 0;
	};
	const double limit = kResolvableSplatPixels;
	for (const bool crossfade : { false, true }) {
		CHECK(cut_size(0.9 * limit, 0.0, crossfade) == 4); // Without the limit: the leaves.
		CHECK(cut_size(0.9 * limit, limit, crossfade) == 2); // Leaf splats below it: the interiors, 1.8 limits wide.
		CHECK(cut_size(0.45 * limit, limit, crossfade) == 1); // Interior splats below it too: the root.
		CHECK(cut_size(1.3 * limit, limit, crossfade) == 4); // Above the band: the leaves.
	}
	// The largest child decides: one child the view can resolve is enough. Interior 2 (leaves 5, 6) keeps its own level.
	data.nodes.write[4].footprint *= 4.0;
	CHECK(cut_size(0.9 * limit, limit) == 3);
	data.nodes.write[4].footprint /= 4.0;
	// Children without a payload say nothing about a splat size: the geometric error alone decides.
	for (int i = 3; i < 7; ++i) { data.nodes.write[i].topology.payload_count = 0; }
	CHECK(cut_size(0.9 * limit, limit) == 4);
}
TEST_CASE("[GaussianSplatting][HLOD] a resolution limit the splats stay above leaves the cut, its fades and its demand unchanged (#1450)") {
	using namespace gs_hlod_runtime;
	GaussianSplatHlodRuntimeData data;
	tree(data);
	for (int i = 0; i < 7; ++i) { data.nodes.write[i].footprint = 1.0e6 * double(data.nodes[i].topology.payload_count); }
	CutHistory plain, limited;
	if (!plain.reserve(7) || !limited.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	r.crossfade = true;
	r.fade_frames = 4;
	r.record_budget = 1.0e15;
	uint32_t fading = 0;
	for (double f = 1.0; f < 20.0; f *= 1.01) { // Both geometric bands, as dolly_max_step().
		r.focal_pixels = f;
		r.resolvable_pixels = 0.0;
		const auto a = plain.select(data, r);
		r.resolvable_pixels = kResolvableSplatPixels;
		const auto b = limited.select(data, r);
		if (a.status != CutHistory::COMPLETE || a.selected_count != b.selected_count) { FAIL("the cuts differ at focal length ", f); return; }
		fading += a.fade_pairs;
		for (uint32_t i = 0; i < a.selected_count; ++i) {
			CHECK(plain.selected_node(i) == limited.selected_node(i));
			CHECK(plain.selected_fade(i) == limited.selected_fade(i));
		}
	}
	CHECK(fading != 0);
}
TEST_CASE("[GaussianSplatting][HLOD] a parked camera at the resolution limit holds one cut, and a dolly crosses it as a blend (#1450)") {
	using namespace gs_hlod_runtime;
	GaussianSplatHlodRuntimeData data;
	sized_tree(data);
	const double limit = kResolvableSplatPixels;
	for (const bool crossfade : { false, true }) {
		uint32_t band_poses = 0;
		for (double px = 0.95 * limit; px < 1.35 * limit; px += 0.01 * limit) {
			float settled[2][7] = {};
			for (int from_near = 0; from_near < 2; ++from_near) {
				CutHistory history;
				if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
				auto r = request();
				r.resolvable_pixels = limit;
				r.crossfade = crossfade;
				r.focal_pixels = focal_for_leaf_pixels(from_near ? 3.0 * limit : 0.8 * limit);
				CHECK(history.select(data, r).selected_count == (from_near ? 4u : 2u));
				r.focal_pixels = focal_for_leaf_pixels(px);
				for (int repeat = 0; repeat < 8; ++repeat) {
					const auto cut = history.select(data, r);
					float w[7];
					cut_weights(history, cut, w);
					CHECK(covered_once_to_twice(w));
					for (int i = 0; i < 7; ++i) {
						if (repeat == 0) { settled[from_near][i] = w[i]; }
						CHECK_MESSAGE(w[i] == settled[from_near][i], "leaf splats of ", px, " px, node ", i, " changed in frame ", repeat);
					}
				}
			}
			const bool same = std::equal(settled[0], settled[0] + 7, settled[1]);
			if (crossfade) { CHECK(same); } // A function of the camera only.
			band_poses += (crossfade ? settled[0][1] < 1.0f && settled[0][1] > 0.0f : !same) ? 1u : 0u;
		}
		CHECK_MESSAGE(band_poses >= 10, "the sweep met the band at ", band_poses, " poses only");
	}
	// The dolly: no node's weight jumps while the leaf splats grow through the limit.
	CutHistory history;
	if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
	auto r = request();
	r.resolvable_pixels = limit;
	r.crossfade = true;
	float prev[7] = {}, w[7];
	float step = 0.0f;
	for (double px = 0.8 * limit; px < 1.5 * limit; px *= 1.002) {
		r.focal_pixels = focal_for_leaf_pixels(px);
		cut_weights(history, history.select(data, r), w);
		for (int i = 0; px > 0.8 * limit && i < 7; ++i) { step = MAX(step, std::abs(w[i] - prev[i])); }
		std::copy(w, w + 7, prev);
	}
	CHECK(w[3] == 1.0f);
	CHECK(w[1] == 0.0f);
	CHECK_MESSAGE(step < 0.1f, "largest step of a weight: ", step);
}
TEST_CASE("[GaussianSplatting][HLOD] an orthographic view applies the resolution limit in its pixels per metre, and an invalid limit is refused (#1450)") {
	using namespace gs_hlod_runtime;
	GaussianSplatHlodRuntimeData data;
	sized_tree(data);
	for (const double z : { 0.0, 1000.0 }) { // Distance-free.
		for (const double px : { 0.9, 1.3 }) {
			CutHistory history;
			if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
			auto r = request();
			r.orthographic = true;
			r.camera = Vector3(0, 0, z);
			r.resolvable_pixels = kResolvableSplatPixels;
			r.focal_pixels = px * kResolvableSplatPixels / 0.3;
			CHECK(history.select(data, r).selected_count == (px < 1.0 ? 2u : 4u));
		}
	}
	for (const double bad : { -1.0, std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity() }) {
		CutHistory history;
		if (!history.reserve(7)) { FAIL("cut workspace unavailable"); return; }
		auto r = request();
		r.resolvable_pixels = bad;
		CHECK(history.select(data, r).status == CutHistory::INVALID);
	}
}
// #1450 on the stationary walk (ADR 6.4, #1758): a parked streamed view walks its own fixed order, and it must not refine
// into, or ask for, splats below the limit either. The same cuts as the first #1450 case; leaves 3 and 4 are missing, so a
// walk that still wanted them would request them.
TEST_CASE("[GaussianSplatting][HLOD] a stationary streamed view applies the resolution limit to its walk and to its demand (#1450)") {
	using namespace gs_hlod_runtime;
	GaussianSplatHlodRuntimeData data;
	sized_tree(data);
	const double limit = kResolvableSplatPixels;
	for (const bool crossfade : { false, true }) {
		for (const bool leaves_resident : { true, false }) {
			uint8_t resident[7] = { 1, 1, 1, uint8_t(leaves_resident), uint8_t(leaves_resident), 1, 1 };
			auto walk = [&](double p_leaf_pixels, double p_limit, uint32_t &r_demand) -> uint32_t {
				CutHistory history;
				if (!history.reserve(7)) { return 0; }
				auto r = request();
				r.stationary_stream = true;
				r.page_splats = 4;
				r.page_budget = 20;
				r.resident = resident;
				r.resident_count = 7;
				r.crossfade = crossfade;
				r.resolvable_pixels = p_limit;
				r.focal_pixels = focal_for_leaf_pixels(p_leaf_pixels);
				const auto cut = history.select(data, r);
				r_demand = history.demand_count();
				return cut.status == CutHistory::COMPLETE && cut.fade_pairs == 0 ? cut.selected_count : 0;
			};
			uint32_t demand = 0;
			// Premise: without the limit the walk wants the leaves, and asks for those it lacks.
			CHECK(walk(0.9 * limit, 0.0, demand) == (leaves_resident ? 4u : 2u));
			CHECK((demand != 0) == !leaves_resident);
			CHECK(walk(0.9 * limit, limit, demand) == 2); // Leaf splats below it: the interiors, and nothing is requested.
			CHECK(demand == 0);
			CHECK(walk(0.45 * limit, limit, demand) == 1); // Interior splats below it too: the root.
			CHECK(demand == 0);
			CHECK(walk(1.3 * limit, limit, demand) == (leaves_resident ? 4u : 2u)); // Above the band: the leaves again.
			CHECK((demand != 0) == !leaves_resident);
		}
	}
}
// #1754: the estimate of a node against its records in close views, counted splat by splat: the tiles that each splat's 3-sigma
// ellipse touches, times the part of its box in the image, with the depth floor of tile_binning.glsl. One node of 80 x 80 thin square splats on a surface; the camera looks at a point on it.
namespace {
struct CloseView {
	gs_hlod_runtime::CutRequest request;
	Basis basis;
	double width = 1920.0, height = 1080.0;
	CloseView(const Vector3 &p_target, const Vector3 &p_euler, double p_distance, double p_fov, double p_ortho_height) {
		basis = Basis::from_euler(p_euler);
		request = sphere_request();
		request.camera = p_target + basis.get_column(2) * real_t(p_distance);
		Projection p;
		request.orthographic = p_ortho_height > 0.0;
		if (request.orthographic) {
			p.set_orthogonal(real_t(p_ortho_height), 16.0f / 9.0f, 0.01f, 500.0f);
			request.focal_pixels = height / p_ortho_height;
		} else {
			p.set_perspective(real_t(p_fov), 16.0f / 9.0f, 0.01f, 500.0f);
			request.focal_pixels = height * 0.5 / std::tan(Math::deg_to_rad(p_fov) * 0.5);
		}
		const Vector<Plane> planes = p.get_projection_planes(Transform3D(basis, request.camera));
		for (int i = 0; i < 6; ++i) { request.frustum[i] = planes[i]; }
		request.frustum_enabled = true;
		request.tau_pixels = 1e30;
		request.node_budget = 1;
		request.splat_budget = 1000000;
		request.record_budget = 1e30;
	}
	double records(const Vector3 &p_center, const Vector3 *p_half_axes) const { // Of one splat; the half axes are three sigma long.
		const Vector3 v = basis.xform_inv(p_center - request.camera);
		const double depth = -double(v.z), sigma = double(MAX(p_half_axes[0].length(), p_half_axes[1].length())) / 3.0;
		if (!request.orthographic && depth < 0.05) { return 0.0; } // The near plane.
		const double floored = MAX(depth, MAX(0.02, 0.5 * sigma)), scale = request.focal_pixels / (request.orthographic ? 1.0 : floored);
		double xx = 9.0 * 0.3, yy = 9.0 * 0.3, xy = 0.0; // The low-pass filter.
		for (int k = 0; k < 3; ++k) {
			const Vector3 h = basis.xform_inv(p_half_axes[k]);
			const double x = (double(h.x) + (request.orthographic ? 0.0 : double(h.z) * double(v.x) / floored)) * scale;
			const double y = (double(h.y) + (request.orthographic ? 0.0 : double(h.z) * double(v.y) / floored)) * scale;
			xx += x * x;
			yy += y * y;
			xy += x * y;
		}
		const double half[2] = { std::sqrt(xx), std::sqrt(yy) }, size[2] = { width, height };
		double tiles = 1.0 + 2.0 * (half[0] + half[1]) / 16.0 + Math::PI * std::sqrt(MAX(0.0, xx * yy - xy * xy)) / 256.0;
		for (int a = 0; a < 2; ++a) {
			const double middle = size[a] * 0.5 + double(v[a]) * request.focal_pixels / (request.orthographic ? 1.0 : depth);
			if (middle + half[a] <= 0.0 || middle - half[a] >= size[a]) { return 0.0; }
			tiles *= (MIN(middle + half[a] + 8.0, size[a]) - MAX(middle - half[a] - 8.0, 0.0)) / (2.0 * half[a] + 16.0);
		}
		return tiles;
	}
};
struct CloseSurface {
	GaussianSplatHlodRuntimeData data;
	std::vector<Vector3> centers;
	Vector3 half_axes[3];
	// A 2 x 2 m piece through the origin with the given normal; the splats overlap about six times.
	explicit CloseSurface(const Vector3 &p_normal) {
		constexpr int SIDE = 80;
		const Vector3 n = p_normal.normalized(), u = n.cross(std::fabs(n.y) < 0.9 ? Vector3(0, 1, 0) : Vector3(1, 0, 0)).normalized(), v = n.cross(u);
		const real_t half = 0.5f * std::sqrt(6.0f) * 2.0f / SIDE; // Three sigma.
		half_axes[0] = u * half;
		half_axes[1] = v * half;
		half_axes[2] = n * half * 0.1f;
		Vector3 reach, low(1e9, 1e9, 1e9), high(-1e9, -1e9, -1e9);
		for (int a = 0; a < 3; ++a) { reach[a] = Vector3(half_axes[0][a], half_axes[1][a], half_axes[2][a]).length(); }
		for (int i = 0; i < SIDE * SIDE; ++i) {
			const Vector3 c = u * ((i % SIDE + 0.5f) * 2.0f / SIDE - 1.0f) + v * ((i / SIDE + 0.5f) * 2.0f / SIDE - 1.0f);
			centers.push_back(c);
			low = low.min(c - reach);
			high = high.max(c + reach);
		}
		data.nodes.resize(1);
		auto &node = data.nodes.write[0];
		node.topology.payload_count = SIDE * SIDE;
		node.topology.aabb_min = low;
		node.topology.aabb_max = high;
		node.topology.radius = 1.42f + half * 1.42f;
		node.footprint = double(SIDE) * SIDE * 4.0 * half * half;
		data.prepare_placement_reserve();
	}
	double counted(const CloseView &p_view) const {
		double sum = 0.0;
		for (const Vector3 &c : centers) { sum += p_view.records(c, half_axes); }
		return sum;
	}
	double estimated(const CloseView &p_view) const {
		gs_hlod_runtime::CutHistory history;
		if (!history.reserve(1)) { return -1.0; }
		const auto cut = history.select(data, p_view.request);
		return cut.status == gs_hlod_runtime::CutHistory::COMPLETE ? cut.estimated_records : -1.0;
	}
};
} // namespace
TEST_CASE("[GaussianSplatting][HLOD] close to a surface the record estimate follows what the image shows, and never falls below 0.8 of it (#1754)") {
	struct Case { const char *name; Vector3 normal, euler; };
	const Case cases[] = {
		{ "wall, head on", Vector3(0, 0, 1), Vector3(0, 0, 0) },
		{ "wall, from the side", Vector3(0, 0, 1), Vector3(-0.2f, 1.1f, 0) },
		{ "ground, from above", Vector3(0, 1, 0), Vector3(-1.2f, 0.4f, 0) },
		{ "ground, along it", Vector3(0, 1, 0), Vector3(-0.15f, 0.4f, 0) },
		{ "wall at 45 degrees", Vector3(1, 0, 1), Vector3(-0.3f, 0.7f, 0) },
		{ "slanted roof", Vector3(1, 2, 1), Vector3(-0.6f, 0.3f, 0) },
	};
	for (const Case &c : cases) {
		const CloseSurface surface(c.normal);
		for (const double size : { 8.0, 3.0, 1.0, 0.3, 0.15 }) { // Metres of image height at the surface.
			for (const double fov : { 0.0, 4.0, 60.0, 100.0 }) { // 0: orthographic.
				for (const Vector3 &target : { Vector3(), surface.centers[80 * 60 + 15] }) {
					const double distance = fov > 0.0 ? size * 0.5 / std::tan(Math::deg_to_rad(fov) * 0.5) : 10.0;
					const CloseView view(target, c.euler, distance, fov, fov > 0.0 ? 0.0 : size);
					const double counted = surface.counted(view), estimated = surface.estimated(view);
					INFO(String(c.name), " size ", size, " fov ", fov, " counted ", counted, " estimated ", estimated);
					CHECK(counted > 0.0);
					CHECK(estimated >= 0.8 * counted);
					// The price of the whole node is up to 140 times too high here.
					if (size <= 0.3) { CHECK(estimated <= 8.0 * counted); }
				}
			}
		}
	}
}
TEST_CASE("[GaussianSplatting][HLOD] a close orthographic view draws the finest level, where the price of the whole nodes drew nothing (#1754)") {
	// A ground of 64 x 64 m: root, four quarters and sixteen leaves of 16 m, ten layers of splats each.
	GaussianSplatHlodRuntimeData data;
	data.nodes.resize(21);
	for (int i = 0; i < 21; ++i) {
		auto &n = data.nodes.write[i];
		const int level = i == 0 ? 0 : (i < 5 ? 1 : 2), first = level == 0 ? 0 : (level == 1 ? 1 : 5), per_side = 1 << level;
		// Children follow their parent: leaf 5 + 4 p + c lies in quarter p.
		const int index = i - first;
		const int x = level == 2 ? ((index / 4) % 2) * 2 + index % 2 : index % 2, z = level == 2 ? (index / 8) * 2 + (index % 4) / 2 : index / 2;
		const real_t side = 64.0f / per_side;
		n.bounds_center = Vector3((x + 0.5f) * side - 32.0f, 0, (z + 0.5f) * side - 32.0f);
		n.topology.aabb_min = Vector3(-side * 0.5f, -0.05f, -side * 0.5f);
		n.topology.aabb_max = -n.topology.aabb_min;
		n.topology.radius = side * 0.7072f + 0.05f;
		n.topology.payload_count = 10000;
		n.topology.geometric_error = level == 0 ? 0.4f : (level == 1 ? 0.2f : 0.0f);
		n.footprint = 10.0 * side * side;
		if (level < 2) { n.topology.first_child = level == 0 ? 1 : 5 + 4 * (i - 1); n.topology.child_count = 4; }
	}
	data.prepare_placement_reserve();
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(21)) { FAIL("cut workspace unavailable"); return; }
	for (const double height : { 40.0, 10.0, 2.0, 0.5 }) {
		INFO("height ", height);
		CloseView view(Vector3(3, 0, 5), Vector3(-0.8f, 0.3f, 0), 60.0, 0.0, height);
		view.request.tau_pixels = 1.0;
		view.request.record_budget = 1000000.0;
		view.request.node_budget = 21;
		history.invalidate();
		const auto cut = history.select(data, view.request);
		CHECK(cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
		CHECK_FALSE(cut.budget_bound);
		CHECK(cut.selected_count > 0);
		for (uint32_t i = 0; i < cut.selected_count; ++i) { CHECK(history.selected_node(i) >= 5); }
	}
}
TEST_CASE("[GaussianSplatting][HLOD] the record estimate moves without steps when a node leaves the image, passes the camera or is looked around in (#1754)") {
	const CloseSurface surface(Vector3(0, 1, 0));
	auto smooth = [&](const char *p_what, int p_steps, auto p_view) {
		double previous = 0.0, top = 0.0, widest = 0.0, least = 1e30;
		for (int i = 0; i <= p_steps; ++i) {
			CloseView view = p_view(double(i) / p_steps);
			view.request.frustum_enabled = false; // Culling removes the node at its ball; the price itself is looked at here.
			const double e = surface.estimated(view);
			least = MIN(least, e);
			if (i > 0) { widest = MAX(widest, std::fabs(e - previous)); }
			top = MAX(top, e);
			previous = e;
		}
		INFO(String(p_what), " least ", least, " widest step ", widest, " of ", top);
		CHECK(top > 6400.0);
		CHECK(widest < 0.02 * top);
		return least / top;
	};
	CHECK(smooth("sideways, perspective", 4000, [](double t) { return CloseView(Vector3(real_t(-6.0 + 12.0 * t), 0, 0), Vector3(-0.5f, 0, 0), 0.6, 60.0, 0.0); }) == 0.0); // Out of the image: free.
	CHECK(smooth("sideways, orthographic", 4000, [](double t) { return CloseView(Vector3(real_t(-4.0 + 8.0 * t), 0, 0), Vector3(-0.5f, 0, 0), 9.0, 0.0, 1.0); }) == 0.0); // Out of the image: free.
	CHECK(smooth("over it and past", 4000, [](double t) { return CloseView(Vector3(0.3f, 0, real_t(6.0 - 12.0 * t)), Vector3(-0.3f, 0, 0), 0.5, 75.0, 0.0); }) == 0.0); // Out of the image: free.
	smooth("turning on it", 4000, [](double t) { return CloseView(Vector3(0.2f, 0.3f, 0.1f), Vector3(-0.3f, real_t(6.2831853 * t), 0), 0.0, 75.0, 0.0); });
	smooth("zooming in", 4000, [](double t) { return CloseView(Vector3(), Vector3(-0.5f, 0.3f, 0), 9.0, 0.0, 10.0 * std::pow(0.01, t)); });
}
TEST_CASE("[GaussianSplatting][HLOD] a displacement margin never lowers the price of the part of a node in the image (#1754)") {
	CloseSurface surface(Vector3(0, 1, 0));
	auto &node = surface.data.nodes.write[0];
	const auto rest = node;
	for (const double size : { 3.0, 1.0, 0.3 }) {
		for (const double fov : { 0.0, 60.0 }) {
			const CloseView view(Vector3(0.9f, 0, 0), Vector3(-0.5f, 0.3f, 0), fov > 0.0 ? size * 0.866 : 10.0, fov, fov > 0.0 ? 0.0 : size);
			node = rest;
			const double before = surface.estimated(view);
			CloseView whole = view; // Without planes nothing is known about the image: the price of the whole node.
			for (Plane &plane : whole.request.frustum) { plane = Plane(); }
			whole.request.frustum_enabled = false;
			CHECK(before <= surface.estimated(whole) * (fov > 0.0 ? 2.0 : 1.0)); // The view angle factor is missing in it.
			if (size < 1.0 && fov == 0.0) { CHECK(before < 0.2 * surface.estimated(whole)); }
			for (const float margin : { 0.01f, 0.3f, 2.0f }) { // As ViewSet::prepare_displacement_bounds() builds the copy.
				INFO("size ", size, " fov ", fov, " margin ", margin);
				node.topology.radius = rest.topology.radius + std::sqrt(3.0f) * margin;
				node.topology.aabb_min = rest.topology.aabb_min - Vector3(margin, margin, margin);
				node.topology.aabb_max = rest.topology.aabb_max + Vector3(margin, margin, margin);
				node.footprint_inflation = gs_hlod_runtime::inflated_radius_footprint_scale(rest.topology.radius, node.topology.radius);
				node.footprint = rest.footprint * node.footprint_inflation;
				CHECK(surface.estimated(view) >= before * 0.999);
			}
		}
	}
}
}
