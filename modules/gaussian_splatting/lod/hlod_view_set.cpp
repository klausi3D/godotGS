#include "hlod_view_set.h"

#include "../core/gs_vector_alloc.h"
#include "../core/gaussian_splat_hlod_merge.h"
#include "../renderer/gs_wind_bounds.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <tuple>
#include <utility>

namespace gs_hlod_runtime {

namespace {
bool mul_u64(uint64_t p_a, uint64_t p_b, uint64_t &r_out) {
	if (p_a != 0 && p_b > UINT64_MAX / p_a) { return false; }
	r_out = p_a * p_b;
	return true;
}
bool add_u64(uint64_t p_a, uint64_t p_b, uint64_t &r_out) {
	if (p_b > UINT64_MAX - p_a) { return false; }
	r_out = p_a + p_b;
	return true;
}
bool caps_valid(const Caps &p_caps) {
	return p_caps.splat_budget != 0 && p_caps.node_budget != 0 && std::isfinite(p_caps.record_budget) &&
			p_caps.record_budget >= 0.0 && p_caps.record_budget < 9.0e18;
}
bool caps_fit(const Caps &p_part, const Caps &p_whole) {
	return p_part.splat_budget <= p_whole.splat_budget && p_part.node_budget <= p_whole.node_budget &&
			p_part.record_budget <= p_whole.record_budget;
}
// Sum of instance caps; false on overflow or an invalid cap.
bool sum_instance_caps(const SelectionSnapshot &p_snapshot, Caps &r_sum) {
	r_sum = Caps();
	for (int i = 0; i < p_snapshot.instances.size(); ++i) {
		const Caps &c = p_snapshot.instances[i].caps;
		if (!caps_valid(c) || !add_u64(r_sum.splat_budget, c.splat_budget, r_sum.splat_budget) ||
				c.node_budget > UINT32_MAX - r_sum.node_budget) {
			return false;
		}
		r_sum.node_budget += c.node_budget;
		r_sum.record_budget += c.record_budget;
	}
	return std::isfinite(r_sum.record_budget);
}
uint64_t mix(uint64_t p_hash, uint64_t p_value) {
	return p_hash ^ (p_value + 0x9e3779b97f4a7c15ull + (p_hash << 6) + (p_hash >> 2));
}
uint64_t bits_of(double p_value) {
	uint64_t bits = 0;
	static_assert(sizeof(bits) == sizeof(p_value), "double width");
	memcpy(&bits, &p_value, sizeof(bits));
	return bits;
}
// Everything that changes how a node's error is measured or blended (tau, tile area, displacement margin, band and
// fade semantics). A change makes the previous frames meaningless: the refinement stamps and the temporal fade history
// are both dropped (a configuration selected under another threshold is not blended from).
uint64_t refinement_policy_hash(const ViewSpec &p_spec, double p_local_margin, bool p_steady_push_active) {
	uint64_t h = 0x484c4f44u;
	h = mix(h, bits_of(p_spec.tau_pixels));
	h = mix(h, bits_of(p_spec.resolvable_pixels));
	h = mix(h, bits_of(p_spec.tile_area));
	h = mix(h, bits_of(p_local_margin));
	if (p_steady_push_active) { h = mix(h, 1u); }
	if (p_spec.crossfade) { h = mix(h, 0x58464144u); } // Band semantics differ (ADR 6.7); unchanged hash when off.
	if (p_spec.fade_frames) { h = mix(h, 0x46414445u ^ p_spec.fade_frames); } // Fade length (S6b).
	if (p_spec.orthographic) { h = mix(h, 0x4f525448u); } // PR-9: another error metric; unchanged hash for perspective.
	return h;
}
// The instance's splat and node budgets. They change whenever instances enter or leave the view
// (prepare_hlod_frame re-divides the reserve), which changes what the cut can afford, not how it is measured: the
// refinement stamps are dropped as before, the temporal fade history is kept, so the cut change blends when the new
// caps leave headroom for it (thread 4676033881 on #1542).
// The record budget is deliberately not part of it (#1734): it is the allocated overlap storage, which grows in small
// steps while the camera moves, and dropping the stamps on each step threw a tenth of the cut away and brought it back.
// The same holds for the refinement record limit (the tracked world share or the streamed target): it is a record cap
// too. The stamps only order the walk and hold the hysteresis band; the walk tests every step against the record budget
// and the refinement limit of this selection, so a smaller one binds at once, with the history kept.
uint64_t cap_policy_hash(const Caps &p_instance_caps) {
	uint64_t h = 0x43415053u;
	h = mix(h, p_instance_caps.splat_budget);
	h = mix(h, p_instance_caps.node_budget);
	return h;
}
// Read the view in the instance frame, so placement, rotation and a
// zoom without camera translation all keep the moving-view policy.
uint64_t stream_pose(const CutRequest &p_request) {
	uint64_t h = mix(0x484c4f44u, bits_of(p_request.focal_pixels));
	h = mix(h, p_request.orthographic);
	for (int axis = 0; axis < 3; ++axis) { h = mix(h, bits_of(p_request.camera[axis])); }
	if (p_request.frustum_enabled) {
		for (const Plane &plane : p_request.frustum) {
			for (int axis = 0; axis < 3; ++axis) { h = mix(h, bits_of(plane.normal[axis])); }
			h = mix(h, bits_of(plane.d));
		}
	}
	return h ? h : 1u;
}
// Rank of every node's NodeKey (ties by index only when keys are identical, i.e. corrupt input).
bool compute_tie_rank(const GaussianSplatHlodRuntimeData &p_data, uint64_t p_asset_key, Vector<uint32_t> &r_rank) {
	const uint32_t n = p_data.nodes.size();
	Vector<NodeKey> keys;
	Vector<uint32_t> idx, rank;
	if (!gs_resize_or_fail(keys, n, "HLOD node keys") || !gs_resize_or_fail(idx, n, "HLOD node key order") ||
			!gs_resize_or_fail(rank, n, "HLOD node tie ranks")) {
		return false;
	}
	for (uint32_t i = 0; i < n; ++i) {
		if (!make_node_key(p_data, i, p_asset_key, keys.write[i])) { return false; }
		idx.write[i] = i;
	}
	std::sort(idx.ptrw(), idx.ptrw() + n, [&](uint32_t a, uint32_t b) {
		return keys[a] == keys[b] ? a < b : keys[a] < keys[b];
	});
	for (uint32_t r = 0; r < n; ++r) { rank.write[idx[r]] = r; }
	r_rank = std::move(rank);
	return true;
}
} // namespace

bool rigid_uniform(const Basis &p_basis) {
	const Vector3 c0 = p_basis.get_column(0), c1 = p_basis.get_column(1), c2 = p_basis.get_column(2);
	if (!c0.is_finite() || !c1.is_finite() || !c2.is_finite()) { return false; }
	const double s = c0.length();
	if (!(s > 1.0e-12) || !std::isfinite(s)) { return false; }
	const double tol = 1.0e-4 * s;
	return std::abs(c1.length() - s) <= tol && std::abs(c2.length() - s) <= tol &&
			std::abs(c0.dot(c1)) <= tol * s && std::abs(c0.dot(c2)) <= tol * s && std::abs(c1.dot(c2)) <= tol * s;
}

bool view_in_instance_frame(const Transform3D &p_frame_transform, const Vector3 &p_camera, const Plane *p_frustum,
		bool p_frustum_enabled, Vector3 &r_camera, Plane *r_frustum) {
	const Transform3D inverse = p_frame_transform.affine_inverse();
	r_camera = inverse.xform(p_camera);
	for (int p = 0; p < 6; ++p) {
		const Vector3 &n = p_frustum[p].normal;
		// Without culling the planes only give the record estimate its view angle: a view need not set them.
		if (!p_frustum_enabled && (!n.is_finite() || n.is_zero_approx())) { continue; }
		const Basis &b = p_frame_transform.basis;
		Vector3 local(b.get_column(0).dot(n), b.get_column(1).dot(n), b.get_column(2).dot(n));
		double d = p_frustum[p].d - n.dot(p_frame_transform.origin);
		const double len = local.length();
		if (!(len > 0.0) || !std::isfinite(len)) { return false; }
		r_frustum[p] = Plane(local / len, d / len);
	}
	return true;
}

bool NodeKey::operator==(const NodeKey &p_other) const {
	return asset_key == p_other.asset_key && cell_e == p_other.cell_e && cell_x == p_other.cell_x &&
			cell_y == p_other.cell_y && cell_z == p_other.cell_z && shape == p_other.shape &&
			split_depth == p_other.split_depth && split_path == p_other.split_path;
}

bool NodeKey::operator<(const NodeKey &p_other) const {
	return std::tie(asset_key, cell_e, cell_x, cell_y, cell_z, shape, split_depth, split_path) <
			std::tie(p_other.asset_key, p_other.cell_e, p_other.cell_x, p_other.cell_y, p_other.cell_z, p_other.shape,
					p_other.split_depth, p_other.split_path);
}

bool make_node_key(const GaussianSplatHlodRuntimeData &p_data, uint32_t p_node, uint64_t p_asset_key, NodeKey &r_key) {
	const uint32_t count = p_data.nodes.size();
	if (p_node >= count) { return false; }
	const auto &top = p_data.nodes[p_node].topology;
	r_key = NodeKey();
	r_key.asset_key = p_asset_key;
	r_key.cell_e = top.cell.e;
	r_key.cell_x = top.cell.ix;
	r_key.cell_y = top.cell.iy;
	r_key.cell_z = top.cell.iz;
	r_key.shape = top.flags & (gs_hlod::kNodeFlagSplitByIndex | gs_hlod::kNodeFlagGroupedLeaf | gs_hlod::kNodeFlagOriginCentredRoot);
	// Walk up through ancestors that share this node's cell (index-split groups): the ordinals
	// within the parents' child ranges are content-determined, unlike the array positions.
	uint32_t cur = p_node;
	while (p_data.nodes[cur].topology.flags & gs_hlod::kNodeFlagSplitByIndex) {
		const auto &n = p_data.nodes[cur].topology;
		if (n.parent == gs_hlod::kNoParent) { break; }
		if (n.parent >= count || n.parent >= cur) { return false; }
		const auto &parent = p_data.nodes[n.parent].topology;
		if (!(parent.cell == n.cell)) { break; }
		if (cur < parent.first_child || cur - parent.first_child >= parent.child_count || r_key.split_depth >= 21) { return false; }
		r_key.split_path |= uint64_t(cur - parent.first_child) << (3 * r_key.split_depth);
		++r_key.split_depth;
		cur = n.parent;
	}
	return true;
}

uint64_t ViewSet::slot_bytes(uint32_t p_nodes, bool p_displaced) {
	uint64_t ranks = 0;
	const uint64_t history = CutHistory::workspace_bytes(p_nodes);
	if (history == 0 || !allocation_bytes(p_nodes, sizeof(uint32_t), ranks)) { return 0; }
	uint64_t total = 0;
	if (!add_u64(history, ranks, total)) { return 0; }
	if (p_displaced) {
		uint64_t nodes = 0;
		if (!allocation_bytes(p_nodes, sizeof(GaussianSplatHlodRuntimeData::Node), nodes) ||
				!add_u64(total, nodes, total) || !add_u64(total, sizeof(GaussianSplatHlodRuntimeData), total)) { return 0; }
	}
	return total;
}

bool ViewSet::view_cost(const ResidencyBudget &p_budget, const Caps &p_caps, uint64_t p_history_bytes,
		uint64_t p_draw_capacity, uint64_t &r_bytes) {
	if (!caps_valid(p_caps)) { return false; }
	uint64_t sort = 0, records = 0, draw = 0, storage = 0, sum = 0;
	// Published plus staging draw records and the desired list are all allocated up front.
	if (!mul_u64(p_caps.splat_budget, p_budget.sort_bytes_per_splat, sort) ||
			!mul_u64(uint64_t(std::ceil(p_caps.record_budget)), p_budget.record_bytes_per_record, records) ||
			!mul_u64(p_caps.node_budget, p_budget.draw_bytes_per_node, draw) ||
			!mul_u64(p_draw_capacity, 2 * sizeof(DrawRecord) + sizeof(DesiredRecord), storage) || !add_u64(sort, records, sum) ||
			!add_u64(sum, draw, sum) || !add_u64(sum, storage, sum) || !add_u64(sum, p_history_bytes, sum)) {
		return false;
	}
	r_bytes = sum;
	return true;
}

// Service priority of one demanded transition (ADR adr-hlod-streaming.md 6.6: missing children are requested in
// refinement-priority order). A refinement is worth its parent's projected screen-space error this frame,
// the selector's own metric (refinement_error_pixels()) in the same instance frame. The root and the bootstrap frontier gate readiness: nothing of the view draws until they are
// resident, so they outrank every refinement. Errors of different instances are in the same pixels and compare.
static float demand_priority(const GaussianSplatHlodRuntimeData &p_data, const CutRequest &p_request, const TransitionGroup &p_group) {
	if (p_group.kind == TRANSITION_ROOT || p_group.kind == TRANSITION_BOOTSTRAP) { return std::numeric_limits<float>::infinity(); }
	if (p_group.kind != TRANSITION_REFINEMENT || p_group.parent >= uint32_t(p_data.nodes.size())) { return 0.0f; }
	const double e = refinement_error_pixels(p_data, p_request, p_group.parent);
	if (!std::isfinite(e)) { return 0.0f; }
	// As in the selection. Far below the infinity of the frontiers: an error is at most some thousand pixels.
	return float(p_request.outdated_first && p_data.is_outdated(p_group.parent) ? MIN(e, 1e6) * kOutdatedPriority : e);
}

// A new edit revision (package F1) invalidates a slot's hysteresis exactly like a new source revision does; an
// unedited snapshot keeps its source revision unchanged.
static uint64_t snapshot_content_key(const GaussianSplatHlodRuntimeData &p_data) {
	return p_data.edit_revision == 0 ? p_data.source_revision : (p_data.source_revision * 0x9E3779B97F4A7C15ull) ^ (p_data.edit_revision + 0xD1B54A32D192ED03ull);
}

// Tie ranks are O(n log n) plus an allocation: keep them per asset content (key, snapshot object, revision,
// node count) so admission and re-admission share them. Slots hold a copy-on-write reference.
bool ViewSet::cached_tie_rank(const SnapshotAsset &p_asset, Vector<uint32_t> &r_rank) const {
	// Every call (re)assigns a slot's ranks, so the table that slot held may now be unreferenced, even on a hit
	// (a second view adopting a table another view already built). Steady-state frames never get here.
	rank_cache_dirty = true;
	const uint64_t source = uint64_t(p_asset.data->get_instance_id());
	const uint64_t revision = p_asset.data->source_revision;
	const uint32_t nodes = p_asset.data->nodes.size();
	for (int i = 0; i < rank_cache.size(); ++i) {
		const RankEntry &e = rank_cache[i];
		if (e.asset_key == p_asset.asset_key && e.source == source && e.revision == revision && e.node_count == nodes) {
			r_rank = e.rank;
			return true;
		}
	}
	RankEntry entry;
	entry.asset_key = p_asset.asset_key;
	entry.source = source;
	entry.revision = revision;
	entry.node_count = nodes;
	if (!compute_tie_rank(*p_asset.data.ptr(), p_asset.asset_key, entry.rank)) { return false; }
	++rank_builds;
	r_rank = entry.rank;
	rank_cache.push_back(entry);
	return true;
}

// Drops cache entries no slot refers to any more. Called on admission and removal, and by select() only in a frame
// that added a table (a content or edit revision replaced a slot's ranks): never in a steady-state frame. Without
// the select() call, edits committed under admitted views kept every superseded table until the next admission.
void ViewSet::prune_rank_cache() {
	rank_cache_dirty = false;
	for (int i = rank_cache.size() - 1; i >= 0; --i) {
		bool used = false;
		for (int v = 0; v < views.size() && !used; ++v) {
			for (int k = 0; k < views[v].slots.size(); ++k) {
				if (views[v].slots[k].tie_rank.ptr() == rank_cache[i].rank.ptr()) { used = true; break; }
			}
		}
		if (!used) { rank_cache.remove_at(i); }
	}
}

bool ViewSet::prepare_scratch(const SelectionSnapshot &p_snapshot) const {
	const uint32_t need = std::max<uint32_t>({ uint32_t(p_snapshot.instances.size()), uint32_t(p_snapshot.assets.size()),
			uint32_t(p_snapshot.views.size()), 1u });
	if (uint32_t(order.size()) < need && !gs_resize_or_fail(order, need, "HLOD view order scratch")) { return false; }
	if (uint32_t(index_scratch.size()) < need && !gs_resize_or_fail(index_scratch, need, "HLOD view index scratch")) { return false; }
	if (uint32_t(key_scratch.size()) < need && !gs_resize_or_fail(key_scratch, need, "HLOD view key scratch")) { return false; }
	return true;
}

bool ViewSet::validate_snapshot(const SelectionSnapshot &p_snapshot) const {
	if (!prepare_scratch(p_snapshot)) { return false; }
	for (int i = 0; i < p_snapshot.assets.size(); ++i) {
		const SnapshotAsset &a = p_snapshot.assets[i];
		if (a.data.is_null() || a.data->nodes.size() == 0 ||
				(a.resident.size() != 0 && uint32_t(a.resident.size()) != uint32_t(a.data->nodes.size()))) {
			return false;
		}
	}
	const int instances = p_snapshot.instances.size();
	for (int i = 0; i < instances; ++i) {
		const SnapshotInstance &inst = p_snapshot.instances[i];
		if (inst.asset_index >= uint32_t(p_snapshot.assets.size()) || !rigid_uniform(inst.placement.basis) || !caps_valid(inst.caps) ||
				!std::isfinite(inst.displacement_margin) || inst.displacement_margin < 0.0) {
			return false;
		}
		key_scratch.write[i] = inst.instance_key;
	}
	std::sort(key_scratch.ptrw(), key_scratch.ptrw() + instances);
	for (int i = 1; i < instances; ++i) {
		if (key_scratch[i] == key_scratch[i - 1]) { return false; }
	}
	const int view_total = p_snapshot.views.size();
	for (int i = 0; i < view_total; ++i) { key_scratch.write[i] = p_snapshot.views[i].view_key; }
	std::sort(key_scratch.ptrw(), key_scratch.ptrw() + view_total);
	for (int i = 1; i < view_total; ++i) {
		if (key_scratch[i] == key_scratch[i - 1]) { return false; }
	}
	return true;
}

void ViewSet::build_order(const SelectionSnapshot &p_snapshot) const {
	const int n = p_snapshot.instances.size();
	for (int i = 0; i < n; ++i) { order.write[i] = i; }
	std::sort(order.ptrw(), order.ptrw() + n, [&](uint32_t a, uint32_t b) {
		return p_snapshot.instances[a].instance_key < p_snapshot.instances[b].instance_key;
	});
}

bool ViewSet::ledger_impl(const SelectionSnapshot &p_snapshot, Ledger &r_ledger) const {
	r_ledger = Ledger();
	// Shared payload is charged once per distinct asset key, however many instances use it.
	const int n = p_snapshot.instances.size();
	for (int i = 0; i < n; ++i) { index_scratch.write[i] = p_snapshot.instances[i].asset_index; }
	std::sort(index_scratch.ptrw(), index_scratch.ptrw() + n, [&](uint32_t a, uint32_t b) {
		return p_snapshot.assets[a].asset_key < p_snapshot.assets[b].asset_key;
	});
	for (int i = 0; i < n; ++i) {
		const SnapshotAsset &a = p_snapshot.assets[index_scratch[i]];
		if (i > 0 && p_snapshot.assets[index_scratch[i - 1]].asset_key == a.asset_key) { continue; }
		if (!add_u64(r_ledger.shared_payload_bytes, a.payload_bytes, r_ledger.shared_payload_bytes)) { return false; }
	}
	for (int i = 0; i < views.size(); ++i) {
		if (!add_u64(r_ledger.view_bytes, views[i].reserved_bytes, r_ledger.view_bytes)) { return false; }
	}
	uint64_t total = 0;
	return add_u64(r_ledger.shared_payload_bytes, r_ledger.view_bytes, total);
}

bool ViewSet::ledger(const SelectionSnapshot &p_snapshot, Ledger &r_ledger) const {
	r_ledger = Ledger();
	return validate_snapshot(p_snapshot) && ledger_impl(p_snapshot, r_ledger);
}

bool ViewSet::required_storage(const SelectionSnapshot &p_snapshot, uint64_t &r_history_bytes, uint64_t &r_nodes) {
	r_history_bytes = 0;
	r_nodes = 0;
	for (int i = 0; i < p_snapshot.instances.size(); ++i) {
		const SnapshotInstance &inst = p_snapshot.instances[i];
		const uint32_t nodes = p_snapshot.assets[inst.asset_index].data->nodes.size();
		const uint64_t bytes = slot_bytes(nodes, inst.displacement_margin > 0.0);
		if (bytes == 0 || !add_u64(r_history_bytes, bytes, r_history_bytes) || !add_u64(r_nodes, nodes, r_nodes)) { return false; }
	}
	return true;
}

// Requires build_order() for this snapshot. Allocates only when the instance set or a node count changed.
bool ViewSet::prepare_slots(View &r_view, const SelectionSnapshot &p_snapshot) const {
	const int count = p_snapshot.instances.size();
	bool matches = r_view.slots.size() == count;
	for (int i = 0; matches && i < count; ++i) {
		const SnapshotInstance &inst = p_snapshot.instances[order[i]];
		const SnapshotAsset &asset = p_snapshot.assets[inst.asset_index];
		matches = r_view.slots[i].instance_key == inst.instance_key &&
				r_view.slots[i].node_count == uint32_t(asset.data->nodes.size());
	}
	if (!matches) {
		Vector<InstanceSlot> next;
		if (!gs_resize_or_fail(next, count, "HLOD view instance slots")) { return false; }
		for (int i = 0; i < count; ++i) {
			const SnapshotInstance &inst = p_snapshot.instances[order[i]];
			const SnapshotAsset &asset = p_snapshot.assets[inst.asset_index];
			const uint32_t nodes = asset.data->nodes.size();
			InstanceSlot &slot = next.write[i];
			slot.instance_key = inst.instance_key;
			slot.node_count = nodes;
			bool reused = false;
			for (int j = 0; j < r_view.slots.size(); ++j) {
				const InstanceSlot &old = r_view.slots[j];
				if (old.instance_key == inst.instance_key && old.node_count == nodes) {
					slot.history = old.history;
					slot.tie_rank = old.tie_rank;
					slot.content_revision = old.content_revision;
					slot.policy = old.policy;
					slot.cap_policy = old.cap_policy;
					slot.last_stream_pose = old.last_stream_pose;
					slot.displacement_source = old.displacement_source;
					slot.displacement_data = old.displacement_data;
					slot.displacement_source_revision = old.displacement_source_revision;
					slot.displacement_edit_revision = old.displacement_edit_revision;
					slot.displacement_local_margin = old.displacement_local_margin;
					slot.displacement_steady_push_active = old.displacement_steady_push_active;
					reused = true;
					break;
				}
			}
			if (!reused) {
				slot.content_revision = snapshot_content_key(*asset.data.ptr());
				if (!slot.history.reserve(nodes) || !cached_tie_rank(asset, slot.tie_rank)) { return false; }
			}
		}
		r_view.slots = std::move(next);
	}
	// A new content revision invalidates the hysteresis and the key ranks of that instance only.
	for (int i = 0; i < count; ++i) {
		const SnapshotAsset &asset = p_snapshot.assets[p_snapshot.instances[order[i]].asset_index];
		InstanceSlot &slot = r_view.slots.write[i];
		if (slot.content_revision != snapshot_content_key(*asset.data.ptr())) {
			if (!cached_tie_rank(asset, slot.tie_rank)) { return false; }
			slot.history.invalidate();
			slot.last_stream_pose = 0;
			slot.content_revision = snapshot_content_key(*asset.data.ptr());
		}
		if (!prepare_displacement_bounds(slot, p_snapshot.instances[order[i]], asset)) { return false; }
	}
	return true;
}

static void restore_nonpaged_wind_metadata(const GaussianSplatHlodRuntimeData &p_source, uint32_t p_node,
		GaussianSplatHlodNode &r_node) {
	// V4 stores this byte. Nonpaged topology does not, even when bit 5 survives a v3 reload.
	if (p_source.is_paged()) { return; }
	// No complete resident payload means legacy/full D_max, never a trusted zero maximum.
	r_node.flags &= ~gs_hlod::kNodeFlagSemanticValid;
	r_node.max_wind_weight = 0;
	if (p_source.is_stale(p_node) || r_node.payload_count == 0) { return; }
	gs_hlod::SplatSpan payload;
	if (const auto *edited = p_source.find_edited(p_node)) {
		if (uint64_t(edited->gaussians.size()) != r_node.payload_count) { return; }
		payload.gaussians = edited->gaussians.ptr();
	} else if (r_node.payload_first < p_source.leaf_count) {
		const auto &leaves = p_source.leaves.get_gaussians();
		const uint64_t first = r_node.payload_first;
		if (r_node.payload_count > p_source.leaf_count - first || first > uint64_t(leaves.size()) ||
				r_node.payload_count > uint64_t(leaves.size()) - first) { return; }
		payload.gaussians = leaves.ptr() + first;
	} else {
		const uint64_t first = r_node.payload_first - p_source.leaf_count;
		if (first > uint64_t(p_source.parents.size()) || r_node.payload_count > uint64_t(p_source.parents.size()) - first) { return; }
		payload.gaussians = p_source.parents.ptr() + first;
	}
	payload.count = r_node.payload_count;
	// Same own-payload maximum/all-valid rule as the bake; unrelated topology flags survive.
	gs_hlod::set_node_payload_semantics(r_node, payload);
}

bool ViewSet::prepare_displacement_bounds(InstanceSlot &r_slot, const SnapshotInstance &p_instance, const SnapshotAsset &p_asset) {
	if (p_instance.displacement_margin == 0.0) {
		r_slot.displacement_data.unref();
		r_slot.displacement_source.unref();
		r_slot.displacement_local_margin = -1.0;
		return true;
	}
	const double local_margin = p_instance.displacement_margin / double(p_instance.placement.basis.get_column(0).length());
	if (!(local_margin > 0.0) || !std::isfinite(local_margin)) { return false; }
	const GaussianSplatHlodRuntimeData &source = *p_asset.data.ptr();
	if (r_slot.displacement_data.is_valid() && r_slot.displacement_source == p_asset.data &&
			r_slot.displacement_source_revision == source.source_revision && r_slot.displacement_edit_revision == source.edit_revision &&
			r_slot.displacement_local_margin == local_margin &&
			r_slot.displacement_steady_push_active == p_instance.steady_push_active) { return true; }
	if (r_slot.displacement_data.is_null()) { r_slot.displacement_data.instantiate(); }
	GaussianSplatHlodRuntimeData &bounds = *r_slot.displacement_data.ptr();
	if (!gs_resize_or_fail(bounds.nodes, source.nodes.size(), "HLOD displaced selection nodes")) { return false; }
	// CutHistory reads exactly these metadata fields besides nodes. Keep edits and placement reserve semantics;
	// do not retain or copy the paged source, Gaussian payload, SH arrays or edited payloads in the derivative.
	bounds.source_revision = source.source_revision;
	bounds.edit_revision = source.edit_revision;
	bounds.edit_state = source.edit_state;
	bounds.max_node_payload_count = source.max_node_payload_count;
	bounds.placement_node_pages = source.placement_node_pages;
	bounds.placement_page_splats = source.placement_page_splats;
	bounds.placement_reserve_prepared = source.placement_reserve_prepared;
	auto *nodes = bounds.nodes.ptrw();
	for (int i = 0; i < source.nodes.size(); ++i) {
		const auto &original = source.nodes[i];
		auto &node = nodes[i];
		node = original;
		// Every main/shadow cut uses this cached derivative before publication. Repair here so even a
		// manually submitted nonpaged snapshot is safe, without mutating shared immutable content.
		restore_nonpaged_wind_metadata(source, i, node.topology);
		const double node_margin = p_instance.steady_push_active ? local_margin :
				gs_wind::node_displacement_bound(local_margin, node.topology.max_wind_weight, node.topology.is_semantic_valid());
		// The existing cut uses an enclosing sphere for culling and near-surface screen error. Growing
		// each AABB axis by m is enclosed by growing its sphere by sqrt(3)*m, at every hierarchy level.
		const double radius = double(original.topology.radius) + std::sqrt(3.0) * node_margin;
		if (!std::isfinite(radius) || original.topology.radius < 0 || radius > std::numeric_limits<float>::max()) { return false; }
		node.topology.radius = float(radius);
		if (double(node.topology.radius) < radius) {
			node.topology.radius = std::nextafter(node.topology.radius, std::numeric_limits<float>::infinity());
		}
		for (int axis = 0; axis < 3; ++axis) {
			const double lo = double(original.topology.aabb_min[axis]) - node_margin;
			const double hi = double(original.topology.aabb_max[axis]) + node_margin;
			if (!std::isfinite(lo) || !std::isfinite(hi) || lo < -std::numeric_limits<real_t>::max() || hi > std::numeric_limits<real_t>::max()) { return false; }
			node.topology.aabb_min[axis] = real_t(lo);
			node.topology.aabb_max[axis] = real_t(hi);
			if (double(node.topology.aabb_min[axis]) > lo) {
				node.topology.aabb_min[axis] = std::nextafter(node.topology.aabb_min[axis], -std::numeric_limits<real_t>::infinity());
			}
			if (double(node.topology.aabb_max[axis]) < hi) {
				node.topology.aabb_max[axis] = std::nextafter(node.topology.aabb_max[axis], std::numeric_limits<real_t>::infinity());
			}
		}
	}
	// Own-payload maxima can be lower than a child's maximum after a merge.
	// Preserve the tree's containment invariant before the selector traverses it.
	// Valid topology orders parents before children; refuse an invalid ordering.
	for (int i = source.nodes.size() - 1; i > 0; --i) {
		const uint32_t parent = source.nodes[i].topology.parent;
		if (parent >= uint32_t(i)) { return false; }
		auto &ancestor = nodes[parent];
		const auto &child = nodes[i];
		const double dx = double(child.bounds_center.x) - double(ancestor.bounds_center.x);
		const double dy = double(child.bounds_center.y) - double(ancestor.bounds_center.y);
		const double dz = double(child.bounds_center.z) - double(ancestor.bounds_center.z);
		const double radius = std::max(double(ancestor.topology.radius),
				std::sqrt(dx * dx + dy * dy + dz * dz) + double(child.topology.radius));
		if (!std::isfinite(radius) || radius > std::numeric_limits<float>::max()) { return false; }
		ancestor.topology.radius = float(radius);
		if (double(ancestor.topology.radius) < radius) {
			ancestor.topology.radius = std::nextafter(ancestor.topology.radius, std::numeric_limits<float>::infinity());
		}
		for (int axis = 0; axis < 3; ++axis) {
			const double offset = child.exact_cell_center[axis] - ancestor.exact_cell_center[axis];
			const double lo = std::min(double(ancestor.topology.aabb_min[axis]), offset + double(child.topology.aabb_min[axis]));
			const double hi = std::max(double(ancestor.topology.aabb_max[axis]), offset + double(child.topology.aabb_max[axis]));
			if (!std::isfinite(lo) || !std::isfinite(hi) || lo < -std::numeric_limits<real_t>::max() || hi > std::numeric_limits<real_t>::max()) { return false; }
			ancestor.topology.aabb_min[axis] = real_t(lo);
			ancestor.topology.aabb_max[axis] = real_t(hi);
			if (double(ancestor.topology.aabb_min[axis]) > lo) {
				ancestor.topology.aabb_min[axis] = std::nextafter(ancestor.topology.aabb_min[axis], -std::numeric_limits<real_t>::infinity());
			}
			if (double(ancestor.topology.aabb_max[axis]) < hi) {
				ancestor.topology.aabb_max[axis] = std::nextafter(ancestor.topology.aabb_max[axis], std::numeric_limits<real_t>::infinity());
			}
		}
	}
	for (int i = 0; i < source.nodes.size(); ++i) {
		const auto &original = source.nodes[i];
		auto &node = nodes[i];
		// A larger ball spreads the node's splats out, which lowers the record estimate near and inside it. Compensate, so
		// the estimate cannot DECREASE for a displaced node (a node of radius 0 included).
		node.footprint = original.footprint * inflated_radius_footprint_scale(double(original.topology.radius), double(node.topology.radius));
		// The same factor: the splats do not grow (#1450).
		node.footprint_inflation = original.footprint_inflation * inflated_radius_footprint_scale(double(original.topology.radius), double(node.topology.radius));
		if (!(node.footprint >= 0.0) || !std::isfinite(node.footprint)) { return false; }
	}
	r_slot.displacement_source = p_asset.data;
	r_slot.displacement_source_revision = source.source_revision;
	r_slot.displacement_edit_revision = source.edit_revision;
	r_slot.displacement_local_margin = local_margin;
	r_slot.displacement_steady_push_active = p_instance.steady_push_active;
	return true;
}

uint64_t ViewSet::page_claim_bytes(uint32_t p_capacity) {
	uint64_t bytes = 0;
	return !p_capacity || allocation_bytes(p_capacity, sizeof(uint32_t), bytes) ? bytes : UINT64_MAX;
}

static uint32_t claim_capacity(const ViewSpec &p_spec, uint64_t p_nodes) {
	return p_spec.page_generation ? uint32_t(MIN(p_nodes, p_spec.page_budget)) : 0u;
}

ViewSet::AdmitResult ViewSet::admit_view(const SelectionSnapshot &p_snapshot, const ViewSpec &p_spec) {
	AdmitResult out;
	out.budget_bytes = p_snapshot.budget.physical_bytes;
	if (!validate_snapshot(p_snapshot) || !caps_valid(p_spec.caps) || p_snapshot.instances.is_empty()) { return out; }
	for (int i = 0; i < views.size(); ++i) {
		if (views[i].view_key == p_spec.view_key) { out.status = REFUSED_DUPLICATE; return out; }
	}
	if (uint32_t(views.size()) >= p_snapshot.budget.max_views) { out.status = REFUSED_VIEW_LIMIT; return out; }
	Caps instance_sum;
	if (!sum_instance_caps(p_snapshot, instance_sum) || !caps_fit(instance_sum, p_spec.caps) ||
			(p_spec.stream_records && p_spec.caps.record_budget > p_spec.stream_records)) {
		out.status = REFUSED_CAPS;
		return out;
	}
	uint64_t history_bytes = 0, node_total = 0;
	if (!required_storage(p_snapshot, history_bytes, node_total)) { out.status = REFUSED_BUDGET; return out; }
	if (p_spec.page_generation && (!p_spec.page_splats || p_snapshot.instances.size() != 1 ||
				p_snapshot.budget.max_views > SharedPagePlan::MAX_VIEWS)) { return out; }
	const uint32_t claims = claim_capacity(p_spec, node_total);
	const uint32_t draw_capacity = uint32_t(std::min<uint64_t>(p_spec.caps.node_budget, node_total));
	Ledger current;
	uint64_t view_bytes = 0, total = 0;
	if (!ledger_impl(p_snapshot, current) || !view_cost(p_snapshot.budget, p_spec.caps, history_bytes, draw_capacity, view_bytes) ||
			!add_u64(view_bytes, page_claim_bytes(claims), view_bytes) ||
			!add_u64(current.total(), view_bytes, total)) {
		out.status = REFUSED_BUDGET; // Arithmetic that cannot be proven to fit is a refusal, never a wrap.
		return out;
	}
	out.view_bytes = view_bytes;
	out.charged_bytes = current.total();
	if (total > p_snapshot.budget.physical_bytes) { out.status = REFUSED_BUDGET; return out; }
	// Reserve everything on a local view; the admitted set is only touched on full success.
	View view;
	view.view_key = p_spec.view_key;
	view.reserved = p_spec.caps;
	// CPU-only ledger: the renderer already owns and charged the shared
	// sorter. Falling object demand can increase the world's fraction of
	// that same storage without discarding the camera's pose and history.
	if (p_spec.page_generation && p_spec.stream_records && !p_snapshot.budget.record_bytes_per_record) {
		view.reserved.record_budget = p_spec.stream_records;
	}
	view.reserved_bytes = view_bytes;
	view.reserved_history_bytes = history_bytes;
	view.reserved_draw_capacity = draw_capacity;
	view.origin_revision = p_snapshot.origin_revision;
	build_order(p_snapshot);
	if ((claims && !gs_resize_or_fail(view.claims.nodes, claims, "HLOD shared page claims")) ||
			!prepare_slots(view, p_snapshot) || !gs_resize_or_fail(view.drawn, draw_capacity, "HLOD view draw records") ||
			!gs_resize_or_fail(view.staging, draw_capacity, "HLOD view draw staging") ||
			!gs_resize_or_fail(view.desired, draw_capacity, "HLOD view desired records") ||
			(uint32_t(result_store.size()) < uint32_t(views.size()) + 1 &&
					!gs_resize_or_fail(result_store, views.size() + 1, "HLOD view results"))) {
		out.status = REFUSED_RESOURCES;
		return out;
	}
	int at = 0;
	while (at < views.size() && views[at].view_key < p_spec.view_key) { ++at; }
	if (views.insert(at, std::move(view)) != OK) {
		out.status = REFUSED_RESOURCES;
		return out;
	}
	prune_rank_cache();
	out.status = ADMITTED;
	return out;
}

bool ViewSet::raise_record_reservation(const SelectionSnapshot &p_snapshot, const ViewSpec &p_spec) {
	for (View &view : views) {
		if (view.view_key != p_spec.view_key) { continue; }
		// Exactly admit_view()'s conditions, for a view whose own storage already suffices: the record and splat budgets size
		// nothing the view allocates, they are only charged.
		Caps raised = view.reserved;
		if (!validate_snapshot(p_snapshot) || !caps_valid(p_spec.caps) || p_snapshot.instances.is_empty() ||
				!(p_spec.caps.record_budget > raised.record_budget || p_spec.caps.splat_budget > raised.splat_budget) ||
				(p_spec.stream_records && p_spec.caps.record_budget > p_spec.stream_records)) { return false; }
		raised.record_budget = std::max(raised.record_budget, p_spec.caps.record_budget);
		raised.splat_budget = std::max(raised.splat_budget, p_spec.caps.splat_budget);
		// As admit_view(): with no record bytes on this ledger a page-generation view reserves its whole streamed ceiling.
		if (p_spec.page_generation && p_spec.stream_records && !p_snapshot.budget.record_bytes_per_record) {
			raised.record_budget = p_spec.stream_records;
		}
		Caps instance_sum;
		uint64_t history_bytes = 0, node_total = 0, view_bytes = 0, others = 0, total = 0;
		Ledger current;
		if (!caps_fit(p_spec.caps, raised) || !sum_instance_caps(p_snapshot, instance_sum) || !caps_fit(instance_sum, p_spec.caps) ||
				!required_storage(p_snapshot, history_bytes, node_total) || history_bytes > view.reserved_history_bytes ||
				std::min<uint64_t>(raised.node_budget, node_total) > view.reserved_draw_capacity ||
				(p_spec.page_generation && (!p_spec.page_splats || p_snapshot.instances.size() != 1 ||
						p_snapshot.budget.max_views > SharedPagePlan::MAX_VIEWS)) ||
				claim_capacity(p_spec, node_total) > uint32_t(view.claims.nodes.size()) || !ledger_impl(p_snapshot, current) ||
				current.view_bytes < view.reserved_bytes ||
				!view_cost(p_snapshot.budget, raised, view.reserved_history_bytes, view.reserved_draw_capacity, view_bytes) ||
				// The view keeps its shared page claims; admit_view() charges them in reserved_bytes too.
				!add_u64(view_bytes, page_claim_bytes(uint32_t(view.claims.nodes.size())), view_bytes) ||
				!add_u64(current.shared_payload_bytes, current.view_bytes - view.reserved_bytes, others) || !add_u64(others, view_bytes, total) ||
				total > p_snapshot.budget.physical_bytes) {
			return false;
		}
		view.reserved = raised;
		view.reserved_bytes = view_bytes;
		return true;
	}
	return false;
}

bool ViewSet::remove_view(uint64_t p_view_key) {
	for (int i = 0; i < views.size(); ++i) {
		if (views[i].view_key == p_view_key) {
			views.remove_at(i);
			prune_rank_cache();
			return true;
		}
	}
	return false;
}

const DrawRecord *ViewSet::drawn(uint64_t p_view_key, uint32_t &r_count) const {
	r_count = 0;
	for (int i = 0; i < views.size(); ++i) {
		if (views[i].view_key == p_view_key) {
			if (!views[i].ready) { return nullptr; }
			r_count = views[i].drawn_count;
			return views[i].drawn.ptr();
		}
	}
	return nullptr;
}

const DesiredRecord *ViewSet::desired(uint64_t p_view_key, uint32_t &r_count) const {
	r_count = 0;
	for (int i = 0; i < views.size(); ++i) {
		if (views[i].view_key == p_view_key) {
			r_count = views[i].desired_count;
			return r_count ? views[i].desired.ptr() : nullptr;
		}
	}
	return nullptr;
}

const CutHistory *ViewSet::cut_diagnostics(uint64_t p_view_key, uint64_t p_instance_key, CutHistory::Result &r_result) const {
	r_result = CutHistory::Result();
	bool selected = false;
	for (uint32_t i = 0; i < result_count; ++i) { selected |= result_store[i].view_key == p_view_key; }
	if (!selected) { return nullptr; }
	for (const View &view : views) {
		if (view.view_key != p_view_key) { continue; }
		for (const InstanceSlot &slot : view.slots) {
			if (slot.instance_key == p_instance_key) {
				r_result = slot.last_cut;
				return &slot.history;
			}
		}
	}
	return nullptr;
}

uint64_t ViewSet::drawn_origin_revision(uint64_t p_view_key) const {
	for (int i = 0; i < views.size(); ++i) {
		if (views[i].view_key == p_view_key) { return views[i].ready ? views[i].drawn_origin_revision : 0; }
	}
	return 0;
}

uint64_t ViewSet::allocated_bytes() const {
	uint64_t bytes = uint64_t(result_store.size()) * sizeof(ViewResult) + uint64_t(order.size()) * sizeof(uint32_t) +
			uint64_t(index_scratch.size()) * sizeof(uint32_t) + uint64_t(key_scratch.size()) * sizeof(uint64_t);
	for (int c = 0; c < rank_cache.size(); ++c) { bytes += uint64_t(rank_cache[c].rank.size()) * sizeof(uint32_t); }
	for (int v = 0; v < views.size(); ++v) {
		const View &view = views[v];
		bytes += page_claim_bytes(view.claims.nodes.size());
		bytes += uint64_t(view.drawn.size() + view.staging.size()) * sizeof(DrawRecord) +
				uint64_t(view.desired.size()) * sizeof(DesiredRecord);
		for (int s = 0; s < view.slots.size(); ++s) {
			bytes += view.slots[s].history.allocated_bytes();
			if (view.slots[s].displacement_data.is_valid()) {
				bytes += sizeof(GaussianSplatHlodRuntimeData) + uint64_t(view.slots[s].displacement_data->nodes.size()) * sizeof(GaussianSplatHlodRuntimeData::Node);
			}
		}
	}
	return bytes;
}

bool ViewSet::PageClaims::precedes(const PageClaims &p_other) const {
	// Stable across buffer recreation, submission order and residency.
	// Equal inputs make equivalent requests, including their cap policy.
	if (depth != p_other.depth) { return depth < p_other.depth; }
	if (focal != p_other.focal) { return focal > p_other.focal; }
	return std::tie(pose, policy) < std::tie(p_other.pose, p_other.policy);
}

bool ViewSet::select_world(const SelectionSnapshot &p_snapshot, const ViewSpec &p_spec, View &p_view, InstanceSlot &p_slot,
		const GaussianSplatHlodRuntimeData &p_data, const CutRequest &p_request, CutHistory::Result &r_cut, ViewResult &r_view) {
	const auto &asset = p_snapshot.assets[p_snapshot.instances[0].asset_index];
	PageClaims &own = p_view.claims;
	own.source = uint64_t(asset.data->get_instance_id());
	own.asset = asset.asset_key;
	own.revision = snapshot_content_key(*asset.data.ptr());
	own.generation = p_spec.page_generation;
	own.page_budget = p_request.page_budget;
	own.page_splats = p_request.page_splats;
	own.depth = p_spec.cascade_depth;
	own.focal = p_request.focal_pixels;
	own.pose = stream_pose(p_request);
	own.policy = mix(p_slot.policy, p_slot.cap_policy);
	SharedPagePlan plan;
	plan.nodes = own.nodes.ptrw();
	plan.capacity = own.nodes.size();
	// Render and light callbacks arrive separately. Renewed owners use
	// this frame's claims, others at most the previous server frame's.
	// No unselected viewport can pin its old plan indefinitely.
	for (const View &view : views) {
		const PageClaims &peer = view.claims;
		if (&view == &p_view || !peer.frame.is_set() || !p_spec.page_frame.is_set() ||
				view.slots.size() != 1 || view.slots[0].node_count != p_slot.node_count ||
				peer.mandatory > peer.count || peer.count > uint32_t(peer.nodes.size()) ||
				p_spec.page_frame < peer.frame || p_spec.page_frame.since(peer.frame) > 1 ||
				view.origin_revision != p_view.origin_revision || peer.source != own.source || peer.asset != own.asset ||
				peer.revision != own.revision || peer.generation != own.generation ||
				peer.page_budget != own.page_budget || peer.page_splats != own.page_splats) { continue; }
		if (plan.peer_count == SharedPagePlan::MAX_VIEWS) { return false; }
		// Only equivalent semantics can tie. Give even these a total
		// order during a moving transition with different fade histories.
		const bool earlier = peer.precedes(own) || (!own.precedes(peer) && view.view_key < p_view.view_key);
		plan.peers[plan.peer_count++] = { peer.nodes.ptr(), peer.mandatory, peer.count, earlier };
	}
	r_cut = p_slot.history.select(p_data, p_request, &plan);
	if (r_cut.status == CutHistory::COMPLETE || r_cut.status == CutHistory::EMPTY ||
			r_cut.status == CutHistory::UNAVAILABLE || r_cut.status == CutHistory::BOOTSTRAP_MISSING_RESIDENCY) {
		own.count = plan.count;
		own.mandatory = plan.mandatory;
		own.frame = p_spec.page_frame;
		r_view.shared_target_pages = int64_t(plan.total_pages);
		if (r_cut.placement_reserve_measured) { r_view.shared_reserve_pages = int64_t(r_cut.placement_reserve_pages); }
	}
	return true;
}

ViewSet::SnapshotStatus ViewSet::select(const SelectionSnapshot &p_snapshot) {
	result_count = 0;
	Ledger current;
	if (!validate_snapshot(p_snapshot) || !ledger_impl(p_snapshot, current)) { return SNAPSHOT_INVALID; }
	// An admitted view keeps its reservation while the shared payload plus that reservation still fit the budget.
	// Other views' reservations are not this view's problem: a shrinking headroom only withdraws a view that
	// is genuinely unaffordable, instead of flapping every view whenever the total dips under it.
	bool any_unaffordable = false;
	Caps instance_sum;
	const bool instance_caps_ok = sum_instance_caps(p_snapshot, instance_sum);
	uint64_t needed_history = 0, needed_nodes = 0;
	const bool storage_ok = required_storage(p_snapshot, needed_history, needed_nodes);
	build_order(p_snapshot);
	for (int v = 0; v < views.size(); ++v) {
		View &view = views.write[v];
		const ViewSpec *spec = nullptr;
		for (int i = 0; i < p_snapshot.views.size(); ++i) {
			if (p_snapshot.views[i].view_key == view.view_key) { spec = &p_snapshot.views[i]; }
		}
		if (!spec) { continue; } // Inactive this frame.
		ViewResult &result = result_store.write[result_count++];
		result = ViewResult();
		result.view_key = view.view_key;
		result.draw_generation = view.draw_generation;
		view.ready = false; // Re-established only by a READY outcome below.
		view.claims.frame = {};
		view.desired_count = 0; // Demand is per selection; a view that is not selected has none.
		for (int s = 0; s < view.slots.size(); ++s) { view.slots.write[s].last_cut = CutHistory::Result(); }
		if (view.origin_revision != p_snapshot.origin_revision) {
			// The frame moved: every history and the published draw set belong to the old offsets. Drop them
			// before anything is selected; the published set is replaced only by a complete selection below.
			for (int s = 0; s < view.slots.size(); ++s) {
				view.slots.write[s].history.invalidate();
				view.slots.write[s].last_stream_pose = 0;
			}
			view.drawn_count = 0;
			view.drawn_origin_revision = 0;
			view.origin_revision = p_snapshot.origin_revision;
			result.origin_changed = true;
		}
		result.origin_revision = p_snapshot.origin_revision;
		uint64_t own_cost = 0;
		const bool unaffordable = !add_u64(current.shared_payload_bytes, view.reserved_bytes, own_cost) ||
				own_cost > p_snapshot.budget.physical_bytes;
		any_unaffordable = any_unaffordable || unaffordable;
		if (unaffordable || !instance_caps_ok || !storage_ok || !caps_valid(spec->caps) || !caps_fit(spec->caps, view.reserved) ||
				(spec->page_generation && (p_snapshot.instances.size() != 1 || !spec->page_splats ||
						claim_capacity(*spec, needed_nodes) > uint32_t(view.claims.nodes.size()))) ||
				(spec->stream_records && (spec->caps.record_budget > spec->stream_records || !caps_fit(instance_sum, spec->caps))) ||
				!caps_fit(instance_sum, view.reserved) || needed_history > view.reserved_history_bytes ||
				std::min<uint64_t>(view.reserved.node_budget, needed_nodes) > view.reserved_draw_capacity) {
			// The snapshot needs more than was reserved (caps, a new instance or larger asset, history or draw
			// storage): explicit, never FAILED. The caller re-admits against the new snapshot.
			result.readiness = NOT_ADMITTED;
			result.reservation_exceeded = true;
			continue;
		}
		if (!prepare_slots(view, p_snapshot)) {
			result.readiness = FAILED;
			continue;
		}
		bool any_failed = false, any_not_admitted = false, any_loading = false;
		uint32_t staged = 0;
		for (int i = 0; i < p_snapshot.instances.size(); ++i) {
			const SnapshotInstance &inst = p_snapshot.instances[order[i]];
			const SnapshotAsset &asset = p_snapshot.assets[inst.asset_index];
			InstanceSlot &slot = view.slots.write[i];
			const uint64_t policy = refinement_policy_hash(*spec, inst.displacement_margin > 0.0 ? slot.displacement_local_margin : 0.0,
					inst.displacement_margin > 0.0 && inst.steady_push_active);
			// Record caps are not part of it (cap_policy_hash): a tracked share advances as each step is paid, and neither that
			// nor the switch between motion and rest is a policy change.
			const uint64_t cap_policy = cap_policy_hash(inst.caps);
			if (slot.policy != policy) {
				slot.history.invalidate(); // tau, tile area, margin or fade semantics changed: no old stamp or blend applies.
				slot.last_stream_pose = 0;
			} else if (slot.cap_policy != cap_policy) {
				slot.history.invalidate_refinement(); // Caps only: old stamps do not apply, the fade history does.
			}
			slot.policy = policy;
			slot.cap_policy = cap_policy;
			// Camera and frustum in the instance frame (rigid + uniform scale: error and distance scale together).
			Transform3D frame_transform;
			if (!inst.placement.to_frame_transform(p_snapshot.origin, frame_transform)) { any_failed = true; continue; }
			CutRequest request;
			request.frustum_enabled = spec->frustum_enabled;
			if (!view_in_instance_frame(frame_transform, spec->camera, spec->frustum, spec->frustum_enabled, request.camera,
						request.frustum)) {
				any_failed = true;
				continue;
			}
			request.focal_pixels = spec->focal_pixels;
			request.orthographic = spec->orthographic;
			if (spec->orthographic) {
				// PR-9: pixels per metre in the instance frame. A perspective error is scale-free (error and distance scale
				// together); an orthographic one scales with the instance's uniform scale s (an instance metre is s frame metres).
				const double scale = double(frame_transform.basis.get_column(0).length());
				request.focal_pixels = spec->focal_pixels * scale;
				if (!std::isfinite(request.focal_pixels) || request.focal_pixels <= 0.0) { any_failed = true; continue; }
			}
			request.tau_pixels = spec->tau_pixels;
			request.resolvable_pixels = spec->resolvable_pixels;
			request.tile_area = spec->tile_area;
			request.record_budget = inst.caps.record_budget;
			request.refinement_record_limit = spec->refinement_record_limit;
			request.splat_budget = inst.caps.splat_budget;
			request.node_budget = std::min<uint32_t>(inst.caps.node_budget, slot.node_count);
			request.page_splats = spec->page_splats;
			request.page_budget = spec->page_budget;
			request.crossfade = spec->crossfade;
			request.fade_frames = spec->fade_frames;
			request.tie_rank = slot.tie_rank.ptr();
			request.tie_rank_count = slot.tie_rank.size();
			if (asset.resident.size() != 0) {
				request.resident = asset.resident.ptr();
				request.resident_count = asset.resident.size();
			}
			// The camera in the precise frame: origin plus the (float) frame-space camera, added in double.
			gs_world_frame::PreciseCoord camera_precise = spec->camera_precise;
			if (!spec->camera_precise_valid) {
				// Float-only camera: precise only to the float rounding of `camera` (see ViewSpec).
				const double camera_delta[3] = { double(spec->camera.x), double(spec->camera.y), double(spec->camera.z) };
				if (!p_snapshot.origin.translated(camera_delta, camera_precise)) { any_failed = true; continue; }
			}
			const GaussianSplatHlodRuntimeData &selection_data = slot.displacement_data.is_valid() ? *slot.displacement_data.ptr() : *asset.data.ptr();
			const uint64_t pose = request.page_splats && request.resident ? stream_pose(request) : 0u;
			request.stationary_stream = pose && pose == slot.last_stream_pose;
			if (pose && spec->stream_records && spec->page_generation) {
				const bool moving = slot.last_stream_pose && !request.stationary_stream;
				// The tracked share counts whole records. If it already
				// covers every whole record, retain the exact fractional
				// remainder after object admission, also at the first stop.
				const bool fractional = request.refinement_record_limit &&
						std::floor(request.record_budget) == request.refinement_record_limit &&
						request.record_budget > request.refinement_record_limit;
				if (moving || fractional) {
					request.ordinary_record_limit = spec->stream_target ? spec->stream_target : UINT32_MAX;
					result.used_funded_limit = true;
				}
			}
			slot.last_stream_pose = pose;
			CutHistory::Result cut;
			if (spec->page_generation) {
				if (!select_world(p_snapshot, *spec, view, slot, selection_data, request, cut, result)) {
					any_failed = true;
					continue;
				}
			} else {
				cut = slot.history.select(selection_data, request);
			}
			slot.last_cut = cut;
			result.selected_splats += cut.selected_splats;
			result.visited_nodes += cut.visited_nodes;
			result.estimated_records += cut.estimated_records;
			result.budget_bound = result.budget_bound || cut.budget_bound;
			result.record_demand += cut.record_demand;
			result.funded_records += cut.funded_records;
			result.edit_forced = result.edit_forced || cut.edit_forced;
			result.fade_pairs += cut.fade_pairs;
			result.fade_refused += cut.fade_refused;
			result.fade_refused_by_records += cut.fade_refused_by_records;
			result.fade_groups += cut.fade_groups;
			result.fade_snapped += cut.fade_snapped;
			result.fade_extra_splats += cut.fade_extra_splats;
			// An incomplete bootstrap is one bundle: demand and resident keeps must fit together.
			// Publishing only some of its residency ownership would discard progress each frame.
			const bool bootstrap_truncated = cut.status == CutHistory::BOOTSTRAP_MISSING_RESIDENCY &&
					uint64_t(slot.history.demand_count()) + slot.history.partial_frontier_count() >
							uint32_t(view.desired.size()) - view.desired_count;
			result.desired_truncated |= bootstrap_truncated;
			if (bootstrap_truncated) {
				// The current reservation cannot own this whole bundle. Report a refusal instead of
				// waiting indefinitely with no demand that could make the frontier resident.
				any_not_admitted = true;
				if (result.worst_status == CutHistory::COMPLETE) { result.worst_status = CutHistory::BOOTSTRAP_INFEASIBLE; }
			}
			// #1654: what the cut booked comes before what it only asks for, so without room the lowest demand yields. A
			// bootstrap bundle is indivisible: if it fits only without the booked records, they are left out and reported.
			const uint64_t bundle = cut.status == CutHistory::BOOTSTRAP_MISSING_RESIDENCY ?
					uint64_t(slot.history.demand_count()) + slot.history.partial_frontier_count() : 0u;
			for (uint32_t k = 0; !bootstrap_truncated && k < slot.history.booked_count(); ++k) {
				if (uint64_t(view.desired_count) + slot.history.booked_count() - k + bundle > uint64_t(view.desired.size())) {
					result.desired_truncated = true;
					if (bundle != 0 || view.desired_count >= uint32_t(view.desired.size())) { break; }
				}
				DesiredRecord &want = view.desired.write[view.desired_count++];
				want.instance_key = inst.instance_key;
				want.node = slot.history.booked_node(k);
				want.keep = want.booked = true;
				want.transition = TransitionGroup();
				++result.booked_count;
			}
			for (uint32_t k = 0; !bootstrap_truncated && k < slot.history.demand_count(); ++k) {
				if (view.desired_count >= uint32_t(view.desired.size())) {
					result.desired_truncated = true;
					// Never leave half a group: drop the copied siblings of the first node that did not fit.
					const uint32_t ordinal = slot.history.demand_transition(k).ordinal;
					while (view.desired_count != 0 && !view.desired[view.desired_count - 1].keep &&
							view.desired[view.desired_count - 1].instance_key == inst.instance_key &&
							view.desired[view.desired_count - 1].transition.ordinal == ordinal) {
						--view.desired_count;
					}
					break;
				}
				DesiredRecord &want = view.desired.write[view.desired_count++];
				want.instance_key = inst.instance_key;
				want.node = slot.history.demand_node(k);
				want.keep = want.booked = false;
				want.transition = slot.history.demand_transition(k);
				want.transition.priority = demand_priority(selection_data, request, want.transition);
			}
			for (uint32_t k = 0; !bootstrap_truncated && k < slot.history.partial_frontier_count(); ++k) {
				if (view.desired_count >= uint32_t(view.desired.size())) { result.desired_truncated = true; break; }
				DesiredRecord &want = view.desired.write[view.desired_count++];
				want.instance_key = inst.instance_key;
				want.node = slot.history.partial_frontier_node(k);
				want.keep = true;
				want.booked = false;
				want.transition = { UINT32_MAX, 0, 0, 0, TRANSITION_BOOTSTRAP };
			}
			result.desired_count = view.desired_count - result.booked_count;
			switch (cut.status) {
				case CutHistory::COMPLETE:
				case CutHistory::EMPTY:
					for (uint32_t k = 0; k < cut.selected_count; ++k) {
						if (staged >= uint32_t(view.staging.size())) { any_failed = true; break; }
						DrawRecord &rec = view.staging.write[staged];
						rec.instance_key = inst.instance_key;
						rec.node = slot.history.selected_node(k);
						rec.fade = slot.history.selected_fade(k);
						rec.version = NodeVersion{ asset.data->node_content_revision(rec.node), asset.bake_rule_revision };
						if (!make_node_key(*asset.data.ptr(), rec.node, asset.asset_key, rec.key) ||
								!gs_world_frame::camera_relative_offset(inst.placement, asset.data->nodes[rec.node].precise_center,
										camera_precise, rec.camera_offset)) {
							any_failed = true;
							break;
						}
						++staged;
					}
					break;
				case CutHistory::UNAVAILABLE:
				case CutHistory::BOOTSTRAP_MISSING_RESIDENCY:
					any_loading = true;
					break;
				case CutHistory::BOOTSTRAP_EXHAUSTED:
				case CutHistory::BOOTSTRAP_INFEASIBLE:
					any_not_admitted = true;
					break;
				case CutHistory::INVALID:
				case CutHistory::BOOTSTRAP_ARITHMETIC:
				default:
					any_failed = true;
					break;
			}
			if (cut.status != CutHistory::COMPLETE && cut.status != CutHistory::EMPTY && result.worst_status == CutHistory::COMPLETE) {
				result.worst_status = cut.status;
			}
		}
		if (any_failed) {
			result.readiness = FAILED;
		} else if (any_not_admitted) {
			result.readiness = NOT_ADMITTED;
		} else if (any_loading) {
			// One instance still loading: the whole view is loading and publishes nothing, even if the
			// other instances are complete.
			result.readiness = LOADING;
		} else {
			// Complete for every instance: publish one coherent, deterministically ordered draw set.
			std::sort(view.staging.ptrw(), view.staging.ptrw() + staged, [](const DrawRecord &a, const DrawRecord &b) {
				return a.instance_key != b.instance_key ? a.instance_key < b.instance_key
						: (a.key == b.key ? a.node < b.node : a.key < b.key);
			});
			std::swap(view.drawn, view.staging);
			view.drawn_count = staged;
			view.drawn_origin_revision = p_snapshot.origin_revision;
			++view.draw_generation;
			view.ready = true;
			result.readiness = READY;
			result.drawn_count = staged;
			result.draw_generation = view.draw_generation;
		}
	}
	if (rank_cache_dirty) { prune_rank_cache(); }
	return any_unaffordable ? SNAPSHOT_OVER_BUDGET : SNAPSHOT_OK;
}

} // namespace gs_hlod_runtime
