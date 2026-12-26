extern "C" int test_hlod_view_set_cpp_force_link() { return 0; }
#include "test_macros.h"
#include "../lod/hlod_view_set.h"
#include "../lod/hlod_node_residency.h"
#include "../renderer/hlod_node_streamer.h"
#include "../core/gaussian_splat_world.h"
#include "../renderer/render_frame_context_manager.h"
#include "../renderer/hlod_budget_classes.h"
#include "../renderer/hlod_world_instances.h"
#include "../io/gaussian_splat_world_io.h"
#include "core/io/dir_access.h"
#include "core/os/os.h"
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>

// ADR 14.1 / 14.2 / 6.9: stable node identity, per-view cuts and one shared residency budget. CPU only.
namespace TestHlodViewSet {
using namespace gs_hlod_runtime;

// Semantic binary tree: 0 root; 1,2 interiors (x = -2, +2); 3..6 leaves (x = -3,-1,1,3).
// `perm[slot]` is the semantic node stored at array slot `slot`; children stay contiguous, so a
// permuted array is a valid reordering (siblings swapped) of the same hierarchy.
static Ref<GaussianSplatHlodRuntimeData> make_tree(const uint32_t p_perm[7], uint64_t p_revision = 7, int64_t p_atlas_shift = 0) {
	Ref<GaussianSplatHlodRuntimeData> data;
	data.instantiate();
	data->source_revision = p_revision;
	data->nodes.resize(7);
	uint32_t slot_of[7];
	for (uint32_t s = 0; s < 7; ++s) { slot_of[p_perm[s]] = s; }
	const float x_of[7] = { 0, -2, 2, -3, -1, 1, 3 };
	for (uint32_t slot = 0; slot < 7; ++slot) {
		const uint32_t sem = p_perm[slot];
		auto &n = data->nodes.write[slot];
		n.bounds_center = Vector3(x_of[sem], 0, 0);
		n.topology.radius = sem == 0 ? 4.5f : (sem < 3 ? 2.5f : 0.5f);
		n.topology.payload_count = sem < 3 ? 2 : 4;
		n.topology.geometric_error = sem == 0 ? 4.0f : (sem < 3 ? 2.0f : 0.0f);
		n.topology.payload_first = uint64_t(1000 + 37 * slot + p_atlas_shift); // Atlas-like address: never part of identity.
		n.topology.cell.e = sem == 0 ? 3 : (sem < 3 ? 2 : 1);
		n.topology.cell.ix = int64_t(sem) * 5 - 2;
		n.topology.cell.iy = -int64_t(sem);
		n.topology.cell.iz = 1;
		if (sem < 3) {
			const uint32_t first_sem = sem * 2 + 1; // Semantic children of `sem`.
			const uint32_t a = slot_of[first_sem], b = slot_of[first_sem + 1];
			n.topology.first_child = MIN(a, b);
			n.topology.child_count = 2;
			CHECK(MAX(a, b) == MIN(a, b) + 1);
		}
		if (sem != 0) { n.topology.parent = slot_of[(sem - 1) / 2]; }
	}
	return data;
}
static gs_world_frame::PreciseCoord coord(double p_x, double p_y, double p_z) {
	const double v[3] = { p_x, p_y, p_z };
	gs_world_frame::PreciseCoord c;
	CHECK(gs_world_frame::PreciseCoord::from_doubles(v, c));
	return c;
}
static gs_world_frame::PrecisePlacement lifted(const Transform3D &p_transform) {
	gs_world_frame::PrecisePlacement p;
	CHECK(gs_world_frame::PrecisePlacement::from_frame_transform(p_transform, gs_world_frame::PreciseCoord(), p));
	return p;
}
static constexpr uint64_t ASSET = 0xA55E7;
static const uint32_t IDENT[7] = { 0, 1, 2, 3, 4, 5, 6 };
static const uint32_t SWAPPED[7] = { 0, 2, 1, 6, 5, 4, 3 };

static Caps caps(uint64_t p_splats = 100, uint32_t p_nodes = 8, double p_records = 1000) {
	Caps c;
	c.splat_budget = p_splats;
	c.node_budget = p_nodes;
	c.record_budget = p_records;
	return c;
}
static ViewSpec perspective(uint64_t p_key) {
	ViewSpec v;
	v.view_key = p_key;
	v.camera = Vector3(0, 0, 10);
	v.frustum_enabled = false;
	v.focal_pixels = 100;
	v.tau_pixels = 1;
	v.caps = caps();
	return v;
}
// Box frustum x in [-4, 0]: a parallel-plane view volume that sees only the left half. The camera is still a
// perspective point, so this is NOT an orthographic projection: the CPU oracle measures error by distance and
// error model; that model is part of the deferred renderer wiring.
static ViewSpec box_view(uint64_t p_key) {
	ViewSpec v = perspective(p_key);
	v.frustum_enabled = true;
	v.frustum[0] = Plane(Vector3(1, 0, 0), 0);
	v.frustum[1] = Plane(Vector3(-1, 0, 0), 4);
	v.frustum[2] = Plane(Vector3(0, 1, 0), 10);
	v.frustum[3] = Plane(Vector3(0, -1, 0), 10);
	v.frustum[4] = Plane(Vector3(0, 0, 1), 100);
	v.frustum[5] = Plane(Vector3(0, 0, -1), 100);
	return v;
}
static SelectionSnapshot snapshot(const Ref<GaussianSplatHlodRuntimeData> &p_data, uint64_t p_payload = 1000, uint64_t p_budget = 100000) {
	SelectionSnapshot s;
	s.hierarchy_revision = 1;
	SnapshotAsset a;
	a.asset_key = ASSET;
	a.data = p_data;
	a.bake_rule_revision = 1;
	a.payload_bytes = p_payload;
	s.assets.push_back(a);
	SnapshotInstance inst;
	inst.instance_key = 11;
	inst.asset_index = 0;
	inst.caps = caps();
	s.instances.push_back(inst);
	s.budget.physical_bytes = p_budget;
	s.budget.sort_bytes_per_splat = 4;
	s.budget.record_bytes_per_record = 1;
	s.budget.draw_bytes_per_node = 16;
	s.budget.max_views = 8;
	return s;
}
// GPU side: 100 splats * 4 + 1000 records * 1 + 8 nodes * 16; CPU side: per instance the cut workspace and tie
// ranks (7 nodes), plus published and staging draw records.
static uint64_t vb(uint32_t p_instances = 1) {
	const uint64_t history = uint64_t(p_instances) * ViewSet::slot_bytes(7);
	const uint64_t draw_capacity = std::min<uint64_t>(8, 7ull * p_instances);
	ResidencyBudget b;
	b.sort_bytes_per_splat = 4;
	b.record_bytes_per_record = 1;
	b.draw_bytes_per_node = 16;
	uint64_t bytes = 0;
	if (!ViewSet::view_cost(b, caps(), history, draw_capacity, bytes)) { return 0; }
	return bytes;
}
// Same charge written out from its parts, so the helper above cannot hide a missing term.
static uint64_t vb_independent(uint32_t p_instances = 1) {
	uint64_t ranks = 0, node_alloc = 0;
	allocation_bytes(7, sizeof(uint32_t), ranks);
	(void)node_alloc;
	const uint64_t draw_capacity = std::min<uint64_t>(8, 7ull * p_instances);
	return 400 + 1000 + 128 + draw_capacity * (2 * sizeof(DrawRecord) + sizeof(DesiredRecord)) +
			p_instances * (CutHistory::workspace_bytes(7) + ranks);
}

static Vector<uint32_t> nodes_of(const ViewSet &p_set, uint64_t p_view) {
	Vector<uint32_t> out;
	uint32_t n = 0;
	const DrawRecord *r = p_set.drawn(p_view, n);
	for (uint32_t i = 0; r && i < n; ++i) { out.push_back(r[i].node); }
	return out;
}
// Copies the set's preallocated results into a caller-owned vector (test convenience; select() itself does not allocate).
static ViewSet::SnapshotStatus run(ViewSet &p_set, const SelectionSnapshot &p_snapshot, Vector<ViewSet::ViewResult> &r_out) {
	const ViewSet::SnapshotStatus status = p_set.select(p_snapshot);
	uint32_t n = 0;
	const ViewSet::ViewResult *src = p_set.results(n);
	r_out.clear();
	for (uint32_t i = 0; i < n; ++i) { r_out.push_back(src[i]); }
	return status;
}
static const ViewSet::ViewResult *result_of(const Vector<ViewSet::ViewResult> &p_results, uint64_t p_view) {
	for (int i = 0; i < p_results.size(); ++i) {
		if (p_results[i].view_key == p_view) { return &p_results[i]; }
	}
	return nullptr;
}
static bool same(const Vector<uint32_t> &a, std::initializer_list<uint32_t> b) {
	if (uint32_t(a.size()) != b.size()) { return false; }
	int i = 0;
	for (uint32_t v : b) { if (a[i++] != v) { return false; } }
	return true;
}

TEST_CASE("[GaussianSplatting][HLOD] NodeKey is stable under array reorder and atlas address change, NodeVersion tracks revisions") {
	auto a = make_tree(IDENT);
	auto b = make_tree(SWAPPED, 7, 123456);
	NodeKey ka[7], kb[7];
	for (uint32_t sem = 0; sem < 7; ++sem) {
		uint32_t slot_b = 0;
		for (uint32_t s = 0; s < 7; ++s) { if (SWAPPED[s] == sem) { slot_b = s; } }
		CHECK(make_node_key(*a.ptr(), sem, ASSET, ka[sem]));
		CHECK(make_node_key(*b.ptr(), slot_b, ASSET, kb[sem]));
		CHECK(ka[sem] == kb[sem]); // Same node, different array slot and different payload address.
		for (uint32_t other = 0; other < sem; ++other) { CHECK_FALSE(ka[sem] == ka[other]); }
	}
	NodeKey other_asset;
	CHECK(make_node_key(*a.ptr(), 3, ASSET + 1, other_asset));
	CHECK_FALSE(other_asset == ka[3]); // Asset identity is part of the key.
	NodeKey out_of_range;
	CHECK_FALSE(make_node_key(*a.ptr(), 7, ASSET, out_of_range));
	// The published draw sequence is keyed, so reordering the array does not reorder it.
	for (const Ref<GaussianSplatHlodRuntimeData> &tree : { a, b }) {
		ViewSet set;
		auto snap = snapshot(tree);
		CHECK(set.admit_view(snap, perspective(1)).status == ViewSet::ADMITTED);
		snap.views.push_back(perspective(1));
		Vector<ViewSet::ViewResult> results;
		CHECK(run(set, snap, results) == ViewSet::SNAPSHOT_OK);
		uint32_t n = 0;
		const DrawRecord *r = set.drawn(1, n);
		CHECK(n == 4);
		for (uint32_t i = 0; r && i < n; ++i) {
			CHECK(r[i].key == ka[3 + i]); // Leaves in cell order, whatever slot they sit in.
			CHECK(r[i].version == (NodeVersion{ 7, 1 }));
		}
	}
	// Index-split group: siblings share a cell; the ordinal in the parent's range separates them and is
	// unchanged when the whole group is shifted in the array.
	for (const uint32_t first : { 1u, 5u }) {
		Ref<GaussianSplatHlodRuntimeData> g;
		g.instantiate();
		g->nodes.resize(first + 2);
		for (uint32_t i = 0; i < uint32_t(g->nodes.size()); ++i) {
			g->nodes.write[i].topology.cell.e = 4;
			g->nodes.write[i].topology.cell.ix = 2;
		}
		g->nodes.write[0].topology.first_child = first;
		g->nodes.write[0].topology.child_count = 2;
		for (uint32_t i = first; i < first + 2; ++i) {
			g->nodes.write[i].topology.flags = gs_hlod::kNodeFlagSplitByIndex;
			g->nodes.write[i].topology.parent = 0;
		}
		NodeKey k0, k1, root;
		CHECK(make_node_key(*g.ptr(), first, 1, k0));
		CHECK(make_node_key(*g.ptr(), first + 1, 1, k1));
		CHECK(make_node_key(*g.ptr(), 0, 1, root));
		CHECK_FALSE(k0 == k1);
		CHECK(k0.split_path == 0);
		CHECK(k1.split_path == 1);
		CHECK_FALSE(k0 == root);
	}
	// NodeVersion changes with the content revision and with the bake rule revision.
	auto c = make_tree(IDENT, 8);
	ViewSet set;
	auto snap = snapshot(c);
	snap.assets.write[0].bake_rule_revision = 2;
	CHECK(set.admit_view(snap, perspective(1)).status == ViewSet::ADMITTED);
	snap.views.push_back(perspective(1));
	Vector<ViewSet::ViewResult> results;
	run(set, snap, results);
	uint32_t n = 0;
	const DrawRecord *r = set.drawn(1, n);
	if (!r || n == 0) { FAIL("no draw records"); return; }
	CHECK(r[0].version == (NodeVersion{ 8, 2 }));
	CHECK_FALSE(r[0].version == (NodeVersion{ 7, 1 }));
}

TEST_CASE("[GaussianSplatting][HLOD] perspective and box-frustum views get independent complete cuts under one shared budget") {
	auto tree = make_tree(IDENT);
	auto snap = snapshot(tree, 1000, 1000 + 2 * vb(1)); // Exactly fits two views.
	ViewSet set;
	const auto p = set.admit_view(snap, perspective(1));
	const auto o = set.admit_view(snap, box_view(2));
	CHECK(p.status == ViewSet::ADMITTED);
	CHECK(o.status == ViewSet::ADMITTED);
	CHECK(p.view_bytes == vb(1));
	CHECK(o.charged_bytes == 1000 + vb(1)); // Payload once plus the first view.
	snap.views.push_back(perspective(1));
	snap.views.push_back(box_view(2));
	Vector<ViewSet::ViewResult> results;
	CHECK(run(set, snap, results) == ViewSet::SNAPSHOT_OK);
	CHECK(results.size() == 2);
	const auto *rp = result_of(results, 1);
	const auto *ro = result_of(results, 2);
	if (!rp || !ro) { return; }
	CHECK(rp->readiness == ViewSet::READY);
	CHECK(ro->readiness == ViewSet::READY);
	CHECK(same(nodes_of(set, 1), { 3, 4, 5, 6 }));
	CHECK(same(nodes_of(set, 2), { 3, 4 })); // Own frustum, own cut: the right half is outside this view.
	ViewSet::Ledger ledger;
	CHECK(set.ledger(snap, ledger));
	CHECK(ledger.shared_payload_bytes == 1000);
	CHECK(ledger.view_bytes == 2 * vb(1));
	CHECK(ledger.total() == snap.budget.physical_bytes); // At the boundary, not over it.
	// One byte less and the second view is refused, not squeezed in.
	auto tight = snapshot(tree, 1000, 1000 + 2 * vb(1) - 1);
	ViewSet tight_set;
	CHECK(tight_set.admit_view(tight, perspective(1)).status == ViewSet::ADMITTED);
	CHECK(tight_set.admit_view(tight, box_view(2)).status == ViewSet::REFUSED_BUDGET);
	CHECK(tight_set.view_count() == 1);
}

TEST_CASE("[GaussianSplatting][HLOD] a streamed atlas admits the shared camera and cascade prefix once") {
	using Frame = gs_hlod_route_clock::ServerFrame;
	for (bool second_camera : { false, true }) {
		for (bool reverse : { false, true }) {
			auto data = make_tree(IDENT);
			data->prepare_placement_reserve(4);
			SelectionSnapshot snap = snapshot(data);
			auto &resident = snap.assets.write[0].resident;
			resident.resize(7);
			resident.fill(1);
			// Five usable pages. Each frustum needs the same root and two
			// interior nodes. Each separate pair of visible leaves fits.
			// Together they would need seven pages plus one placement run.
			auto camera = box_view(reverse ? 9 : 1);
			camera.page_splats = 4;
			camera.page_budget = 6;
			camera.page_generation = 1;
			auto right = camera;
			right.view_key = reverse ? 1 : 9;
			right.frustum[0] = Plane(Vector3(1, 0, 0), 4);
			right.frustum[1] = Plane(Vector3(-1, 0, 0), 0);
			right.cascade_depth = second_camera ? 0u : 1u;
			right.focal_pixels = second_camera ? 90 : 120;
			right.orthographic = !second_camera;
			ViewSet set;
			auto admit = [&](const ViewSpec &p_spec) {
				const auto a = set.admit_view(snap, p_spec);
				CHECK(a.status == ViewSet::ADMITTED);
				uint64_t bytes = 0;
				CHECK(allocation_bytes(6, sizeof(uint32_t), bytes));
				CHECK(a.view_bytes == vb() + bytes);
				return a.status == ViewSet::ADMITTED;
			};
			if (!admit(reverse ? right : camera) || !admit(reverse ? camera : right)) { return; }
			auto step = [&](ViewSpec p_spec, uint64_t p_frame) {
				p_spec.page_frame = Frame(p_frame);
				snap.views.clear();
				snap.views.push_back(p_spec);
				CHECK(set.select(snap) == ViewSet::SNAPSHOT_OK);
				uint32_t n = 0;
				const auto *results = set.results(n);
				if (!results || n != 1) { FAIL("missing shared view result"); return ViewSet::ViewResult(); }
				CHECK(results[0].readiness == ViewSet::READY);
				CHECK(results[0].shared_reserve_pages == 1);
				return results[0];
			};
			// An already detailed lower-priority cut must release its
			// exclusive claim even while the camera's children are missing.
			CHECK(step(right, 1).selected_splats == 8);
			resident.write[3] = resident.write[4] = 0;
			const uint64_t allocated = set.allocated_bytes();
			for (uint64_t frame = 2; frame <= 6; ++frame) {
				const auto first = step(reverse ? right : camera, frame);
				const auto last = step(reverse ? camera : right, frame);
				const auto &main = reverse ? last : first;
				const auto &peer = reverse ? first : last;
				CHECK(main.shared_target_pages == 5);
				CHECK(main.desired_count == (frame < 5 ? 2 : 0));
				if (frame >= 3) {
					CHECK(peer.shared_target_pages == 5);
					CHECK(peer.selected_splats < 8);
					CHECK(peer.selected_splats > 0);
					CHECK(peer.desired_count == 0);
				}
				if (frame == 4) { resident.write[3] = resident.write[4] = 1; }
				if (frame >= 5) { CHECK(main.selected_splats == 8); }
			}
			CHECK(set.allocated_bytes() == allocated);
			// A second view of precisely the camera's nodes pays zero
			// additional pages. The placement run remains free.
			auto shared = camera;
			shared.view_key = right.view_key;
			shared.cascade_depth = 2;
			const auto same = step(shared, 6);
			CHECK(same.selected_splats == 8);
			CHECK(same.shared_target_pages == 5);
			CHECK(set.remove_view(right.view_key));
			CHECK(step(camera, 7).selected_splats == 8);
			if (!admit(right)) { return; }
			CHECK(step(right, 7).selected_splats < 8);
			// No camera renewal. Its idle slot no longer withholds pages.
			CHECK(step(right, 9).selected_splats == 8);
			CHECK(step(camera, 9).selected_splats == 8);
			CHECK(step(right, 10).selected_splats < 8);
			// A replacement atlas must not inherit the previous targets.
			++right.page_generation;
			CHECK(step(right, 10).selected_splats == 8);
		}
	}
}

TEST_CASE("[GaussianSplatting][HLOD] a later mandatory cascade frontier preempts an optional camera group") {
	for (bool reverse : { false, true }) {
		auto data = make_tree(IDENT);
		data->nodes.write[0].topology.payload_count = 6;
		for (int i = 1; i < 3; ++i) { data->nodes.write[i].topology.radius = 1.75f; }
		data->prepare_placement_reserve(8);
		auto snap = snapshot(data);
		snap.assets.write[0].resident.resize(7);
		snap.assets.write[0].resident.fill(1);
		ViewSpec camera = box_view(5);
		camera.page_generation = 1;
		camera.page_splats = 8;
		camera.page_budget = 5; // Four usable pages.
		ViewSpec cascade = camera;
		cascade.view_key = 2;
		cascade.frustum[0] = Plane(Vector3(1, 0, 0), 4);
		cascade.frustum[1] = Plane(Vector3(-1, 0, 0), 0);
		cascade.cascade_depth = 1;
		cascade.orthographic = true;
		ViewSet set;
		if (set.admit_view(snap, camera).status != ViewSet::ADMITTED ||
				set.admit_view(snap, cascade).status != ViewSet::ADMITTED) { FAIL("views did not fit"); return; }
		auto step = [&](ViewSpec p_spec, uint64_t p_frame) {
			p_spec.page_frame = gs_hlod_route_clock::ServerFrame(p_frame);
			// The root alone cannot cover the cascade at its cap. The
			// right interior is the cheapest complete representation.
			snap.instances.write[0].caps.splat_budget = p_spec.cascade_depth ? 4 : 100;
			snap.views.clear();
			snap.views.push_back(p_spec);
			CHECK(set.select(snap) == ViewSet::SNAPSHOT_OK);
			uint32_t n = 0;
			const auto *results = set.results(n);
			if (!results || n != 1) { FAIL("missing mandatory view result"); return ViewSet::ViewResult(); }
			return results[0];
		};
		CHECK(step(camera, 1).selected_splats == 8); // root, left interior, two leaves.
		snap.assets.write[0].resident.write[2] = 0;
		const auto loading = step(cascade, 1);
		CHECK(loading.readiness == ViewSet::LOADING);
		// Pending need is five pages against four usable, never READY.
		CHECK(loading.shared_target_pages == 5);
		CHECK(loading.shared_reserve_pages == 1);
		uint32_t n = 0;
		const auto *desired = set.desired(cascade.view_key, n);
		if (!desired || n != 2 || loading.desired_count != 2) { FAIL("expected one bootstrap child and one keep"); return; }
		CHECK(desired[0].node == 2);
		CHECK_FALSE(desired[0].keep);
		CHECK(desired[0].transition.kind == TRANSITION_BOOTSTRAP);
		CHECK(desired[1].node == 0);
		CHECK(desired[1].keep);
		CHECK(step(camera, 2).selected_splats == 2);
		snap.assets.write[0].resident.write[2] = 1;
		CHECK(step(cascade, 2).readiness == ViewSet::READY);
		for (uint64_t frame = 3; frame < 7; ++frame) {
			const auto first = step(reverse ? cascade : camera, frame);
			const auto last = step(reverse ? camera : cascade, frame);
			for (const auto &result : { first, last }) {
				CHECK(result.readiness == ViewSet::READY);
				CHECK(result.shared_target_pages == 3);
				CHECK(result.shared_reserve_pages == 1);
				CHECK(result.selected_splats == 2);
				CHECK(result.desired_count == 0);
			}
		}
		CHECK(set.remove_view(cascade.view_key));
		CHECK(step(camera, 7).selected_splats == 8);
		// Rejoin after the camera has already committed. The child's
		// presence alone cannot finance the new frontier in that frame.
		if (set.admit_view(snap, cascade).status != ViewSet::ADMITTED) { FAIL("rejoin refused"); return; }
		const auto joining = step(cascade, 7);
		CHECK(joining.readiness == ViewSet::LOADING);
		CHECK(joining.shared_target_pages == 5);
		CHECK(joining.drawn_count == 0);
		CHECK(nodes_of(set, camera.view_key).size() == 2);
		CHECK(step(camera, 8).selected_splats == 2);
		CHECK(step(cascade, 8).readiness == ViewSet::READY);
		// Two mandatory children plus the root cannot fit in two
		// usable pages. The later one must refuse instead of loading.
		auto mandatory_camera = camera;
		mandatory_camera.page_budget = 3;
		mandatory_camera.cascade_depth = 1;
		auto mandatory_light = cascade;
		mandatory_light.page_budget = 3;
		mandatory_light.cascade_depth = 2;
		for (int rep = 0; rep < 2; ++rep) {
			CHECK(step(mandatory_camera, 9).readiness == ViewSet::READY);
			const auto refused = step(mandatory_light, 9);
			CHECK(refused.readiness == ViewSet::NOT_ADMITTED);
			CHECK(refused.worst_status == CutHistory::BOOTSTRAP_INFEASIBLE);
			CHECK(refused.desired_count == 0);
		}
		CHECK(set.remove_view(cascade.view_key));
		CHECK(step(camera, 10).selected_splats == 8);
		// An unrelated topology under the same object cannot reuse page
		// IDs from the previously admitted, larger world.
		data->nodes.resize(3);
		for (int i = 1; i < 3; ++i) { data->nodes.write[i].topology.child_count = 0; }
		data->prepare_placement_reserve(8);
		snap.assets.write[0].resident.resize(3);
		if (set.admit_view(snap, cascade).status != ViewSet::ADMITTED) { FAIL("replacement view refused"); return; }
		const auto replacement = step(cascade, 10);
		CHECK(replacement.readiness == ViewSet::READY);
		CHECK(replacement.shared_target_pages == 2);
		CHECK(replacement.shared_reserve_pages == 0);
	}
}

TEST_CASE("[GaussianSplatting][HLOD] cut diagnostics require a current selection and preserve admission boundaries") {
	auto tree = make_tree(IDENT);
	auto snap = snapshot(tree, 1000, 1000 + vb(1));
	ViewSet set;
	CHECK(set.admit_view(snap, perspective(1)).status == ViewSet::ADMITTED);
	CutHistory::Result cut;
	CHECK(set.cut_diagnostics(1, 11, cut) == nullptr);
	snap.views.push_back(perspective(1));
	CHECK(set.select(snap) == ViewSet::SNAPSHOT_OK);
	const CutHistory *history = set.cut_diagnostics(1, 11, cut);
	if (!history) { FAIL("selected slot has no diagnostics"); return; }
	CHECK(cut.status == CutHistory::COMPLETE);
	CHECK(cut.selected_count > 0);
	CHECK(set.cut_diagnostics(1, 99, cut) == nullptr);
	snap.assets.clear(); // Validation fails before any slot is selected this invocation.
	CHECK(set.select(snap) == ViewSet::SNAPSHOT_INVALID);
	CHECK(set.cut_diagnostics(1, 11, cut) == nullptr);
	CHECK(cut.status == CutHistory::INVALID);
}

TEST_CASE("[GaussianSplatting][HLOD] a third view that does not fit is refused explicitly and leaves existing cuts unchanged") {
	auto tree = make_tree(IDENT);
	auto snap = snapshot(tree, 1000, 1000 + 2 * vb(1) + vb(1) / 2);
	ViewSet set;
	CHECK(set.admit_view(snap, perspective(1)).status == ViewSet::ADMITTED);
	CHECK(set.admit_view(snap, box_view(2)).status == ViewSet::ADMITTED);
	snap.views.push_back(perspective(1));
	snap.views.push_back(box_view(2));
	Vector<ViewSet::ViewResult> before;
	run(set, snap, before);
	const Vector<uint32_t> cut1 = nodes_of(set, 1), cut2 = nodes_of(set, 2);
	const auto refusal = set.admit_view(snap, perspective(3));
	CHECK(refusal.status == ViewSet::REFUSED_BUDGET);
	CHECK(refusal.charged_bytes + refusal.view_bytes > refusal.budget_bytes);
	CHECK(set.view_count() == 2);
	uint32_t n = 0;
	CHECK(set.drawn(3, n) == nullptr);
	snap.views.push_back(perspective(3)); // An unadmitted view in the snapshot is ignored, not partly served.
	Vector<ViewSet::ViewResult> after;
	CHECK(run(set, snap, after) == ViewSet::SNAPSHOT_OK);
	CHECK(after.size() == 2);
	CHECK(result_of(after, 3) == nullptr);
	CHECK(nodes_of(set, 1) == cut1);
	CHECK(nodes_of(set, 2) == cut2);
	for (const uint64_t key : { uint64_t(1), uint64_t(2) }) {
		CHECK(result_of(after, key)->readiness == ViewSet::READY);
		CHECK(result_of(after, key)->selected_splats == result_of(before, key)->selected_splats);
	}
	// Other explicit refusals.
	CHECK(set.admit_view(snap, perspective(1)).status == ViewSet::REFUSED_DUPLICATE);
	auto limited = snap;
	limited.budget.max_views = 2;
	limited.budget.physical_bytes = 1000000;
	CHECK(set.admit_view(limited, perspective(4)).status == ViewSet::REFUSED_VIEW_LIMIT);
	ViewSpec big = perspective(5);
	big.caps = caps(10); // Instance caps (100 splats) no longer fit the view's caps.
	auto roomy = snap;
	roomy.budget.physical_bytes = 1000000;
	CHECK(set.admit_view(roomy, big).status == ViewSet::REFUSED_CAPS);
	// Removing a view releases its reservation so the refused one now fits.
	CHECK(set.remove_view(2));
	CHECK(set.admit_view(snap, perspective(3)).status == ViewSet::ADMITTED);
	CHECK(nodes_of(set, 1) == cut1);
}

TEST_CASE("[GaussianSplatting][HLOD] shared payload is charged once per asset, view allocations once per view") {
	auto tree = make_tree(IDENT);
	auto snap = snapshot(tree);
	SnapshotInstance second = snap.instances[0];
	second.instance_key = 12;
	second.placement.translation = coord(500, 0, 0);
	snap.instances.push_back(second); // Same asset, second placement.
	snap.instances.write[0].caps = caps(50, 4, 500);
	snap.instances.write[1].caps = caps(50, 4, 500);
	ViewSet set;
	ViewSet::Ledger ledger;
	CHECK(set.ledger(snap, ledger));
	CHECK(ledger.shared_payload_bytes == 1000); // Two instances, one payload.
	CHECK(set.admit_view(snap, perspective(1)).status == ViewSet::ADMITTED);
	CHECK(set.admit_view(snap, box_view(2)).status == ViewSet::ADMITTED);
	CHECK(set.ledger(snap, ledger));
	CHECK(ledger.shared_payload_bytes == 1000); // Two views do not recharge it.
	CHECK(ledger.view_bytes == 2 * vb(2)); // Views are charged from their own caps and instances, once each.
	// A distinct asset key is a distinct payload.
	SnapshotAsset other = snap.assets[0];
	other.asset_key = 0xB0B;
	snap.assets.push_back(other);
	snap.instances.write[1].asset_index = 1;
	CHECK(set.ledger(snap, ledger));
	CHECK(ledger.shared_payload_bytes == 2000);
	// Instance caps may not exceed the view caps they were reserved from.
	snap.instances.write[0].caps = caps(100, 4, 1000);
	ViewSet small;
	CHECK(small.admit_view(snap, perspective(1)).status == ViewSet::REFUSED_CAPS);
}

TEST_CASE("[GaussianSplatting][HLOD] instance transforms are applied to the view and non-uniform scale is refused") {
	auto tree = make_tree(IDENT);
	auto plain = snapshot(tree);
	ViewSet reference;
	CHECK(reference.admit_view(plain, box_view(1)).status == ViewSet::ADMITTED);
	plain.views.push_back(box_view(1));
	Vector<ViewSet::ViewResult> r0;
	run(reference, plain, r0);
	const Vector<uint32_t> expected = nodes_of(reference, 1);
	CHECK(same(expected, { 3, 4 }));
	// Place the instance (rotation + uniform scale 2 + translation) and move the same view with it.
	const Transform3D placement(Basis(Vector3(0, 1, 0), 0.7).scaled(Vector3(2, 2, 2)), Vector3(40, -3, 25));
	ViewSpec local = box_view(1);
	ViewSpec world = local;
	world.camera = placement.xform(local.camera);
	for (int i = 0; i < 6; ++i) {
		const Vector3 point = local.frustum[i].normal * local.frustum[i].d;
		const Vector3 wp = placement.xform(point);
		const Vector3 wn = placement.basis.xform(local.frustum[i].normal).normalized();
		world.frustum[i] = Plane(wn, wn.dot(wp));
	}
	auto placed = snapshot(tree);
	placed.instances.write[0].placement = lifted(placement);
	ViewSet set;
	CHECK(set.admit_view(placed, world).status == ViewSet::ADMITTED);
	placed.views.push_back(world);
	Vector<ViewSet::ViewResult> r1;
	run(set, placed, r1);
	CHECK(same(nodes_of(set, 1), { 3, 4 })); // Scale and distance cancel: same cut as in the asset frame.
	// The unmoved world view no longer sees the placed instance the same way: transform is not ignored.
	ViewSet naive;
	auto moved_only = snapshot(tree);
	moved_only.instances.write[0].placement = lifted(placement);
	CHECK(naive.admit_view(moved_only, local).status == ViewSet::ADMITTED);
	moved_only.views.push_back(local);
	Vector<ViewSet::ViewResult> r2;
	run(naive, moved_only, r2);
	CHECK_FALSE(same(nodes_of(naive, 1), { 3, 4 }));
	// Non-uniform scale cannot keep error and distance consistent: refused up front.
	auto skew = snapshot(tree);
	skew.instances.write[0].placement.basis = Basis().scaled(Vector3(1, 2, 1));
	ViewSet refused;
	CHECK(refused.admit_view(skew, perspective(1)).status == ViewSet::REFUSED_INVALID);
}

TEST_CASE("[GaussianSplatting][HLOD] per-view publication is deterministic, order independent and reaches a static fixed point") {
	auto tree = make_tree(IDENT);
	auto snap = snapshot(tree, 1000, 100000);
	SnapshotInstance second = snap.instances[0];
	second.instance_key = 5; // Sorts before instance 11 whatever the listing order.
	second.placement.translation = coord(0.5, 0, 0);
	snap.instances.push_back(second);
	snap.instances.write[0].caps = caps(50, 4, 500);
	snap.instances.write[1].caps = caps(50, 4, 500);
	auto reversed = snap;
	reversed.instances.write[0] = snap.instances[1];
	reversed.instances.write[1] = snap.instances[0];
	for (auto *s : { &snap, &reversed }) {
		s->views.push_back(box_view(2));
		s->views.push_back(perspective(1));
	}
	ViewSet forward, backward;
	CHECK(forward.admit_view(snap, perspective(1)).status == ViewSet::ADMITTED);
	CHECK(forward.admit_view(snap, box_view(2)).status == ViewSet::ADMITTED);
	CHECK(backward.admit_view(reversed, box_view(2)).status == ViewSet::ADMITTED); // Opposite admission order.
	CHECK(backward.admit_view(reversed, perspective(1)).status == ViewSet::ADMITTED);
	Vector<ViewSet::ViewResult> rf, rb;
	uint64_t previous_records[2] = { 0, 0 };
	Vector<DrawRecord> first_frame[2];
	for (int frame = 0; frame < 4; ++frame) {
		CHECK(run(forward, snap, rf) == ViewSet::SNAPSHOT_OK);
		CHECK(run(backward, reversed, rb) == ViewSet::SNAPSHOT_OK);
		if (rf.size() != 2 || rb.size() != 2) { FAIL("expected two results"); return; }
		CHECK(rf[0].view_key == 1); // Ascending view key regardless of snapshot or admission order.
		CHECK(rf[1].view_key == 2);
		for (int v = 0; v < 2; ++v) {
			const uint64_t key = v + 1;
			uint32_t nf = 0, nb = 0;
			const DrawRecord *df = forward.drawn(key, nf);
			const DrawRecord *db = backward.drawn(key, nb);
			CHECK(nf == nb);
			CHECK(nf > 0);
			for (uint32_t i = 0; i < nf && i < nb; ++i) {
				CHECK(df[i].instance_key == db[i].instance_key);
				CHECK(df[i].key == db[i].key);
				CHECK(df[i].node == db[i].node);
				if (i > 0) { CHECK(df[i - 1].instance_key <= df[i].instance_key); }
			}
			CHECK(rf[v].readiness == ViewSet::READY);
			if (frame == 0) {
				first_frame[v].resize(nf);
				for (uint32_t i = 0; i < nf; ++i) { first_frame[v].write[i] = df[i]; }
			} else {
				CHECK(nf == uint32_t(first_frame[v].size())); // Static camera: fixed point from the first frame.
				for (uint32_t i = 0; i < nf && i < uint32_t(first_frame[v].size()); ++i) {
					CHECK(df[i].key == first_frame[v][i].key);
					CHECK(df[i].instance_key == first_frame[v][i].instance_key);
				}
			}
			previous_records[v] = rf[v].selected_splats;
		}
	}
	CHECK(previous_records[0] > previous_records[1]); // The two views really differ.
}

TEST_CASE("[GaussianSplatting][HLOD] readiness is loading, ready, not admitted or failed and only a complete frontier is ready") {
	auto tree = make_tree(IDENT);
	// Heavy root: root payload 100 exceeds the splat cap, so the complete child frontier is required.
	tree->nodes.write[0].topology.payload_count = 100;
	tree->nodes.write[0].topology.radius = 50.0f;
	for (int i = 1; i < 3; ++i) { tree->nodes.write[i].topology.payload_count = 40; }
	auto snap = snapshot(tree);
	snap.instances.write[0].caps = caps(90, 7, 1000);
	ViewSpec inside = perspective(1);
	inside.camera = Vector3(0, 0, 0);
	inside.tau_pixels = 1e9; // No refinement wanted: isolate the bootstrap frontier.
	inside.caps = caps(90, 7, 1000);
	ViewSet set;
	CHECK(set.admit_view(snap, inside).status == ViewSet::ADMITTED);
	ViewSpec other = box_view(2);
	other.caps = caps(90, 7, 1000);
	other.tau_pixels = 1e9;
	snap.assets.write[0].resident = Vector<uint8_t>();
	CHECK(set.admit_view(snap, other).status == ViewSet::ADMITTED);
	// Loading: interior 2 is not resident, so the frontier {1, 2} cannot be completed.
	Vector<uint8_t> resident;
	resident.resize(7);
	resident.fill(1);
	resident.write[2] = 0;
	snap.assets.write[0].resident = resident;
	snap.views.push_back(inside);
	snap.views.push_back(other);
	Vector<ViewSet::ViewResult> results;
	run(set, snap, results);
	const auto *a = result_of(results, 1);
	const auto *b = result_of(results, 2);
	if (!a || !b) { return; }
	CHECK(a->readiness == ViewSet::LOADING);
	CHECK(a->worst_status == CutHistory::BOOTSTRAP_MISSING_RESIDENCY);
	CHECK(a->drawn_count == 0);
	CHECK(a->draw_generation == 0); // Nothing was published as ready.
	uint32_t n = 0;
	set.drawn(1, n);
	CHECK(n == 0);
	CHECK(b->readiness == ViewSet::LOADING); // Its frontier needs interior 1 only, but the root is over the cap too.
	// Full residency: the whole frontier is present, so the view becomes ready with exactly that frontier.
	snap.assets.write[0].resident = Vector<uint8_t>();
	run(set, snap, results);
	a = result_of(results, 1);
	CHECK(a->readiness == ViewSet::READY);
	CHECK(same(nodes_of(set, 1), { 1, 2 }));
	CHECK(a->draw_generation == 1);
	// Not admitted: no complete frontier fits the splat cap (leaves hold 16). The other view still fits.
	const Vector<uint32_t> before = nodes_of(set, 1);
	snap.instances.write[0].caps = caps(10, 7, 1000);
	run(set, snap, results);
	CHECK(result_of(results, 1)->readiness == ViewSet::NOT_ADMITTED);
	CHECK(result_of(results, 1)->worst_status == CutHistory::BOOTSTRAP_INFEASIBLE);
	CHECK(before.size() == 2);
	CHECK(nodes_of(set, 1).is_empty()); // A stale set is never exposed once the view is not ready.
	CHECK(result_of(results, 1)->drawn_count == 0);
	CHECK(result_of(results, 2)->readiness == ViewSet::READY); // Its visible frontier (2 leaves, 8 splats) fits.
	snap.instances.write[0].caps = caps(90, 7, 1000);
	// Failed: invalid arithmetic input.
	snap.views.write[0].tau_pixels = std::numeric_limits<double>::quiet_NaN();
	run(set, snap, results);
	CHECK(result_of(results, 1)->readiness == ViewSet::FAILED);
	// Exceeding the reservation is explicit and selects nothing.
	snap.views.write[0].tau_pixels = 1e9;
	snap.views.write[0].caps = caps(200, 7, 1000);
	run(set, snap, results);
	CHECK(result_of(results, 1)->readiness == ViewSet::NOT_ADMITTED);
	CHECK(result_of(results, 1)->reservation_exceeded);
}

TEST_CASE("[GaussianSplatting][HLOD] a payload that outgrows the shared budget is reported without selecting or touching admitted views") {
	auto tree = make_tree(IDENT);
	auto snap = snapshot(tree, 1000, 1000 + vb(1));
	ViewSet set;
	CHECK(set.admit_view(snap, perspective(1)).status == ViewSet::ADMITTED);
	snap.views.push_back(perspective(1));
	Vector<ViewSet::ViewResult> results;
	CHECK(run(set, snap, results) == ViewSet::SNAPSHOT_OK);
	const Vector<uint32_t> cut = nodes_of(set, 1);
	if (results.size() != 1) { FAIL("expected one result, got ", results.size()); return; }
	const uint64_t generation = results[0].draw_generation;
	snap.assets.write[0].payload_bytes = 1001; // The shared payload grew past the budget.
	CHECK(run(set, snap, results) == ViewSet::SNAPSHOT_OVER_BUDGET);
	if (results.size() != 1) { FAIL("expected one result, got ", results.size()); return; }
	CHECK(results[0].readiness == ViewSet::NOT_ADMITTED);
	CHECK(results[0].reservation_exceeded);
	CHECK(cut.size() == 4);
	CHECK(nodes_of(set, 1).is_empty()); // Not ready: the earlier set is no longer exposed.
	snap.assets.write[0].payload_bytes = 1000;
	CHECK(run(set, snap, results) == ViewSet::SNAPSHOT_OK);
	if (results.size() != 1) { FAIL("expected one result, got ", results.size()); return; }
	CHECK(results[0].draw_generation == generation + 1);
	snap.instances.write[0].asset_index = 5; // Malformed snapshot.
	CHECK(run(set, snap, results) == ViewSet::SNAPSHOT_INVALID);
}

static Vector<NodeKey> keys_of(const ViewSet &p_set, uint64_t p_view) {
	Vector<NodeKey> out;
	uint32_t n = 0;
	const DrawRecord *r = p_set.drawn(p_view, n);
	for (uint32_t i = 0; r && i < n; ++i) { out.push_back(r[i].key); }
	return out;
}

TEST_CASE("[GaussianSplatting][HLOD] view set charges real allocated bytes: cut workspaces and draw storage count") {
	CHECK(vb(1) == vb_independent(1));
	CHECK(vb(2) == vb_independent(2));
	auto tree = make_tree(IDENT);
	const uint64_t storage = 7 * (2 * sizeof(DrawRecord) + sizeof(DesiredRecord));
	const uint64_t history = ViewSet::slot_bytes(7);
	CHECK(history > CutHistory::workspace_bytes(7)); // Tie ranks are part of the slot.
	// The GPU-side figure (all the first version charged) plus draw storage still leaves the history out: refused.
	ViewSet short_set;
	auto without_history = snapshot(tree, 1000, 1000 + 1528 + storage);
	const auto refused = short_set.admit_view(without_history, perspective(1));
	CHECK(refused.status == ViewSet::REFUSED_BUDGET);
	CHECK(short_set.view_count() == 0);
	CHECK(refused.view_bytes == 1528 + storage + history);
	// One byte under the full charge is refused, the exact charge is admitted.
	ViewSet under;
	CHECK(under.admit_view(snapshot(tree, 1000, 1000 + vb(1) - 1), perspective(1)).status == ViewSet::REFUSED_BUDGET);
	ViewSet exact;
	CHECK(exact.admit_view(snapshot(tree, 1000, 1000 + vb(1)), perspective(1)).status == ViewSet::ADMITTED);
	// A second instance adds its own workspace to the same view.
	auto two = snapshot(tree, 1000, 1000 + vb(2) - 1);
	SnapshotInstance second = two.instances[0];
	second.instance_key = 12;
	two.instances.write[0].caps = caps(50, 4, 500);
	second.caps = caps(50, 4, 500);
	two.instances.push_back(second);
	ViewSet two_set;
	CHECK(two_set.admit_view(two, perspective(1)).status == ViewSet::REFUSED_BUDGET);
	two.budget.physical_bytes = 1000 + vb(2);
	CHECK(two_set.admit_view(two, perspective(1)).status == ViewSet::ADMITTED);
}

TEST_CASE("[GaussianSplatting][HLOD] admission refuses overflow, NaN and out-of-range caps explicitly") {
	auto tree = make_tree(IDENT);
	const double nan = std::numeric_limits<double>::quiet_NaN();
	// mul overflow in the view charge: splats * bytes-per-splat wraps.
	{
		auto snap = snapshot(tree);
		snap.instances.write[0].caps = caps(UINT64_MAX / 2, 8, 1000);
		ViewSpec v = perspective(1);
		v.caps = caps(UINT64_MAX / 2, 8, 1000);
		ViewSet set;
		CHECK(set.admit_view(snap, v).status == ViewSet::REFUSED_BUDGET);
		CHECK(set.view_count() == 0);
		uint64_t out = 0;
		ResidencyBudget b = snap.budget;
		CHECK_FALSE(ViewSet::view_cost(b, v.caps, 0, 7, out));
		b.record_bytes_per_record = UINT64_MAX;
		CHECK_FALSE(ViewSet::view_cost(b, caps(), 0, 7, out)); // records * bytes overflows
		b = snap.budget;
		CHECK_FALSE(ViewSet::view_cost(b, caps(), UINT64_MAX, 7, out)); // add overflow
		CHECK(ViewSet::view_cost(b, caps(), 0, 7, out));
	}
	// add overflow in the shared ledger: two distinct payloads that do not fit in 64 bits together.
	{
		auto snap = snapshot(tree);
		snap.assets.write[0].payload_bytes = UINT64_MAX;
		SnapshotAsset other = snap.assets[0];
		other.asset_key = 0xB0B;
		other.payload_bytes = 1;
		snap.assets.push_back(other);
		SnapshotInstance second = snap.instances[0];
		second.instance_key = 12;
		second.asset_index = 1;
		snap.instances.write[0].caps = caps(50, 4, 500);
		second.caps = caps(50, 4, 500);
		snap.instances.push_back(second);
		ViewSet set;
		ViewSet::Ledger ledger;
		CHECK_FALSE(set.ledger(snap, ledger));
		CHECK(set.admit_view(snap, perspective(1)).status == ViewSet::REFUSED_BUDGET);
		CHECK(set.view_count() == 0);
	}
	// Instance caps whose sum overflows (splats, then nodes) never fit the view.
	{
		auto snap = snapshot(tree);
		SnapshotInstance second = snap.instances[0];
		second.instance_key = 12;
		snap.instances.write[0].caps = caps(UINT64_MAX / 2 + 1, 4, 10);
		second.caps = caps(UINT64_MAX / 2 + 1, 4, 10);
		snap.instances.push_back(second);
		ViewSpec v = perspective(1);
		v.caps = caps(UINT64_MAX, 8, 1000);
		ViewSet set;
		CHECK(set.admit_view(snap, v).status == ViewSet::REFUSED_CAPS);
		snap.instances.write[0].caps = caps(10, UINT32_MAX, 10);
		snap.instances.write[1].caps = caps(10, UINT32_MAX, 10);
		v.caps = caps(100, UINT32_MAX, 1000);
		CHECK(set.admit_view(snap, v).status == ViewSet::REFUSED_CAPS);
		CHECK(set.view_count() == 0);
	}
	// NaN, infinite and absurd caps are invalid, on the view and on an instance.
	{
		ViewSet set;
		ViewSpec v = perspective(1);
		v.caps.record_budget = nan;
		CHECK(set.admit_view(snapshot(tree), v).status == ViewSet::REFUSED_INVALID);
		v.caps.record_budget = std::numeric_limits<double>::infinity();
		CHECK(set.admit_view(snapshot(tree), v).status == ViewSet::REFUSED_INVALID);
		v.caps.record_budget = 1.0e19;
		CHECK(set.admit_view(snapshot(tree), v).status == ViewSet::REFUSED_INVALID);
		v = perspective(1);
		v.caps.splat_budget = 0;
		CHECK(set.admit_view(snapshot(tree), v).status == ViewSet::REFUSED_INVALID);
		auto bad = snapshot(tree);
		bad.instances.write[0].caps.record_budget = nan;
		CHECK(set.admit_view(bad, perspective(1)).status == ViewSet::REFUSED_INVALID);
		CHECK(set.view_count() == 0);
	}
}

TEST_CASE("[GaussianSplatting][HLOD] a view with one loading instance is loading and publishes nothing") {
	auto tree_a = make_tree(IDENT);
	auto tree_b = make_tree(IDENT, 9);
	auto snap = snapshot(tree_a);
	SnapshotAsset b;
	b.asset_key = 0xB0B;
	b.data = tree_b;
	b.bake_rule_revision = 1;
	b.payload_bytes = 500;
	snap.assets.push_back(b);
	SnapshotInstance inst_b = snap.instances[0];
	inst_b.instance_key = 22;
	inst_b.asset_index = 1;
	snap.instances.write[0].caps = caps(50, 4, 500);
	inst_b.caps = caps(50, 4, 500);
	snap.instances.push_back(inst_b);
	ViewSet set;
	CHECK(set.admit_view(snap, perspective(1)).status == ViewSet::ADMITTED);
	snap.views.push_back(perspective(1));
	// Instance A (key 11) is fully resident; instance B (key 22) has no resident root yet.
	Vector<uint8_t> none;
	none.resize(7);
	none.fill(1);
	none.write[0] = 0;
	snap.assets.write[1].resident = none;
	Vector<ViewSet::ViewResult> results;
	CHECK(run(set, snap, results) == ViewSet::SNAPSHOT_OK);
	if (results.size() != 1) { FAIL("expected one result"); return; }
	CHECK(results[0].readiness == ViewSet::LOADING);
	CHECK(results[0].worst_status == CutHistory::UNAVAILABLE);
	CHECK(results[0].drawn_count == 0);
	CHECK(results[0].draw_generation == 0);
	uint32_t n = 99;
	CHECK(set.drawn(1, n) == nullptr);
	CHECK(n == 0); // A's complete cut is not exposed on its own.
	snap.assets.write[1].resident = Vector<uint8_t>();
	CHECK(run(set, snap, results) == ViewSet::SNAPSHOT_OK);
	if (results.size() != 1) { FAIL("expected one result"); return; }
	CHECK(results[0].readiness == ViewSet::READY);
	const DrawRecord *r = set.drawn(1, n);
	if (!r || n != 8) { FAIL("expected both instances' leaves"); return; }
	CHECK(r[0].instance_key == 11);
	CHECK(r[n - 1].instance_key == 22);
}

TEST_CASE("[GaussianSplatting][HLOD] a drawn node that loses residency never stays in the published set") {
	auto tree = make_tree(IDENT);
	auto snap = snapshot(tree);
	ViewSet set;
	CHECK(set.admit_view(snap, perspective(1)).status == ViewSet::ADMITTED);
	snap.views.push_back(perspective(1));
	Vector<ViewSet::ViewResult> results;
	run(set, snap, results);
	CHECK(same(nodes_of(set, 1), { 3, 4, 5, 6 }));
	const uint64_t generation = results.size() == 1 ? results[0].draw_generation : 0;
	// Steady state: leaf 5 is evicted. The new cut keeps its resident parent instead of the evicted leaf.
	Vector<uint8_t> resident;
	resident.resize(7);
	resident.fill(1);
	resident.write[5] = 0;
	snap.assets.write[0].resident = resident;
	run(set, snap, results);
	if (results.size() != 1) { FAIL("expected one result"); return; }
	CHECK(results[0].readiness == ViewSet::READY);
	CHECK(results[0].draw_generation == generation + 1);
	const Vector<uint32_t> after = nodes_of(set, 1);
	CHECK(same(after, { 3, 4, 2 }));
	for (int i = 0; i < after.size(); ++i) { CHECK(resident[after[i]] == 1); }
	// The root itself is evicted: nothing complete exists, so the view is loading and exposes nothing.
	resident.write[0] = 0;
	snap.assets.write[0].resident = resident;
	run(set, snap, results);
	if (results.size() != 1) { FAIL("expected one result"); return; }
	CHECK(results[0].readiness == ViewSet::LOADING);
	CHECK(nodes_of(set, 1).is_empty());
	// Residency returns: ready again with the full cut.
	snap.assets.write[0].resident = Vector<uint8_t>();
	run(set, snap, results);
	if (results.size() != 1) { FAIL("expected one result"); return; }
	CHECK(results[0].readiness == ViewSet::READY);
	CHECK(same(nodes_of(set, 1), { 3, 4, 5, 6 }));
}

// #1472: the route sizes the overlap storage from this, so the view result must carry what the selector reported.
TEST_CASE("[GaussianSplatting][HLOD] a view result carries the record demand only the record cap refused (#1472)") {
	auto tree = make_tree(IDENT);
	for (int leg = 0; leg < 2; ++leg) {
		// Leg 0: 80 percent of 12.5 records admits 10; refining the second interior (16) is refused by records alone.
		// Leg 1: the splat cap refuses the same step, which more records would not admit.
		const Caps c = leg == 0 ? caps(100, 8, 12.5) : caps(10, 8, 1000);
		auto snap = snapshot(tree);
		snap.instances.write[0].caps = c;
		ViewSpec v = perspective(1);
		v.caps = c;
		ViewSet set;
		CHECK(set.admit_view(snap, v).status == ViewSet::ADMITTED);
		snap.views.push_back(v);
		Vector<ViewSet::ViewResult> results;
		run(set, snap, results);
		if (results.size() != 1) { FAIL("expected one result"); return; }
		CHECK(results[0].readiness == ViewSet::READY);
		CHECK(results[0].budget_bound);
		CHECK(results[0].selected_splats == 10);
		if (leg == 0) {
			CHECK(results[0].record_demand == doctest::Approx(16.0));
		} else {
			CHECK(results[0].record_demand == 0.0);
		}
	}
}

TEST_CASE("[GaussianSplatting][HLOD] equal-priority ties break on the stable key, not the array index, under budget pressure") {
	auto a = make_tree(IDENT);
	auto b = make_tree(SWAPPED); // Same hierarchy, sibling order reversed in the array.
	Vector<NodeKey> cuts[2];
	int idx = 0;
	for (const Ref<GaussianSplatHlodRuntimeData> &tree : { a, b }) {
		auto snap = snapshot(tree);
		snap.instances.write[0].caps = caps(10, 8, 1000); // Refining both interiors (16 splats) is refused.
		ViewSpec v = perspective(1);
		v.caps = caps(10, 8, 1000);
		ViewSet set;
		CHECK(set.admit_view(snap, v).status == ViewSet::ADMITTED);
		snap.views.push_back(v);
		Vector<ViewSet::ViewResult> results;
		run(set, snap, results);
		if (results.size() != 1) { FAIL("expected one result"); return; }
		CHECK(results[0].readiness == ViewSet::READY);
		CHECK(results[0].budget_bound); // The refusal really happened.
		CHECK(results[0].selected_splats == 10);
		cuts[idx++] = keys_of(set, 1);
	}
	if (cuts[0].size() != 3 || cuts[1].size() != 3) { FAIL("expected three-node cuts"); return; }
	for (int i = 0; i < 3; ++i) { CHECK(cuts[0][i] == cuts[1][i]); }
	// And the winner is the smaller key (semantic node 1's subtree), in both array orders.
	NodeKey leaf3;
	CHECK(make_node_key(*a.ptr(), 3, ASSET, leaf3));
	CHECK(cuts[0][0] == leaf3);
	// CutHistory with no rank keeps the pre-existing index tie-break (B1 behaviour is unchanged).
	CutHistory history;
	CHECK(history.reserve(7));
	CutRequest r;
	r.frustum_enabled = false;
	r.camera = Vector3(0, 0, 10);
	r.focal_pixels = 100;
	r.tau_pixels = 1;
	r.record_budget = 1000;
	r.splat_budget = 10;
	r.node_budget = 7;
	CHECK(history.select(*b.ptr(), r).selected_count == 3);
	// Slot 1 holds semantic node 2 in the swapped array: index order refines it (its leaves, x = +1 and +3, sit in
	// slots 3 and 4), the opposite of the key order used above.
	CHECK(b->nodes[history.selected_node(1)].bounds_center.x == 3.0f);
}

TEST_CASE("[GaussianSplatting][HLOD] a stationary stream retains motion hysteresis only while the camera moves") {
	auto tree = make_tree(IDENT);
	auto snap = snapshot(tree);
	if (snap.assets.size() != 1) { FAIL("test asset missing"); return; }
	Vector<uint8_t> resident;
	if (resident.resize(7) != OK) { FAIL("residency allocation failed"); return; }
	resident.fill(1);
	snap.assets.write[0].resident = resident;
	ViewSpec v = perspective(1);
	v.tau_pixels = 22;
	v.page_splats = 4;
	v.page_budget = 20;
	v.camera.z = 8;
	ViewSet set;
	if (set.admit_view(snap, v).status != ViewSet::ADMITTED) { FAIL("view admission failed"); return; }
	Vector<ViewSet::ViewResult> results;
	snap.views.push_back(v);
	if (snap.views.size() != 1) { FAIL("test view missing"); return; }
	for (int repeat = 0; repeat < 2; ++repeat) {
		snap.views.write[0].camera.z = 8; // Above the refinement band.
		run(set, snap, results);
		CHECK(same(nodes_of(set, 1), { 3, 4, 5, 6 }));
		snap.views.write[0].camera.z = 10; // Moving into the band preserves the leaves.
		run(set, snap, results);
		CHECK(same(nodes_of(set, 1), { 3, 4, 5, 6 }));
		run(set, snap, results); // Same pose again uses the cold threshold.
		CHECK(same(nodes_of(set, 1), { 1, 2 }));
	}
}
TEST_CASE("[GaussianSplatting][HLOD] a changed tau invalidates the refinement history") {
	auto tree = make_tree(IDENT);
	ViewSpec v = perspective(1);
	auto snap = snapshot(tree);
	ViewSet set;
	CHECK(set.admit_view(snap, v).status == ViewSet::ADMITTED);
	Vector<ViewSet::ViewResult> results;
	snap.views.push_back(v);
	run(set, snap, results); // tau 1: everything refined, interiors stamped as refined.
	CHECK(same(nodes_of(set, 1), { 3, 4, 5, 6 }));
	// tau 22: interior error ~26 lies in the hysteresis band (22, 27.5]. With stale stamps they would stay
	// refined; with the stamps dropped for the new policy the cut is what a cold start gives.
	snap.views.write[0].tau_pixels = 22;
	run(set, snap, results);
	ViewSet cold;
	CHECK(cold.admit_view(snap, v).status == ViewSet::ADMITTED);
	Vector<ViewSet::ViewResult> cold_results;
	run(cold, snap, cold_results);
	CHECK(same(nodes_of(cold, 1), { 1, 2 }));
	CHECK(same(nodes_of(set, 1), { 1, 2 }));
	// Unchanged policy keeps its history: next frame is a fixed point.
	run(set, snap, results);
	CHECK(same(nodes_of(set, 1), { 1, 2 }));
}
// Thread 4676033881: instances entering or leaving the view change the world's splat and record caps every frame they
// do (prepare_hlod_frame), and the caps are part of the policy hash. A cap-only change must not erase the temporal fade
// history: the cut change it causes blends when the headroom allows, and a running fade is not cut off.
static float drawn_fade(const ViewSet &p_set, uint64_t p_view, uint32_t p_node) {
	uint32_t n = 0;
	const DrawRecord *r = p_set.drawn(p_view, n);
	for (uint32_t i = 0; r && i < n; ++i) {
		if (r[i].node == p_node) { return r[i].fade; }
	}
	return 0.0f;
}
static Vector<uint32_t> sorted_nodes_of(const ViewSet &p_set, uint64_t p_view) {
	Vector<uint32_t> out = nodes_of(p_set, p_view);
	out.sort();
	return out;
}
TEST_CASE("[GaussianSplatting][HLOD] a cap-only policy change keeps the temporal fade history: the switch it causes blends (S6b)") {
	auto tree = make_tree(IDENT);
	ViewSpec v = perspective(1);
	v.fade_frames = 12;
	auto snap = snapshot(tree);
	snap.instances.write[0].caps = caps(3); // Root only (2 splats): its children (4) do not fit.
	ViewSet set;
	CHECK(set.admit_view(snap, v).status == ViewSet::ADMITTED);
	snap.views.push_back(v);
	Vector<ViewSet::ViewResult> results;
	for (int k = 0; k < 3; ++k) { run(set, snap, results); }
	CHECK(same(nodes_of(set, 1), { 0 }));
	CHECK(drawn_fade(set, 1, 0) == 1.0f);
	// Only the caps change (an instance entering the view frees reserve): the cut refines to the leaves (16 splats) and
	// the old root (2) fits the headroom, so the root -> leaves switch blends instead of popping.
	snap.instances.write[0].caps = caps(100);
	run(set, snap, results);
	const ViewSet::ViewResult *first = result_of(results, 1);
	if (!first) { FAIL("view result missing"); return; }
	CHECK(first->fade_groups == 1);
	CHECK(first->fade_snapped == 0);
	CHECK(same(sorted_nodes_of(set, 1), { 0, 3, 4, 5, 6 })); // Cut plus the old root, in any publication order.
	CHECK(drawn_fade(set, 1, 0) == 1.0f); // fade_cover(1 - 1/12): the old root keeps full weight for half the fade.
	const float leaf_first = drawn_fade(set, 1, 3);
	CHECK(leaf_first > 0.0f);
	CHECK(leaf_first < 1.0f);
	// A second cap-only change mid-fade (another instance leaves; the cut and the headroom still fit) continues the fade.
	snap.instances.write[0].caps = caps(90);
	run(set, snap, results);
	const ViewSet::ViewResult *second = result_of(results, 1);
	if (!second) { FAIL("view result missing"); return; }
	CHECK(second->fade_groups == 1);
	CHECK(same(sorted_nodes_of(set, 1), { 0, 3, 4, 5, 6 })); // Cut plus the old root, in any publication order.
	CHECK(drawn_fade(set, 1, 3) > leaf_first); // The running fade advanced; it was not restarted or cut off.
	CHECK(drawn_fade(set, 1, 3) < 1.0f);
	for (int k = 0; k < 12; ++k) { run(set, snap, results); }
	CHECK(same(nodes_of(set, 1), { 3, 4, 5, 6 })); // Converged: the leaves alone, at full weight.
	CHECK(drawn_fade(set, 1, 3) == 1.0f);
	// A refinement-policy change (tau) still drops the whole history: the new cut is drawn at once, never blended from
	// a configuration selected under another error threshold.
	snap.views.write[0].tau_pixels = 22;
	run(set, snap, results);
	const ViewSet::ViewResult *policy = result_of(results, 1);
	if (!policy) { FAIL("view result missing"); return; }
	CHECK(policy->fade_groups == 0);
	CHECK(same(nodes_of(set, 1), { 1, 2 }));
	CHECK(drawn_fade(set, 1, 1) == 1.0f);
}

// #1734: the record budget is the allocated overlap storage. It grows in small steps while the camera moves; neither a step up
// nor a step down may erase what the view remembers.
TEST_CASE("[GaussianSplatting][HLOD] a changed record budget or refinement record limit keeps the refinement history, a changed splat budget does not (#1734)") {
	struct Row { uint64_t splats; double records; uint32_t limit; bool kept; };
	// 80 percent of 13 to 14 holds one refined interior (10 records), not both (16). The refinement record limit is a record
	// cap as well (CutRequest::refinement_record_budget(): the smaller of the two): changing it keeps the stamps too.
	for (const Row &row : { Row{ 100, 13.0, 0, true }, Row{ 100, 13.001, 0, true }, Row{ 100, 14.0, 0, true }, Row{ 100, 12.6, 0, true },
				 Row{ 100, 13.0, 14, true }, Row{ 100, 14.0, 13, true }, Row{ 99, 13.0, 0, false } }) {
		INFO("splats ", row.splats, " records ", row.records, " refinement limit ", row.limit);
		auto snap = snapshot(make_tree(IDENT));
		snap.instances.write[0].caps = caps(100, 8, 13.0);
		ViewSpec v = perspective(1);
		v.camera = Vector3(1, 0, 10); // Nearer to interior 2: it is the one refined.
		ViewSet set;
		CHECK(set.admit_view(snap, v).status == ViewSet::ADMITTED);
		snap.views.push_back(v);
		Vector<ViewSet::ViewResult> results;
		run(set, snap, results);
		CHECK(same(sorted_nodes_of(set, 1), { 1, 5, 6 }));
		// Centred: both interiors have the same error. The history keeps interior 2; without it the key order takes 1.
		snap.views.write[0].camera = Vector3(0, 0, 10);
		snap.instances.write[0].caps = caps(row.splats, 8, row.records);
		snap.views.write[0].refinement_record_limit = row.limit;
		run(set, snap, results);
		if (row.kept) {
			CHECK(same(sorted_nodes_of(set, 1), { 1, 5, 6 }));
		} else {
			CHECK(same(sorted_nodes_of(set, 1), { 2, 3, 4 }));
		}
	}
}
TEST_CASE("[GaussianSplatting][HLOD] a smaller record budget binds in the same selection, fades included, with the history kept (#1734)") {
	for (const uint32_t fade_frames : { 0u, 12u }) {
		auto snap = snapshot(make_tree(IDENT));
		ViewSpec v = perspective(1);
		v.fade_frames = fade_frames;
		ViewSet set;
		CHECK(set.admit_view(snap, v).status == ViewSet::ADMITTED);
		snap.views.push_back(v);
		Vector<ViewSet::ViewResult> results;
		for (int k = 0; k < 3; ++k) { run(set, snap, results); }
		CHECK(same(sorted_nodes_of(set, 1), { 3, 4, 5, 6 }));
		// No footprint in this tree: a node costs one record per splat. Each budget is tried right after the full cut's.
		for (const double budget : { 19.9, 13.0, 12.4, 5.0, 2.5, 13.0, 1000.0, 12.5 }) {
			INFO("fade frames ", fade_frames, " record budget ", budget);
			snap.instances.write[0].caps = caps(100, 8, budget);
			run(set, snap, results);
			const ViewSet::ViewResult *result = result_of(results, 1);
			if (!result) { FAIL("view result missing"); return; }
			CHECK(result->readiness == ViewSet::READY);
			CHECK(result->estimated_records <= 0.8 * budget);
			uint64_t drawn = 0;
			for (const uint32_t node : sorted_nodes_of(set, 1)) { drawn += node == 0 ? 2 : (node < 3 ? 2 : 4); }
			CHECK(double(drawn) <= 0.8 * budget); // The old configurations of a running fade count against it too.
		}
	}
}
TEST_CASE("[GaussianSplatting][HLOD] a smaller refinement record limit binds in the same selection, fades included, with the history kept (#1734)") {
	// The limit is not part of the cap policy (cap_policy_hash): like the record budget it must bind at once, not through
	// an invalidated history.
	for (const uint32_t fade_frames : { 0u, 12u }) {
		auto snap = snapshot(make_tree(IDENT));
		snap.instances.write[0].caps = caps(100, 8, 1000);
		ViewSpec v = perspective(1);
		v.fade_frames = fade_frames;
		v.caps = caps(100, 8, 1000);
		ViewSet set;
		CHECK(set.admit_view(snap, v).status == ViewSet::ADMITTED);
		snap.views.push_back(v);
		Vector<ViewSet::ViewResult> results;
		for (int k = 0; k < 3; ++k) { run(set, snap, results); }
		CHECK(same(sorted_nodes_of(set, 1), { 3, 4, 5, 6 }));
		for (const uint32_t limit : { 19u, 13u, 12u, 5u, 2u, 13u, 0u, 12u }) {
			INFO("fade frames ", fade_frames, " refinement record limit ", limit);
			snap.views.write[0].refinement_record_limit = limit;
			run(set, snap, results);
			const ViewSet::ViewResult *result = result_of(results, 1);
			if (!result) { FAIL("view result missing"); return; }
			CHECK(result->readiness == ViewSet::READY);
			if (!limit) { continue; } // No limit: the record budget (1000) alone, so refinement may resume.
			uint64_t drawn = 0;
			for (const uint32_t node : sorted_nodes_of(set, 1)) { drawn += node == 0 ? 2 : (node < 3 ? 2 : 4); }
			CHECK(double(drawn) <= MAX(0.8 * limit, 2.0)); // The root (2 records) is the floor of a cut.
		}
	}
}
TEST_CASE("[GaussianSplatting][HLOD] the drawn set of a running fade is priced with the view angle, with culling on or off (#1734)") {
	for (const bool culling : { true, false }) {
		INFO("culling ", culling);
		auto tree = make_tree(IDENT);
		for (int i = 0; i < 7; ++i) { tree->nodes.write[i].footprint = 1.0; }
		auto snap = snapshot(tree);
		snap.instances.write[0].caps = caps(3, 8, 1000);
		ViewSpec v = perspective(1);
		v.fade_frames = 12;
		v.frustum_enabled = culling;
		Projection p;
		p.set_perspective(100.0f, 16.0f / 9.0f, 0.05f, 400.0f);
		const Vector<Plane> planes = p.get_projection_planes(Transform3D(Basis(), v.camera));
		if (planes.size() != 6) { FAIL("planes missing"); return; }
		for (int i = 0; i < 6; ++i) { v.frustum[i] = planes[i]; }
		ViewSet set;
		CHECK(set.admit_view(snap, v).status == ViewSet::ADMITTED);
		snap.views.push_back(v);
		Vector<ViewSet::ViewResult> results;
		for (int k = 0; k < 3; ++k) { run(set, snap, results); }
		snap.instances.write[0].caps = caps(100, 8, 1000);
		run(set, snap, results);
		CHECK(same(sorted_nodes_of(set, 1), { 0, 3, 4, 5, 6 })); // The old root on top of the leaves.
		double expected = 0.0;
		for (const uint32_t node : sorted_nodes_of(set, 1)) {
			const auto &n = tree->nodes[node];
			expected += gs_hlod_runtime::estimate_overlap_records(n.topology.payload_count, 1.0, (n.bounds_center - v.camera).length(),
					n.topology.radius, 100.0, v.tile_area, 3.299262); // The angle factor of 100 degrees in 16:9.
		}
		CHECK(results[0].estimated_records == doctest::Approx(expected).epsilon(1.0e-4));
	}
}
TEST_CASE("[GaussianSplatting][HLOD] a record reservation is raised in place: the running fade goes on and the charge is admission's (#1734)") {
	auto snap = snapshot(make_tree(IDENT));
	snap.instances.write[0].caps = caps(3, 8, 1000);
	ViewSpec v = perspective(1);
	v.fade_frames = 12;
	ViewSet set;
	CHECK(set.admit_view(snap, v).status == ViewSet::ADMITTED);
	snap.views.push_back(v);
	Vector<ViewSet::ViewResult> results;
	for (int k = 0; k < 3; ++k) { run(set, snap, results); }
	snap.instances.write[0].caps = caps(100, 8, 1000); // Root to leaves: a fade starts.
	run(set, snap, results);
	const float before = drawn_fade(set, 1, 3);
	CHECK(before > 0.0f);
	CHECK(before < 1.0f);
	const uint64_t builds = set.tie_rank_builds(), bytes = set.allocated_bytes();
	// The storage grew: the view's and the instance's record budget exceed the reservation.
	snap.views.write[0].caps = caps(100, 8, 1001);
	snap.instances.write[0].caps = caps(100, 8, 1001);
	run(set, snap, results);
	CHECK(results[0].reservation_exceeded);
	CHECK(set.raise_record_reservation(snap, snap.views[0]));
	run(set, snap, results);
	CHECK(results[0].readiness == ViewSet::READY);
	CHECK(results[0].fade_groups == 1);
	CHECK(drawn_fade(set, 1, 3) > before);
	CHECK(drawn_fade(set, 1, 3) < 1.0f);
	CHECK(set.tie_rank_builds() == builds);
	CHECK(set.allocated_bytes() == bytes);
	// The ledger charges what a fresh admission of the same caps charges.
	ViewSet fresh;
	CHECK(fresh.admit_view(snap, snap.views[0]).status == ViewSet::ADMITTED);
	ViewSet::Ledger raised, admitted;
	CHECK(set.ledger(snap, raised));
	CHECK(fresh.ledger(snap, admitted));
	CHECK(raised.total() == admitted.total());
	// Refused, with nothing changed: no growth, another cap grew as well, an unknown view, a budget that no longer holds it.
	CHECK_FALSE(set.raise_record_reservation(snap, snap.views[0]));
	ViewSpec other = snap.views[0];
	other.caps = caps(101, 9, 2000);
	CHECK_FALSE(set.raise_record_reservation(snap, other));
	other.caps = caps(100, 9, 2000);
	CHECK_FALSE(set.raise_record_reservation(snap, other));
	other.caps = caps(100, 8, 2000);
	other.view_key = 2;
	CHECK_FALSE(set.raise_record_reservation(snap, other));
	other.view_key = 1;
	auto exact = snap;
	exact.budget.physical_bytes = raised.total() + 998; // 999 more records at 1 byte do not fit; one byte more does.
	CHECK_FALSE(set.raise_record_reservation(exact, other));
	ViewSet::Ledger unchanged;
	CHECK(set.ledger(snap, unchanged));
	CHECK(unchanged.total() == raised.total());
	exact.budget.physical_bytes += 1;
	CHECK(set.raise_record_reservation(exact, other));
	// Wind on the same instance needs a displacement table the view never reserved, with every cap and the draw storage
	// unchanged: that stays a re-admission.
	auto windy = snap;
	windy.instances.write[0].displacement_margin = 0.1;
	other.caps = caps(100, 8, 2500);
	CHECK_FALSE(set.raise_record_reservation(windy, other));
	CHECK(set.raise_record_reservation(snap, other));
	// A second instance does too.
	SnapshotInstance second = snap.instances[0];
	second.instance_key = 12;
	snap.instances.write[0].caps = caps(50, 4, 500);
	second.caps = caps(50, 4, 500);
	snap.instances.push_back(second);
	other.caps = caps(100, 8, 3000);
	CHECK_FALSE(set.raise_record_reservation(snap, other));
}

// An object that leaves the view returns its splats to the world: the view's splat share grows, its own storage does not.
TEST_CASE("[GaussianSplatting][HLOD] a splat share that grows is reserved in place: the running fade and the record limit go on") {
	auto snap = snapshot(make_tree(IDENT));
	snap.instances.write[0].caps = caps(3, 8, 1000);
	ViewSpec v = perspective(1);
	v.fade_frames = 12;
	v.caps = caps(100, 8, 1000);
	ViewSet set;
	CHECK(set.admit_view(snap, v).status == ViewSet::ADMITTED);
	snap.views.push_back(v);
	Vector<ViewSet::ViewResult> results;
	for (int k = 0; k < 3; ++k) { run(set, snap, results); }
	snap.instances.write[0].caps = caps(100, 8, 1000);
	run(set, snap, results);
	const float before = drawn_fade(set, 1, 3);
	CHECK(before > 0.0f);
	CHECK(before < 1.0f);
	snap.views.write[0].caps = caps(150, 8, 1000);
	snap.instances.write[0].caps = caps(150, 8, 1000);
	run(set, snap, results);
	CHECK(results[0].reservation_exceeded);
	CHECK(set.raise_record_reservation(snap, snap.views[0]));
	run(set, snap, results);
	CHECK(results[0].readiness == ViewSet::READY);
	CHECK(results[0].fade_groups == 1);
	CHECK(drawn_fade(set, 1, 3) > before);
	ViewSet fresh; // Charged as a fresh admission of the same caps.
	CHECK(fresh.admit_view(snap, snap.views[0]).status == ViewSet::ADMITTED);
	ViewSet::Ledger raised, admitted;
	CHECK(set.ledger(snap, raised));
	CHECK(fresh.ledger(snap, admitted));
	CHECK(raised.total() == admitted.total());
	auto tight = snap; // And refused, with nothing changed, where that does not fit.
	ViewSpec more = snap.views[0];
	more.caps = caps(100000000, 8, 1000);
	tight.instances.write[0].caps = more.caps;
	tight.budget.physical_bytes = raised.total();
	CHECK_FALSE(set.raise_record_reservation(tight, more));
	ViewSet::Ledger unchanged;
	CHECK(set.ledger(snap, unchanged));
	CHECK(unchanged.total() == raised.total());
}

TEST_CASE("[GaussianSplatting][HLOD] a raised record reservation keeps charging the view's shared page claims, under admission's limits (#1734)") {
	auto snap = snapshot(make_tree(IDENT));
	snap.instances.write[0].caps = caps(100, 8, 1000);
	ViewSpec v = perspective(1);
	v.page_splats = 4;
	v.page_budget = 20;
	v.page_generation = 1; // Shared page claims: admit_view() charges them in the view's reservation.
	v.caps = caps(100, 8, 1000);
	ViewSet set;
	CHECK(set.admit_view(snap, v).status == ViewSet::ADMITTED);
	v.caps = caps(100, 8, 1001);
	snap.instances.write[0].caps = v.caps;
	CHECK(set.raise_record_reservation(snap, v));
	// The ledger charges what a fresh admission of the same caps charges, page claims included.
	ViewSet fresh;
	CHECK(fresh.admit_view(snap, v).status == ViewSet::ADMITTED);
	ViewSet::Ledger raised, admitted;
	CHECK(set.ledger(snap, raised));
	CHECK(fresh.ledger(snap, admitted));
	CHECK(raised.total() == admitted.total());
	// A record budget above the streamed ceiling: admission refuses it, so the raise refuses it too, with nothing changed.
	ViewSpec streamed = v;
	streamed.set_streamed_overlap(1001, 1001, 0);
	streamed.caps = caps(100, 8, 1002);
	snap.instances.write[0].caps = streamed.caps;
	ViewSet probe;
	CHECK(probe.admit_view(snap, streamed).status == ViewSet::REFUSED_CAPS);
	CHECK_FALSE(set.raise_record_reservation(snap, streamed));
	streamed.set_streamed_overlap(1002, 1002, 0); // Within the ceiling it is raised.
	ViewSet::Ledger before_raise;
	CHECK(set.ledger(snap, before_raise));
	CHECK(before_raise.total() == raised.total());
	CHECK(set.raise_record_reservation(snap, streamed));
	// An empty snapshot, which admission refuses, is refused too.
	auto empty = snap;
	empty.instances.clear();
	streamed.caps = caps(100, 8, 1003);
	streamed.set_streamed_overlap(1003, 1003, 0);
	CHECK_FALSE(set.raise_record_reservation(empty, streamed));
	// With no record bytes on the ledger, admission reserves the whole streamed ceiling; a raise does the same, so a budget
	// that grows up to the new ceiling needs no further raise.
	auto free_records = snap;
	free_records.budget.record_bytes_per_record = 0;
	ViewSpec ceiling = v;
	ceiling.caps = caps(100, 8, 1000);
	ceiling.set_streamed_overlap(1001, 1001, 0);
	free_records.instances.write[0].caps = ceiling.caps;
	ViewSet zero;
	CHECK(zero.admit_view(free_records, ceiling).status == ViewSet::ADMITTED);
	ceiling.caps = caps(100, 8, 1001);
	free_records.instances.write[0].caps = ceiling.caps;
	CHECK_FALSE(zero.raise_record_reservation(free_records, ceiling)); // Admission already reserved 1001.
	ceiling.caps = caps(100, 8, 1002);
	ceiling.set_streamed_overlap(1010, 1010, 0);
	free_records.instances.write[0].caps = ceiling.caps;
	CHECK(zero.raise_record_reservation(free_records, ceiling));
	ceiling.caps = caps(100, 8, 1010);
	free_records.instances.write[0].caps = ceiling.caps;
	CHECK_FALSE(zero.raise_record_reservation(free_records, ceiling)); // The raise reserved the ceiling, 1010.
}

TEST_CASE("[GaussianSplatting][HLOD] a snapshot that outgrows a view's reservation is reported, not failed, until re-admitted") {
	auto tree = make_tree(IDENT);
	auto snap = snapshot(tree, 1000, 1000000);
	snap.instances.write[0].caps = caps(50, 4, 500);
	ViewSet set;
	CHECK(set.admit_view(snap, perspective(1)).status == ViewSet::ADMITTED); // View caps (100, 8, 1000) leave room.
	snap.views.push_back(perspective(1));
	Vector<ViewSet::ViewResult> results;
	run(set, snap, results);
	if (results.size() != 1) { FAIL("expected one result"); return; }
	CHECK(results[0].readiness == ViewSet::READY);
	SnapshotInstance second = snap.instances[0];
	second.instance_key = 12;
	snap.instances.push_back(second); // Within the view's caps, but its workspace and draw storage were never reserved.
	CHECK(run(set, snap, results) == ViewSet::SNAPSHOT_OK);
	if (results.size() != 1) { FAIL("expected one result"); return; }
	CHECK(results[0].readiness == ViewSet::NOT_ADMITTED);
	CHECK(results[0].reservation_exceeded);
	CHECK(nodes_of(set, 1).is_empty());
	CHECK(set.remove_view(1));
	CHECK(set.admit_view(snap, perspective(1)).status == ViewSet::ADMITTED);
	run(set, snap, results);
	if (results.size() != 1) { FAIL("expected one result"); return; }
	CHECK(results[0].readiness == ViewSet::READY);
}

TEST_CASE("[GaussianSplatting][HLOD] steady-state selection allocates nothing") {
	auto tree = make_tree(IDENT);
	auto snap = snapshot(tree);
	SnapshotInstance second = snap.instances[0];
	second.instance_key = 5;
	snap.instances.write[0].caps = caps(50, 4, 500);
	second.caps = caps(50, 4, 500);
	snap.instances.push_back(second);
	ViewSet set;
	CHECK(set.admit_view(snap, perspective(1)).status == ViewSet::ADMITTED);
	CHECK(set.admit_view(snap, box_view(2)).status == ViewSet::ADMITTED);
	snap.views.push_back(perspective(1));
	snap.views.push_back(box_view(2));
	// Control: the counter below does see an ordinary Vector allocation.
	const uint64_t control_before = Memory::get_mem_usage();
	Vector<uint8_t> control;
	control.resize(4096);
	CHECK(Memory::get_mem_usage() > control_before);
	for (int i = 0; i < 3; ++i) { set.select(snap); } // Warm-up.
	const uint64_t bytes = set.allocated_bytes();
	const uint64_t usage = Memory::get_mem_usage();
	uint32_t count_before = 0;
	const ViewSet::ViewResult *results_before = set.results(count_before);
	for (int frame = 0; frame < 64; ++frame) {
		// Move the camera and change tau: the work changes, the storage must not.
		snap.views.write[0].camera = Vector3(0.01f * frame, 0, 10 + 0.02f * frame);
		snap.views.write[1].tau_pixels = (frame & 1) ? 1.0 : 1.5;
		CHECK(set.select(snap) == ViewSet::SNAPSHOT_OK);
	}
	uint32_t count_after = 0;
	CHECK(set.results(count_after) == results_before);
	CHECK(count_after == 2);
	CHECK(set.allocated_bytes() == bytes);
	CHECK(Memory::get_mem_usage() == usage);
	// Admitting more work is allowed to allocate; that is the contrast the counter must show.
	const uint64_t before_admit = Memory::get_mem_usage();
	CHECK(set.admit_view(snap, perspective(3)).status == ViewSet::ADMITTED);
	CHECK(Memory::get_mem_usage() > before_admit);
}

// ---- Package B3: the renderer per-view cuts live in ViewSet, owned through RenderFrameContextManager. ----
// CPU only: select_hlod_view() is the same entry the render path calls; the RenderSceneBuffersRD token lookup
// (acquire_hlod_identity) is the only part that needs a live buffers object and is covered by the GPU gate.
static bool all_live(const HlodViewIdentity &) { return true; } // Fake buffers ids: nothing resolves in ObjectDB.
static HlodViewIdentity identity_of(uint64_t p_buffers, uint64_t p_target, uint64_t p_epoch) {
	HlodViewIdentity id;
	id.buffers = ObjectID(p_buffers);
	id.target = RID::from_uint64(p_target);
	id.epoch = p_epoch;
	return id;
}

TEST_CASE("[GaussianSplatting][HLOD] a falling object share keeps the streamed view reservation") {
	auto snap = snapshot(make_tree(IDENT));
	if (snap.assets.size() != 1 || snap.instances.size() != 1) { FAIL("missing test snapshot"); return; }
	snap.budget = ResidencyBudget(); // Same CPU-only reservation as prepare_hlod_frame().
	snap.budget.physical_bytes = 100000;
	auto &resident = snap.assets.write[0].resident;
	if (resident.resize(7) != OK) { FAIL("missing residency mask"); return; }
	resident.fill(1);
	RenderFrameContextManager mgr;
	mgr.set_hlod_liveness_check(&all_live);
	const HlodViewIdentity id = identity_of(101, 7, 5);
	ViewSpec spec = perspective(0);
	spec.page_splats = 4;
	spec.page_budget = 20;
	spec.page_generation = 1;
	spec.set_streamed_overlap(1201283, 1265419, 0);
	uint64_t bytes = 0;
	for (int i = 0; i < 5; ++i) {
		const double objects = 101700.25 - 10.0 * (i <= 2 ? i : 4 - i);
		spec.camera.z = 10.0f + float(i) * 0.1f;
		spec.caps.record_budget = 1201283.0 - objects;
		snap.instances.write[0].caps = spec.caps;
		const HlodViewOutcome out = mgr.select_hlod_view(id, 1, snap, spec);
		CHECK(out.active());
		CHECK(out.admitted_now == (i == 0));
		const uint64_t allocated = mgr.get_hlod_view_set().allocated_bytes();
		if (!i) { bytes = allocated; }
		CHECK(allocated == bytes);
	}
}

// The root has one ordinary transition to a pair of visible children.
static bool motion_snapshot(SelectionSnapshot &r_snap, ViewSpec &r_spec) {
	auto data = make_tree(IDENT);
	if (data->nodes.size() != 7) { return false; }
	for (int i = 1; i < 3; ++i) {
		data->nodes.write[i].topology.geometric_error = 0;
		data->nodes.write[i].footprint = 128;
	}
	r_snap = snapshot(data);
	if (r_snap.assets.size() != 1 || r_snap.instances.size() != 1) { return false; }
	r_snap.budget = ResidencyBudget();
	r_snap.budget.physical_bytes = 100000;
	auto &resident = r_snap.assets.write[0].resident;
	if (resident.resize(7) != OK) { return false; }
	resident.fill(1);
	r_spec = perspective(0);
	r_spec.orthographic = true;
	r_spec.page_splats = 4;
	r_spec.page_budget = 20;
	r_spec.page_generation = 1;
	return true;
}

// The unbounded control measures this selector's projected costs. Keep
// its topology fixed, even when the footprint estimator changes.
static bool ordinary_cost(const SelectionSnapshot &p_snap, double p_focal, double &r_cost) {
	CutHistory history;
	if (!history.reserve(7)) { return false; }
	CutRequest r;
	r.frustum_enabled = false;
	r.orthographic = true;
	r.focal_pixels = p_focal;
	r.tile_area = 256;
	r.tau_pixels = 1;
	r.record_budget = 2000000;
	r.splat_budget = 100;
	r.node_budget = 7;
	const auto cut = history.select(*p_snap.assets[0].data.ptr(), r);
	r_cost = cut.estimated_records;
	return cut.status == CutHistory::COMPLETE && !cut.budget_bound && cut.selected_count == 2 &&
			history.selected_node(0) == 1 && history.selected_node(1) == 2 && cut.selected_splats == 4 &&
			std::isfinite(r_cost) && r_cost > 0;
}

TEST_CASE("[GaussianSplatting][HLOD] a moving stream uses funded ordinary groups in the current selection") {
	SelectionSnapshot snap;
	ViewSpec spec;
	if (!motion_snapshot(snap, spec)) { FAIL("missing test snapshot"); return; }
	RenderFrameContextManager mgr;
	mgr.set_hlod_liveness_check(&all_live);
	const HlodViewIdentity id = identity_of(101, 7, 5);
	constexpr uint32_t capacity = 1201283;
	constexpr uint32_t admitted = 1265419;
	gs_hlod_bundle::OverlapWorldNeed tracked{ 1080000, capacity };
	spec.set_streamed_overlap(capacity, admitted, 0);
	double previous = 0.0;
	for (int i = 0; i <= 70; ++i) {
		const double objects = 101700.25 - i * 1.25;
		spec.caps.record_budget = double(capacity) - objects;
		snap.instances.write[0].caps = spec.caps;
		spec.refinement_record_limit = uint32_t(tracked.world_records);
		spec.focal_pixels = 932.0 + 0.055 * i;
		double cost = 0.0;
		if (!ordinary_cost(snap, spec.focal_pixels, cost)) { FAIL("invalid reference cut"); return; }
		const HlodViewOutcome out = mgr.select_hlod_view(id, 1, snap, spec);
		CHECK(out.active());
		CHECK(out.admitted_now == (i == 0));
		CHECK(cost > kRecordAdmissionFactor * spec.refinement_record_limit);
		CHECK(cost <= kRecordAdmissionFactor * spec.caps.record_budget);
		if (i == 0) {
			CHECK_FALSE(out.view.used_funded_limit);
			CHECK(out.record_count == 1);
			CHECK(out.view.record_demand == doctest::Approx(cost));
		} else {
			CHECK(cost - previous >= 98.0);
			CHECK(cost - previous <= 106.0);
			CHECK(out.record_count == 2);
			CHECK(out.view.estimated_records == doctest::Approx(cost));
			CHECK(out.view.funded_records == doctest::Approx(cost));
			CHECK(out.view.record_demand == 0.0);
			CHECK_FALSE(out.view.budget_bound);
			gs_hlod_bundle::recognize_used_world_records(tracked, out.view.funded_records, capacity, spec.caps.record_budget);
			CHECK(gs_hlod_bundle::world_plus_objects_overlap_records(tracked.world_records, objects) <= capacity);
		}
		previous = cost;
	}
	spec.refinement_record_limit = uint32_t(tracked.world_records);
	for (int i = 0; i < 3; ++i) {
		const HlodViewOutcome stop = mgr.select_hlod_view(id, 1, snap, spec);
		CHECK_FALSE(stop.view.used_funded_limit);
		CHECK(stop.record_count == 2);
		CHECK(stop.view.record_demand == 0.0);
	}
	RenderFrameContextManager cold;
	cold.set_hlod_liveness_check(&all_live);
	spec.refinement_record_limit = 1080000;
	const HlodViewOutcome start = cold.select_hlod_view(id, 1, snap, spec);
	CHECK(start.record_count == 1);
	gs_hlod_bundle::OverlapWorldNeed fresh{ 1080000, capacity };
	gs_hlod_bundle::recognize_funded_world_demand(fresh, start.view.record_demand, double(capacity) - spec.caps.record_budget,
			capacity, admitted, 0u);
	spec.refinement_record_limit = uint32_t(fresh.world_records);
	const HlodViewOutcome rest = cold.select_hlod_view(id, 1, snap, spec);
	CHECK(rest.record_count == 2);
	CHECK(rest.view.estimated_records == doctest::Approx(previous));
}

TEST_CASE("[GaussianSplatting][HLOD] a moving stream respects physical admission target and fractional object costs") {
	for (bool missing : { false, true }) {
		for (int constraint = 0; constraint < 6; ++constraint) {
			SelectionSnapshot snap;
			ViewSpec spec;
			if (!motion_snapshot(snap, spec)) { FAIL("missing test snapshot"); return; }
			RenderFrameContextManager mgr;
			mgr.set_hlod_liveness_check(&all_live);
			const HlodViewIdentity id = identity_of(101, 7, 5);
			double cost = 0.0;
			if (!ordinary_cost(snap, 100.25, cost)) { FAIL("invalid reference cut"); return; }
			const double exact = cost / kRecordAdmissionFactor;
			CHECK(exact > 12000.0);
			CHECK(exact < 14000.0);
			CHECK(exact != std::floor(exact));
			const uint32_t capacity = 14000 - (constraint == 1);
			const uint32_t rf = 14000 - (constraint == 2);
			const uint32_t target = uint32_t(exact) + (constraint == 3 ? 0u : 1u);
			const double objects = 14000.0 - exact + (constraint == 4 ? 0.125 : (constraint == 5 ? -0.125 : 0.0));
			spec.set_streamed_overlap(capacity, rf, target);
			spec.caps.record_budget = double(spec.stream_records) - objects;
			snap.instances.write[0].caps = spec.caps;
			spec.refinement_record_limit = 11000;
			spec.fade_frames = 4;
			if (missing) { snap.assets.write[0].resident.write[2] = 0; }
			CHECK(mgr.select_hlod_view(id, 1, snap, spec).record_count == 1);
			spec.focal_pixels = 100.25;
			const HlodViewOutcome moving = mgr.select_hlod_view(id, 1, snap, spec);
			const bool fits = constraint == 0 || constraint == 5;
			CHECK(moving.active());
			CHECK(moving.record_count == (fits && !missing ? 2 : 1));
			CHECK(moving.view.desired_count == (fits && missing ? 1 : 0));
			CHECK(moving.view.fade_groups == 0);
			CHECK(moving.view.record_demand == doctest::Approx(fits ? 0.0 : cost));
			CHECK(moving.view.funded_records == doctest::Approx(fits ? cost : 0.0));
			gs_hlod_bundle::OverlapWorldNeed tracked{ 11000, capacity };
			gs_hlod_bundle::recognize_used_world_records(tracked, moving.view.funded_records, capacity,
					MIN(double(target), spec.caps.record_budget));
			CHECK(gs_hlod_bundle::world_plus_objects_overlap_records(tracked.world_records, objects) <= spec.stream_records);
			spec.refinement_record_limit = uint32_t(tracked.world_records);
			if (missing) { snap.assets.write[0].resident.write[2] = 1; }
			const HlodViewOutcome stop = mgr.select_hlod_view(id, 1, snap, spec);
			CHECK(stop.record_count == (fits ? 2 : 1));
			CHECK(stop.view.fade_groups == 0);

			// Cold stationary comparison at the same fractional boundary.
			// No movement exception, readmission or growth is available.
			RenderFrameContextManager cold;
			cold.set_hlod_liveness_check(&all_live);
			spec.refinement_record_limit = 11000;
			const HlodViewOutcome first = cold.select_hlod_view(id, 1, snap, spec);
			CHECK(first.record_count == 1);
			CHECK_FALSE(first.view.used_funded_limit);
			CHECK(first.view.record_demand == doctest::Approx(cost));
			gs_hlod_bundle::OverlapWorldNeed fresh{ 11000, capacity };
			const uint32_t requested = gs_hlod_bundle::streamed_world_record_request(fresh,
					first.view.record_demand, objects, capacity, rf, target);
			CHECK((requested <= spec.stream_records) == fits);
			CHECK(fresh.world_records == tracked.world_records);
			spec.refinement_record_limit = uint32_t(fresh.world_records);
			const HlodViewOutcome rest = cold.select_hlod_view(id, 1, snap, spec);
			CHECK_FALSE(rest.admitted_now);
			CHECK(rest.record_count == (fits ? 2 : 1));
			CHECK(rest.view.estimated_records == doctest::Approx(stop.view.estimated_records));
		}
	}
}

// The record limit of a view follows from the target, its size and the most the budget admits. What an earlier view asked for, and
// the store that was enlarged for it, change nothing for the next one.
TEST_CASE("[GaussianSplatting][HLOD] a streamed view's record limit follows from its size and leaves no trace in the next view") {
	using gs_hlod_bundle::view_overlap_limit;
	static constexpr uint32_t TARGET = 4219000, ANY = UINT32_MAX;
	CHECK(view_overlap_limit(TARGET, 1920 * 1080, ANY) == TARGET);
	CHECK(view_overlap_limit(TARGET, 640 * 360, ANY) == TARGET); // Never below the target.
	CHECK(view_overlap_limit(TARGET, 0, ANY) == TARGET);
	CHECK(view_overlap_limit(TARGET, 3840 * 2160, ANY) == 4u * TARGET);
	CHECK(view_overlap_limit(TARGET, 2560 * 1440, ANY) == uint32_t(double(TARGET) * 2560.0 * 1440.0 / (1920.0 * 1080.0)));
	CHECK(view_overlap_limit(TARGET, 3840 * 2160, 9000000) == 9000000); // Never above what the budget admits.
	CHECK(view_overlap_limit(TARGET, 640 * 360, 3000000) == 3000000);
	CHECK(view_overlap_limit(0, 3840 * 2160, ANY) == 0);
	CHECK(view_overlap_limit(4000000000u, uint64_t(1) << 40, ANY) == ANY);
	gs_hlod_budget::OverlapSort sort;
	const uint64_t g = uint64_t(2) << 30, cap = gs_hlod_budget::overlap_cap_records(g, sort);
	CHECK(gs_hlod_budget::overlap_storage_bytes(cap, sort) <= g / 4u);
	CHECK(gs_hlod_budget::overlap_storage_bytes(cap + cap / 20u, sort) > g / 4u);

	SelectionSnapshot snap;
	ViewSpec spec;
	if (!motion_snapshot(snap, spec)) { FAIL("missing test snapshot"); return; }
	const HlodViewIdentity id = identity_of(101, 7, 5);
	static constexpr double LARGE = 100.0, SMALL = 50.0; // Pixels per metre: the larger view is twice as wide and high.
	double cost = 0.0;
	if (!ordinary_cost(snap, LARGE, cost)) { FAIL("invalid reference cut"); return; }
	const uint32_t need = uint32_t(cost / kRecordAdmissionFactor) + 1u;
	const uint32_t target = view_overlap_limit(need / 4u + 1u, 1000, ANY);
	const auto aim = [&](double p_focal, uint32_t p_limit, uint32_t p_store) {
		spec.focal_pixels = p_focal;
		spec.set_streamed_overlap(p_store, p_store, p_limit);
		spec.refinement_record_limit = p_limit;
		spec.caps.record_budget = double(p_store);
		snap.instances.write[0].caps = spec.caps;
	};
	RenderFrameContextManager used;
	used.set_hlod_liveness_check(&all_live);
	// The large view with a store below its need: the refused step names it, every frame alike.
	aim(LARGE, need, need / 2u);
	for (int i = 0; i < 4; ++i) {
		const HlodViewOutcome out = used.select_hlod_view(id, 1, snap, spec);
		CHECK(out.record_count == 1);
		CHECK(out.view.record_demand == doctest::Approx(cost));
	}
	aim(LARGE, need, need);
	HlodViewOutcome out = used.select_hlod_view(id, 1, snap, spec);
	CHECK(out.record_count == 2);
	CHECK(out.view.record_demand == 0.0);
	// One extreme frame, then the smaller view, beside the store the larger one needed: as in a manager that saw neither.
	aim(LARGE * 1000.0, need, need);
	used.select_hlod_view(id, 1, snap, spec);
	for (const double focal : { SMALL, LARGE }) { // The second does not fit the smaller limit.
		RenderFrameContextManager fresh;
		fresh.set_hlod_liveness_check(&all_live);
		for (int i = 0; i < 4; ++i) {
			aim(focal, target, need);
			const HlodViewOutcome after = used.select_hlod_view(id, 1, snap, spec);
			aim(focal, target, target);
			const HlodViewOutcome cold = fresh.select_hlod_view(id, 1, snap, spec);
			CHECK(after.record_count == cold.record_count);
			CHECK(after.view.selected_splats == cold.view.selected_splats);
			CHECK(after.view.record_demand == doctest::Approx(cold.view.record_demand));
			CHECK(after.view.estimated_records == doctest::Approx(cold.view.estimated_records));
		}
	}
}

TEST_CASE("[GaussianSplatting][HLOD] a moving stream forgets old poses on origin or content change and keeps band caps") {
	SelectionSnapshot snap;
	ViewSpec spec;
	if (!motion_snapshot(snap, spec)) { FAIL("missing test snapshot"); return; }
	RenderFrameContextManager mgr;
	mgr.set_hlod_liveness_check(&all_live);
	const HlodViewIdentity id = identity_of(101, 7, 5);
	spec.set_streamed_overlap(20000, 20000, 0);
	spec.caps.record_budget = 20000;
	snap.instances.write[0].caps = spec.caps;
	spec.refinement_record_limit = 11000;
	CHECK(mgr.select_hlod_view(id, 1, snap, spec).record_count == 1);
	++snap.origin_revision;
	spec.focal_pixels += 0.1;
	CHECK_FALSE(mgr.select_hlod_view(id, 1, snap, spec).view.used_funded_limit);
	++snap.assets.write[0].data->source_revision;
	spec.focal_pixels += 0.1;
	CHECK_FALSE(mgr.select_hlod_view(id, 1, snap, spec).view.used_funded_limit);
	spec.crossfade = true;
	spec.tau_pixels = 350;
	spec.focal_pixels += 0.1;
	CHECK_FALSE(mgr.select_hlod_view(id, 1, snap, spec).view.used_funded_limit);
	spec.focal_pixels += 0.1;
	const HlodViewOutcome moving = mgr.select_hlod_view(id, 1, snap, spec);
	CHECK(moving.view.used_funded_limit);
	CHECK(moving.record_count == 1);
	CHECK(moving.view.fade_refused == 1);
	CHECK(moving.view.funded_records == 0.0);
}

TEST_CASE("[GaussianSplatting][HLOD] renderer view is admitted, reused, refused and re-admitted across buffer lifetime and epoch") {
	auto tree = make_tree(IDENT);
	SelectionSnapshot snap = snapshot(tree, 0, 1000000);
	RenderFrameContextManager mgr;
	mgr.set_hlod_liveness_check(&all_live);
	ViewSpec spec = perspective(0);
	const HlodViewIdentity a = identity_of(101, 7, 5);

	HlodViewOutcome out = mgr.select_hlod_view(a, 1, snap, spec);
	CHECK(out.active());
	CHECK(out.admitted_now);
	CHECK(out.view.draw_generation == 1);
	CHECK(out.record_count == 4);
	CHECK(mgr.hlod_bound_view_count() == 1);
	CHECK(mgr.get_hlod_view_set().view_count() == 1);

	// Same buffers, target, epoch and snapshot: the same view, its history and generation carry on.
	out = mgr.select_hlod_view(a, 1, snap, spec);
	CHECK(out.active());
	CHECK_FALSE(out.admitted_now);
	CHECK(out.view.draw_generation == 2);

	// The buffers object was reconfigured (new lifetime epoch): the old view is dropped and a new one admitted.
	HlodViewIdentity next_epoch = a;
	next_epoch.epoch = 6;
	out = mgr.select_hlod_view(next_epoch, 1, snap, spec);
	CHECK(out.active());
	CHECK(out.admitted_now);
	CHECK(out.view.draw_generation == 1);
	CHECK(mgr.hlod_bound_view_count() == 1);
	CHECK(mgr.get_hlod_view_set().view_count() == 1); // Nothing leaked from the old epoch.
	CHECK(RenderFrameContextManager::hlod_view_key(a) != RenderFrameContextManager::hlod_view_key(next_epoch));

	// A different render target or snapshot object also starts a new view (the old slot rules).
	HlodViewIdentity next_target = next_epoch;
	next_target.target = RID::from_uint64(8);
	out = mgr.select_hlod_view(next_target, 1, snap, spec);
	CHECK(out.admitted_now);
	out = mgr.select_hlod_view(next_target, 2, snap, spec);
	CHECK(out.admitted_now);
	CHECK(mgr.get_hlod_view_set().view_count() == 1);

	// Refusal: a budget that cannot hold another view is explicit, leaves no half-admitted state and does
	// not disturb the admitted view.
	const HlodViewIdentity b = identity_of(202, 9, 5);
	SelectionSnapshot tiny = snapshot(tree, 0, 10);
	out = mgr.select_hlod_view(b, 1, tiny, spec);
	CHECK_FALSE(out.active());
	CHECK(String(out.fallback.reason) == "hlod_view_budget_refused");
	CHECK(out.record_count == 0);
	CHECK(out.records == nullptr);
	CHECK(mgr.hlod_bound_view_count() == 1);
	CHECK(mgr.get_hlod_view_set().view_count() == 1);
	// The refused buffers is re-admitted as soon as the budget allows it.
	out = mgr.select_hlod_view(b, 1, snap, spec);
	CHECK(out.active());
	CHECK(out.admitted_now);
	CHECK(mgr.get_hlod_view_set().view_count() == 2);
	out = mgr.select_hlod_view(next_target, 2, snap, spec);
	CHECK_FALSE(out.admitted_now);

	// Four live views at most: the fifth evicts the least recently used one, which is re-admitted on return.
	CHECK(mgr.select_hlod_view(identity_of(303, 10, 5), 1, snap, spec).active());
	CHECK(mgr.select_hlod_view(identity_of(404, 11, 5), 1, snap, spec).active());
	CHECK(mgr.hlod_bound_view_count() == 4);
	CHECK(mgr.select_hlod_view(b, 1, snap, spec).active()); // Refresh b: next_target is now the oldest.
	CHECK(mgr.select_hlod_view(identity_of(505, 12, 5), 1, snap, spec).admitted_now);
	CHECK(mgr.hlod_bound_view_count() == 4);
	CHECK(mgr.get_hlod_view_set().view_count() == 4);
	CHECK(mgr.select_hlod_view(next_target, 2, snap, spec).admitted_now); // It was evicted.
	CHECK(mgr.get_hlod_view_set().view_count() == 4);

	// An invalid identity never selects.
	out = mgr.select_hlod_view(HlodViewIdentity(), 1, snap, spec);
	CHECK_FALSE(out.active());
	CHECK(String(out.fallback.reason) == "complete_view_history_unavailable");

	mgr.clear_hlod_views();
	CHECK(mgr.hlod_bound_view_count() == 0);
	CHECK(mgr.get_hlod_view_set().view_count() == 0);
	CHECK(mgr.get_hlod_snapshot().assets.is_empty()); // The runtime snapshot is not kept alive.
}

TEST_CASE("[GaussianSplatting][HLOD] renderer policy change invalidates the refinement history through the view set") {
	auto tree = make_tree(IDENT);
	SelectionSnapshot snap = snapshot(tree, 0, 1000000);
	RenderFrameContextManager mgr;
	mgr.set_hlod_liveness_check(&all_live);
	ViewSpec spec = perspective(0);
	const HlodViewIdentity id = identity_of(101, 7, 5);
	auto nodes = [](const HlodViewOutcome &p_out) {
		Vector<uint32_t> v;
		for (uint32_t i = 0; i < p_out.record_count; ++i) { v.push_back(p_out.records[i].node); }
		return v;
	};
	HlodViewOutcome out = mgr.select_hlod_view(id, 1, snap, spec);
	CHECK(same(nodes(out), { 3, 4, 5, 6 }));
	// tau 22 is in the hysteresis band of the interiors: stale stamps would keep the leaves.
	spec.tau_pixels = 22;
	out = mgr.select_hlod_view(id, 1, snap, spec);
	CHECK_FALSE(out.admitted_now); // Invalidated in place, not by re-admission.
	CHECK(same(nodes(out), { 1, 2 }));
	RenderFrameContextManager cold;
	cold.set_hlod_liveness_check(&all_live);
	CHECK(same(nodes(cold.select_hlod_view(id, 1, snap, spec)), { 1, 2 }));
	// Unchanged policy keeps its history.
	out = mgr.select_hlod_view(id, 1, snap, spec);
	CHECK(same(nodes(out), { 1, 2 }));
}

TEST_CASE("[GaussianSplatting][HLOD] every non-ready view state falls back to the canonical route with an explicit reason") {
	using Cut = CutHistory;
	// Mapping table: nothing but READY is active, and every other state names its reason.
	ViewSet::ViewResult r;
	r.readiness = ViewSet::READY;
	CHECK(RenderFrameContextManager::hlod_fallback_for_view(r).reason == nullptr);
	struct Row {
		ViewSet::Readiness readiness;
		Cut::SelectStatus worst;
		bool exceeded;
		const char *reason;
		uint32_t bound;
		uint32_t dropped;
	};
	const Row rows[] = {
		{ ViewSet::LOADING, Cut::BOOTSTRAP_MISSING_RESIDENCY, false, "hlod_bootstrap_missing_residency", 1, 0 },
		{ ViewSet::LOADING, Cut::UNAVAILABLE, false, "cut_unavailable", 0, 0 },
		{ ViewSet::NOT_ADMITTED, Cut::BOOTSTRAP_INFEASIBLE, false, "hlod_bootstrap_infeasible", 1, 1 },
		{ ViewSet::NOT_ADMITTED, Cut::BOOTSTRAP_EXHAUSTED, false, "hlod_bootstrap_search_exhausted", 1, 0 },
		{ ViewSet::NOT_ADMITTED, Cut::COMPLETE, true, "hlod_view_reservation_exceeded", 1, 0 },
		{ ViewSet::NOT_ADMITTED, Cut::COMPLETE, false, "hlod_view_not_admitted", 1, 0 },
		{ ViewSet::FAILED, Cut::BOOTSTRAP_ARITHMETIC, false, "hlod_bootstrap_arithmetic_invalid", 0, 0 },
		{ ViewSet::FAILED, Cut::COMPLETE, false, "hlod_view_failed", 0, 0 },
		{ ViewSet::FAILED, Cut::INVALID, false, "hlod_view_failed", 0, 0 },
	};
	for (const Row &row : rows) {
		ViewSet::ViewResult v;
		v.readiness = row.readiness;
		v.worst_status = row.worst;
		v.reservation_exceeded = row.exceeded;
		const HlodFallback f = RenderFrameContextManager::hlod_fallback_for_view(v);
		REQUIRE(f.reason != nullptr);
		CHECK(String(f.reason) == String(row.reason));
		CHECK(f.budget_bound_frames == row.bound);
		CHECK(f.root_dropped_frames == row.dropped);
	}
	CHECK(RenderFrameContextManager::hlod_fallback_for_admission(ViewSet::ADMITTED).reason == nullptr);
	const ViewSet::AdmitStatus refusals[] = { ViewSet::REFUSED_INVALID, ViewSet::REFUSED_DUPLICATE, ViewSet::REFUSED_VIEW_LIMIT,
		ViewSet::REFUSED_CAPS, ViewSet::REFUSED_BUDGET, ViewSet::REFUSED_RESOURCES };
	for (ViewSet::AdmitStatus s : refusals) {
		CHECK(RenderFrameContextManager::hlod_fallback_for_admission(s).reason != nullptr);
	}
	CHECK(RenderFrameContextManager::hlod_fallback_for_snapshot(ViewSet::SNAPSHOT_OK).reason == nullptr);
	CHECK(String(RenderFrameContextManager::hlod_fallback_for_snapshot(ViewSet::SNAPSHOT_OVER_BUDGET).reason) == "hlod_snapshot_over_budget");
	CHECK(String(RenderFrameContextManager::hlod_fallback_for_snapshot(ViewSet::SNAPSHOT_INVALID).reason) == "hlod_snapshot_invalid");

	// End to end through the renderer entry, on a heavy-root tree that needs the bootstrap frontier.
	auto tree = make_tree(IDENT);
	tree->nodes.write[0].topology.payload_count = 100;
	tree->nodes.write[0].topology.radius = 50.0f;
	for (int i = 1; i < 3; ++i) { tree->nodes.write[i].topology.payload_count = 40; }
	SelectionSnapshot snap = snapshot(tree, 0, 1000000);
	snap.instances.write[0].caps = caps(90, 7, 1000);
	ViewSpec spec = perspective(0);
	spec.camera = Vector3(0, 0, 0);
	spec.tau_pixels = 1e9;
	spec.caps = caps(90, 7, 1000);
	RenderFrameContextManager mgr;
	mgr.set_hlod_liveness_check(&all_live);
	const HlodViewIdentity id = identity_of(101, 7, 5);
	HlodViewOutcome out = mgr.select_hlod_view(id, 1, snap, spec);
	CHECK(out.active());
	CHECK(out.record_count == 2);
	const uint64_t generation = out.view.draw_generation;

	// LOADING: a needed node loses residency. Not active, nothing published, no empty cut.
	Vector<uint8_t> resident;
	resident.resize(7);
	resident.fill(1);
	resident.write[2] = 0;
	snap.assets.write[0].resident = resident;
	out = mgr.select_hlod_view(id, 1, snap, spec);
	CHECK_FALSE(out.active());
	CHECK(out.view.readiness == ViewSet::LOADING);
	CHECK(String(out.fallback.reason) == "hlod_bootstrap_missing_residency");
	CHECK(out.records == nullptr);
	CHECK(out.record_count == 0);
	snap.assets.write[0].resident = Vector<uint8_t>();

	// NOT_ADMITTED: no complete frontier fits the instance splat cap.
	snap.instances.write[0].caps = caps(10, 7, 1000);
	out = mgr.select_hlod_view(id, 1, snap, spec);
	CHECK_FALSE(out.active());
	CHECK(out.view.readiness == ViewSet::NOT_ADMITTED);
	CHECK(String(out.fallback.reason) == "hlod_bootstrap_infeasible");
	CHECK(out.fallback.root_dropped_frames == 1);
	CHECK(out.records == nullptr);
	snap.instances.write[0].caps = caps(90, 7, 1000);

	// FAILED: invalid arithmetic input.
	ViewSpec nan_spec = spec;
	nan_spec.tau_pixels = std::numeric_limits<double>::quiet_NaN();
	out = mgr.select_hlod_view(id, 1, snap, nan_spec);
	CHECK_FALSE(out.active());
	CHECK(out.view.readiness == ViewSet::FAILED);
	CHECK(out.records == nullptr);

	// Recovery publishes a new complete set.
	out = mgr.select_hlod_view(id, 1, snap, spec);
	CHECK(out.active());
	CHECK(out.view.draw_generation > generation);

	// Outgrowing the reservation is repaired by one re-admission against the current snapshot.
	ViewSpec bigger = spec;
	bigger.caps = caps(200, 8, 1000);
	out = mgr.select_hlod_view(id, 1, snap, bigger);
	CHECK(out.active());
	CHECK(out.admitted_now);
	// More splats alone (an object left the view) are none.
	bigger.caps = caps(300, 8, 1000);
	snap.instances.write[0].caps = caps(250, 7, 1000);
	out = mgr.select_hlod_view(id, 1, snap, bigger);
	CHECK(out.active());
	CHECK_FALSE(out.admitted_now);
	snap.instances.write[0].caps = caps(90, 7, 1000);
	// A larger record budget alone (the overlap storage grew) is no re-admission: the view and its history go on (#1734).
	const uint64_t carried = out.view.draw_generation;
	bigger.caps = caps(300, 8, 1001);
	snap.instances.write[0].caps = caps(90, 7, 1001);
	out = mgr.select_hlod_view(id, 1, snap, bigger);
	CHECK(out.active());
	CHECK_FALSE(out.admitted_now);
	CHECK(out.view.draw_generation == carried + 1);
	snap.instances.write[0].caps = caps(90, 7, 1000);
	// ...and when the re-admission is refused the result is the explicit refusal, never an active cut.
	SelectionSnapshot tiny = snap;
	tiny.budget.physical_bytes = 10;
	ViewSpec biggest = spec;
	biggest.caps = caps(400, 7, 1000);
	out = mgr.select_hlod_view(id, 1, tiny, biggest);
	CHECK_FALSE(out.active());
	CHECK(String(out.fallback.reason) == "hlod_view_budget_refused");
	CHECK(mgr.hlod_bound_view_count() == 0);
	CHECK(mgr.get_hlod_view_set().view_count() == 0);
}

// ---- B3 review round ----
static Vector<uint64_t> g_live_buffers;
static bool test_liveness(const HlodViewIdentity &p_identity) {
	return g_live_buffers.has(uint64_t(p_identity.buffers));
}

TEST_CASE("[GaussianSplatting][HLOD] shrinking headroom keeps an affordable reservation active without re-admission") {
	auto tree = make_tree(IDENT);
	SelectionSnapshot snap = snapshot(tree, 0, 1000000);
	RenderFrameContextManager mgr;
	mgr.set_hlod_liveness_check(&all_live);
	ViewSpec spec = perspective(0);
	const HlodViewIdentity a = identity_of(101, 7, 5);
	const HlodViewIdentity b = identity_of(202, 8, 5);
	CHECK(mgr.select_hlod_view(a, 1, snap, spec).admitted_now);
	CHECK(mgr.select_hlod_view(b, 1, snap, spec).admitted_now);
	ViewSet::Ledger ledger;
	REQUIRE(mgr.get_hlod_view_set().ledger(snap, ledger));
	const uint64_t builds = mgr.get_hlod_view_set().tie_rank_builds();
	CHECK(builds == 1); // Both views share one rank table.
	// Headroom drops below the total of both reservations but stays above either one.
	snap.budget.physical_bytes = ledger.total() - 1;
	REQUIRE(snap.budget.physical_bytes >= ledger.view_bytes / 2);
	for (int frame = 0; frame < 3; ++frame) {
		HlodViewOutcome out = mgr.select_hlod_view(a, 1, snap, spec);
		CHECK(out.active());
		CHECK_FALSE(out.admitted_now);
		CHECK(out.view.draw_generation == uint64_t(2 + frame));
		out = mgr.select_hlod_view(b, 1, snap, spec);
		CHECK(out.active());
		CHECK_FALSE(out.admitted_now);
	}
	CHECK(mgr.get_hlod_view_set().tie_rank_builds() == builds); // No rank table was rebuilt.
	// A view that is genuinely unaffordable on its own is still withdrawn, explicitly.
	snap.budget.physical_bytes = ledger.view_bytes / 2 - 1;
	HlodViewOutcome out = mgr.select_hlod_view(a, 1, snap, spec);
	CHECK_FALSE(out.active());
	CHECK(String(out.fallback.reason) == "hlod_view_budget_refused");
	// Re-admitting unchanged content reuses the cached rank table.
	snap.budget.physical_bytes = 1000000;
	CHECK(mgr.select_hlod_view(a, 1, snap, spec).admitted_now);
	CHECK(mgr.get_hlod_view_set().tie_rank_builds() == builds);
	// New content revision builds a new table.
	tree->source_revision = 99;
	CHECK(mgr.select_hlod_view(a, 1, snap, spec).active());
	CHECK(mgr.get_hlod_view_set().tie_rank_builds() == builds + 1);
}

TEST_CASE("[GaussianSplatting][HLOD] content revisions under admitted views do not accumulate superseded rank tables") {
	// Successive edits (each a new content revision) commit while the same views stay admitted: no admission or
	// removal runs, so only select() can drop the table each revision supersedes.
	auto tree = make_tree(IDENT);
	SelectionSnapshot snap = snapshot(tree, 0, 1000000);
	RenderFrameContextManager mgr;
	mgr.set_hlod_liveness_check(&all_live);
	ViewSpec spec = perspective(0);
	const HlodViewIdentity a = identity_of(101, 7, 5);
	const HlodViewIdentity b = identity_of(202, 8, 5);
	CHECK(mgr.select_hlod_view(a, 1, snap, spec).admitted_now);
	CHECK(mgr.select_hlod_view(b, 1, snap, spec).admitted_now);
	const uint64_t builds = mgr.get_hlod_view_set().tie_rank_builds();
	const uint64_t steady_bytes = mgr.get_hlod_view_set().allocated_bytes();
	for (int revision = 0; revision < 8; ++revision) {
		tree->source_revision = 1000 + revision;
		HlodViewOutcome out = mgr.select_hlod_view(a, 1, snap, spec);
		CHECK(out.active());
		CHECK_FALSE(out.admitted_now);
		out = mgr.select_hlod_view(b, 1, snap, spec);
		CHECK(out.active());
		CHECK_FALSE(out.admitted_now);
		// One new table per revision, shared by both views; the superseded one is gone.
		CHECK(mgr.get_hlod_view_set().tie_rank_builds() == builds + 1 + revision);
		CHECK(mgr.get_hlod_view_set().allocated_bytes() == steady_bytes);
	}
}

TEST_CASE("[GaussianSplatting][HLOD] bindings of freed buffers or stale epochs are evicted before a new view is refused") {
	auto tree = make_tree(IDENT);
	SelectionSnapshot snap = snapshot(tree, 0, 1000000);
	RenderFrameContextManager mgr;
	mgr.set_hlod_liveness_check(&test_liveness);
	g_live_buffers.clear();
	ViewSpec spec = perspective(0);
	for (uint64_t id = 1; id <= 4; ++id) {
		g_live_buffers.push_back(id);
		CHECK(mgr.select_hlod_view(identity_of(id, 10 + id, 5), 1, snap, spec).admitted_now);
	}
	CHECK(mgr.hlod_bound_view_count() == 4);
	// Buffers 4 (the most recently used) were freed. The LRU rule alone would evict buffers 1 instead.
	g_live_buffers.erase(4);
	CHECK(mgr.select_hlod_view(identity_of(5, 15, 5), 1, snap, spec).admitted_now);
	g_live_buffers.push_back(5);
	CHECK(mgr.hlod_bound_view_count() == 4);
	CHECK(mgr.get_hlod_view_set().view_count() == 4);
	CHECK_FALSE(mgr.select_hlod_view(identity_of(1, 11, 5), 1, snap, spec).admitted_now); // Not evicted.
	// Budget refusal case: room for exactly the live views; a freed one is released first.
	ViewSet::Ledger ledger;
	REQUIRE(mgr.get_hlod_view_set().ledger(snap, ledger));
	snap.budget.physical_bytes = ledger.total();
	g_live_buffers.erase(2);
	g_live_buffers.push_back(6);
	CHECK(mgr.select_hlod_view(identity_of(6, 16, 5), 1, snap, spec).admitted_now);
	CHECK(mgr.get_hlod_view_set().view_count() == 4);
	// A stale epoch is not live: with the check rejecting it, its reservation goes.
	mgr.set_hlod_liveness_check(nullptr); // Default check: these buffers do not exist in ObjectDB.
	CHECK(mgr.evict_stale_hlod_bindings() == 4);
	CHECK(mgr.get_hlod_view_set().view_count() == 0);
	mgr.set_hlod_liveness_check(&test_liveness);
}

static bool none_live(const HlodViewIdentity &) { return false; }

TEST_CASE("[GaussianSplatting][HLOD] a view is live only while it is bound and its buffers still resolve") {
	auto tree = make_tree(IDENT);
	SelectionSnapshot snap = snapshot(tree, 0, 1000000);
	RenderFrameContextManager mgr;
	mgr.set_hlod_liveness_check(&all_live);
	const HlodViewIdentity a = identity_of(101, 7, 5);
	const HlodViewIdentity b = identity_of(102, 8, 5);
	const uint64_t key_a = RenderFrameContextManager::hlod_view_key(a);
	const uint64_t key_b = RenderFrameContextManager::hlod_view_key(b);
	CHECK_FALSE(mgr.is_hlod_view_live(key_a)); // Never bound.
	CHECK(mgr.select_hlod_view(a, 1, snap, perspective(0)).active());
	CHECK(mgr.is_hlod_view_live(key_a));
	CHECK_FALSE(mgr.is_hlod_view_live(key_b));
	CHECK(mgr.select_hlod_view(b, 1, snap, perspective(0)).active());
	CHECK(mgr.is_hlod_view_live(key_a));
	CHECK(mgr.is_hlod_view_live(key_b));
	mgr.set_hlod_liveness_check(&none_live); // Both buffers objects are gone.
	CHECK_FALSE(mgr.is_hlod_view_live(key_a));
	CHECK_FALSE(mgr.is_hlod_view_live(key_b));
	mgr.set_hlod_liveness_check(&all_live);
	CHECK(mgr.is_hlod_view_live(key_a));
	mgr.clear_hlod_views();
	CHECK_FALSE(mgr.is_hlod_view_live(key_a));
}

TEST_CASE("[GaussianSplatting][HLOD] lifetime token epoch changes with configure and free_data and builds the view identity") {
	Ref<GaussianHlodViewLifetime> token;
	token.instantiate();
	HlodViewIdentity id;
	CHECK_FALSE(RenderFrameContextManager::hlod_identity_from_token(token.ptr(), ObjectID(uint64_t(9)), RID::from_uint64(3), id));
	Ref<RenderSceneBuffersRD> buffers;
	buffers.instantiate();
	token->configure(buffers.ptr());
	REQUIRE(RenderFrameContextManager::hlod_identity_from_token(token.ptr(), ObjectID(uint64_t(9)), RID::from_uint64(3), id));
	const uint64_t first = id.epoch;
	CHECK(first != 0);
	token->free_data();
	HlodViewIdentity after;
	REQUIRE(RenderFrameContextManager::hlod_identity_from_token(token.ptr(), ObjectID(uint64_t(9)), RID::from_uint64(3), after));
	CHECK(after.epoch != first);
	CHECK(RenderFrameContextManager::hlod_view_key(after) != RenderFrameContextManager::hlod_view_key(id));
	token->configure(nullptr);
	CHECK_FALSE(RenderFrameContextManager::hlod_identity_from_token(token.ptr(), ObjectID(uint64_t(9)), RID::from_uint64(3), after));
	CHECK_FALSE(RenderFrameContextManager::hlod_identity_from_token(nullptr, ObjectID(uint64_t(9)), RID::from_uint64(3), after));
	CHECK_FALSE(RenderFrameContextManager::hlod_identity_from_token(token.ptr(), ObjectID(), RID::from_uint64(3), after));
	// No render target on a fresh buffers object: no identity, and no token is attached.
	CHECK_FALSE(RenderFrameContextManager::acquire_hlod_identity(buffers.ptr(), after));
	CHECK_FALSE(RenderFrameContextManager::acquire_hlod_identity(nullptr, after));
}

TEST_CASE("[GaussianSplatting][HLOD] the reusable snapshot releases its runtime data reference") {
	auto tree = make_tree(IDENT);
	RenderFrameContextManager mgr;
	SelectionSnapshot &snap = mgr.get_hlod_snapshot();
	snap = snapshot(tree, 0, 1000000);
	CHECK(tree->get_reference_count() > 1);
	mgr.release_hlod_snapshot_data();
	CHECK(snap.assets[0].data.is_null());
	CHECK(tree->get_reference_count() == 1);
}

static Vector<uint32_t> desired_of(const ViewSet &p_set, uint64_t p_view) {
	Vector<uint32_t> out;
	uint32_t n = 0;
	const DesiredRecord *r = p_set.desired(p_view, n);
	for (uint32_t i = 0; i < n && r; ++i) { out.push_back(r[i].node); }
	return out;
}

TEST_CASE("[GaussianSplatting][HLOD] Desired(view) lists missing nodes as demand only, also while the view is loading") {
	auto tree = make_tree(IDENT);
	auto snap = snapshot(tree);
	ViewSet set;
	const ViewSpec view = perspective(1);
	CHECK(set.admit_view(snap, view).status == ViewSet::ADMITTED);
	snap.views.push_back(view);
	Vector<ViewSet::ViewResult> results;
	// Nothing resident: the root is the demand, the view is loading and publishes no draw record.
	Vector<uint8_t> resident;
	resident.resize(7);
	resident.fill(0);
	snap.assets.write[0].resident = resident;
	run(set, snap, results);
	const auto *a = result_of(results, 1);
	if (!a) { FAIL("view result missing"); return; }
	CHECK(a->readiness == ViewSet::LOADING);
	CHECK(a->desired_count == 1);
	CHECK(same(desired_of(set, 1), { 0 }));
	uint32_t drawn = 0;
	CHECK(set.drawn(1, drawn) == nullptr);
	// Root resident: the view is ready with the root alone, and demand is the root's whole child group.
	resident.write[0] = 1;
	snap.assets.write[0].resident = resident;
	run(set, snap, results);
	a = result_of(results, 1);
	CHECK(a->readiness == ViewSet::READY);
	CHECK(same(nodes_of(set, 1), { 0 }));
	CHECK(same(desired_of(set, 1), { 1, 2 }));
	// One child arrives: the cut does not move (no partial replacement), only the missing one is demanded.
	resident.write[1] = 1;
	snap.assets.write[0].resident = resident;
	run(set, snap, results);
	CHECK(same(nodes_of(set, 1), { 0 }));
	CHECK(same(desired_of(set, 1), { 2 }));
	// The whole group arrived: replaced, and the next group is demanded (children of 1 and 2).
	resident.write[2] = 1;
	snap.assets.write[0].resident = resident;
	run(set, snap, results);
	CHECK(same(nodes_of(set, 1), { 1, 2 }));
	CHECK(desired_of(set, 1).size() == 4);
	// Everything resident: the cut is the leaves and nothing is demanded.
	snap.assets.write[0].resident = Vector<uint8_t>();
	run(set, snap, results);
	CHECK(same(nodes_of(set, 1), { 3, 4, 5, 6 }));
	CHECK(desired_of(set, 1).size() == 0);
}
TEST_CASE("[GaussianSplatting][HLOD][StreamPriority] Desired(view) carries each transition's current projected error as its service priority") {
	auto tree = make_tree(IDENT);
	auto snap = snapshot(tree);
	ViewSet set;
	const ViewSpec view = perspective(1);
	CHECK(set.admit_view(snap, view).status == ViewSet::ADMITTED);
	snap.views.push_back(view);
	Vector<ViewSet::ViewResult> results;
	Vector<uint8_t> resident;
	resident.resize(7);
	resident.fill(0);
	snap.assets.write[0].resident = resident;
	run(set, snap, results);
	uint32_t count = 0;
	const DesiredRecord *want = set.desired(1, count);
	if (!want || count != 1) { FAIL("expected the root as the only demand, got ", count); return; }
	CHECK(want[0].transition.priority == std::numeric_limits<float>::infinity()); // Readiness outranks every refinement.
	// Root, 1 and 2 resident: the demand is the two child groups of 1 and 2, each worth its parent's error.
	resident.write[0] = resident.write[1] = resident.write[2] = 1;
	snap.assets.write[0].resident = resident;
	run(set, snap, results);
	want = set.desired(1, count);
	if (!want || count == 0) { FAIL("expected refinement demand"); return; }
	for (uint32_t i = 0; i < count; ++i) {
		const auto &g = want[i].transition;
		if (g.kind != TRANSITION_REFINEMENT || g.parent >= uint32_t(tree->nodes.size())) { FAIL("unexpected demand kind"); return; }
		// Independent oracle: e = geometric_error x f / max(|centre - camera| - radius, 1e-6), the selector's metric.
		const auto &n = tree->nodes[g.parent];
		const double d = MAX(double((n.bounds_center - view.camera).length()) - double(n.topology.radius), 1.0e-6);
		const double e = double(n.topology.geometric_error) * view.focal_pixels / d;
		CHECK(std::isfinite(g.priority));
		CHECK(g.priority > 0.0f);
		CHECK(double(g.priority) == doctest::Approx(e).epsilon(1e-5));
	}
	// #1450: the same transitions under a resolution limit are worth what the selector thinks of them, the bounded error:
	// tau x the child splats' pixels / the limit, here 1.5 (splats 1.5 limits wide) and not the geometric error above.
	for (int i = 0; i < 7; ++i) {
		auto &n = tree->nodes.write[i];
		const uint32_t parent = i == 0 ? 0 : n.topology.parent;
		const auto &p = tree->nodes[parent];
		const double d = MAX(double((p.bounds_center - view.camera).length()) - double(p.topology.radius), 1.0e-6);
		const double diameter = 1.5 * kResolvableSplatPixels * d / view.focal_pixels;
		n.footprint = diameter * diameter * double(n.topology.payload_count);
	}
	ViewSpec limited = view;
	limited.resolvable_pixels = kResolvableSplatPixels;
	snap.views.write[0] = limited;
	run(set, snap, results);
	want = set.desired(1, count);
	if (!want || count == 0) { FAIL("expected refinement demand under the limit"); return; }
	for (uint32_t i = 0; i < count; ++i) { CHECK(double(want[i].transition.priority) == doctest::Approx(1.5).epsilon(1e-5)); }
}

TEST_CASE("[GaussianSplatting][HLOD] Desired(view) separates the nodes to request from the resident frontier to keep") {
	auto tree = make_tree(IDENT);
	tree->nodes.write[0].topology.payload_count = 100;
	tree->nodes.write[0].topology.radius = 50.0f;
	for (int i = 1; i < 3; ++i) { tree->nodes.write[i].topology.payload_count = 40; }
	auto snap = snapshot(tree);
	snap.instances.write[0].caps = caps(45, 7, 1000);
	ViewSpec inside = perspective(1);
	inside.camera = Vector3(0, 0, 0);
	inside.tau_pixels = 1e9;
	inside.caps = caps(45, 7, 1000);
	ViewSet set;
	CHECK(set.admit_view(snap, inside).status == ViewSet::ADMITTED);
	snap.views.push_back(inside);
	Vector<uint8_t> resident;
	resident.resize(7);
	resident.fill(1);
	resident.write[5] = 0;
	resident.write[6] = 0;
	snap.assets.write[0].resident = resident;
	Vector<ViewSet::ViewResult> results;
	run(set, snap, results);
	const auto *a = result_of(results, 1);
	if (!a) { FAIL("view result missing"); return; }
	CHECK(a->readiness == ViewSet::LOADING);
	CHECK(a->worst_status == CutHistory::BOOTSTRAP_MISSING_RESIDENCY);
	uint32_t count = 0;
	const DesiredRecord *want = set.desired(1, count);
	if (!want || count != 5) { FAIL("expected 5 desired records, got ", count); return; }
	Vector<uint32_t> request, keep;
	for (uint32_t i = 0; i < count; ++i) {
		(want[i].keep ? keep : request).push_back(want[i].node);
		CHECK(want[i].transition.kind == TRANSITION_BOOTSTRAP);
		if (!want[i].keep) {
			CHECK(want[i].transition.parent == 2);
			CHECK(want[i].transition.first_child == 5);
			CHECK(want[i].transition.visible_mask == 3);
		}
	}
	CHECK(same(request, { 5, 6 }));
	keep.sort();
	CHECK(same(keep, { 2, 3, 4 }));
	CHECK(count == a->desired_count);
	// Complete frontier: nothing to request or keep.
	snap.assets.write[0].resident = Vector<uint8_t>();
	run(set, snap, results);
	CHECK(set.desired(1, count) == nullptr);
	CHECK(count == 0);
}

TEST_CASE("[GaussianSplatting][HLOD] view demand preserves the explicit mask when only one sibling remains missing (#1483 B)") {
	auto tree = make_tree(IDENT);
	auto snap = snapshot(tree);
	ViewSet set;
	const auto spec = perspective(1);
	if (set.admit_view(snap, spec).status != ViewSet::ADMITTED) { FAIL("view admission failed"); return; }
	snap.views.push_back(spec);
	snap.assets.write[0].resident.resize(7);
	snap.assets.write[0].resident.fill(1);
	snap.assets.write[0].resident.write[2] = 0;
	CHECK(set.select(snap) == ViewSet::SNAPSHOT_OK);
	uint32_t count = 0;
	const auto *want = set.desired(1, count);
	if (!want || count != 1) { FAIL("expected one missing sibling, got ", count); return; }
	CHECK(want[0].node == 2);
	CHECK_FALSE(want[0].keep);
	CHECK(want[0].transition.parent == 0);
	CHECK(want[0].transition.first_child == 1);
	CHECK(want[0].transition.visible_mask == 3);
	CHECK(want[0].transition.kind == TRANSITION_REFINEMENT);
	CHECK(want[0].transition.ordinal == 0);
	CHECK(same(nodes_of(set, 1), { 0 }));
}

TEST_CASE("[GaussianSplatting][HLOD] bootstrap demand and resident keeps truncate together and never publish a partial frontier (#1483 B)") {
	auto tree = make_tree(IDENT);
	tree->nodes.write[0].topology.payload_count = 100;
	tree->nodes.write[0].topology.radius = 50;
	for (int i = 1; i < 3; ++i) { tree->nodes.write[i].topology.payload_count = 40; }
	auto snap = snapshot(tree);
	snap.instances.write[0].caps = caps(45, 4, 1000);
	auto spec = perspective(1);
	spec.camera = Vector3(0, 0, 0);
	spec.tau_pixels = 1e9;
	spec.caps = caps(45, 4, 1000);
	ViewSet set;
	if (set.admit_view(snap, spec).status != ViewSet::ADMITTED) { FAIL("view admission failed"); return; }
	snap.views.push_back(spec);
	snap.assets.write[0].resident.resize(7);
	snap.assets.write[0].resident.fill(1);
	snap.assets.write[0].resident.write[5] = 0;
	snap.assets.write[0].resident.write[6] = 0;
	Vector<ViewSet::ViewResult> results;
	CHECK(run(set, snap, results) == ViewSet::SNAPSHOT_OK);
	const auto *result = result_of(results, 1);
	if (!result) { FAIL("view result missing"); return; }
	CHECK(result->readiness == ViewSet::NOT_ADMITTED);
	CHECK(result->worst_status == CutHistory::BOOTSTRAP_INFEASIBLE);
	CHECK(result->desired_truncated); // Two missing nodes plus three keeps exceed four records.
	CHECK(result->desired_count == 0);
	uint32_t count = 0;
	CHECK(set.desired(1, count) == nullptr);
	CHECK(count == 0);
	CHECK(set.drawn(1, count) == nullptr);
	CHECK(count == 0);
	CHECK(result->draw_generation == 0);
	// Once the complete frontier is resident, the same caps publish all four leaves.
	snap.assets.write[0].resident = Vector<uint8_t>();
	CHECK(run(set, snap, results) == ViewSet::SNAPSHOT_OK);
	result = result_of(results, 1);
	if (!result) { FAIL("ready view result missing"); return; }
	CHECK(result->readiness == ViewSet::READY);
	CHECK(same(nodes_of(set, 1), { 3, 4, 5, 6 }));
	// An infeasible cap clears the published set and cannot expose the prior complete set as current.
	snap.instances.write[0].caps = caps(10, 4, 1000);
	CHECK(run(set, snap, results) == ViewSet::SNAPSHOT_OK);
	result = result_of(results, 1);
	if (!result) { FAIL("infeasible view result missing"); return; }
	CHECK(result->readiness == ViewSet::NOT_ADMITTED);
	CHECK(set.drawn(1, count) == nullptr);
	CHECK(count == 0);
}

TEST_CASE("[GaussianSplatting][HLOD][Edit] a blocked stale bootstrap ancestor is neither a keep nor a published partial cut (#1483 B)") {
	auto tree = make_tree(IDENT);
	tree->edit_revision = 1;
	tree->edit_state.resize(7);
	tree->edit_state.fill(GaussianSplatHlodRuntimeData::EDIT_CLEAN);
	tree->edit_state.write[0] = GaussianSplatHlodRuntimeData::EDIT_STALE;
	auto snap = snapshot(tree);
	auto spec = perspective(1);
	spec.tau_pixels = 1e9;
	ViewSet set;
	if (set.admit_view(snap, spec).status != ViewSet::ADMITTED) { FAIL("view admission failed"); return; }
	snap.views.push_back(spec);
	snap.assets.write[0].resident.resize(7);
	snap.assets.write[0].resident.fill(1);
	snap.assets.write[0].resident.write[2] = 0;
	Vector<ViewSet::ViewResult> results;
	CHECK(run(set, snap, results) == ViewSet::SNAPSHOT_OK);
	const auto *result = result_of(results, 1);
	if (!result) { FAIL("view result missing"); return; }
	CHECK(result->readiness == ViewSet::LOADING);
	CHECK(result->worst_status == CutHistory::BOOTSTRAP_MISSING_RESIDENCY);
	uint32_t count = 0;
	const auto *want = set.desired(1, count);
	if (!want || count != 1) { FAIL("expected only the missing child demand, got ", count); return; }
	CHECK(want[0].node == 2);
	CHECK_FALSE(want[0].keep);
	CHECK(want[0].transition.kind == TRANSITION_BOOTSTRAP);
	CHECK(want[0].transition.visible_mask == 3);
	CHECK(set.drawn(1, count) == nullptr);
	CHECK(count == 0);
	CHECK(result->draw_generation == 0);
}

TEST_CASE("[GaussianSplatting][HLOD][Edit] the view set never publishes a stale ancestor and versions an edited leaf apart from its untouched siblings (package F1)") {
	// Leaf 3 (semantic) is edited at revision 1: its ancestors 1 and 0 are stale. A loose quality threshold would normally
	// stop at the root; the published cut is the replacement cut {2, 3, 4} instead.
	auto tree = make_tree(IDENT);
	tree->edit_revision = 1;
	tree->edit_state.resize(7);
	tree->edit_state.fill(GaussianSplatHlodRuntimeData::EDIT_CLEAN);
	tree->edit_state.write[3] = GaussianSplatHlodRuntimeData::EDIT_LEAF;
	tree->edit_state.write[1] = GaussianSplatHlodRuntimeData::EDIT_STALE;
	tree->edit_state.write[0] = GaussianSplatHlodRuntimeData::EDIT_STALE;
	GaussianSplatHlodRuntimeData::EditedLeaf edited;
	edited.node = 3;
	edited.revision = 1;
	edited.base_first = tree->nodes[3].topology.payload_first;
	edited.base_count = tree->nodes[3].topology.payload_count;
	tree->edited.push_back(edited);
	CHECK(tree->sort_edited_by_base());
	ViewSet set;
	auto snap = snapshot(tree);
	ViewSpec spec = perspective(1);
	spec.tau_pixels = 1.0e9;
	CHECK(set.admit_view(snap, spec).status == ViewSet::ADMITTED);
	snap.views.push_back(spec);
	Vector<ViewSet::ViewResult> results;
	CHECK(run(set, snap, results) == ViewSet::SNAPSHOT_OK);
	const auto *r = result_of(results, 1);
	if (!r) { FAIL("view result missing"); return; }
	CHECK(r->readiness == ViewSet::READY);
	CHECK(r->edit_forced); // The forced replacement is visible in the view result (P2-3).
	uint32_t n = 0;
	const DrawRecord *records = set.drawn(1, n);
	if (!records || n != 3) { FAIL("expected the replacement cut of 3 nodes, got ", n); return; }
	Vector<uint32_t> nodes = nodes_of(set, 1);
	nodes.sort();
	CHECK(same(nodes, { 2, 3, 4 }));
	for (uint32_t i = 0; i < n; ++i) {
		CHECK_FALSE(tree->is_stale(records[i].node));
		if (records[i].node == 3) {
			CHECK(records[i].version == (NodeVersion{ (uint64_t(1) << 63) | 1, 1 }));
		} else {
			CHECK(records[i].version == (NodeVersion{ 7, 1 }));
		}
	}
}

TEST_CASE("[GaussianSplatting][HLOD] wind bound inflation keeps a displaced node at the frustum edge, with a forcing control") {
	// The same rest node is invisible with zero margin and visible once its displacement envelope reaches x=0.
	// This test-only environment switch makes the positive assertion fail through the real selector; it changes
	// no shipping setting or production branch. Run with GODOTGS_TEST_DISABLE_WIND_BOUND_INFLATION=1 to force RED.
	const char *forcing = std::getenv("GODOTGS_TEST_DISABLE_WIND_BOUND_INFLATION");
	for (const double scale : { 1.0, 4.0 }) {
		auto tree = make_tree(IDENT);
		tree->nodes.resize(1); // A single root has no child dependency to hide the culling result.
		auto &node = tree->nodes.write[0];
		node.topology.child_count = 0;
		node.topology.radius = 0.5f;
		node.topology.aabb_min = Vector3(-0.5, -0.5, -0.5);
		node.topology.aabb_max = Vector3(0.5, 0.5, 0.5);
		node.bounds_center = Vector3(0.9, 0, 0);
		for (const bool enabled : { false, true }) {
			auto snap = snapshot(tree);
			snap.instances.write[0].placement.basis = Basis().scaled(Vector3(scale, scale, scale));
			snap.instances.write[0].displacement_margin = enabled && !(forcing && std::strcmp(forcing, "1") == 0) ? 0.25 * scale : 0.0;
			ViewSpec spec = box_view(1);
			spec.camera = Vector3(0, 0, 10 * scale);
			snap.views.push_back(spec);
			ViewSet set;
			if (set.admit_view(snap, spec).status != ViewSet::ADMITTED) { FAIL("edge-case view was not admitted"); return; }
			Vector<ViewSet::ViewResult> results;
			CHECK(run(set, snap, results) == ViewSet::SNAPSHOT_OK);
			const auto *result = result_of(results, 1);
			if (!result) { FAIL("edge-case result missing"); return; }
			CHECK(result->readiness == ViewSet::READY);
			if (enabled) {
				CHECK(same(nodes_of(set, 1), { 0 })); // FORCING: zero inflation must turn this assertion red.
			} else {
				CHECK(nodes_of(set, 1).is_empty()); // The control really is culled.
			}
		}
		// The source snapshot is immutable: an opted-in row never changes the bounds used by other rows.
		CHECK(tree->nodes[0].topology.radius == 0.5f);
		CHECK(tree->nodes[0].topology.aabb_min == Vector3(-0.5, -0.5, -0.5));
		CHECK(tree->nodes[0].topology.aabb_max == Vector3(0.5, 0.5, 0.5));
	}
}

TEST_CASE("[GaussianSplatting][HLOD] wind inflation participates in screen error and changed margins update an admitted cut") {
	auto tree = make_tree(IDENT);
	tree->nodes.resize(3);
	for (uint32_t i = 0; i < 3; ++i) {
		auto &node = tree->nodes.write[i];
		node.bounds_center = Vector3();
		node.topology.radius = i == 0 ? 1.0f : 0.5f;
		node.topology.geometric_error = i == 0 ? 1.0f : 0.0f;
		node.topology.payload_count = 2;
		node.topology.child_count = i == 0 ? 2 : 0;
	}
	auto snap = snapshot(tree);
	snap.instances.write[0].displacement_margin = 0.01;
	ViewSpec spec = perspective(1);
	spec.tau_pixels = 9; // 100/(10-1.0173) < 1.25*tau; 100/(10-1.1732) > 1.25*tau.
	snap.views.push_back(spec);
	ViewSet set;
	if (set.admit_view(snap, spec).status != ViewSet::ADMITTED) { FAIL("screen-error view was not admitted"); return; }
	Vector<ViewSet::ViewResult> results;
	CHECK(run(set, snap, results) == ViewSet::SNAPSHOT_OK);
	CHECK(same(nodes_of(set, 1), { 0 }));
	const uint64_t allocated = set.allocated_bytes();
	snap.instances.write[0].displacement_margin = 0.1;
	CHECK(run(set, snap, results) == ViewSet::SNAPSHOT_OK);
	CHECK(same(nodes_of(set, 1), { 1, 2 }));
	CHECK(set.allocated_bytes() == allocated); // A changed bound reuses its reserved node table.
	CHECK(tree->nodes[0].topology.radius == 1.0f);
}

// #1450: wind moves splats, it does not resize them. The displaced copy inflates the footprint for the record estimate; read
// as a splat size that would lift the resolution limit off every swaying node. Nor may wind hide a level the view resolves.
TEST_CASE("[GaussianSplatting][HLOD] wind neither lifts the resolution limit nor coarsens a node the view resolves (#1450)") {
	const double limit = kResolvableSplatPixels;
	for (const double pixels : { 0.9 * limit, 1.3 * limit }) { // Of the children's splats at rest; refined above 1.25 limits.
		auto tree = make_tree(IDENT);
		tree->nodes.resize(3);
		const double diameter = pixels * 9.0 / 100.0; // Camera 10 m away, root radius 1 m, focal length 100 px.
		for (uint32_t i = 0; i < 3; ++i) {
			auto &node = tree->nodes.write[i];
			node.bounds_center = Vector3();
			node.topology.radius = i == 0 ? 1.0f : 0.1f; // The margin doubles it, so an inflated footprint reads as 2x the size.
			node.topology.geometric_error = i == 0 ? 1.0f : 0.0f;
			node.topology.payload_count = 2;
			node.topology.child_count = i == 0 ? 2 : 0;
			node.footprint = 2.0 * diameter * diameter;
		}
		for (const double margin : { 0.0, 0.1 }) {
			auto snap = snapshot(tree);
			snap.instances.write[0].displacement_margin = margin;
			ViewSpec spec = perspective(1);
			spec.resolvable_pixels = kResolvableSplatPixels;
			snap.views.push_back(spec);
			ViewSet set;
			if (set.admit_view(snap, spec).status != ViewSet::ADMITTED) { FAIL("wind view was not admitted"); return; }
			Vector<ViewSet::ViewResult> results;
			CHECK(run(set, snap, results) == ViewSet::SNAPSHOT_OK);
			const Vector<uint32_t> drawn = nodes_of(set, 1);
			CHECK_MESSAGE((pixels < limit ? same(drawn, { 0 }) : same(drawn, { 1, 2 })), pixels, " px, margin ", margin, ": ", drawn.size(), " nodes drawn");
		}
	}
}

TEST_CASE("[GaussianSplatting][HLOD] wind inflation never decreases record estimates including inside and zero-radius nodes") {
	for (const float radius : { 0.0f, 0.5f }) {
		for (const float distance : { 0.0f, 0.5f, 2.0f, 10.0f }) {
			auto tree = make_tree(IDENT);
			tree->nodes.resize(1);
			tree->nodes.write[0].topology.child_count = 0;
			tree->nodes.write[0].topology.radius = radius;
			tree->nodes.write[0].bounds_center = Vector3();
			tree->nodes.write[0].footprint = 1;
			double estimates[2] = {};
			for (uint32_t leg = 0; leg < 2; ++leg) {
				auto snap = snapshot(tree);
				snap.instances.write[0].displacement_margin = leg ? 0.1 : 0;
				ViewSpec spec = perspective(1);
				spec.camera = Vector3(0, 0, distance);
				spec.focal_pixels = 1.0e-5; // Keeps even the zero-radius, camera-at-centre control within the normal cap.
				snap.views.push_back(spec);
				ViewSet set;
				if (set.admit_view(snap, spec).status != ViewSet::ADMITTED) { FAIL("record-estimate view was not admitted"); return; }
				Vector<ViewSet::ViewResult> results;
				CHECK(run(set, snap, results) == ViewSet::SNAPSHOT_OK);
				const auto *result = result_of(results, 1);
				if (!result) { FAIL("record-estimate result missing"); return; }
				CHECK(result->readiness == ViewSet::READY);
				CHECK(same(nodes_of(set, 1), { 0 }));
				estimates[leg] = result->estimated_records;
				CHECK(std::isfinite(estimates[leg]));
			}
			CHECK(estimates[1] + 1.0e-12 >= estimates[0]);
			if (distance == 10.0f) { CHECK(estimates[1] > estimates[0]); }
		}
	}
}

TEST_CASE("[GaussianSplatting][HLOD][B3] semantic node margin drives actual culling and cut record estimates") {
	for (const bool valid : { false, true }) {
		for (const uint8_t weight : { uint8_t(0), uint8_t(255) }) {
			auto tree = make_tree(IDENT);
			tree->nodes.resize(1);
			auto &node = tree->nodes.write[0];
			node.topology.child_count = 0;
			node.topology.radius = 0.5f;
			node.topology.flags = valid ? gs_hlod::kNodeFlagSemanticValid : 0;
			node.topology.max_wind_weight = weight;
			node.topology.payload_first = 0;
			node.topology.payload_count = 1;
			tree->parent_count = 1;
			tree->parents.resize(1);
			tree->parents.write[0].semantic = valid ? gaussian_pack_semantic(1, weight) : 0;
			node.topology.aabb_min = Vector3(-0.5, -0.5, -0.5);
			node.topology.aabb_max = Vector3(0.5, 0.5, 0.5);
			node.bounds_center = Vector3(0.9, 0, 0);
			node.footprint = 1;
			auto snap = snapshot(tree);
			snap.instances.write[0].displacement_margin = 0.25;
			ViewSpec edge = box_view(1);
			edge.camera = Vector3(0, 0, 10);
			snap.views.push_back(edge);
			ViewSet set;
			if (set.admit_view(snap, edge).status != ViewSet::ADMITTED) { FAIL("B3 edge view refused"); return; }
			Vector<ViewSet::ViewResult> results;
			CHECK(run(set, snap, results) == ViewSet::SNAPSHOT_OK);
			CHECK(nodes_of(set, 1).is_empty() == (valid && weight == 0));
			// A second, unculled view observes the same derivative in the cost estimate.
			double costs[2] = {};
			for (int displaced = 0; displaced < 2; ++displaced) {
				auto cost_snap = snapshot(tree);
				cost_snap.instances.write[0].displacement_margin = displaced ? 0.25 : 0.0;
				ViewSpec spec = perspective(2);
				cost_snap.views.push_back(spec);
				ViewSet cost_set;
				if (cost_set.admit_view(cost_snap, spec).status != ViewSet::ADMITTED) { FAIL("B3 cost view refused"); return; }
				Vector<ViewSet::ViewResult> cost_results;
				CHECK(run(cost_set, cost_snap, cost_results) == ViewSet::SNAPSHOT_OK);
				const auto *result = result_of(cost_results, 2);
				if (!result) { FAIL("B3 cost view result absent"); return; }
				CHECK(result->readiness == ViewSet::READY);
				CHECK(same(nodes_of(cost_set, 2), { 0 }));
				costs[displaced] = result->estimated_records;
			}
			if (valid && weight == 0) { CHECK(costs[0] == costs[1]); }
			else { CHECK(costs[1] > costs[0]); }
			CHECK(tree->nodes[0].topology.radius == 0.5f);
		}
	}
	// B2 stores the maximum of the OWN payload, not the subtree. A rigid parent
	// must still enclose a swaying child or traversal could cull that child first.
	auto tree = make_tree(IDENT);
	tree->nodes.resize(3);
	for (int i = 0; i < 3; ++i) {
		auto &node = tree->nodes.write[i];
		node.bounds_center = Vector3(0.9, 0, 0);
		node.topology.radius = 0.5f;
		node.topology.flags = gs_hlod::kNodeFlagSemanticValid;
		node.topology.max_wind_weight = i == 0 ? 0 : 255;
		node.topology.payload_first = i;
		node.topology.payload_count = 1;
		node.topology.child_count = i == 0 ? 2 : 0;
	}
	tree->parent_count = 3;
	tree->parents.resize(3);
	for (int i = 0; i < 3; ++i) { tree->parents.write[i].semantic = gaussian_pack_semantic(1, i == 0 ? 0 : 255); }
	auto snap = snapshot(tree);
	snap.instances.write[0].displacement_margin = 0.25;
	ViewSpec edge = box_view(3);
	snap.views.push_back(edge);
	ViewSet set;
	if (set.admit_view(snap, edge).status != ViewSet::ADMITTED) { FAIL("B3 ancestor view refused"); return; }
	Vector<ViewSet::ViewResult> results;
	CHECK(run(set, snap, results) == ViewSet::SNAPSHOT_OK);
	CHECK(same(nodes_of(set, 3), { 1, 2 }));
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][B3] v3 reload restores every own-payload wind maximum and V4 keeps persisted maxima") {
	Ref<GaussianData> data;
	data.instantiate();
	LocalVector<Gaussian> gaussians;
	gaussians.resize(40000);
	for (uint32_t i = 0; i < gaussians.size(); ++i) {
		auto &g = gaussians[i];
		g.position = Vector3((i < 20000 ? -8.0f : 8.0f) + float(i % 40) / 32.0f, float((i / 40) % 40) / 32.0f, 0);
		g.scale = Vector3(0.03125, 0.03125, 0.03125);
		g.rotation = Quaternion(); g.opacity = 1; g.sh_dc = Color(0.5, 0.5, 0.5);
		g.semantic = gaussian_pack_semantic(1, i < 20000 ? 0 : (i % 2 ? 128 : 255));
	}
	LocalVector<Vector3> sh;
	data->set_gaussian_payload(gaussians, sh, 0u, 0u, false, false);
	Ref<GaussianSplatWorld> world;
	world.instantiate(); world->set_gaussian_data(data);
	if (world->bake_hlod() != OK) { FAIL("semantic world bake failed"); return; }
	Ref<GaussianSplatHlodRuntimeData> before;
	String reason;
	if (world->capture_hlod_runtime_snapshot(before, reason) != OK || before.is_null() || before->nodes.size() < 2) {
		FAIL("semantic fixture needs a multi-node snapshot"); return;
	}
	bool rigid = false, swaying = false;
	for (const auto &node : before->nodes) {
		CHECK(node.topology.is_semantic_valid());
		rigid |= node.topology.max_wind_weight == 0;
		swaying |= node.topology.max_wind_weight > 0;
	}
	CHECK(rigid); CHECK(swaying);
	for (const bool paged : { false, true }) {
		struct TempFile {
			String path;
			~TempFile() { DirAccess::remove_absolute(path); }
		} file{ OS::get_singleton()->get_temp_path().path_join(vformat("gs_wind_reload_%d_%d.gsplatworld", int(paged), int64_t(OS::get_singleton()->get_ticks_usec()))) };
		ResourceFormatSaverGaussianSplatWorld saver;
		const Error saved = paged ? world->save_hlod_paged(file.path) : saver.save_resident_uncompressed(world, file.path);
		if (saved != OK) { FAIL("semantic world save failed"); return; }
		ResourceFormatLoaderGaussianSplatWorld loader;
		Error error = ERR_BUG;
		Ref<GaussianSplatWorld> loaded;
		if (paged) { loaded = loader.load(file.path, "", &error); }
		else { loaded = loader.load_resident(file.path, &error); }
		if (error != OK || loaded.is_null()) { FAIL("semantic world reload failed"); return; }
		Ref<GaussianSplatHlodRuntimeData> after;
		if (loaded->capture_hlod_runtime_snapshot(after, reason) != OK || after.is_null() || after->nodes.size() != before->nodes.size()) {
			FAIL("reloaded snapshot mismatch"); return;
		}
		CHECK(after->is_paged() == paged);
		auto snap = snapshot(after, 0, uint64_t(1) << 30);
		snap.instances.write[0].displacement_margin = 0.25;
		snap.instances.write[0].caps = caps(100000, after->nodes.size(), 1000000);
		ViewSpec spec = perspective(1);
		spec.caps = snap.instances[0].caps; spec.tau_pixels = 1000000;
		snap.views.push_back(spec);
		ViewSet set;
		if (set.admit_view(snap, spec).status != ViewSet::ADMITTED) { FAIL("reload view admission failed"); return; }
		Vector<ViewSet::ViewResult> results;
		CHECK(run(set, snap, results) == ViewSet::SNAPSHOT_OK);
		const auto *bounds = set.test_displacement_data(1, 11);
		if (!bounds || bounds->nodes.size() != before->nodes.size()) { FAIL("selection bounds missing"); return; }
		for (int i = 0; i < before->nodes.size(); ++i) {
			const auto &expected = before->nodes[i].topology;
			const auto &actual = bounds->nodes[i].topology;
			CHECK(actual.max_wind_weight == expected.max_wind_weight);
			CHECK(actual.is_semantic_valid() == expected.is_semantic_valid());
			const double margin = 0.25 * double(expected.max_wind_weight) / 255.0;
			CHECK(double(actual.radius) >= double(after->nodes[i].topology.radius) + std::sqrt(3.0) * margin);
			// The source stays immutable. V4 retains its persisted byte; v3 did not store it.
			CHECK(after->nodes[i].topology.max_wind_weight == (paged ? expected.max_wind_weight : 0));
		}
	}
}

TEST_CASE("[GaussianSplatting][HLOD][B3] missing incomplete and mixed nonpaged payloads use full wind inflation") {
	for (int kind = 0; kind < 3; ++kind) {
		auto tree = make_tree(IDENT);
		tree->nodes.resize(1);
		auto &node = tree->nodes.write[0];
		node.topology.child_count = 0; node.topology.payload_first = 0; node.topology.payload_count = 2;
		node.topology.radius = 0.5f; node.bounds_center = Vector3(0.9, 0, 0);
		node.topology.flags = gs_hlod::kNodeFlagSemanticValid;
		node.topology.max_wind_weight = 0; // Exactly the misleading v3 load state.
		tree->parent_count = 2;
		tree->parents.resize(kind); // 0: unavailable, 1: incomplete, 2: mixed semantic/legacy.
		if (kind > 0) { tree->parents.write[0].semantic = gaussian_pack_semantic(1, 0); }
		auto snap = snapshot(tree);
		snap.instances.write[0].displacement_margin = 0.25;
		const auto spec = box_view(1);
		snap.views.push_back(spec);
		ViewSet set;
		if (set.admit_view(snap, spec).status != ViewSet::ADMITTED) { FAIL("fallback view refused"); return; }
		Vector<ViewSet::ViewResult> results;
		CHECK(run(set, snap, results) == ViewSet::SNAPSHOT_OK);
		const auto *bounds = set.test_displacement_data(1, 11);
		if (!bounds || bounds->nodes.size() != 1) { FAIL("fallback bounds missing"); return; }
		CHECK_FALSE(bounds->nodes[0].topology.is_semantic_valid());
		CHECK(double(bounds->nodes[0].topology.radius) >= 0.5 + std::sqrt(3.0) * 0.25);
		CHECK(same(nodes_of(set, 1), { 0 }));
		CHECK(tree->nodes[0].topology.is_semantic_valid());
	}
}

TEST_CASE("[GaussianSplatting][HLOD] displaced selection tables are reserved before admission and invalid margins fail closed") {
	auto tree = make_tree(IDENT);
	uint64_t node_bytes = 0;
	CHECK(allocation_bytes(7, sizeof(GaussianSplatHlodRuntimeData::Node), node_bytes));
	const uint64_t overlay_bytes = node_bytes + sizeof(GaussianSplatHlodRuntimeData);
	CHECK(ViewSet::slot_bytes(7, true) == ViewSet::slot_bytes(7) + overlay_bytes);
	auto snap = snapshot(tree, 1000, 1000 + vb(1) + overlay_bytes - 1);
	snap.instances.write[0].displacement_margin = 1;
	ViewSet set;
	CHECK(set.admit_view(snap, perspective(1)).status == ViewSet::REFUSED_BUDGET);
	snap.budget.physical_bytes += 1;
	CHECK(set.admit_view(snap, perspective(1)).status == ViewSet::ADMITTED);
	ViewSet::Ledger ledger;
	CHECK(set.ledger(snap, ledger));
	CHECK(ledger.total() == snap.budget.physical_bytes);
	for (const double invalid : { -1.0, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN() }) {
		auto bad = snap;
		bad.instances.write[0].displacement_margin = invalid;
		ViewSet other;
		CHECK(other.admit_view(bad, perspective(1)).status == ViewSet::REFUSED_INVALID);
		CHECK(other.select(bad) == ViewSet::SNAPSHOT_INVALID);
	}
}

// #1654, the cycle left after one admission rule for band groups: a node refined into nothing. Root 0 -> {1, 2, 3, 4};
// 1 -> {5, 6}; 2 -> {7, 8}; 5 -> {9, 10}; 7 -> {11, 12}; one atlas page per node. The views look along z; a plane bounds
// them in x. With the bound at x = 0 the interiors 5 and 7 reach into the view with their own sphere while their children
// (9..12, x = 3) and the nodes 3 and 4 (x = 6) are outside: the cut is {6, 8} and books {0, 1, 2, 5, 6, 7, 8}.
static Ref<GaussianSplatHlodRuntimeData> make_booked_tree() {
	struct Spec { uint32_t parent, first, children, height; float x, radius, error; };
	static const Spec specs[13] = {
		{ gs_hlod::kNoParent, 1, 4, 3, 0, 20, 8 },
		{ 0, 5, 2, 2, -2, 3, 4 }, { 0, 7, 2, 2, -2, 3, 4 }, { 0, 0, 0, 2, 6, 1, 0 }, { 0, 0, 0, 2, 6, 1, 0 },
		{ 1, 9, 2, 1, 0.5f, 1, 3 }, { 1, 0, 0, 0, -3, 1, 0 }, { 2, 11, 2, 1, 0.5f, 1, 3 }, { 2, 0, 0, 0, -3, 1, 0 },
		{ 5, 0, 0, 0, 3, 1, 0 }, { 5, 0, 0, 0, 3, 1, 0 }, { 7, 0, 0, 0, 3, 1, 0 }, { 7, 0, 0, 0, 3, 1, 0 },
	};
	Ref<GaussianSplatHlodRuntimeData> data;
	data.instantiate();
	data->source_revision = 7;
	data->nodes.resize(13);
	for (uint32_t i = 0; i < 13; ++i) {
		auto &n = data->nodes.write[i];
		n.bounds_center = Vector3(specs[i].x, 0, 0);
		n.topology.radius = specs[i].radius;
		n.topology.geometric_error = specs[i].error;
		n.topology.payload_count = 1000;
		n.topology.height = specs[i].height;
		n.topology.parent = specs[i].parent;
		n.topology.first_child = specs[i].first;
		n.topology.child_count = specs[i].children;
		n.topology.cell.e = int(specs[i].height) + 1;
		n.topology.cell.ix = i; // Distinct node keys.
	}
	data->prepare_placement_reserve();
	return data;
}

// The production frame on the CPU: ViewSet::select() per view, HlodNodeStreamer's split into protection and demand, and
// the residency state machine. Payloads arrive within their frame. Views after the first make every view an owner.
struct BookedSim {
	Ref<GaussianSplatHlodRuntimeData> data = make_booked_tree();
	ViewSet set;
	SelectionSnapshot snap;
	NodeResidency res;
	uint64_t frame = 0;
	uint32_t pages = 0;
	uint32_t protected_peak = 0; // Pages of protected nodes, highest over the run.
	uint32_t not_ready = 0, root_missing = 0, drawn_missing = 0;
	LocalVector<uint32_t> drawn, demand, kept;
	LocalVector<TransitionGroup> groups;

	static ViewSpec view(uint64_t p_key, uint32_t p_pages, bool p_crossfade, const Plane &p_side) {
		ViewSpec v = perspective(p_key);
		v.tau_pixels = 10;
		v.caps = caps(1u << 20, 13, 1.0e9);
		v.page_splats = GaussianSplatHlodRuntimeData::DEFAULT_PAGE_SPLATS;
		v.page_budget = p_pages;
		v.crossfade = p_crossfade;
		v.fade_frames = p_crossfade ? kDefaultFadeFrames : 0;
		v.frustum_enabled = true;
		v.frustum[0] = p_side;
		for (int p = 1; p < 6; ++p) { v.frustum[p] = Plane(Vector3(0, 1, 0), 1.0e6); }
		return v;
	}
	bool init(uint32_t p_pages, uint32_t p_retire = 3) {
		pages = p_pages;
		snap = snapshot(data, 1000, uint64_t(1) << 50);
		snap.instances.write[0].caps = caps(1u << 20, 13, 1.0e9);
		Vector<NodeResidency::NodeInfo> infos;
		NodeResidency::Config c;
		c.page_capacity = p_pages;
		c.retire_delay_frames = p_retire;
		return make_node_infos(*data.ptr(), infos) && res.reset(infos, c, 1, 1);
	}
	bool add_view(const ViewSpec &p_spec) {
		snap.views.push_back(p_spec);
		return set.admit_view(snap, p_spec).status == ViewSet::ADMITTED;
	}
	bool load(std::initializer_list<uint32_t> p_nodes) {
		for (uint32_t node : p_nodes) {
			LocalVector<NodeResidency::Ticket> t;
			res.begin_frame(++frame);
			res.request(&node, 1, t);
			if (t.size() != 1 || !res.begin_upload(t[0]) || !res.finish_upload(t[0], true)) { return false; }
		}
		return true;
	}
	void step() {
		res.begin_frame(++frame);
		snap.assets.write[0].resident = res.resident_mask();
		CHECK(set.select(snap) == ViewSet::SNAPSHOT_OK);
		for (int v = 0; v < snap.views.size(); ++v) {
			const uint64_t key = snap.views[v].view_key;
			if (snap.views.size() > 1) { CHECK(res.begin_owner(key)); }
			uint32_t drawn_count = 0, desired_count = 0;
			const DrawRecord *records = set.drawn(key, drawn_count);
			const DesiredRecord *desired = set.desired(key, desired_count);
			not_ready += records ? 0u : 1u;
			HlodNodeStreamer::split_protection_and_demand(desired, desired_count, records, drawn_count, drawn, demand, &kept, &groups);
			res.protect_drawn(drawn.ptr(), drawn.size());
			LocalVector<NodeResidency::Ticket> tickets;
			res.request(demand.ptr(), demand.size(), tickets, groups.ptr(), kept.ptr(), kept.size());
			uint32_t held = 0;
			for (uint32_t i = 0; i < 13; ++i) { held += res.is_protected(i) && res.state(i) == NodeResidency::RESIDENT ? 1u : 0u; }
			protected_peak = MAX(protected_peak, held);
			for (uint32_t i = 0; i < drawn_count; ++i) { drawn_missing += res.state(records[i].node) == NodeResidency::RESIDENT ? 0u : 1u; }
			for (const auto &t : tickets) { if (res.begin_upload(t)) { res.finish_upload(t, true); } }
		}
		root_missing += res.state(0) == NodeResidency::RESIDENT ? 0u : 1u;
	}
	uint64_t digest() const {
		uint64_t value = 1469598103934665603ULL;
		for (int v = 0; v < snap.views.size(); ++v) {
			uint32_t count = 0;
			const DrawRecord *records = set.drawn(snap.views[v].view_key, count);
			for (uint32_t i = 0; i < count; ++i) {
				uint32_t bits = 0;
				memcpy(&bits, &records[i].fade, sizeof(bits));
				value = (value ^ records[i].node) * 1099511628211ULL;
				value = (value ^ bits) * 1099511628211ULL;
			}
		}
		return value;
	}
	// Every leaf inside the frustum of view 0 has a drawn, resident ancestor or is drawn itself.
	bool covered() const {
		uint32_t count = 0;
		const DrawRecord *records = set.drawn(snap.views[0].view_key, count);
		for (uint32_t leaf = 0; leaf < 13; ++leaf) {
			const auto &n = data->nodes[leaf];
			if (n.topology.child_count != 0 || snap.views[0].frustum[0].distance_to(n.bounds_center) > n.topology.radius) { continue; }
			bool found = false;
			for (uint32_t a = leaf; !found; a = data->nodes[a].topology.parent) {
				for (uint32_t i = 0; i < count; ++i) { found = found || (records[i].node == a && res.state(a) == NodeResidency::RESIDENT); }
				if (a == 0) { break; }
			}
			if (!found) { return false; }
		}
		return true;
	}
};
static const Plane LEFT_OF_ZERO(Vector3(1, 0, 0), 0);

TEST_CASE("[GaussianSplatting][HLOD][Residency] a parked camera settles when its cut refines nodes into nothing, in either arrival order (#1654)") {
	for (const bool crossfade : { true, false }) {
		for (const uint32_t first : { 5u, 7u }) {
			CAPTURE(crossfade);
			CAPTURE(first);
			BookedSim sim;
			// Eight pages: the booked cut needs seven and fits next to the one-page reserve. The previous camera left 3 and 4
			// resident, so the pool is full and one of the two interiors is still missing.
			if (!sim.init(8) || !sim.load({ 0, 1, 2, 3, 4, 6, 8, first }) ||
					!sim.add_view(BookedSim::view(1, 8, crossfade, LEFT_OF_ZERO))) { FAIL("setup failed"); return; }
			CHECK(sim.res.stats().pages_free == 0);
			for (int i = 0; i < 60; ++i) { sim.step(); }
			const auto settled = sim.res.stats();
			const uint64_t digest = sim.digest();
			uint32_t changes = 0;
			for (int i = 0; i < 120; ++i) {
				sim.step();
				changes += sim.digest() != digest ? 1u : 0u;
			}
			const auto end = sim.res.stats();
			CHECK(end.evicted_total == settled.evicted_total);
			CHECK(end.requested_total == settled.requested_total);
			CHECK(end.cancelled_total == settled.cancelled_total);
			CHECK(changes == 0);
			// Settled on the complete cut, not on a coarser one; only the previous camera's leftovers made room.
			CHECK(same(nodes_of(sim.set, 1), { 6, 8 }));
			CHECK(end.evicted_total == 1);
			for (uint32_t node : { 0u, 1u, 2u, 5u, 6u, 7u, 8u }) { CHECK(sim.res.state(node) == NodeResidency::RESIDENT); }
			CHECK(sim.protected_peak <= sim.pages);
			CHECK(sim.not_ready == 0);
			CHECK(sim.drawn_missing == 0);
		}
	}
}

TEST_CASE("[GaussianSplatting][HLOD][Residency] booked protection covers the current cut only and ends with it (#1654)") {
	BookedSim sim;
	if (!sim.init(9) || !sim.load({ 0, 1, 2, 5, 6, 7, 8 }) || !sim.add_view(BookedSim::view(1, 9, false, LEFT_OF_ZERO))) { FAIL("setup failed"); return; }
	sim.step();
	Vector<ViewSet::ViewResult> results;
	run(sim.set, sim.snap, results);
	CHECK(results[0].booked_count == 2);
	CHECK(results[0].desired_count == 0);
	CHECK(sim.res.is_protected(5));
	CHECK(sim.res.is_protected(7));
	CHECK(sim.protected_peak == 7);
	// The camera turns to the other side: only 3 and 4 are in view. Nothing of the old cut stays protected, nothing adds up.
	sim.protected_peak = 0;
	sim.snap.views.write[0].frustum[0] = Plane(Vector3(-1, 0, 0), -4.5);
	sim.step();
	for (uint32_t node : { 1u, 2u, 5u, 6u, 7u, 8u }) { CHECK_FALSE(sim.res.is_protected(node)); }
	// Back and forth many times: never more than one cut's booking, and the old side's pages are free to go.
	for (int turn = 0; turn < 20; ++turn) {
		sim.snap.views.write[0].frustum[0] = turn & 1 ? Plane(Vector3(-1, 0, 0), -4.5) : LEFT_OF_ZERO;
		for (int i = 0; i < 12; ++i) { sim.step(); }
		CHECK(sim.protected_peak <= 7);
	}
	CHECK(same(nodes_of(sim.set, 1), { 3, 4 }));
	CHECK(sim.root_missing == 0);
	CHECK(sim.drawn_missing == 0);
}

TEST_CASE("[GaussianSplatting][HLOD][Residency] a child panned into view appears without a gap from a node refined into nothing (#1654)") {
	for (const uint32_t pages : { 8u, 12u }) { // 8: the children never fit. 12: they load and replace their parents.
		CAPTURE(pages);
		BookedSim sim;
		if (!sim.init(pages) || !sim.load({ 0, 1, 2, 3, 4, 6, 8, 5 }) || !sim.add_view(BookedSim::view(1, pages, false, LEFT_OF_ZERO))) { FAIL("setup failed"); return; }
		for (int i = 0; i < 60; ++i) { sim.step(); }
		CHECK(same(nodes_of(sim.set, 1), { 6, 8 }));
		uint32_t gaps = 0;
		bool entered = false;
		for (int i = 0; i <= 120; ++i) {
			// The bound moves from x = 0 to x = 3; the children enter at x = 2.
			const float bound = MIN(3.0f, float(i) * 0.05f);
			sim.snap.views.write[0].frustum[0] = Plane(Vector3(1, 0, 0), bound);
			sim.step();
			gaps += sim.covered() ? 0u : 1u;
			if (!entered && bound >= 2.0f) {
				entered = true;
				// The first frame with a child in view: its parent is still resident and stands in for it at once.
				CHECK(same(sorted_nodes_of(sim.set, 1), { 5, 6, 7, 8 }));
			}
		}
		CHECK(entered);
		CHECK(gaps == 0);
		CHECK(sim.not_ready == 0);
		CHECK(sim.drawn_missing == 0);
		if (pages == 12) { CHECK(same(nodes_of(sim.set, 1), { 6, 8, 9, 10, 11, 12 })); }
		else { CHECK(same(sorted_nodes_of(sim.set, 1), { 5, 6, 7, 8 })); }
	}
}

TEST_CASE("[GaussianSplatting][HLOD][Residency] two views protect the union of their cuts within the pool, and the root and every drawn node stay (#1654)") {
	BookedSim sim;
	// View 1 books seven pages. View 2 sees only 3 and 4, which do not fit next to them: it keeps drawing the root.
	if (!sim.init(8) || !sim.load({ 0, 1, 2, 5, 6, 7, 8 }) || !sim.add_view(BookedSim::view(1, 8, false, LEFT_OF_ZERO)) ||
			!sim.add_view(BookedSim::view(2, 8, false, Plane(Vector3(-1, 0, 0), -4.5)))) { FAIL("setup failed"); return; }
	for (int i = 0; i < 60; ++i) { sim.step(); }
	const auto settled = sim.res.stats();
	const uint64_t digest = sim.digest();
	uint32_t changes = 0;
	for (int i = 0; i < 120; ++i) {
		sim.step();
		changes += sim.digest() != digest ? 1u : 0u;
	}
	CHECK(changes == 0);
	CHECK(sim.res.stats().evicted_total == settled.evicted_total);
	CHECK(sim.res.stats().requested_total == settled.requested_total);
	CHECK(same(nodes_of(sim.set, 1), { 6, 8 }));
	CHECK(same(nodes_of(sim.set, 2), { 0 }));
	CHECK(sim.protected_peak <= sim.pages);
	CHECK(sim.not_ready == 0);
	CHECK(sim.root_missing == 0);
	CHECK(sim.drawn_missing == 0);
	// View 1 goes away: its booking goes with it and view 2 gets the pages.
	CHECK(sim.set.remove_view(1));
	sim.snap.views.remove_at(0);
	sim.res.end_owners(2);
	for (int i = 0; i < 30; ++i) { sim.step(); }
	CHECK(same(nodes_of(sim.set, 2), { 3, 4 }));
	CHECK(sim.root_missing == 0);
}

TEST_CASE("[GaussianSplatting][HLOD] a bootstrap books the nodes it refines into nothing, also while it waits for residency (#1654)") {
	auto data = make_booked_tree();
	data->nodes.write[0].topology.payload_count = 5000;
	data->nodes.write[1].topology.payload_count = data->nodes.write[2].topology.payload_count = 3000;
	CutHistory history;
	if (!history.reserve(13)) { FAIL("cut workspace unavailable"); return; }
	CutRequest r;
	r.camera = Vector3(0, 0, 10);
	r.focal_pixels = 100;
	r.tau_pixels = 1.0e12; // Only the splat cap refines: the root (5000) and both interiors (6000) exceed it.
	r.record_budget = 1.0e9;
	r.splat_budget = 2500;
	r.node_budget = 13;
	r.frustum[0] = LEFT_OF_ZERO;
	for (int p = 1; p < 6; ++p) { r.frustum[p] = Plane(Vector3(0, 1, 0), 1.0e6); }
	uint8_t resident[13];
	memset(resident, 1, sizeof(resident));
	r.resident = resident;
	r.resident_count = 13;
	auto cut = history.select(*data.ptr(), r);
	CHECK(cut.status == CutHistory::COMPLETE);
	CHECK(cut.selected_count == 2);
	if (history.booked_count() != 2) { FAIL("expected two booked nodes, got ", history.booked_count()); return; }
	CHECK(MIN(history.booked_node(0), history.booked_node(1)) == 5);
	CHECK(MAX(history.booked_node(0), history.booked_node(1)) == 7);
	resident[8] = 0; // 2 cannot be expanded: the frontier is incomplete, 5 is already refined into nothing.
	cut = history.select(*data.ptr(), r);
	CHECK(cut.status == CutHistory::BOOTSTRAP_MISSING_RESIDENCY);
	if (history.booked_count() != 1) { FAIL("expected one booked node, got ", history.booked_count()); return; }
	CHECK(history.booked_node(0) == 5);
	CHECK(history.demand_count() == 1);
	CHECK(history.demand_node(0) == 8);
	r.splat_budget = 1; // No frontier fits: nothing is booked by a cut that does not exist.
	resident[8] = 1;
	cut = history.select(*data.ptr(), r);
	CHECK(cut.status == CutHistory::BOOTSTRAP_INFEASIBLE);
	CHECK(history.booked_count() == 0);
}
}
