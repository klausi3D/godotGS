#include "hlod_node_residency.h"

#include "../core/gs_vector_alloc.h"
#include <algorithm>

namespace gs_hlod_runtime {

bool make_node_infos(const GaussianSplatHlodRuntimeData &p_data, Vector<NodeResidency::NodeInfo> &r_infos) {
	const uint32_t count = p_data.nodes.size();
	if (count == 0 || !gs_resize_or_fail(r_infos, count, "HLOD residency node table")) {
		return false;
	}
	for (uint32_t i = 0; i < count; ++i) {
		const auto &topology = p_data.nodes[i].topology;
		NodeResidency::NodeInfo &info = r_infos.write[i];
		info.splat_count = topology.payload_count;
		info.parent = topology.parent == gs_hlod::kNoParent ? UINT32_MAX : topology.parent;
		info.height = topology.height;
		info.stale = p_data.is_stale(i);
	}
	return true;
}

bool NodeResidency::reset(const Vector<NodeInfo> &p_nodes, const Config &p_config, uint64_t p_world_generation, uint64_t p_device_generation) {
	nodes.clear();
	mask.clear();
	retiring.clear();
	candidates.clear();
	evicted_log.clear();
	eviction_events.clear();
	eviction_events_next = eviction_events_count = 0;
	cancelled_generations.clear();
	cancelled_next = 0;
	groups.clear();
	group_order.clear();
	need_scratch.clear();
	reconciliation = transition_signature = 0;
	arbitration_head = UINT32_MAX;
	owners.clear();
	current_owner = UINT32_MAX;
	allocator.clear();
	totals = Stats();
	pages_retiring = 0;
	edit_staged = false;
	staged_revision = committed_revision = 0;
	staged_leaves.clear();
	staged_splats.clear();
	staged_stale.clear();
	staged_required.clear();
	shadow_alloc_pending = false;
	requests_this_frame = evictions_this_frame = 0;
	current_frame = 0;
	request_serial = alloc_serial = 0;
	cfg = p_config;
	world_gen = p_world_generation;
	device_gen = p_device_generation;
	const uint32_t count = p_nodes.size();
	if (count == 0 || cfg.page_capacity == 0 || cfg.page_splats == 0) {
		return false;
	}
	uint32_t max_splats = gs_hlod::kMaxNodeSplats;
	for (const NodeInfo &info : p_nodes) { max_splats = MAX(max_splats, info.splat_count); }
	const uint32_t max_pages = uint32_t((uint64_t(max_splats) + cfg.page_splats - 1) / cfg.page_splats);
	if (!allocator.reset(cfg.page_capacity, max_pages)) { return false; }
	Vector<Node> next;
	Vector<uint8_t> next_mask;
	if (!gs_resize_or_fail(next, count, "HLOD residency nodes") || !gs_resize_or_fail(next_mask, count, "HLOD residency mask")) {
		return false;
	}
	next_mask.fill(0);
	for (uint32_t i = 0; i < count; ++i) {
		const NodeInfo &info = p_nodes[i];
		if (info.splat_count == 0 || (info.parent != UINT32_MAX && info.parent >= i)) {
			return false; // Parents precede children (validated tree shape).
		}
		Node &n = next.write[i];
		n = Node();
		n.parent = info.parent;
		n.height = info.height;
		n.stale = info.stale;
		n.pages = uint32_t((uint64_t(info.splat_count) + cfg.page_splats - 1u) / cfg.page_splats);
	}
	nodes = std::move(next);
	mask = std::move(next_mask);
	if (!gs_resize_or_fail(groups, uint64_t(count) + 2, "HLOD transition groups")) { nodes.clear(); mask.clear(); return false; }
	// Reserve all reconciliation scratch at initialization, never while rendering.
	group_order.reserve(count + 2);
	need_scratch.reserve(count);
	for (uint32_t i = count; i-- > 0;) {
		const uint32_t parent = nodes[i].parent;
		if (parent != UINT32_MAX) {
			nodes.write[i].next_sibling = nodes[parent].first_child;
			nodes.write[parent].first_child = i;
		}
	}
	committed_revision = cfg.committed_edit_revision;
	eviction_events.resize(EVICTION_EVENT_CAPACITY);
	totals.pressure_measured = true;
	totals.transitions_measured = true;
	totals.transition_state = NORMAL;
	return true;
}

uint64_t NodeResidency::make_alloc_key(uint32_t p_node) {
	return (++alloc_serial << 32) | uint64_t(p_node);
}

void NodeResidency::begin_frame(uint64_t p_frame) {
	if (current_frame != p_frame) { totals.abandoned_transitions_this_frame = 0; }
	current_frame = p_frame;
	requests_this_frame = 0;
	evictions_this_frame = 0;
	for (uint32_t i = 0; i < retiring.size();) {
		if (retiring[i].retire_frame <= current_frame) {
			allocator.release(retiring[i].page_list, retiring[i].pt_base);
			pages_retiring -= retiring[i].pages;
			retiring[i] = retiring[retiring.size() - 1];
			retiring.resize(retiring.size() - 1);
		} else {
			++i;
		}
	}
}

void NodeResidency::protect_drawn(const uint32_t *p_nodes, uint32_t p_count) {
	if (current_owner < owners.size()) {
		// ADR A7a: the owner's drawn cut (and its ancestors, the cut's fallback) stays held until this owner protects
		// its next cut, so an owner that updates earlier in a later frame cannot evict what this one still draws.
		OwnerSlot &o = owners[current_owner];
		if (o.hold_frame != current_frame) {
			release_holds(o);
			o.hold_frame = current_frame;
		}
		for (uint32_t i = 0; i < p_count; ++i) {
			for (uint32_t n = p_nodes[i]; n < uint32_t(nodes.size()) && !o.held[n]; n = nodes[n].parent) {
				o.held[n] = 1;
				o.hold_list.push_back(n);
				++nodes.write[n].draw_holds;
			}
		}
	}
	for (uint32_t i = 0; i < p_count; ++i) {
		// Keep report marks independent of protection: transition leases also hold nodes that are not
		// part of the current drawn cut.
		for (uint32_t observed = p_nodes[i]; observed < uint32_t(nodes.size()); observed = nodes[observed].parent) {
			if (nodes[observed].observed_cut_frame == current_frame) { break; }
			nodes.write[observed].observed_cut_frame = current_frame;
		}
		uint32_t n = p_nodes[i];
		bool first = true;
		while (n < uint32_t(nodes.size())) {
			if (!first) {
				if (nodes[n].refined_frame == current_frame) {
					break; // The rest of the chain was already walked as ancestors this frame.
				}
				// A refined node: its whole child group, visible or not, is what keeps it refined.
				nodes.write[n].refined_frame = current_frame;
				for (uint32_t c = nodes[n].first_child; c != UINT32_MAX; c = nodes[c].next_sibling) {
					nodes.write[c].last_needed_frame = current_frame;
				}
			}
			Node &node = nodes.write[n];
			node.protected_frame = current_frame;
			node.last_drawn_frame = current_frame;
			first = false;
			n = node.parent;
		}
	}
}

void NodeResidency::observe_demand(const uint32_t *p_demand, uint32_t p_count) {
	for (uint32_t i = 0; i < p_count; ++i) {
		const uint32_t index = p_demand[i];
		if (index >= uint32_t(nodes.size())) { continue; }
		const Node &n = nodes[index];
		if (!n.stale && n.state != RESIDENT && n.parent < uint32_t(nodes.size())) {
			nodes.write[n.parent].observed_transition_frame = current_frame;
		}
	}
}

void NodeResidency::record_eviction(uint32_t p_node) {
	const Node &n = nodes[p_node];
	// Only the legacy forcing control reaches this. A committed edit's stale node is replaced by design, never counted.
	if (n.draw_holds != 0 && !n.stale) { ++totals.evicted_owner_drawn_total; }
	EvictionEvent event;
	event.sequence = totals.evicted_total;
	event.frame = current_frame;
	event.node = p_node;
	if (n.observed_cut_frame == current_frame) {
		event.classification = EVICTION_IN_CUT;
		++totals.evicted_in_cut_total;
	} else if (n.parent < uint32_t(nodes.size()) && nodes[n.parent].observed_transition_frame == current_frame) {
		event.classification = EVICTION_IN_TRANSITION;
		++totals.evicted_in_transition_total;
	} else {
		event.classification = EVICTION_NEITHER;
		++totals.evicted_neither_total;
	}
	eviction_events[eviction_events_next] = event;
	eviction_events_next = (eviction_events_next + 1u) % EVICTION_EVENT_CAPACITY;
	if (eviction_events_count < EVICTION_EVENT_CAPACITY) {
		++eviction_events_count;
	} else {
		++totals.eviction_events_dropped_total;
	}
}

bool NodeResidency::eviction_event(uint32_t p_index, EvictionEvent &r_event) const {
	if (p_index >= eviction_events_count) { return false; }
	const uint32_t oldest = (eviction_events_next + EVICTION_EVENT_CAPACITY - eviction_events_count) % EVICTION_EVENT_CAPACITY;
	r_event = eviction_events[(oldest + p_index) % EVICTION_EVENT_CAPACITY];
	return true;
}

void NodeResidency::record_allocation_refusal(uint32_t p_pages, uint32_t p_exclude_parent) {
	++totals.allocation_refused_total;
	const uint64_t free = allocator.get_free_page_count();
	if (p_pages > cfg.page_capacity) {
		++totals.allocation_over_page_budget_total;
	} else if (free >= p_pages) {
		++totals.allocation_other_total;
	} else if (free + pages_retiring >= p_pages) {
		++totals.allocation_pending_retire_total;
	} else {
		// Observe the exact eligibility predicate used by evict_for(), without collecting/sorting candidates
		// or changing any node. "Protected capacity" includes the current group's parent/sibling exclusions.
		uint64_t reclaimable = free + pages_retiring;
		for (uint32_t i = 0; i < uint32_t(nodes.size()); ++i) {
			const Node &n = nodes[i];
			if (n.state == RESIDENT && !is_protected(i) && i != p_exclude_parent &&
					(p_exclude_parent == UINT32_MAX || n.parent != p_exclude_parent)) {
				reclaimable += n.pages;
			}
		}
		if (reclaimable < p_pages) {
			++totals.allocation_protected_capacity_total;
		} else if (evictions_this_frame >= cfg.evictions_per_frame) {
			++totals.allocation_eviction_limit_total;
		} else {
			++totals.allocation_other_total;
		}
	}
}

bool NodeResidency::is_protected(uint32_t p_node) const {
	if (p_node >= uint32_t(nodes.size())) {
		return false;
	}
	const Node &n = nodes[p_node];
	// In-flight work is protected by construction: only RESIDENT nodes are ever evictable.
	// A stale node (package F1) is neither pinned nor protected: it is no valid fallback. A replacement child of a staged
	// edit is held until the edit commits or is cancelled.
	if (n.stale) {
		return false;
	}
	// ADR A7a: another owner's lease or any owner's latest drawn cut holds the node as well (both zero with one owner).
	return n.protected_frame == current_frame || n.leases != 0 || (cfg.pin_root && p_node == 0) || n.state == LOADING || n.state == UPLOADING || n.edit_hold ||
			(shared_protection() && (n.other_leases != 0 || n.draw_holds != 0));
}

void NodeResidency::release_run_now(Node &r_node) {
	if (r_node.alloc_key != 0) {
		allocator.release(r_node.page_list, r_node.pt_base);
		r_node.page_list.clear();
		r_node.alloc_key = 0;
	}
}

void NodeResidency::release_unrequested_run(Node &r_node) {
	// A capped bootstrap owns this run, but no ticket or GPU command has used it.
	if (r_node.state == ABSENT && r_node.alloc_key != 0 && r_node.request_generation != 0) {
		r_node.request_generation = 0;
		release_run_now(r_node);
	}
}

void NodeResidency::retire_run(Node &r_node) {
	if (r_node.alloc_key == 0) {
		return;
	}
	if (cfg.retire_delay_frames == 0) {
		release_run_now(r_node);
		return;
	}
	Retiring r;
	r.alloc_key = r_node.alloc_key;
	r.page_list = r_node.page_list;
	r.pt_base = r_node.pt_base;
	r.pages = r_node.pages;
	r.retire_frame = current_frame + cfg.retire_delay_frames;
	retiring.push_back(r);
	pages_retiring += r.pages;
	r_node.alloc_key = 0;
	r_node.page_list.clear();
}

bool NodeResidency::evict(uint32_t p_node) {
	if (p_node >= uint32_t(nodes.size())) {
		return false;
	}
	Node &n = nodes.write[p_node];
	if (n.state != RESIDENT || is_protected(p_node)) {
		return false;
	}
	mask.write[p_node] = 0;
	n.state = ABSENT;
	n.request_generation = 0; // Any ticket still around for this node is dead.
	retire_run(n);
	evicted_log.push_back(p_node);
	++totals.evicted_total;
	record_eviction(p_node);
	++evictions_this_frame;
	return true;
}

uint32_t NodeResidency::evict_for(uint32_t p_pages, uint32_t p_exclude_parent) {
	uint32_t evicted = 0;
	if (allocator.get_free_page_count() >= p_pages) {
		return 0;
	}
	candidates.clear();
	for (uint32_t i = 0; i < uint32_t(nodes.size()); ++i) {
		const Node &n = nodes[i];
		if (n.state != RESIDENT || is_protected(i) || i == p_exclude_parent || (p_exclude_parent != UINT32_MAX && n.parent == p_exclude_parent)) {
			continue;
		}
		candidates.push_back(i);
	}
	// Evicting must pay for the request: when every reclaimable page together still cannot hold the group the
	// request is skipped and nothing is evicted (a futile eviction only forces its victims to be re-requested).
	uint64_t reclaimable = uint64_t(allocator.get_free_page_count()) + pages_retiring;
	for (uint32_t i = 0; i < candidates.size(); ++i) {
		reclaimable += nodes[candidates[i]].pages;
	}
	if (reclaimable < p_pages) {
		return 0;
	}
	// Least recently used first (drawn, or needed as a child of a refined node), then the finest level (leaves)
	// before interiors, then node index. A needed child outside the frustum is never drawn; ranked by its last
	// draw alone it was the first victim, and its parent collapsed the frame the child came back into view.
	std::sort(candidates.ptr(), candidates.ptr() + candidates.size(), [this](uint32_t a, uint32_t b) {
		const Node &na = nodes[a];
		const Node &nb = nodes[b];
		const uint64_t used_a = MAX(na.last_drawn_frame, na.last_needed_frame);
		const uint64_t used_b = MAX(nb.last_drawn_frame, nb.last_needed_frame);
		if (used_a != used_b) { return used_a < used_b; }
		if (na.height != nb.height) { return na.height < nb.height; }
		return a < b;
	});
	// Retiring runs count toward the target: they become free on their own.
	for (uint32_t i = 0; i < candidates.size() && allocator.get_free_page_count() + pages_retiring < p_pages &&
			evictions_this_frame < cfg.evictions_per_frame; ++i) {
		if (evict(candidates[i])) {
			++evicted;
		}
	}
	return evicted;
}

void NodeResidency::lease_group(uint32_t p_group, bool p_acquire) {
	Group &g = groups.write[p_group];
	auto lease = [&](uint32_t p_node, bool p_sibling) {
		if (p_node >= uint32_t(nodes.size()) || nodes[p_node].stale) { return; }
		Node &n = nodes.write[p_node];
		if (p_acquire) { ++n.leases; if (p_sibling) { ++n.sibling_leases; } }
		else { if (n.leases) { --n.leases; } if (p_sibling && n.sibling_leases) { --n.sibling_leases; } }
	};
	if (g.descriptor.kind == TRANSITION_BOOTSTRAP || g.descriptor.kind == TRANSITION_ROOT) {
		for (uint32_t n = g.head; n != UINT32_MAX; n = nodes[n].next_demand) {
			lease(n, g.descriptor.kind == TRANSITION_BOOTSTRAP && nodes[n].bootstrap_sibling && nodes[n].parent != UINT32_MAX);
		}
		return;
	}
	lease(g.descriptor.parent, false);
	if (g.descriptor.kind == TRANSITION_INFERRED) {
		for (uint32_t n = nodes[g.descriptor.parent].first_child; n != UINT32_MAX; n = nodes[n].next_sibling) { lease(n, true); }
	} else {
		for (uint32_t bit = 0; bit < 16; ++bit) {
			if (g.descriptor.visible_mask & (1u << bit)) { lease(g.descriptor.first_child + bit, true); }
		}
	}
}

bool NodeResidency::group_complete(uint32_t p_group) const {
	const Group &g = groups[p_group];
	for (uint32_t n = g.head; n != UINT32_MAX; n = nodes[n].next_demand) {
		if (nodes[n].state != RESIDENT) { return false; }
	}
	return g.head != UINT32_MAX;
}

void NodeResidency::abandon_group(uint32_t p_group, bool p_count) {
	Group &g = groups.write[p_group];
	const bool was_active = g.active;
	if (g.active) { lease_group(p_group, false); g.active = false; }
	bool killed = false;
	for (uint32_t n = g.head; n != UINT32_MAX; n = nodes[n].next_demand) {
		Node &node = nodes.write[n];
		// Another dependency or a genuine drawn/edit hold is non-revocable by this group.
		// ADR A7a: another owner's lease is such a dependency (zero with one owner).
		if ((node.state == LOADING || node.state == UPLOADING) && node.leases == 0 && node.other_leases == 0 &&
				node.protected_frame != current_frame && !(cfg.pin_root && n == 0) && !node.edit_hold) {
			node.abandoned_generation = node.request_generation;
			killed = cancel(n) || killed;
		}
		if (node.leases == 0 && node.other_leases == 0) { release_unrequested_run(node); }
	}
	if (p_count && (was_active || killed)) {
		++totals.abandoned_transitions_total;
		++totals.abandoned_transitions_this_frame;
	}
}

void NodeResidency::withdraw_transitions() {
	for (uint32_t i = 0; i < uint32_t(nodes.size()); ++i) {
		Node &n = nodes.write[i];
		n.leases = n.sibling_leases = 0;
		release_unrequested_run(n);
		if ((n.state == LOADING || n.state == UPLOADING) && !n.edit_hold && n.protected_frame != current_frame &&
				!(cfg.pin_root && i == 0)) {
			n.abandoned_generation = n.request_generation;
			cancel(i);
		}
	}
	groups.fill(Group());
	arbitration_head = UINT32_MAX;
	transition_signature = 0;
}

#ifdef TESTS_ENABLED
void NodeResidency::release_transition_leases() {
	if (nodes.is_empty()) { return; }
	totals.transition_state = UNSUPPORTED_OWNERS;
	// All state is confined to the residency owner thread. Once legacy admission has cleared the
	// policy, later views in the same frame need no table walk and retain each other's drawn stamps.
	if (group_order.is_empty() && arbitration_head == UINT32_MAX) { return; }
	for (uint32_t i = 0; i < uint32_t(nodes.size()); ++i) {
		nodes.write[i].leases = nodes.write[i].sibling_leases = 0;
		release_unrequested_run(nodes.write[i]);
	}
	groups.fill(Group());
	group_order.clear();
	arbitration_head = UINT32_MAX;
	transition_signature = 0;
}
#endif

// ---------------------------------------------------------------------------------------------------------------------
// ADR A7a: several owners of one tree.
// ---------------------------------------------------------------------------------------------------------------------

bool NodeResidency::make_owner_slot(OwnerSlot &r_slot, uint64_t p_key) {
	const uint32_t count = nodes.size();
	r_slot = OwnerSlot();
	r_slot.key = p_key;
	r_slot.last_frame = current_frame;
	if (!gs_resize_or_fail(r_slot.groups, uint64_t(count) + 2, "HLOD owner transition groups")) { return false; }
	r_slot.parked.resize(count);
	r_slot.held.resize(count);
	if (r_slot.parked.size() != count || r_slot.held.size() != count) { return false; }
	for (uint32_t i = 0; i < count; ++i) { r_slot.held[i] = 0; }
	// Reserved once per owner, never while rendering.
	r_slot.group_order.reserve(count + 2);
	r_slot.hold_list.reserve(count);
	return true;
}

void NodeResidency::release_holds(OwnerSlot &r_slot) {
	for (uint32_t node : r_slot.hold_list) {
		if (node < uint32_t(nodes.size()) && r_slot.held[node]) {
			r_slot.held[node] = 0;
			Node &n = nodes.write[node];
			if (n.draw_holds) { --n.draw_holds; }
		}
	}
	r_slot.hold_list.clear();
}

void NodeResidency::switch_owner(uint32_t p_slot) {
	if (p_slot == current_owner || p_slot >= owners.size()) { return; }
	const uint32_t count = nodes.size();
	OwnerSlot *from = current_owner < owners.size() ? &owners[current_owner] : nullptr;
	OwnerSlot &to = owners[p_slot];
	for (uint32_t i = 0; i < count; ++i) {
		Node &n = nodes.write[i];
		if (from) {
			OwnerNode &p = from->parked[i];
			p.leases = n.leases; p.sibling_leases = n.sibling_leases;
			p.offered_group = n.offered_group; p.next_demand = n.next_demand;
			p.demand_pass = n.demand_pass; p.offered_keep = n.offered_keep; p.bootstrap_sibling = n.bootstrap_sibling;
			n.other_leases += n.leases;
			n.other_sibling_leases += n.sibling_leases;
		}
		const OwnerNode &q = to.parked[i];
		n.leases = q.leases; n.sibling_leases = q.sibling_leases;
		n.offered_group = q.offered_group; n.next_demand = q.next_demand;
		n.demand_pass = q.demand_pass; n.offered_keep = q.offered_keep; n.bootstrap_sibling = q.bootstrap_sibling;
		n.other_leases -= MIN(n.other_leases, q.leases);
		n.other_sibling_leases -= MIN(n.other_sibling_leases, q.sibling_leases);
	}
	if (from) {
		from->groups = std::move(groups);
		from->group_order = std::move(group_order);
		from->arbitration_head = arbitration_head;
		from->transition_signature = transition_signature;
	}
	groups = std::move(to.groups);
	group_order = std::move(to.group_order);
	arbitration_head = to.arbitration_head;
	transition_signature = to.transition_signature;
	current_owner = p_slot;
}

void NodeResidency::release_current_transitions() {
	for (uint32_t i = 0; i < uint32_t(nodes.size()); ++i) {
		Node &n = nodes.write[i];
		n.leases = n.sibling_leases = 0;
		if (n.other_leases == 0) { release_unrequested_run(n); }
	}
	groups.fill(Group());
	group_order.clear();
	arbitration_head = UINT32_MAX;
	transition_signature = 0;
}

void NodeResidency::drop_owner(uint32_t p_slot) {
	if (p_slot >= owners.size() || p_slot == current_owner) { return; }
	OwnerSlot &o = owners[p_slot];
	for (uint32_t i = 0; i < uint32_t(nodes.size()); ++i) {
		Node &n = nodes.write[i];
		n.other_leases -= MIN(n.other_leases, o.parked[i].leases);
		n.other_sibling_leases -= MIN(n.other_sibling_leases, o.parked[i].sibling_leases);
	}
	release_holds(o);
	// Its loads keep their tickets: undemanded ones end by the grace period, as a view that moved on.
	const uint32_t last = owners.size() - 1;
	if (p_slot != last) {
		owners[p_slot] = std::move(owners[last]);
		if (current_owner == last) { current_owner = p_slot; }
	}
	owners.resize(last);
}

bool NodeResidency::adopt_single_owner(uint64_t p_owner) {
	if (nodes.is_empty() || !owners.is_empty()) { return false; }
	OwnerSlot slot;
	if (!make_owner_slot(slot, p_owner)) { ++totals.owner_refused_total; return false; }
	slot.groups.clear(); // The current state (main fields) is this owner's; the slot parks it only when another is current.
	owners.push_back(std::move(slot));
	current_owner = 0;
	return true;
}

void NodeResidency::drop_current_owner() {
	if (current_owner >= owners.size()) { return; }
	// Its leases are the node fields: release them (and its groups and unissued reservations) without cancelling.
	release_current_transitions();
	release_holds(owners[current_owner]);
	const uint32_t last = owners.size() - 1;
	if (current_owner != last) { owners[current_owner] = std::move(owners[last]); }
	owners.resize(last);
	current_owner = UINT32_MAX;
}

void NodeResidency::expire_owners(uint64_t p_keep) {
	for (uint32_t i = owners.size(); i-- > 0;) {
		if (owners[i].key == p_keep || owners[i].last_frame + MAX(1u, cfg.owner_expiry_frames) >= current_frame) { continue; }
		if (i == current_owner) { drop_current_owner(); }
		else { drop_owner(i); }
		++totals.owners_expired_total;
	}
}

bool NodeResidency::begin_owner(uint64_t p_owner) {
	if (nodes.is_empty()) { return false; }
	// Owners that stopped updating give their slots, leases and holds back first, so a table full of expired owners
	// never refuses a live one.
	expire_owners(p_owner);
	uint32_t slot = UINT32_MAX;
	for (uint32_t i = 0; i < owners.size(); ++i) {
		if (owners[i].key == p_owner) { slot = i; break; }
	}
	if (slot == UINT32_MAX) {
		if (owners.size() >= MAX_OWNERS) { ++totals.owner_refused_total; return false; }
		OwnerSlot made;
		if (!make_owner_slot(made, p_owner)) { ++totals.owner_refused_total; return false; }
		if (owners.is_empty()) {
			// Shared service starts and nobody adopted the single-owner state: release it, cancel nothing.
			release_current_transitions();
		}
		owners.push_back(std::move(made));
		slot = owners.size() - 1;
	}
	switch_owner(slot);
	owners[current_owner].last_frame = current_frame;
	return true;
}

bool NodeResidency::end_owners(uint64_t p_owner) {
	if (owners.is_empty()) { return false; }
	uint32_t keep = UINT32_MAX;
	for (uint32_t i = 0; i < owners.size(); ++i) {
		if (owners[i].key == p_owner) { keep = i; break; }
	}
	if (keep != UINT32_MAX) { switch_owner(keep); }
	for (OwnerSlot &o : owners) { release_holds(o); }
	for (uint32_t i = 0; i < uint32_t(nodes.size()); ++i) {
		Node &n = nodes.write[i];
		n.other_leases = n.other_sibling_leases = 0;
		n.draw_holds = 0;
	}
	if (keep == UINT32_MAX) { release_current_transitions(); }
	owners.clear();
	current_owner = UINT32_MAX;
	return keep != UINT32_MAX;
}

bool NodeResidency::owner_stats(uint64_t p_owner, OwnerStats &r_stats) const {
	for (const OwnerSlot &o : owners) {
		if (o.key != p_owner) { continue; }
		r_stats.key = o.key;
		r_stats.requested_total = o.requested_total;
		r_stats.starved_passes_total = o.starved_total;
		r_stats.starve_streak = o.starve_streak;
		r_stats.quota = o.quota;
		r_stats.held_nodes = o.hold_list.size();
		return true;
	}
	return false;
}

// The current owner's share of the shared per-frame cap (ADR A7a). With K live owners each owner is reserved C/K
// requests; the owner with the longest starvation streak (ties: the lower slot) is reserved what its blocked group
// needs, and the others share the rest. An owner may take everything that is not reserved for an owner that was not
// served yet this frame, so whatever order the owners update in, each one finds at least its own reservation. Returns
// the bound for requests_this_frame; r_window is the owner's own reservation (the incremental-bootstrap threshold).
uint32_t NodeResidency::owner_request_limit(uint32_t &r_window) {
	const uint32_t cap = cfg.max_requests_per_frame;
	r_window = cap;
	if (current_owner >= owners.size() || owners.size() < 2) {
		if (current_owner < owners.size()) { owners[current_owner].quota = cap; }
		return cap;
	}
	const uint32_t k = owners.size();
	uint32_t boosted = UINT32_MAX;
	for (uint32_t i = 0; i < k; ++i) {
		if (owners[i].starve_streak != 0 && (boosted == UINT32_MAX || owners[i].starve_streak > owners[boosted].starve_streak)) { boosted = i; }
	}
	const uint32_t fair = cap / k;
	uint32_t boost = 0;
	if (boosted != UINT32_MAX) { boost = MIN(cap, MAX(fair, owners[boosted].blocked_need)); }
	const uint32_t rest = boosted == UINT32_MAX ? fair : (cap - boost) / (k - 1);
	uint32_t reserved = 0;
	for (uint32_t i = 0; i < k; ++i) {
		owners[i].quota = i == boosted ? boost : rest;
		if (i != current_owner && owners[i].served_frame != current_frame) { reserved += owners[i].quota; }
	}
	r_window = owners[current_owner].quota;
	const uint32_t used = MIN(requests_this_frame, cap);
	const uint32_t free = cap - used;
	return used + (free > reserved ? free - reserved : 0);
}

bool NodeResidency::executable(uint32_t p_node) const {
	if (p_node >= uint32_t(nodes.size())) { return false; }
	const Node &n = nodes[p_node];
	return n.demand_pass == reconciliation && !n.offered_keep && n.offered_group < uint32_t(groups.size()) &&
			groups[n.offered_group].offered_pass == reconciliation && groups[n.offered_group].active &&
			!groups[n.offered_group].suppressed && !groups[n.offered_group].coarse_blocked;
}

uint64_t NodeResidency::transition_workspace_bytes() const {
	// The node table now owns lease references/tombstones, so charge its complete rounded storage too.
	uint64_t bytes = 0, node_bytes = 0;
	if (!allocation_bytes(groups.size(), sizeof(Group), bytes) || !allocation_bytes(nodes.size(), sizeof(Node), node_bytes)) { return UINT64_MAX; }
	uint64_t total = bytes + node_bytes + (uint64_t(group_order.get_capacity()) + need_scratch.get_capacity()) * sizeof(uint32_t);
	// ADR A7a: every owner slot (parked groups and per-node state, drawn holds) is charged as well.
	for (const OwnerSlot &o : owners) {
		uint64_t slot_groups = 0, slot_nodes = 0;
		if (!allocation_bytes(o.groups.size(), sizeof(Group), slot_groups) || !allocation_bytes(o.parked.get_capacity(), sizeof(OwnerNode), slot_nodes)) {
			return UINT64_MAX;
		}
		total += slot_groups + slot_nodes + o.held.get_capacity() + (uint64_t(o.group_order.get_capacity()) + o.hold_list.get_capacity()) * sizeof(uint32_t);
	}
	return total;
}

uint64_t NodeResidency::owner_slot_bytes() const {
	// make_owner_slot(): groups (count + 2), parked and held (count), group_order (count + 2) and hold_list (count). A
	// LocalVector reserves at least 2 elements. Every term is rounded up as allocation_bytes() rounds, so the sum bounds
	// what transition_workspace_bytes() charges for the slot (it charges each of these capacities at most once).
	const uint64_t count = nodes.size();
	const uint64_t at_least_two = MAX(count, uint64_t(2));
	uint64_t groups_bytes = 0, parked_bytes = 0, held_bytes = 0, order_bytes = 0, hold_bytes = 0;
	if (!allocation_bytes(count + 2, sizeof(Group), groups_bytes) || !allocation_bytes(at_least_two, sizeof(OwnerNode), parked_bytes) ||
			!allocation_bytes(at_least_two, 1, held_bytes) || !allocation_bytes(count + 2, sizeof(uint32_t), order_bytes) ||
			!allocation_bytes(at_least_two, sizeof(uint32_t), hold_bytes)) {
		return UINT64_MAX;
	}
	const uint64_t parts[] = { groups_bytes, parked_bytes, held_bytes, order_bytes, hold_bytes };
	uint64_t total = 0;
	for (uint64_t part : parts) {
		if (part > UINT64_MAX - total) { return UINT64_MAX; }
		total += part;
	}
	return total;
}

uint64_t NodeResidency::transition_workspace_bytes_for_owners(uint32_t p_owners) const {
	const uint64_t current = transition_workspace_bytes();
	const uint32_t target = MIN(p_owners, MAX_OWNERS);
	if (current == UINT64_MAX || nodes.is_empty() || target <= owners.size()) { return current; }
	const uint64_t slot = owner_slot_bytes();
	const uint64_t missing = target - owners.size();
	if (slot == UINT64_MAX || slot > (UINT64_MAX - current) / missing) { return UINT64_MAX; }
	return current + missing * slot;
}

NodeResidency::RequestResult NodeResidency::request(const uint32_t *p_demand, uint32_t p_count, LocalVector<Ticket> &r_tickets,
		const TransitionGroup *p_transitions, const uint32_t *p_kept, uint32_t p_kept_count) {
	RequestResult out;
	if (nodes.is_empty()) { return out; }
#ifdef TESTS_ENABLED
	if (legacy_shared_owners && !owners.is_empty()) {
		// FORCING control: the pre-A7a streamer path for several owners (keeps stamped, legacy admission).
		protect_drawn(p_kept, p_kept_count);
		return request_legacy(p_demand, p_count, r_tickets);
	}
#endif
	// ADR A7a: one owner keeps the whole cap; several share it (owner_request_limit()).
	uint32_t bootstrap_window = cfg.max_requests_per_frame;
	const uint32_t request_limit = owner_request_limit(bootstrap_window);
	uint32_t capped_need = 0;
	observe_demand(p_demand, p_count);
	++reconciliation;
	group_order.clear();
	const uint32_t count = nodes.size(), root_group = count, bootstrap_group = count + 1;
	// Clear soft references only. Drawn stamps, pinned root and edit holds are never touched.
	for (uint32_t i = 0; i < count; ++i) { nodes.write[i].leases = nodes.write[i].sibling_leases = 0; }
	auto offer = [&](uint32_t p_node, TransitionGroup p_descriptor, bool p_keep, bool p_sibling) {
		if (p_node >= count) { return; }
		if (nodes[p_node].demand_pass == reconciliation) {
			if (p_descriptor.kind == TRANSITION_BOOTSTRAP && p_sibling) { nodes.write[p_node].bootstrap_sibling = true; }
			return;
		}
		if (p_descriptor.kind > TRANSITION_BOOTSTRAP) { ++out.blocked_groups; return; }
		if (p_descriptor.kind == TRANSITION_REFINEMENT || (p_descriptor.kind == TRANSITION_BOOTSTRAP && p_descriptor.visible_mask)) {
			if (p_descriptor.parent >= count) { ++out.blocked_groups; return; }
			for (uint32_t bit = 0; bit < 16; ++bit) {
				if (!(p_descriptor.visible_mask & (1u << bit))) { continue; }
				const uint64_t child = uint64_t(p_descriptor.first_child) + bit;
				if (child >= count || nodes[child].parent != p_descriptor.parent) { ++out.blocked_groups; return; }
			}
			if (!p_keep && (p_node < p_descriptor.first_child || p_node - p_descriptor.first_child >= 16 ||
					!(p_descriptor.visible_mask & (1u << (p_node - p_descriptor.first_child))))) { ++out.blocked_groups; return; }
		}
		if (p_descriptor.kind == TRANSITION_INFERRED) {
			p_descriptor.parent = nodes[p_node].parent;
			if (p_descriptor.parent == UINT32_MAX) { p_descriptor.kind = TRANSITION_ROOT; }
		}
		if (p_descriptor.kind == TRANSITION_BOOTSTRAP) {
			// The whole frontier is one stable plan, independent of which child finishes first.
			p_descriptor.parent = UINT32_MAX; p_descriptor.first_child = 0; p_descriptor.visible_mask = 0;
		}
		const uint32_t key = p_descriptor.kind == TRANSITION_BOOTSTRAP ? bootstrap_group :
				(p_descriptor.kind == TRANSITION_ROOT ? root_group : p_descriptor.parent);
		if (key >= uint32_t(groups.size()) || (key < count && nodes[p_node].parent != key)) {
			++out.blocked_groups; return;
		}
		Group &g = groups.write[key];
		if (g.offered_pass != reconciliation) {
			// A visibility/plan-kind change is a new offered transition. Emission ordinal itself is not identity.
			if (g.descriptor.kind != p_descriptor.kind || g.descriptor.parent != p_descriptor.parent ||
					g.descriptor.first_child != p_descriptor.first_child || g.descriptor.visible_mask != p_descriptor.visible_mask) {
				g.active = g.suppressed = g.coarse_blocked = false;
				g.retire_wait_since = UINT64_MAX;
			}
			g.descriptor = p_descriptor;
			g.offered_pass = reconciliation;
			g.head = g.tail = UINT32_MAX;
			group_order.push_back(key);
		}
		Node &n = nodes.write[p_node];
		n.demand_pass = reconciliation;
		n.offered_group = key;
		n.offered_keep = p_keep;
		n.bootstrap_sibling = p_sibling;
		n.next_demand = UINT32_MAX;
		if (g.tail == UINT32_MAX) { g.head = p_node; } else { nodes.write[g.tail].next_demand = p_node; }
		g.tail = p_node;
	};
	for (uint32_t i = 0; i < p_count; ++i) {
		const TransitionGroup descriptor = p_transitions ? p_transitions[i] : TransitionGroup();
		offer(p_demand[i], descriptor, false, descriptor.kind == TRANSITION_BOOTSTRAP);
		// Bootstrap's partial frontier can still contain the parent while one child is missing. The
		// descriptor preserves resident visible children omitted from BOTH missing demand and that frontier.
		if (descriptor.kind == TRANSITION_BOOTSTRAP) {
			if (descriptor.parent < count && nodes[descriptor.parent].state == RESIDENT && !nodes[descriptor.parent].stale) {
				TransitionGroup plan;
				plan.kind = TRANSITION_BOOTSTRAP;
				offer(descriptor.parent, plan, true, false);
			}
			for (uint32_t bit = 0; bit < 16; ++bit) {
				const uint64_t child = uint64_t(descriptor.first_child) + bit;
				if ((descriptor.visible_mask & (1u << bit)) && child < count &&
						nodes[child].parent == descriptor.parent && nodes[child].state == RESIDENT && !nodes[child].stale) {
					offer(uint32_t(child), descriptor, true, true);
				}
			}
		}
	}
	for (uint32_t i = 0; i < p_kept_count; ++i) {
		TransitionGroup bootstrap;
		bootstrap.kind = TRANSITION_BOOTSTRAP;
		offer(p_kept[i], bootstrap, true, true);
	}
	for (uint32_t i = 0; i < uint32_t(groups.size()); ++i) {
		Group &g = groups.write[i];
		if (g.offered_pass != reconciliation) { g = Group(); }
	}
	// Only the still-admitted bootstrap may retain unissued reservations across reconciliations.
	for (uint32_t i = 0; i < count; ++i) {
		Node &n = nodes.write[i];
		if (n.state != ABSENT || n.alloc_key == 0 || n.request_generation == 0) { continue; }
		// Another owner's lease means another owner's bootstrap still owns the reservation (ADR A7a).
		const bool owned = n.other_leases != 0 || (n.demand_pass == reconciliation && n.offered_group < uint32_t(groups.size()) &&
				groups[n.offered_group].descriptor.kind == TRANSITION_BOOTSTRAP && groups[n.offered_group].active &&
				!groups[n.offered_group].suppressed && !groups[n.offered_group].coarse_blocked);
		if (!owned) { release_unrequested_run(n); }
	}
	bool priority_changed = false;
	for (uint32_t key : group_order) {
		if (key == arbitration_head) { break; }
		priority_changed = priority_changed || groups[key].suppressed;
	}
	if (priority_changed || arbitration_head >= uint32_t(groups.size()) || groups[arbitration_head].offered_pass != reconciliation ||
			group_complete(arbitration_head)) {
		arbitration_head = UINT32_MAX;
		for (uint32_t key : group_order) { groups.write[key].suppressed = false; }
	}
	// Renew every previously admitted group before allocation, including the lower-priority ones.
	// Evicting their siblings now requires an explicit suffix abandonment below.
	for (uint32_t key : group_order) {
		if (groups[key].active && !groups[key].suppressed && !groups[key].coarse_blocked) { lease_group(key, true); }
	}
	auto signature = [&]() {
		uint64_t value = 1469598103934665603ULL;
		auto mix = [&](uint64_t part) { value = (value ^ part) * 1099511628211ULL; };
		for (uint32_t i = 0; i < count; ++i) {
			const Node &n = nodes[i];
			mix(n.state); mix(n.alloc_key); mix(n.pt_base); mix(n.page_list.size());
			for (uint32_t page : n.page_list) { mix(page); }
			mix(n.shadow_key); mix(n.shadow_pt_base); mix(n.shadow_state); mix(n.shadow_page_list.size());
			for (uint32_t page : n.shadow_page_list) { mix(page); }
			// Another owner's lease or drawn hold blocks a placement as much as a drawn stamp; when it is released, a
			// placement blocked by it must be retried (ADR A7a). Both are zero with one owner.
			mix(n.protected_frame == current_frame || n.edit_hold || (cfg.pin_root && i == 0) ||
					(shared_protection() && (n.other_leases != 0 || n.draw_holds != 0)));
		}
		mix(pages_retiring);
		for (const Retiring &run : retiring) {
			mix(run.alloc_key); mix(run.pt_base); mix(run.pages);
			for (uint32_t page : run.page_list) { mix(page); }
		}
		for (uint32_t key : group_order) {
			const auto &d = groups[key].descriptor;
			mix(key); mix(d.kind); mix(d.first_child); mix(d.visible_mask);
			if (d.kind == TRANSITION_BOOTSTRAP) {
				for (uint32_t n = 0; n < count; ++n) {
					if (nodes[n].demand_pass == reconciliation && nodes[n].offered_group == key) { mix(n); }
				}
			}
		}
		return value;
	};
	const uint64_t before = signature();
	totals.transition_state = NORMAL;
	bool arbitrated = false;
	// #1654: a higher-priority group waits for retiring runs; lower groups keep their loads but place nothing new.
	bool hold_lower_placements = false;
	for (uint32_t order = 0; order < group_order.size(); ++order) {
		const uint32_t key = group_order[order];
		Group &g = groups.write[key];
		// #1654: only a retirement wait that continues from the previous reconciliation keeps its start (below), and the
		// request cap interrupts it without ending it (with several owners the shares alternate between capped and
		// waiting passes). Every other path this loop visits (placed, nothing needed, blocked, coarse blocked, a real
		// shortfall, held, suppressed) ends it. Groups after the cap's break are not visited and keep their start.
		const uint64_t retire_wait_since = g.retire_wait_since;
		g.retire_wait_since = UINT64_MAX;
		if (g.suppressed) { continue; }
		if (g.coarse_blocked && g.blocked_signature == before) {
			totals.transition_state = COARSE_PLACEMENT_BLOCKED;
			continue;
		}
		g.coarse_blocked = false;
		for (uint32_t n = g.head; n != UINT32_MAX; n = nodes[n].next_demand) { nodes.write[n].last_demand_frame = current_frame; }
		need_scratch.clear();
		uint32_t total_pages = 0;
		bool reserved_bootstrap = false;
		bool blocked = false;
		bool terminal_dependency = false;
		for (uint32_t n = g.head; n != UINT32_MAX; n = nodes[n].next_demand) {
			const Node &node = nodes[n];
			if (node.stale || (node.offered_keep && node.state != RESIDENT)) { blocked = terminal_dependency = true; }
			else if (node.state == LOADING || node.state == UPLOADING || node.state == RESIDENT) { ++out.satisfied; }
			else if (node.state == FAILED && (node.failures >= cfg.max_failures || current_frame < node.retry_after_frame)) {
				blocked = true;
				terminal_dependency = terminal_dependency || node.failures >= cfg.max_failures;
			} else if (node.alloc_key != 0 && !(g.descriptor.kind == TRANSITION_BOOTSTRAP &&
					node.state == ABSENT && node.request_generation != 0)) { blocked = true; }
			else {
				need_scratch.push_back(n);
				if (node.alloc_key == 0) { total_pages += node.pages; }
				else { reserved_bootstrap = true; }
			}
		}
		if (blocked) {
			++out.blocked_groups;
			// A blocked dependency cannot retain soft protection or suppress the suffix. A retryable
			// cooldown must still let already-admitted siblings finish/fail and release their own permits:
			// cancelling them here can erase serialized jobs before they even perform their first read.
			if (terminal_dependency) { abandon_group(key, false); }
			else if (g.active) { lease_group(key, false); g.active = false; }
			for (uint32_t n = g.head; n != UINT32_MAX; n = nodes[n].next_demand) {
				if (nodes[n].leases == 0 && nodes[n].other_leases == 0) { release_unrequested_run(nodes.write[n]); }
			}
			if (arbitration_head == key) {
				arbitration_head = UINT32_MAX;
				for (uint32_t lower : group_order) { groups.write[lower].suppressed = false; }
			}
			continue;
		}
		if (need_scratch.is_empty()) {
			if (!g.active) { g.active = true; lease_group(key, true); }
			for (uint32_t n = g.head; n != UINT32_MAX; n = nodes[n].next_demand) { nodes.write[n].last_demand_frame = current_frame; }
			g.retire_wait_since = UINT64_MAX;
			continue;
		}
		const bool incremental_bootstrap = g.descriptor.kind == TRANSITION_BOOTSTRAP &&
				(reserved_bootstrap || need_scratch.size() > bootstrap_window);
		if (requests_this_frame >= request_limit ||
				(!incremental_bootstrap && requests_this_frame + need_scratch.size() > request_limit)) {
			g.retire_wait_since = retire_wait_since; // Interrupted by the cap, not ended (see above).
			out.capped = true; capped_need = need_scratch.size(); break;
		}
		// Preserve the existing largest-node-first admission order.
		for (uint32_t a = 1; a < need_scratch.size(); ++a) {
			const uint32_t node = need_scratch[a];
			uint32_t b = a;
			while (b && nodes[need_scratch[b - 1]].pages < nodes[node].pages) { need_scratch[b] = need_scratch[b - 1]; --b; }
			need_scratch[b] = node;
		}
		// #1654: a higher-priority group waits for the retiring runs; the pages they free are its. In-flight and
		// complete lower groups keep their leases (above); new placements wait for the next reconciliation.
		if (hold_lower_placements) { ++out.held_groups; ++totals.held_groups_total; continue; }
		// Bootstrap keeps are dependencies of this indivisible plan, not drawn nodes. Protect them only
		// while attempting/reserving the plan; a failed irreducible placement releases them below.
		if (g.descriptor.kind == TRANSITION_BOOTSTRAP && !g.active) { g.active = true; lease_group(key, true); }
		auto allocate_all = [&]() {
			for (uint32_t k = 0; k < need_scratch.size(); ++k) {
				Node &n = nodes.write[need_scratch[k]];
				if (n.alloc_key != 0) { continue; } // Reuse the plan's unissued reservations.
				const uint64_t alloc_key = make_alloc_key(need_scratch[k]);
				if (!allocator.allocate(need_scratch[k], n.pages, n.page_list, n.pt_base)) {
					for (uint32_t r = 0; r < k; ++r) {
						Node &allocated = nodes.write[need_scratch[r]];
						if (allocated.request_generation == 0) { release_run_now(allocated); }
					}
					return false;
				}
				n.alloc_key = alloc_key;
			}
			return true;
		};
		const uint32_t parent = g.descriptor.kind == TRANSITION_BOOTSTRAP ? UINT32_MAX : g.descriptor.parent;
		auto place = [&]() {
			bool placed = allocate_all();
			if (!placed) { out.evicted += evict_for(total_pages, parent); placed = allocate_all(); }
			return placed;
		};
		bool placed = place();
		// #1654: when the free and retiring pages already cover the group, it only waits for retirement (evict_for counts
		// retiring runs as cover; they free themselves within retire_delay_frames). That is no priority conflict:
		// withdrawing the lower groups would cancel their loads for nothing. They are held instead (below). Only a real
		// shortfall, which lower-priority leases may cause, withdraws them. The wait is bounded: every run retiring when it
		// began is free after retire_delay_frames, so a wait still unplaced beyond that is no longer "only retirement"
		// (with several owners another one may take the freed pages, and fresh evictions keep pages retiring) and
		// falls back to the arbitration.
		bool retirement_covers = !placed && pages_retiring != 0 &&
				uint64_t(allocator.get_free_page_count()) + pages_retiring >= total_pages;
		if (retirement_covers) {
			g.retire_wait_since = retire_wait_since == UINT64_MAX ? current_frame : retire_wait_since;
			retirement_covers = current_frame - g.retire_wait_since < cfg.retire_delay_frames;
		}
		if (!placed && !arbitrated && !retirement_covers) {
			arbitrated = true;
			arbitration_head = key;
			// One deterministic suffix withdrawal and one placement retry per reconciliation.
			for (uint32_t lower = order + 1; lower < group_order.size(); ++lower) {
				const uint32_t low_key = group_order[lower];
				abandon_group(low_key, true);
				groups.write[low_key].suppressed = true;
			}
			placed = place();
		}
		if (!placed) {
			++out.skipped_groups; ++totals.skipped_groups_total;
			record_allocation_refusal(total_pages, parent);
			// Any retirement can remove a blocking run, even if free+retiring is not yet the whole group.
			// Eviction-limit and request-limit waits are not irreducible coarse blockage.
			if (pages_retiring != 0 || evictions_this_frame >= cfg.evictions_per_frame) {
				++out.pending_retire_groups;
				totals.transition_state = RETIREMENT_WAIT;
				if (!g.active) { g.active = true; lease_group(key, true); }
				hold_lower_placements = hold_lower_placements || retirement_covers;
			} else {
				abandon_group(key, false);
				g.coarse_blocked = true;
				totals.transition_state = COARSE_PLACEMENT_BLOCKED;
			}
			continue;
		}
		if (!g.active) { g.active = true; lease_group(key, true); }
		g.retire_wait_since = UINT64_MAX;
		for (uint32_t n = g.head; n != UINT32_MAX; n = nodes[n].next_demand) { nodes.write[n].last_demand_frame = current_frame; }
		for (uint32_t node : need_scratch) {
			Node &n = nodes.write[node];
			// Reserve every generation with the whole plan; only emitted tickets become LOADING.
			if (n.request_generation == 0) { n.request_generation = ++request_serial; }
			if (requests_this_frame >= request_limit) { n.state = ABSENT; out.capped = true; continue; }
			for (uint32_t e = 0; e < evicted_log.size(); ++e) {
				if (evicted_log[e] == node) { evicted_log[e] = evicted_log[evicted_log.size() - 1]; evicted_log.resize(evicted_log.size() - 1); break; }
			}
			n.state = LOADING;
			Ticket ticket;
			ticket.node = node; ticket.pages = n.page_list; ticket.pt_base = n.pt_base;
			ticket.request_generation = n.request_generation; ticket.world_generation = world_gen; ticket.device_generation = device_gen;
			r_tickets.push_back(ticket);
			++out.requested; ++requests_this_frame; ++totals.requested_total;
		}
		if (out.capped) { break; } // Keep lower-priority groups behind the unfinished bootstrap.
	}
	// Undemanded legacy work retains the established grace period. Explicitly abandoned work was cancelled above.
	// Work another owner leases is still demanded (ADR A7a).
	for (uint32_t i = 0; i < count; ++i) {
		const Node &n = nodes[i];
		if (n.state == LOADING && n.leases == 0 && n.other_leases == 0 && current_frame > n.last_demand_frame + cfg.cancel_grace_frames) { cancel(i); }
	}
	if (current_owner < owners.size()) {
		// ADR A7a: an owner that had admissible demand and got nothing from the shared cap is starved: counted, and
		// served first by the next frame's shares.
		OwnerSlot &o = owners[current_owner];
		o.served_frame = current_frame;
		o.requested_total += out.requested;
		if (out.capped && out.requested == 0 && owners.size() > 1) {
			++o.starve_streak; ++o.starved_total; ++totals.owner_starved_passes_total;
			o.blocked_need = MAX(capped_need, 1u);
		} else {
			o.starve_streak = 0; o.blocked_need = 0;
		}
	}
	transition_signature = signature();
	for (uint32_t key : group_order) {
		if (groups[key].coarse_blocked) { groups.write[key].blocked_signature = transition_signature; }
	}
	return out;
}

#ifdef TESTS_ENABLED
// Shared-owner fallback preserves the pre-transition-policy request algorithm. Deduplication uses
// the same monotonic stamp as request(), and its existing charged scratch, so mode switches cannot
// mistake a previous policy pass for this demand or allocate another persistent workspace.
NodeResidency::RequestResult NodeResidency::request_legacy(const uint32_t *p_demand, uint32_t p_count, LocalVector<Ticket> &r_tickets) {
	RequestResult out;
	if (nodes.is_empty()) { return out; }
	release_transition_leases();
	observe_demand(p_demand, p_count);
	// The selector can list a node twice (a bootstrap expansion and the refinement walk both reach it). One
	// node is one demand and gets at most one run: keep the first occurrence, in priority order.
	need_scratch.clear();
	++reconciliation;
	for (uint32_t i = 0; i < p_count; ++i) {
		if (p_demand[i] < uint32_t(nodes.size()) && nodes[p_demand[i]].demand_pass != reconciliation) {
			nodes.write[p_demand[i]].demand_pass = reconciliation;
			nodes.write[p_demand[i]].last_demand_frame = current_frame;
			need_scratch.push_back(p_demand[i]);
		}
	}
	p_demand = need_scratch.ptr();
	p_count = need_scratch.size();
	// Requests nobody asked for lately are cancelled, so a camera that moved on does not keep loading.
	for (uint32_t i = 0; i < uint32_t(nodes.size()); ++i) {
		const Node &n = nodes[i];
		if (n.state == LOADING && current_frame > n.last_demand_frame + cfg.cancel_grace_frames) {
			cancel(i);
		}
	}
	uint32_t at = 0;
	while (at < p_count) {
		if (p_demand[at] >= uint32_t(nodes.size())) {
			++at;
			continue;
		}
		// One group = consecutive demand with the same parent (the root is its own group).
		const uint32_t parent = nodes[p_demand[at]].parent;
		uint32_t end = at + 1;
		while (parent != UINT32_MAX && end < p_count && p_demand[end] < uint32_t(nodes.size()) && nodes[p_demand[end]].parent == parent) {
			++end;
		}
		uint32_t need[16];
		uint32_t need_count = 0, total_pages = 0;
		bool blocked = false;
		for (uint32_t k = at; k < end; ++k) {
			const Node &n = nodes[p_demand[k]];
			if (n.stale) {
				blocked = true; // Package F1: a stale node is never loaded; the selector replaces it by its children.
			} else if (n.state == LOADING || n.state == UPLOADING || n.state == RESIDENT) {
				++out.satisfied;
			} else if (n.state == FAILED && (n.failures >= cfg.max_failures || current_frame < n.retry_after_frame)) {
				blocked = true; // A child cannot arrive now, so the parent's whole transition cannot complete.
			} else if (n.alloc_key != 0) {
				blocked = true; // Never give a node a second run: its first one would leak.
			} else if (need_count < 16) {
				need[need_count++] = p_demand[k];
				total_pages += n.pages;
			} else {
				blocked = true;
			}
		}
		const uint32_t group_begin = at;
		at = end;
		// A group that is complete or already on its way is wanted by a higher-priority refinement than anything
		// still to be placed this pass: its members (resident ones included) are protected from eviction by
		// lower-priority groups. Without this, two groups competing for one atlas evict each other's
		// half-finished children every frame and neither completes.
		auto want_group = [&]() {
			for (uint32_t k = group_begin; k < end; ++k) {
				nodes.write[p_demand[k]].protected_frame = current_frame;
			}
		};
		if (blocked) {
			++out.blocked_groups;
			continue;
		}
		if (need_count == 0) {
			want_group();
			continue;
		}
		if (requests_this_frame + need_count > cfg.max_requests_per_frame) {
			out.capped = true;
			break; // Priority order: lower-priority groups do not jump the queue.
		}
		// Preserve the existing largest-node-first admission order.
		for (uint32_t a = 1; a < need_count; ++a) {
			const uint32_t v = need[a];
			uint32_t b = a;
			while (b > 0 && nodes[need[b - 1]].pages < nodes[v].pages) { need[b] = need[b - 1]; --b; }
			need[b] = v;
		}
		auto allocate_all = [&]() {
			for (uint32_t k = 0; k < need_count; ++k) {
				Node &n = nodes.write[need[k]];
				const uint64_t key = make_alloc_key(need[k]);
				if (!allocator.allocate(need[k], n.pages, n.page_list, n.pt_base)) {
					for (uint32_t r = 0; r < k; ++r) { // Roll back: these runs were never used.
						release_run_now(nodes.write[need[r]]);
					}
					return false;
				}
				n.alloc_key = key;
			}
			return true;
		};
		bool placed = allocate_all();
		if (!placed) {
			out.evicted += evict_for(total_pages, parent);
			placed = allocate_all();
		}
		if (!placed) {
			++out.skipped_groups;
			++totals.skipped_groups_total;
			record_allocation_refusal(total_pages, parent);
			if (uint64_t(allocator.get_free_page_count()) + pages_retiring >= total_pages) {
				// It will fit as soon as the retiring runs are released. Until then the group still outranks
				// every lower-priority one: its half-finished children and the pages being freed for it stay.
				++out.pending_retire_groups;
				want_group();
			}
			continue; // Skipped, not waited for: the parent keeps being drawn.
		}
		want_group();
		for (uint32_t k = 0; k < need_count; ++k) {
			Node &n = nodes.write[need[k]];
			// An evicted node that is requested again in the same pass is no longer "evicted": clearing its GPU
			// metadata after the new payload landed would leave a resident node that draws nothing.
			for (uint32_t e = 0; e < evicted_log.size(); ++e) {
				if (evicted_log[e] == need[k]) {
					evicted_log[e] = evicted_log[evicted_log.size() - 1];
					evicted_log.resize(evicted_log.size() - 1);
					break;
				}
			}
			n.state = LOADING;
			n.request_generation = ++request_serial;
			Ticket t;
			t.node = need[k];
			t.pages = n.page_list;
			t.pt_base = n.pt_base;
			t.request_generation = n.request_generation;
			t.world_generation = world_gen;
			t.device_generation = device_gen;
			r_tickets.push_back(t);
			++out.requested;
			++requests_this_frame;
			++totals.requested_total;
		}
	}
	return out;
}
#endif

bool NodeResidency::ticket_current(const Ticket &p_ticket, State p_expected) const {
	return p_ticket.valid() && !p_ticket.shadow && p_ticket.world_generation == world_gen && p_ticket.device_generation == device_gen &&
			p_ticket.node < uint32_t(nodes.size()) && nodes[p_ticket.node].request_generation == p_ticket.request_generation &&
			nodes[p_ticket.node].state == p_expected;
}

bool NodeResidency::consume_cancelled(const Ticket &p_ticket) {
	if (!p_ticket.valid() || p_ticket.world_generation != world_gen || p_ticket.device_generation != device_gen) {
		return false;
	}
	bool abandoned = p_ticket.node < uint32_t(nodes.size()) && nodes[p_ticket.node].abandoned_generation == p_ticket.request_generation;
	if (abandoned) { nodes.write[p_ticket.node].abandoned_generation = 0; }
	for (uint32_t i = 0; i < cancelled_generations.size(); ++i) {
		if (cancelled_generations[i] == p_ticket.request_generation) {
			cancelled_generations[i] = 0; // Consumed: a second delivery of the same ticket is a duplicate, not a cancel.
			return true;
		}
	}
	return abandoned;
}

bool NodeResidency::was_cancelled(const Ticket &p_ticket) const {
	if (!p_ticket.valid() || p_ticket.world_generation != world_gen || p_ticket.device_generation != device_gen) { return false; }
	if (p_ticket.node < uint32_t(nodes.size()) && nodes[p_ticket.node].abandoned_generation == p_ticket.request_generation) { return true; }
	for (uint64_t generation : cancelled_generations) { if (generation == p_ticket.request_generation) { return true; } }
	return false;
}

void NodeResidency::discard_known_cancelled(const Ticket &p_ticket) {
	// The streamer's exact token owns one output receipt; it outlives the bounded report history.
	// Epoch mismatches still represent real loss, even when another world's requester was cancelled.
	if (p_ticket.valid() && p_ticket.world_generation == world_gen && p_ticket.device_generation == device_gen) {
		consume_cancelled(p_ticket);
		++totals.late_dropped_cancelled_total;
	} else { ++totals.late_dropped_total; }
}

void NodeResidency::count_rejected_completion(const Ticket &p_ticket) {
	if (consume_cancelled(p_ticket)) {
		++totals.late_dropped_cancelled_total;
	} else {
		++totals.late_dropped_total;
	}
}

void NodeResidency::note_cancelled_generation(uint64_t p_generation) {
	if (cancelled_generations.size() < CANCELLED_WINDOW) {
		cancelled_generations.push_back(p_generation);
	} else {
		cancelled_generations[cancelled_next] = p_generation;
		cancelled_next = (cancelled_next + 1) % CANCELLED_WINDOW;
	}
}

bool NodeResidency::begin_upload(const Ticket &p_ticket) {
	if (!ticket_current(p_ticket, LOADING)) {
		count_rejected_completion(p_ticket);
		return false;
	}
	nodes.write[p_ticket.node].state = UPLOADING;
	return true;
}

bool NodeResidency::finish_upload(const Ticket &p_ticket, bool p_success) {
	if (!ticket_current(p_ticket, UPLOADING)) {
		count_rejected_completion(p_ticket);
		return false;
	}
	Node &n = nodes.write[p_ticket.node];
	if (p_success) {
		n.state = RESIDENT;
		n.failures = 0;
		n.retry_later_failures = 0;
		n.last_failure_class = FAILURE_PERMANENT;
		n.last_drawn_frame = current_frame; // A fresh node is not the first eviction victim.
		mask.write[p_ticket.node] = 1;
		++totals.completed_total;
		return true;
	}
	n.state = FAILED;
	n.request_generation = 0;
	n.retry_later_failures = 0;
	n.last_failure_class = FAILURE_PERMANENT;
	++n.failures;
	n.retry_after_frame = current_frame + uint64_t(cfg.retry_delay_frames) * n.failures;
	++totals.failed_total;
	if (n.failures == cfg.max_failures || (cfg.max_failures == 0 && n.failures == 1)) {
		note_permanent_failure(p_ticket.node, false);
	}
	retire_run(n); // The GPU may have partly written the run.
	return true;
}

void NodeResidency::note_permanent_failure(uint32_t p_node, bool p_retry_exhausted) {
	++totals.nodes_failed_permanently_total;
	if (p_retry_exhausted) { ++totals.retry_later_exhausted_total; }
	totals.last_permanent_failure_node = p_node;
	totals.last_permanent_failure_retry_exhausted = p_retry_exhausted;
}

bool NodeResidency::fail_load(const Ticket &p_ticket, FailureClass p_class) {
	if (!ticket_current(p_ticket, LOADING)) {
		count_rejected_completion(p_ticket);
		return false;
	}
	Node &n = nodes.write[p_ticket.node];
	n.state = FAILED;
	n.request_generation = 0;
	if (p_class == FAILURE_RETRY_LATER) {
		n.last_failure_class = FAILURE_RETRY_LATER;
		if (n.retry_later_failures != UINT32_MAX) { ++n.retry_later_failures; }
		const uint32_t shift = std::min(n.retry_later_failures - 1u, 16u);
		// Promote before shifting: even UINT32_MAX << 16 fits in uint64_t.
		const uint64_t backoff = std::max<uint64_t>(1, std::min<uint64_t>(
				uint64_t(cfg.retry_delay_frames) << shift, cfg.retry_later_max_delay_frames));
		n.retry_after_frame = current_frame > UINT64_MAX - backoff ? UINT64_MAX : current_frame + backoff;
		++totals.failed_retry_later_total;
		// MF-5: retry-later is bounded. The attempt stays counted in its own class; only the node's state escalates.
		if (n.retry_later_failures >= std::max<uint32_t>(1u, cfg.retry_later_max_attempts) && n.failures < cfg.max_failures) {
			n.failures = cfg.max_failures;
			note_permanent_failure(p_ticket.node, true);
		}
	} else {
		n.last_failure_class = FAILURE_PERMANENT;
		n.retry_later_failures = 0;
		++n.failures;
		n.retry_after_frame = current_frame + uint64_t(cfg.retry_delay_frames) * n.failures;
		++totals.failed_permanent_total;
		if (n.failures == cfg.max_failures || (cfg.max_failures == 0 && n.failures == 1)) {
			note_permanent_failure(p_ticket.node, false);
		}
	}
	++totals.failed_total;
	release_run_now(n); // Nothing reached the GPU.
	return true;
}

bool NodeResidency::cancel(uint32_t p_node) {
	if (p_node >= uint32_t(nodes.size())) {
		return false;
	}
	Node &n = nodes.write[p_node];
	if (n.state == ABSENT && n.alloc_key != 0 && n.request_generation != 0) {
		release_unrequested_run(n);
		return true;
	}
	if (n.state != LOADING && n.state != UPLOADING) {
		return false;
	}
	n.state = ABSENT;
	note_cancelled_generation(n.request_generation); // Its late completion is told apart from a real loss.
	n.request_generation = 0; // Kills the ticket: its late completion is dropped.
	retire_run(n);
	++totals.cancelled_total;
	return true;
}

bool NodeResidency::page_allocation(uint32_t p_node, Vector<uint32_t> &r_pages, uint32_t &r_pt_base) const {
	if (p_node >= uint32_t(nodes.size())) {
		return false;
	}
	const Node &n = nodes[p_node];
	if (n.alloc_key == 0) {
		return false;
	}
	r_pages = n.page_list;
	r_pt_base = n.pt_base;
	return true;
}

bool NodeResidency::allocation_matches(const Ticket &p_ticket) const {
	if (!p_ticket.valid() || p_ticket.world_generation != world_gen || p_ticket.device_generation != device_gen ||
			p_ticket.node >= uint32_t(nodes.size())) { return false; }
	const Node &n = nodes[p_ticket.node];
	const bool current = p_ticket.shadow ? n.shadow_key != 0 && n.shadow_generation == p_ticket.request_generation &&
			n.shadow_page_list == p_ticket.pages && n.shadow_pt_base == p_ticket.pt_base :
			n.alloc_key != 0 && n.request_generation == p_ticket.request_generation && n.page_list == p_ticket.pages && n.pt_base == p_ticket.pt_base;
	return current && allocator.matches(p_ticket.node, p_ticket.pages, p_ticket.pt_base);
}

bool NodeResidency::root_permanently_failed() const {
	return !nodes.is_empty() && nodes[0].state == FAILED && nodes[0].failures >= cfg.max_failures;
}

NodeResidency::Stats NodeResidency::stats() const {
	Stats s = totals;
	for (uint32_t i = 0; i < uint32_t(nodes.size()); ++i) {
		const Node &n = nodes[i];
		if (n.state == RESIDENT && (n.sibling_leases != 0 || n.other_sibling_leases != 0)) { ++s.protected_sibling_nodes; }
		switch (n.state) {
			case ABSENT:
				++s.absent;
				if (n.alloc_key != 0) { s.pages_in_flight += n.pages; }
				break;
			case LOADING: ++s.loading; s.pages_in_flight += n.pages; break;
			case UPLOADING: ++s.uploading; s.pages_in_flight += n.pages; break;
			case RESIDENT: ++s.resident; s.pages_resident += n.pages; break;
			case FAILED:
				++s.failed;
				if (n.failures >= cfg.max_failures) {
					++s.permanently_failed;
				} else if (n.last_failure_class == FAILURE_RETRY_LATER) {
					++s.retry_later_waiting;
				}
				break;
		}
	}
	for (uint32_t i = 0; i < uint32_t(nodes.size()); ++i) {
		const Node &n = nodes[i];
		if (n.stale) { ++s.stale_nodes; }
		if (n.shadow_state != Node::SHADOW_NONE) {
			s.pages_shadow += n.shadow_pages;
			s.pages_in_flight += n.shadow_pages;
		}
	}
	s.edit_staged = edit_staged;
	s.edit_waiting_for_space = edit_staged && shadow_alloc_pending;
	s.committed_edit_revision = committed_revision;
	s.pages_retiring = pages_retiring;
	s.pages_free = allocator.get_free_page_count();
	s.largest_free_run = s.pages_free;
	s.owners = owners.size();
	for (const OwnerSlot &o : owners) { s.owner_starve_streak_max = MAX(s.owner_starve_streak_max, o.starve_streak); }
	return s;
}


// ---------------------------------------------------------------------------------------------------------------------
// Package F1: staged edits (ADR 14.5).
// ---------------------------------------------------------------------------------------------------------------------

void NodeResidency::release_edit_state() {
	for (uint32_t i = 0; i < staged_leaves.size(); ++i) {
		Node &n = nodes.write[staged_leaves[i]];
		if (n.shadow_key != 0) {
			// Transferred atlas bytes remain invisible until metadata publication. No submitted draw names this
			// run, so cancellation can return it immediately, including a partly transferred run.
			allocator.release(n.shadow_page_list, n.shadow_pt_base);
		}
		if (n.shadow_state == Node::SHADOW_LOADING || n.shadow_state == Node::SHADOW_PACKED) {
			note_cancelled_generation(n.shadow_generation); // A late pack or transfer completion is harmless.
		}
		n.shadow_key = 0;
		n.shadow_page_list.clear();
		n.shadow_pt_base = n.shadow_pages = 0;
		n.shadow_generation = 0;
		n.shadow_state = Node::SHADOW_NONE;
	}
	for (uint32_t i = 0; i < staged_required.size(); ++i) {
		nodes.write[staged_required[i]].edit_hold = false;
	}
	staged_leaves.clear();
	staged_splats.clear();
	staged_stale.clear();
	staged_required.clear();
	shadow_alloc_pending = false;
	edit_staged = false;
}

NodeResidency::EditResult NodeResidency::stage_edit(uint64_t p_revision, const EditedLeaf *p_leaves, uint32_t p_count, LocalVector<Ticket> &r_tickets) {
	if (nodes.is_empty() || edit_staged) {
		++totals.edits_rejected_total;
		return EDIT_BUSY;
	}
	const uint32_t node_total = nodes.size();
	auto reject = [&](EditResult p_result) {
		++totals.edits_rejected_total;
		return p_result;
	};
	if (p_leaves == nullptr || p_count == 0 || p_revision != committed_revision + 1) {
		return reject(EDIT_INVALID);
	}
	// Leaf = no node names it as a parent.
	LocalVector<uint8_t> has_child;
	has_child.resize(node_total);
	for (uint32_t i = 0; i < node_total; ++i) {
		has_child[i] = 0;
	}
	for (uint32_t i = 0; i < node_total; ++i) {
		if (nodes[i].parent < node_total) {
			has_child[nodes[i].parent] = 1;
		}
	}
	LocalVector<uint8_t> edited_flag, stale_flag;
	edited_flag.resize(node_total);
	stale_flag.resize(node_total);
	for (uint32_t i = 0; i < node_total; ++i) {
		edited_flag[i] = stale_flag[i] = 0;
	}
	for (uint32_t i = 0; i < p_count; ++i) {
		const uint32_t node = p_leaves[i].node;
		if (node >= node_total || p_leaves[i].splat_count == 0 || has_child[node] || edited_flag[node] || nodes[node].stale) {
			return reject(EDIT_INVALID);
		}
		edited_flag[node] = 1;
	}
	for (uint32_t i = 0; i < p_count; ++i) {
		for (uint32_t up = nodes[p_leaves[i].node].parent; up < node_total && !stale_flag[up]; up = nodes[up].parent) {
			stale_flag[up] = 1;
		}
	}
	// The pages the shadow runs need.
	uint32_t total_pages = 0;
	LocalVector<uint32_t> pages;
	pages.resize(p_count);
	for (uint32_t i = 0; i < p_count; ++i) {
		const uint64_t leaf_pages = (uint64_t(p_leaves[i].splat_count) + cfg.page_splats - 1u) / cfg.page_splats;
		if (leaf_pages > allocator.max_pages_per_node()) { return reject(EDIT_NO_SPACE); }
		pages[i] = uint32_t(leaf_pages);
		total_pages += pages[i];
	}
	// Admission from free plus reclaimable pages, WITHOUT evicting: a refused edit changes nothing. The holds on the
	// replacement children are part of the decision (a held child is not reclaimable).
	// The replacement cut: every child of a stale node that is neither stale (a committed or newly stale node is only
	// ever expanded, never required to be resident) nor edited (those come with a shadow). Grouped by parent.
	LocalVector<uint32_t> required;
	LocalVector<uint32_t> stale_list;
	for (uint32_t s = 0; s < node_total; ++s) {
		if (!stale_flag[s]) { continue; }
		stale_list.push_back(s);
		for (uint32_t c = s + 1; c < node_total; ++c) {
			if (nodes[c].parent == s && !stale_flag[c] && !nodes[c].stale && !edited_flag[c]) {
				required.push_back(c);
			}
		}
	}
	uint64_t reclaimable = uint64_t(allocator.get_free_page_count()) + pages_retiring;
	for (uint32_t i = 0; i < node_total; ++i) {
		bool held = false;
		for (uint32_t r = 0; r < required.size() && !held; ++r) { held = required[r] == i; }
		// The drawn cut and its ancestors are protected every frame, but this call may come before this frame's
		// protect_drawn(): a node protected on the previous frame counts as protected here, so admission is not optimistic.
		const bool recently_protected = nodes[i].protected_frame != UINT64_MAX && nodes[i].protected_frame + 1 >= current_frame;
		if (nodes[i].state == RESIDENT && !is_protected(i) && !recently_protected && !held) {
			reclaimable += nodes[i].pages;
		}
	}
	if (reclaimable < total_pages) {
		return reject(EDIT_NO_SPACE); // Nothing was evicted, held or reserved.
	}
	// Admitted: holds first, so nothing the edit needs can be evicted from here on.
	for (uint32_t i = 0; i < required.size(); ++i) {
		nodes.write[required[i]].edit_hold = true;
	}
	for (uint32_t i = 0; i < p_count; ++i) {
		staged_leaves.push_back(p_leaves[i].node);
		staged_splats.push_back(p_leaves[i].splat_count);
	}
	staged_stale = stale_list;
	staged_required = required;
	edit_staged = true;
	staged_revision = p_revision;
	staged_frame = current_frame;
	shadow_alloc_pending = true;
	try_allocate_shadows(r_tickets); // No eviction here: advance_edit() evicts, after the frame's protection is known.
	return EDIT_OK;
}

bool NodeResidency::try_allocate_shadows(LocalVector<Ticket> &r_tickets) {
	if (!edit_staged || !shadow_alloc_pending) {
		return false;
	}
	const uint32_t count = staged_leaves.size();
	LocalVector<Ticket> reserved;
	for (uint32_t i = 0; i < count; ++i) {
		Ticket t;
		t.node = staged_leaves[i];
		const uint32_t pages = (staged_splats[i] + cfg.page_splats - 1u) / cfg.page_splats;
		if (!allocator.allocate(t.node, pages, t.pages, t.pt_base)) {
			for (const Ticket &allocated : reserved) { allocator.release(allocated.pages, allocated.pt_base); }
			return false;
		}
		reserved.push_back(t);
	}
	for (uint32_t i = 0; i < count; ++i) {
		Node &n = nodes.write[staged_leaves[i]];
		Ticket t = reserved[i];
		n.shadow_key = make_alloc_key(t.node);
		n.shadow_page_list = t.pages;
		n.shadow_pt_base = t.pt_base;
		n.shadow_pages = t.pages.size();
		n.shadow_generation = ++request_serial;
		n.shadow_state = Node::SHADOW_LOADING;
		t.request_generation = n.shadow_generation;
		t.world_generation = world_gen;
		t.device_generation = device_gen;
		t.shadow = true;
		r_tickets.push_back(t);
	}
	shadow_alloc_pending = false;
	return true;
}

void NodeResidency::advance_edit(LocalVector<Ticket> &r_tickets) {
	if (!edit_staged || !shadow_alloc_pending) {
		return;
	}
	if (try_allocate_shadows(r_tickets)) {
		return;
	}
	// Not enough free pages: free unprotected nodes (the drawn set and its ancestors are protected once the
	// caller ran protect_drawn for this frame; the replacement children are held). A freed run retires after the delay,
	// so the allocation is retried on a later frame.
	uint32_t total_pages = 0;
	for (uint32_t i = 0; i < staged_splats.size(); ++i) {
		total_pages += (staged_splats[i] + cfg.page_splats - 1u) / cfg.page_splats;
	}
	evict_for(total_pages, UINT32_MAX);
	try_allocate_shadows(r_tickets);
}

void NodeResidency::edit_prefetch(LocalVector<uint32_t> &r_demand) const {
	if (!edit_staged) {
		return;
	}
	for (uint32_t i = 0; i < staged_required.size(); ++i) {
		const uint32_t node = staged_required[i];
		if (nodes[node].state != RESIDENT) {
			r_demand.push_back(node);
		}
	}
}

bool NodeResidency::shadow_ticket_current(const Ticket &p_ticket, Node::ShadowState p_expected) const {
	if (!edit_staged || !p_ticket.shadow || !p_ticket.valid() || p_ticket.world_generation != world_gen || p_ticket.device_generation != device_gen ||
			p_ticket.node >= uint32_t(nodes.size())) {
		return false;
	}
	const Node &n = nodes[p_ticket.node];
	return n.shadow_state == p_expected && n.shadow_key != 0 && n.shadow_pages != 0 && n.shadow_generation == p_ticket.request_generation &&
			n.shadow_page_list == p_ticket.pages && n.shadow_pt_base == p_ticket.pt_base;
}

bool NodeResidency::is_shadow_pending(const Ticket &p_ticket) const {
	return shadow_ticket_current(p_ticket, Node::SHADOW_LOADING);
}

bool NodeResidency::finish_shadow(const Ticket &p_ticket, bool p_success) {
	if (!is_shadow_pending(p_ticket)) {
		count_rejected_completion(p_ticket);
		return false;
	}
	nodes.write[p_ticket.node].shadow_state = p_success ? Node::SHADOW_PACKED : Node::SHADOW_FAILED;
	return true;
}

bool NodeResidency::is_shadow_packed(const Ticket &p_ticket) const {
	return shadow_ticket_current(p_ticket, Node::SHADOW_PACKED);
}

bool NodeResidency::finish_shadow_transfer(const Ticket &p_ticket, bool p_success) {
	if (!is_shadow_packed(p_ticket)) {
		count_rejected_completion(p_ticket);
		return false;
	}
	nodes.write[p_ticket.node].shadow_state = p_success ? Node::SHADOW_READY : Node::SHADOW_FAILED;
	return true;
}

bool NodeResidency::shadow_ticket(uint32_t p_node, Ticket &r_ticket) const {
	r_ticket = Ticket();
	if (!edit_staged || p_node >= uint32_t(nodes.size())) {
		return false;
	}
	const Node &n = nodes[p_node];
	if (n.shadow_state == Node::SHADOW_NONE || n.shadow_key == 0 || n.shadow_pages == 0 || n.shadow_generation == 0) {
		return false;
	}
	r_ticket.node = p_node;
	r_ticket.pages = n.shadow_page_list;
	r_ticket.pt_base = n.shadow_pt_base;
	r_ticket.request_generation = n.shadow_generation;
	r_ticket.world_generation = world_gen;
	r_ticket.device_generation = device_gen;
	r_ticket.shadow = true;
	return true;
}

bool NodeResidency::edit_ready() const {
	if (!edit_staged || shadow_alloc_pending) {
		return false;
	}
	for (uint32_t i = 0; i < staged_leaves.size(); ++i) {
		if (nodes[staged_leaves[i]].shadow_state != Node::SHADOW_READY) {
			return false;
		}
	}
	for (uint32_t i = 0; i < staged_required.size(); ++i) {
		if (nodes[staged_required[i]].state != RESIDENT) {
			return false;
		}
	}
	return true;
}

bool NodeResidency::edit_blocked() const {
	if (!edit_staged) {
		return false;
	}
	for (uint32_t i = 0; i < staged_leaves.size(); ++i) {
		if (nodes[staged_leaves[i]].shadow_state == Node::SHADOW_FAILED) {
			return true;
		}
	}
	for (uint32_t i = 0; i < staged_required.size(); ++i) {
		const Node &n = nodes[staged_required[i]];
		if (n.state == FAILED && n.failures >= cfg.max_failures) {
			return true;
		}
	}
	return false;
}

bool NodeResidency::commit_edit() {
	if (!edit_ready()) {
		return false;
	}
	for (uint32_t i = 0; i < staged_leaves.size(); ++i) {
		const uint32_t index = staged_leaves[i];
		Node &n = nodes.write[index];
		if (n.state == LOADING || n.state == UPLOADING) {
			++totals.cancelled_total; // A load of the OLD content is in flight: its ticket dies below.
			note_cancelled_generation(n.request_generation);
		}
		release_unrequested_run(n);
		retire_run(n); // Uses the old page count; the old run serves already submitted frames until it retires.
		n.alloc_key = n.shadow_key;
		n.page_list = n.shadow_page_list;
		n.pt_base = n.shadow_pt_base;
		n.pages = n.shadow_pages;
		n.request_generation = ++request_serial; // Any ticket made for the old content is dead.
		n.state = RESIDENT;
		n.failures = 0;
		n.retry_later_failures = 0;
		n.last_failure_class = FAILURE_PERMANENT;
		n.last_drawn_frame = current_frame;
		mask.write[index] = 1;
		n.shadow_key = 0;
		n.shadow_page_list.clear();
		n.shadow_pt_base = n.shadow_pages = 0;
		n.shadow_generation = 0;
		n.shadow_state = Node::SHADOW_NONE;
		for (uint32_t e = 0; e < evicted_log.size(); ++e) { // A pending clear must not zero the new metadata.
			if (evicted_log[e] == index) {
				evicted_log[e] = evicted_log[evicted_log.size() - 1];
				evicted_log.resize(evicted_log.size() - 1);
				break;
			}
		}
	}
	for (uint32_t i = 0; i < staged_stale.size(); ++i) {
		const uint32_t index = staged_stale[i];
		Node &n = nodes.write[index];
		release_unrequested_run(n);
		if (n.state == LOADING || n.state == UPLOADING) {
			++totals.cancelled_total;
			note_cancelled_generation(n.request_generation);
		}
		const bool was_resident = n.state == RESIDENT;
		n.stale = true;
		n.state = ABSENT;
		n.request_generation = 0;
		n.failures = 0;
		n.retry_later_failures = 0;
		n.last_failure_class = FAILURE_PERMANENT;
		mask.write[index] = 0;
		retire_run(n);
		if (was_resident) {
			evicted_log.push_back(index); // The glue clears its GPU metadata.
			++totals.evicted_total;
			record_eviction(index);
		}
	}
	committed_revision = staged_revision;
	++totals.edits_committed_total;
	for (uint32_t i = 0; i < staged_required.size(); ++i) {
		nodes.write[staged_required[i]].edit_hold = false;
	}
	staged_leaves.clear();
	staged_splats.clear();
	staged_stale.clear();
	staged_required.clear();
	edit_staged = false;
	return true;
}

bool NodeResidency::cancel_edit() {
	if (!edit_staged) {
		return false;
	}
	release_edit_state();
	++totals.edits_cancelled_total;
	return true;
}

} // namespace gs_hlod_runtime
