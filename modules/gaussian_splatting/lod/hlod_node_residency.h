#ifndef GS_HLOD_NODE_RESIDENCY_H
#define GS_HLOD_NODE_RESIDENCY_H

#include "hlod_transition.h"

// ADR docs/architecture/adr-hlod-streaming.md sections 6.6, 14.1 and 14.2 (package D1).
//
// CPU-only residency model for HLOD tree nodes. Owns an HLOD-only single-page pool and follows the same
// lifetime contracts the chunk streamer uses:
// whole-run admission, per-request generations (the #1177 upload-sequence idea: a completion whose ticket is
// not the node's current one is dropped), a retirement delay before a freed run may be reused, and an
// eviction order of outside the protected closure, then least recently drawn, then finest level first.
// It owns no GPU resource and performs no I/O: the renderer glue (renderer/hlod_node_streamer.*) packs and
// uploads, this class decides what is requested, what may be freed and what counts as resident-ready.
//
//   ABSENT --request--> LOADING --begin_upload--> UPLOADING --finish_upload(ok)--> RESIDENT
//                          |                          |  \--finish_upload(fail)--> FAILED
//                          \--fail_load--> FAILED     \--cancel--> ABSENT (run retires, ticket dead)
//
// Only RESIDENT nodes are visible to the selector (resident_mask()). A node is RESIDENT only after its
// payload was validated, completely uploaded and finish_upload() was called for the current ticket on the
// current world and device generation; an allocated or partly uploaded run is accounted for separately.
//
// Package F1 (ADR 14.5, editable regions): an edit replaces the payload of leaf nodes and makes their ancestors STALE.
//   stage_edit()    admits the whole edit or none of it: a reserved SHADOW run for every edited leaf (the old run keeps
//                   serving the old content, which stays consistent until the flip), one ticket per leaf, and a hold on
//                   the children of every stale node (the replacement cut the selector will draw), which therefore
//                   cannot be evicted. Nothing drawable changes while the edit is only staged.
//   edit_prefetch() the children of stale nodes that still need loading, as ordinary demand.
//   finish_shadow() a packed shadow payload arrived (ticket checked against world, device, generation and run).
//                   Packing alone is not ready: finish_shadow_transfer() marks the whole reserved run transferred.
//   commit_edit()   the atomic publication boundary: once every shadow is transferred and every replacement child is
//                   RESIDENT, each edited leaf takes its shadow run (the old run retires, any in-flight ticket of the
//                   old content dies) and every stale node is dropped (mask 0, run retired, never requested again).
//   cancel_edit()   gives the reservation back; the world is exactly as before the edit was staged.
// One edit is staged at a time and its revision must follow the committed one (expected prior revision).
//
// ADR A7a (several owners of one tree): every view (and every instance of the tree within one view) that selects a cut
// is an owner. begin_owner() makes an owner current; protect_drawn() and request() then act for it with the same
// transition semantics a single owner has (whole groups, leases on resident siblings, parents held until the children
// are ready, arbitration and abandonment of its own lower groups). Leases are counted per owner, and an owner's last
// drawn cut stays held until that owner protects its next one, so a node is freed only when NO owner draws it or
// holds it for a transition. The per-frame request budget stays one shared cap: each owner gets a deterministic share
// and an owner that got nothing although it had admissible demand is counted as starved and served first next frame.
// The owner set is not tied to "one tree": an owner is any key, and the per-owner state lives in the owner's slot.
// Without begin_owner() (one owner) nothing of this runs and the single-owner behaviour is unchanged.
//
// Threading: not thread-safe; call from the thread that owns the selection state (the render thread).

#include "../core/gaussian_splat_hlod_runtime_data.h"
#include "hlod_page_pool.h"
#include "core/error/error_list.h"
#include "core/templates/local_vector.h"
#include "core/templates/vector.h"
#include <cstdint>

namespace gs_hlod_runtime {

enum FailureClass : uint8_t { FAILURE_PERMANENT = 0, FAILURE_RETRY_LATER };

// Load-error policy: ERR_BUSY, ERR_OUT_OF_MEMORY, ERR_UNAVAILABLE and ERR_SKIP
// retry later (ERR_SKIP reaches HLOD only for read-service cancellation/shutdown).
// All other errors fail closed: corrupt records/digests/decodes,
// layout mismatches, missing/unopenable files, changed lengths, EOF and I/O errors.
inline FailureClass classify_load_error(Error p_error) {
	switch (p_error) {
		case ERR_BUSY:
		case ERR_OUT_OF_MEMORY:
		case ERR_UNAVAILABLE:
		case ERR_SKIP:
			return FAILURE_RETRY_LATER;
		default:
			return FAILURE_PERMANENT;
	}
}

class NodeResidency {
public:
	// Stable, report-only protocol. No complete cut is manufactured by a blocked transition.
	// UNSUPPORTED_OWNERS means legacy admission is active, without transition leases or abandonment. Since ADR A7a it is
	// reached only through the TESTS_ENABLED forcing control test_set_legacy_shared_owners().
	enum TransitionState { TRANSITIONS_ABSENT = -1, NORMAL = 0, RETIREMENT_WAIT = 1,
		COARSE_PLACEMENT_BLOCKED = 2, UNSUPPORTED_OWNERS = 3 };
	enum State : uint8_t {
		ABSENT = 0,
		LOADING, // Run allocated, payload being read/packed. Not drawable.
		UPLOADING, // Payload ready, GPU upload in progress. Not drawable.
		RESIDENT, // Validated, completely uploaded, valid GPU lifetime. The only drawable state.
		FAILED, // Read, validation or upload failed; retried after a delay, permanent after max_failures
				// (or after retry_later_max_attempts consecutive retry-later failures).
	};

	struct NodeInfo {
		uint32_t splat_count = 0;
		uint32_t parent = UINT32_MAX; // UINT32_MAX for the root.
		uint32_t height = 0; // 0 = leaf. Larger = coarser. Used for the finest-first eviction order.
		bool stale = false; // Package F1: ancestor of an edited leaf in an already edited snapshot.
	};

	struct Config {
		uint32_t page_capacity = 0; // Atlas size in pages.
		uint32_t page_splats = GaussianSplatHlodRuntimeData::DEFAULT_PAGE_SPLATS;
		// Frames a freed (evicted, cancelled, rolled back) run stays allocated before it can be reused:
		// resources awaiting GPU retirement are still protected (ADR 14.1).
		uint32_t retire_delay_frames = 3;
		uint32_t max_requests_per_frame = 64; // Nodes newly requested per begin_frame().
		uint32_t evictions_per_frame = 32;
		// A LOADING request that was not demanded for this many frames is cancelled.
		uint32_t cancel_grace_frames = 4;
		uint32_t retry_delay_frames = 8;
		uint32_t retry_later_max_delay_frames = 64; // Zero is treated as one frame.
		// MF-5: consecutive retry-later failures before the node is treated as permanently failed. A deterministic
		// out-of-memory, or a store that stays busy, must not re-read and re-decode the node forever. With the default
		// delays this is about 4000 frames (about a minute at 60 fps). Zero is treated as one attempt: never unbounded.
		uint32_t retry_later_max_attempts = 64;
		uint32_t max_failures = 3;
		bool pin_root = true; // The root is the complete coarse fallback; it is never evicted.
		uint64_t committed_edit_revision = 0; // Package F1: the edit revision of the snapshot this table describes.
		// ADR A7a: an owner that did not call begin_owner() for this many frames is dropped with its leases and holds.
		uint32_t owner_expiry_frames = 8;
	};
	static constexpr uint32_t MAX_OWNERS = 20; // RenderFrameContextManager::HLOD_MAX_ALL_VIEWS: every render and light view (PR-5b).

	// A request handle. Every field is checked on completion: the world generation (which world/snapshot the
	// request was made for), the device generation (which RenderingDevice the run lives on) and the request
	// generation (which request of this node, so a cancelled or overwritten request cannot publish).
	struct Ticket {
		uint32_t node = UINT32_MAX;
		Vector<uint32_t> pages;
		uint32_t pt_base = 0;
		uint64_t request_generation = 0;
		uint64_t world_generation = 0;
		uint64_t device_generation = 0;
		bool shadow = false; // Package F1: a payload for the edited leaf's reserved shadow run, not for the node's own run.
		bool valid() const { return node != UINT32_MAX && request_generation != 0; }
	};

	struct Stats {
		uint32_t absent = 0, loading = 0, uploading = 0, resident = 0, failed = 0, permanently_failed = 0;
		uint32_t retry_later_waiting = 0;
		uint32_t pages_resident = 0; // Pages of RESIDENT nodes.
		uint32_t pages_in_flight = 0; // Reserved runs and pages of LOADING/UPLOADING nodes.
		uint32_t pages_retiring = 0; // Freed runs still awaiting retirement.
		uint32_t pages_free = 0; // Allocator free pages (retiring runs are not free).
		uint32_t largest_free_run = 0; // Compatibility key: the page pool can place every free page, so reports pages_free.
		uint64_t requested_total = 0;
		uint64_t completed_total = 0;
		uint64_t cancelled_total = 0;
		// Real loss: a completion rejected by a generation or state check although its request was never cancelled
		// (stale world or device generation, a duplicate or out-of-order completion). The zero rule applies here.
		uint64_t late_dropped_total = 0;
		// Harmless: the completion of a request that cancel() had already killed. The node was released by the
		// cancel, so nothing was drawn wrong and nothing was lost. Never part of the zero rule.
		uint64_t late_dropped_cancelled_total = 0;
		uint64_t evicted_total = 0;
		uint64_t failed_total = 0;
		uint64_t failed_permanent_total = 0; // fail_load attempts only, by class.
		uint64_t failed_retry_later_total = 0;
		// MF-5: nodes that entered the permanent-failure state (each counted once per entry), and how many of them
		// got there by exhausting retry_later_max_attempts. The last one is kept for the one-time report.
		uint64_t nodes_failed_permanently_total = 0;
		uint64_t retry_later_exhausted_total = 0;
		uint32_t last_permanent_failure_node = UINT32_MAX;
		bool last_permanent_failure_retry_exhausted = false;
		uint64_t skipped_groups_total = 0; // Whole transitions that did not fit and were skipped.
		uint64_t held_groups_total = 0; // #1654: RequestResult::held_groups summed over every reconciliation.
		bool transitions_measured = false;
		uint32_t protected_sibling_nodes = 0;
		uint64_t abandoned_transitions_total = 0;
		uint32_t abandoned_transitions_this_frame = 0;
		TransitionState transition_state = TRANSITIONS_ABSENT;
		// Report-only pressure observations, reset with the residency table. Each finally skipped allocation
		// group increments refused and exactly one reason; failed/retry-blocked and request-capped groups do not.
		bool pressure_measured = false;
		uint64_t allocation_refused_total = 0;
		uint64_t allocation_no_contiguous_run_total = 0; // Deprecated: always zero with page-table allocation.
		uint64_t allocation_protected_capacity_total = 0;
		uint64_t allocation_over_page_budget_total = 0;
		uint64_t allocation_pending_retire_total = 0;
		uint64_t allocation_eviction_limit_total = 0;
		uint64_t allocation_other_total = 0;
		uint64_t evicted_in_cut_total = 0;
		uint64_t evicted_in_transition_total = 0;
		uint64_t evicted_neither_total = 0;
		uint64_t eviction_events_dropped_total = 0; // Oldest events overwritten by the bounded report ring.
		// Package F1.
		bool edit_staged = false;
		bool edit_waiting_for_space = false; // Admitted, but the shadow runs are not allocated yet (pages retiring or to be freed).
		uint32_t pages_shadow = 0; // Pages reserved for staged edited leaves (also counted in pages_in_flight).
		uint32_t stale_nodes = 0; // Nodes dropped by committed edits.
		uint64_t edits_committed_total = 0;
		uint64_t edits_cancelled_total = 0;
		uint64_t edits_rejected_total = 0;
		uint64_t committed_edit_revision = 0;
		// ADR A7a, several owners. owners = 0 while one owner is served without begin_owner().
		uint32_t owners = 0;
		uint32_t owner_starve_streak_max = 0; // Longest current run of starved passes over the live owners.
		uint64_t owner_starved_passes_total = 0; // Passes with admissible demand that got no request from the shared cap.
		uint64_t owner_refused_total = 0; // begin_owner() refusals (MAX_OWNERS reached or no memory): that owner admits nothing.
		uint64_t owners_expired_total = 0;
		// A node that a live owner's latest drawn cut holds was evicted. Zero by construction; only the legacy forcing
		// control can make it move.
		uint64_t evicted_owner_drawn_total = 0;
	};
	struct OwnerStats {
		uint64_t key = 0;
		uint64_t requested_total = 0;
		uint64_t starved_passes_total = 0;
		uint32_t starve_streak = 0;
		uint32_t quota = 0; // Requests reserved for this owner in the last pass that computed shares.
		uint32_t held_nodes = 0; // Nodes of its latest drawn cut and their ancestors.
	};

	enum EvictionClass : uint8_t {
		EVICTION_IN_CUT = 0,
		EVICTION_IN_TRANSITION,
		EVICTION_NEITHER,
	};
	struct EvictionEvent {
		uint64_t sequence = 0; // Monotonic within one reset(), starting at 1.
		uint64_t frame = 0;
		uint32_t node = UINT32_MAX;
		EvictionClass classification = EVICTION_NEITHER;
	};
	static constexpr uint32_t EVICTION_EVENT_CAPACITY = 4096;

	enum EditResult : uint8_t {
		EDIT_OK = 0,
		EDIT_BUSY, // Another edit is staged, or the residency model is not initialized.
		EDIT_INVALID, // Wrong revision, bad node, not a leaf, empty leaf, duplicate, or a leaf that is another's ancestor.
		EDIT_NO_SPACE, // The shadow runs do not fit (after bounded eviction): nothing was changed.
	};
	struct EditedLeaf {
		uint32_t node = 0;
		uint32_t splat_count = 0; // The replacement payload size.
	};

	struct RequestResult {
		uint32_t requested = 0; // Tickets appended.
		uint32_t satisfied = 0; // Demanded nodes already LOADING/UPLOADING/RESIDENT.
		uint32_t skipped_groups = 0; // Whole transitions that did not fit this frame.
		uint32_t evicted = 0;
		bool capped = false; // max_requests_per_frame reached: remaining demand waits.
		// Why groups did not progress, kept apart (ADR 14.2: failed is not a budget problem):
		uint32_t blocked_groups = 0; // A child failed (waiting for retry or permanently): the transition cannot complete.
		uint32_t fragmented_groups = 0; // Deprecated: always zero with page-table allocation.
		uint32_t pending_retire_groups = 0; // Skipped only because the needed pages are still retiring.
		uint32_t held_groups = 0; // #1654: lower groups whose new placement waited behind a higher group's retirement wait.
	};

	// Sizes every table and the allocator. Fails (false) on an empty or inconsistent table. Resets all state;
	// call again with new generations for a new world or a new device.
	bool reset(const Vector<NodeInfo> &p_nodes, const Config &p_config, uint64_t p_world_generation, uint64_t p_device_generation);
	bool is_initialized() const { return !nodes.is_empty(); }

	// Starts a frame: retires freed runs and expires drawn stamps. Soft leases survive until selection
	// renews/withdraws the offered group, including across final upload completion.
	void begin_frame(uint64_t p_frame);
	uint64_t frame() const { return current_frame; }

	// Protection (ADR 14.1): union over admitted views of drawn versions and their fallback coverage.
	// Marks each node and all of its ancestors, and stamps them as drawn this frame. Every child of an ancestor
	// (a refined node) is stamped as needed this frame, including children outside the frustum: the selector
	// refines a parent only while all of its visible children are resident, so a child evicted while out of view
	// collapses the parent's whole subtree to the parent the frame it re-enters the view. Needed children stay
	// evictable, after every node that was neither drawn nor needed more recently. Call once per admitted view
	// per frame, after its selection.
	void protect_drawn(const uint32_t *p_nodes, uint32_t p_count);
	bool is_protected(uint32_t p_node) const;
	// Report-only: marks parents of currently missing demanded children, so resident siblings can be
	// classified before ANY group is processed. Does not protect nodes or alter admission/eviction policy.
	// request() calls this automatically; the owner may call it before advance_edit() as well.
	void observe_demand(const uint32_t *p_demand, uint32_t p_count);
	uint32_t eviction_event_count() const { return eviction_events_count; }
	// Chronological retained ring, oldest first. Like all residency state, owner-thread only; renderer
	// cross-thread snapshots must use the streamer's established mutex.
	bool eviction_event(uint32_t p_index, EvictionEvent &r_event) const;

	// Demand (Desired(view)) in priority order, children of one parent consecutive. Each parent's missing
	// children are admitted as one whole transition: every run is allocated or none is. A group that does not
	// fit (after bounded eviction outside the protected closure) is skipped, not waited for. Appends tickets
	// for the nodes that now need a payload. Also cancels LOADING requests that stayed undemanded past the
	// grace period. Explicit descriptors retain visible residents absent from missing demand. All bootstrap
	// emissions and keeps form one revocable plan; no partial bootstrap bundle is admitted.
	RequestResult request(const uint32_t *p_demand, uint32_t p_count, LocalVector<Ticket> &r_tickets,
			const TransitionGroup *p_transitions = nullptr, const uint32_t *p_kept = nullptr, uint32_t p_kept_count = 0);
	// ADR A7a. Makes p_owner the current owner (creating its slot on first use) and drops owners that were not current
	// for owner_expiry_frames. Following protect_drawn()/request() calls act for it. The first call ends single-owner
	// service: the transition state served so far is released without cancelling anything, unless adopt_single_owner()
	// named its owner first. False (counted in owner_refused_total) when no slot can be made: that owner admits nothing.
	bool begin_owner(uint64_t p_owner);
	// The transition state served without begin_owner() belongs to p_owner: it keeps it when owners start.
	bool adopt_single_owner(uint64_t p_owner);
	// Back to one owner: p_owner keeps its transition state when it is known (true); every other owner's leases and
	// every drawn hold are dropped without cancelling work (undemanded loads end by the grace period). Unknown p_owner:
	// all transition state is released (false), as on entering shared service.
	bool end_owners(uint64_t p_owner);
	uint32_t owner_count() const { return owners.size(); }
	bool owner_stats(uint64_t p_owner, OwnerStats &r_stats) const;
	// Single-owner reconciliation only: cancels the transitions of the one owner that is replaced.
	// Owner-thread only, like the rest of this class; never clear drawn/edited protection when withdrawing.
	void withdraw_transitions();
	bool executable(uint32_t p_node) const;
	bool was_cancelled(const Ticket &p_ticket) const;
	void discard_known_cancelled(const Ticket &p_ticket); // Streamer holds the exact cancellation token, beyond the report ring.
	uint64_t transition_workspace_bytes() const;
	// #1598: an upper bound of what one more owner slot adds to transition_workspace_bytes() (make_owner_slot()'s
	// allocations, each rounded as allocation_bytes() rounds). UINT64_MAX when it cannot be represented.
	uint64_t owner_slot_bytes() const;
	// #1598: transition_workspace_bytes() plus owner_slot_bytes() for every slot `p_owners` owners (at most MAX_OWNERS)
	// would still have to make. A view is admitted against this BEFORE its first update makes its slot, so the slot never
	// turns an admitted view into a budget refusal a frame later. UINT64_MAX on overflow.
	uint64_t transition_workspace_bytes_for_owners(uint32_t p_owners) const;

	// True while the ticket is the node's current request and its payload has not been handed to the upload
	// yet (LOADING). Does not count as a dropped completion; used to skip work for cancelled requests.
	bool is_pending(const Ticket &p_ticket) const { return ticket_current(p_ticket, LOADING); }
	// Worker finished reading/packing a payload. True when the ticket is current and the node moved to
	// UPLOADING; false when the world, device or request generation or the node state no longer
	// matches. The rejection counts in late_dropped_cancelled_total when the request had been cancelled, and in
	// late_dropped_total (real loss) otherwise. A rejected ticket never touches the node's current state.
	bool begin_upload(const Ticket &p_ticket);
	// The upload command stream for the whole run was issued (true) or failed (false). Only a current
	// UPLOADING ticket can make a node RESIDENT.
	bool finish_upload(const Ticket &p_ticket, bool p_success);
	// The worker could not read or validate the payload.
	bool fail_load(const Ticket &p_ticket, FailureClass p_class = FAILURE_PERMANENT);
	// Drops an in-flight request (LOADING or UPLOADING). Its run is not reusable until the retirement delay
	// elapsed and its ticket is dead. Returns false for a node that is not in flight.
	bool cancel(uint32_t p_node);
	// Evicts one RESIDENT node (never a protected one). The run retires; returns false when refused.
	bool evict(uint32_t p_node);

	// --- Package F1 ---
	// Admits the whole edit or none of it, WITHOUT evicting anything: the decision is free + retiring + reclaimable
	// (unprotected, unheld) pages against the shadow runs. Tickets are appended when the shadow runs could be allocated
	// at once; otherwise the edit waits for space and advance_edit() delivers them (and evicts, after the frame's
	// protection is known). EDIT_NO_SPACE changes nothing at all.
	EditResult stage_edit(uint64_t p_revision, const EditedLeaf *p_leaves, uint32_t p_count, LocalVector<Ticket> &r_tickets);
	// Call after protect_drawn() for the frame: allocates the waiting shadow runs, evicting unprotected nodes when needed.
	void advance_edit(LocalVector<Ticket> &r_tickets);
	// Frames since the edit was staged (0 when none).
	uint64_t staged_edit_age_frames() const { return edit_staged ? current_frame - staged_frame : 0; }
	bool is_edit_staged() const { return edit_staged; }
	uint64_t staged_edit_revision() const { return edit_staged ? staged_revision : 0; }
	uint64_t committed_edit_revision() const { return committed_revision; }
	// Appends the replacement children that are not resident yet (children of one parent consecutive), as demand for
	// request(). Empty when no edit is staged.
	void edit_prefetch(LocalVector<uint32_t> &r_demand) const;
	// True while the ticket is the current shadow request of its leaf and its payload has not arrived.
	bool is_shadow_pending(const Ticket &p_ticket) const;
	// A packed shadow payload arrived (true) or could not be built (false). False when the ticket is not current.
	bool finish_shadow(const Ticket &p_ticket, bool p_success);
	// True only for the current packed payload awaiting transfer into its reserved, still invisible shadow run.
	bool is_shadow_packed(const Ticket &p_ticket) const;
	// The whole packed payload reached its reserved run (true), or its transfer failed (false). Only a current
	// packed ticket can become ready; stale generations and different runs are rejected without changing state.
	bool finish_shadow_transfer(const Ticket &p_ticket, bool p_success = true);
	// Observes the current reserved shadow run without retaining a payload. False before allocation and after
	// cancellation/commit; includes packed and transferred shadows while the edit remains staged.
	bool shadow_ticket(uint32_t p_node, Ticket &r_ticket) const;
	// Every staged shadow is transferred, and every replacement child is resident.
	bool edit_ready() const;
	// A shadow payload failed or a replacement child can never load: the edit cannot commit and should be cancelled.
	bool edit_blocked() const;
	bool commit_edit();
	bool cancel_edit();
	bool is_stale(uint32_t p_node) const { return p_node < uint32_t(nodes.size()) && nodes[p_node].stale; }

	// Nodes evicted since the last call (the glue clears their GPU node metadata, so an evicted node can never
	// be drawn from a run that is about to be reused).
	void take_evicted(LocalVector<uint32_t> &r_nodes) {
		r_nodes = evicted_log;
		evicted_log.clear();
	}

	State state(uint32_t p_node) const { return p_node < uint32_t(nodes.size()) ? nodes[p_node].state : ABSENT; }
	bool page_allocation(uint32_t p_node, Vector<uint32_t> &r_pages, uint32_t &r_pt_base) const;
	bool allocation_matches(const Ticket &p_ticket) const;
	static constexpr uint32_t FREE_PAGE = HlodPagePool::FREE;
	const Vector<uint32_t> &page_table() const { return allocator.page_table(); }
	const Vector<uint32_t> &page_owners() const { return allocator.page_owners(); }
	uint32_t max_pages_per_node() const { return allocator.max_pages_per_node(); }
	void take_released_pages(LocalVector<uint32_t> &r_pages) { allocator.take_released_pages(r_pages); }
	void take_released_slots(LocalVector<uint32_t> &r_bases) { allocator.take_released_slots(r_bases); }
#ifdef TESTS_ENABLED
	void test_set_require_contiguous(bool p_enabled) { allocator.test_set_require_contiguous(p_enabled); }
	void test_reverse_free_pages() { allocator.test_reverse_free_pages(); }
	// FORCING control (ADR A7a negative control; env GODOTGS_TEST_HLOD_LEGACY_SHARED_OWNERS=1 through the streamer):
	// while several owners are live, request() takes the pre-A7a shared-owner path again (request_legacy(): no
	// transition leases, no abandonment, the bootstrap keeps only stamped), and other owners' leases and drawn holds stop
	// protecting. Owner bookkeeping and evicted_owner_drawn_total keep running, so the control is observable.
	void test_set_legacy_shared_owners(bool p_enabled) { legacy_shared_owners = p_enabled; }
	bool test_legacy_shared_owners() const { return legacy_shared_owners; }
	// The pre-A7a shared-owner admission, kept only for the forcing control above: consecutive missing-demand groups,
	// protection stamps and grace cancellation; never a transition lease or an abandoned group.
	RequestResult request_legacy(const uint32_t *p_demand, uint32_t p_count, LocalVector<Ticket> &r_tickets);
	// Drops the transition policy state on entering legacy admission. Preserves tickets, drawn/edit holds and
	// cancellation tombstones.
	void release_transition_leases();
	// GS-GAME-1 churn diagnosis (read-only): why a RESIDENT node is still held. Every input of is_protected() and of
	// evict_for()'s least-recently-drawn order.
	struct TestHold {
		uint32_t leases = 0, sibling_leases = 0;
		uint32_t other_leases = 0, draw_holds = 0; // ADR A7a: leases of the owners that are not current, drawn holds of all owners.
		uint64_t last_drawn_frame = 0;
		bool drawn_this_frame = false, edit_hold = false, pinned_root = false;
	};
	bool test_hold(uint32_t p_node, TestHold &r_hold) const {
		if (p_node >= uint32_t(nodes.size())) { return false; }
		const Node &n = nodes[p_node];
		r_hold.leases = n.leases;
		r_hold.sibling_leases = n.sibling_leases;
		r_hold.other_leases = n.other_leases;
		r_hold.draw_holds = n.draw_holds;
		r_hold.last_drawn_frame = n.last_drawn_frame;
		r_hold.drawn_this_frame = n.protected_frame == current_frame;
		r_hold.edit_hold = n.edit_hold;
		r_hold.pinned_root = cfg.pin_root && p_node == 0;
		return true;
	}
#endif
	uint32_t pages_for(uint32_t p_node) const { return p_node < uint32_t(nodes.size()) ? nodes[p_node].pages : 0; }
	// 1 per node = RESIDENT. Copy-on-write shared with the selector's snapshot.
	const Vector<uint8_t> &resident_mask() const { return mask; }
	Stats stats() const;
	// True when the root can never become resident (permanent failure): the view is FAILED, not LOADING.
	bool root_permanently_failed() const;
	bool permanently_failed(uint32_t p_node) const { return nodes[p_node].state == FAILED && nodes[p_node].failures >= cfg.max_failures; }
	// The coarsest cut of the whole world: the root, or in an edited world, whose root is stale, the fresh nodes right below stale ones.
	bool is_base(uint32_t p_node) const { return !nodes[p_node].stale && (p_node == 0 || nodes[nodes[p_node].parent].stale); }
	uint32_t node_count() const { return nodes.size(); }
	uint64_t world_generation() const { return world_gen; }
	uint64_t device_generation() const { return device_gen; }
	const Config &config() const { return cfg; }

private:
	struct Node {
		State state = ABSENT;
		uint32_t parent = UINT32_MAX;
		uint32_t height = 0;
		uint32_t pages = 0;
		Vector<uint32_t> page_list;
		uint32_t pt_base = 0;
		uint64_t alloc_key = 0; // Unique per allocation, so a retiring run is never confused with a new one.
		uint64_t request_generation = 0; // Bootstrap may reserve a generation before issuing its ticket.
		uint64_t last_drawn_frame = 0;
		// Last frame this node was a child of a refined node (a strict ancestor of a drawn node), visible or not. Its
		// parent can only stay refined while it is resident, so eviction ranks it as recently used (see evict_for()).
		uint64_t last_needed_frame = 0;
		uint64_t refined_frame = UINT64_MAX; // == current_frame once protect_drawn() walked it as an ancestor.
		uint64_t last_demand_frame = 0;
		uint64_t protected_frame = UINT64_MAX; // == current_frame while protected.
		// Owner-thread transition leases are independent of the non-revocable drawn stamp above. leases and
		// sibling_leases belong to the current owner; other_* are the sums over the owners that are not current (ADR A7a).
		uint32_t leases = 0, sibling_leases = 0;
		uint32_t other_leases = 0, other_sibling_leases = 0;
		uint32_t draw_holds = 0; // ADR A7a: owners whose latest drawn cut holds this node (itself or a drawn descendant).
		uint32_t first_child = UINT32_MAX, next_sibling = UINT32_MAX;
		uint32_t offered_group = UINT32_MAX, next_demand = UINT32_MAX;
		bool offered_keep = false;
		bool bootstrap_sibling = false;
		uint64_t abandoned_generation = 0; // One unconsumed abandoned completion per node, independent of the 256 report entries.
		// Observational marks only: never read by protection, selection, allocation or admission decisions.
		uint64_t observed_cut_frame = UINT64_MAX;
		uint64_t observed_transition_frame = UINT64_MAX; // This parent has a missing demanded child.
		uint64_t retry_after_frame = 0;
		uint64_t demand_pass = 0; // request() pass that last listed this node (duplicate demand is one demand).
		uint32_t failures = 0;
		uint32_t retry_later_failures = 0;
		FailureClass last_failure_class = FAILURE_PERMANENT;
		// Package F1.
		bool stale = false; // Ancestor of an edited leaf: never requested, never drawn, not protected, not pinned.
		bool edit_hold = false; // Replacement child of a staged edit: protected until the edit commits or is cancelled.
		enum ShadowState : uint8_t { SHADOW_NONE = 0, SHADOW_LOADING, SHADOW_PACKED, SHADOW_READY, SHADOW_FAILED };
		ShadowState shadow_state = SHADOW_NONE;
		uint64_t shadow_key = 0;
		Vector<uint32_t> shadow_page_list;
		uint32_t shadow_pt_base = 0;
		uint32_t shadow_pages = 0;
		uint64_t shadow_generation = 0;
	};
	struct Retiring {
		uint64_t alloc_key = 0;
		Vector<uint32_t> page_list;
		uint32_t pt_base = 0;
		uint32_t pages = 0;
		uint64_t retire_frame = 0;
	};

	Vector<Node> nodes;
	Vector<uint8_t> mask;
	Config cfg;
	HlodPagePool allocator;
	LocalVector<Retiring> retiring;
	LocalVector<uint32_t> candidates; // Eviction scratch.
	LocalVector<uint32_t> evicted_log;
	uint64_t world_gen = 0, device_gen = 0;
	uint64_t current_frame = 0;
	uint64_t request_serial = 0, alloc_serial = 0;
	uint32_t requests_this_frame = 0;
	uint32_t evictions_this_frame = 0;
	uint32_t pages_retiring = 0;
	Stats totals;
	// All preallocated by reset(), confined to the residency owner thread. Workers never access these
	// fields; the streamer copies diagnostics on that same thread, alongside its existing stats.
	struct Group {
		TransitionGroup descriptor;
		uint64_t offered_pass = 0;
		uint64_t blocked_signature = 0;
		uint32_t head = UINT32_MAX, tail = UINT32_MAX;
		bool active = false, suppressed = false, coarse_blocked = false;
		// #1654: first frame of the current placement wait that retiring runs covered (UINT64_MAX: not waiting).
		uint64_t retire_wait_since = UINT64_MAX;
	};
	Vector<Group> groups;
	LocalVector<uint32_t> group_order;
	LocalVector<uint32_t> need_scratch;
	uint64_t reconciliation = 0;
	uint64_t transition_signature = 0;
	uint32_t arbitration_head = UINT32_MAX;
	// ADR A7a. The current owner's transition state lives in the fields above (groups, group_order, arbitration_head,
	// transition_signature and the per-node lease/offer fields); an owner that is not current keeps it parked in its slot.
	struct OwnerNode {
		uint64_t demand_pass = 0;
		uint32_t leases = 0, sibling_leases = 0;
		uint32_t offered_group = UINT32_MAX, next_demand = UINT32_MAX;
		bool offered_keep = false, bootstrap_sibling = false;
	};
	struct OwnerSlot {
		uint64_t key = 0;
		uint64_t last_frame = 0; // Last frame begin_owner() selected it.
		uint64_t served_frame = UINT64_MAX; // Frame of its last request() pass.
		Vector<Group> groups; // Parked while not current.
		LocalVector<uint32_t> group_order;
		uint32_t arbitration_head = UINT32_MAX;
		uint64_t transition_signature = 0;
		LocalVector<OwnerNode> parked;
		// Drawn holds stay with the slot (never swapped): the nodes of its latest drawn cut and their ancestors.
		LocalVector<uint8_t> held;
		LocalVector<uint32_t> hold_list;
		uint64_t hold_frame = UINT64_MAX;
		// Shared request cap.
		uint32_t quota = 0, blocked_need = 0, starve_streak = 0;
		uint64_t starved_total = 0, requested_total = 0;
	};
	LocalVector<OwnerSlot> owners;
	uint32_t current_owner = UINT32_MAX;
	bool legacy_shared_owners = false; // TESTS_ENABLED forcing control only; always false otherwise.
	bool make_owner_slot(OwnerSlot &r_slot, uint64_t p_key);
	void switch_owner(uint32_t p_slot);
	void release_holds(OwnerSlot &r_slot);
	void drop_owner(uint32_t p_slot); // Not the current one.
	void drop_current_owner();
	void expire_owners(uint64_t p_keep); // Drops every owner but p_keep that was not current for owner_expiry_frames.
	void release_current_transitions(); // Leases, groups and unissued reservations of the current owner; cancels nothing.
	bool shared_protection() const { return !legacy_shared_owners; }
	uint32_t owner_request_limit(uint32_t &r_window);
	void lease_group(uint32_t p_group, bool p_acquire);
	void abandon_group(uint32_t p_group, bool p_count);
	bool group_complete(uint32_t p_group) const;
	LocalVector<EvictionEvent> eviction_events; // Sized once by reset(), never grown on the frame path.
	uint32_t eviction_events_next = 0, eviction_events_count = 0;
	void record_eviction(uint32_t p_node);
	void record_allocation_refusal(uint32_t p_pages, uint32_t p_exclude_parent);
	// MF-5: counts a node's entry into the permanent-failure state (failures just reached max_failures).
	void note_permanent_failure(uint32_t p_node, bool p_retry_exhausted);
	// Package F1: the staged edit.
	bool edit_staged = false;
	uint64_t staged_revision = 0;
	uint64_t committed_revision = 0;
	LocalVector<uint32_t> staged_leaves;
	LocalVector<uint32_t> staged_splats; // Replacement payload size per staged leaf.
	LocalVector<uint32_t> staged_stale;
	uint64_t staged_frame = 0;
	bool shadow_alloc_pending = false;
	bool try_allocate_shadows(LocalVector<Ticket> &r_tickets);
	LocalVector<uint32_t> staged_required; // Replacement children, grouped by parent.
	void release_edit_state();

	uint64_t make_alloc_key(uint32_t p_node);
	void retire_run(Node &r_node);
	void release_run_now(Node &r_node);
	void release_unrequested_run(Node &r_node);
	bool ticket_current(const Ticket &p_ticket, State p_expected) const;
	bool shadow_ticket_current(const Ticket &p_ticket, Node::ShadowState p_expected) const;
	// A completion was rejected: counted as harmless when the ticket's request was cancelled in this world and
	// device generation, as real loss otherwise.
	void count_rejected_completion(const Ticket &p_ticket);
	// True once per cancelled ticket: the first late delivery consumes its window entry, so a duplicate delivery
	// of the same ticket is real loss again.
	bool consume_cancelled(const Ticket &p_ticket);
	// Records a request or shadow generation that is being killed, so its late completion is harmless.
	void note_cancelled_generation(uint64_t p_generation);
	// Request generations killed by cancel(), newest overwriting oldest. Request generations are unique per
	// reset(), so membership identifies the request. A ticket older than the window is counted as real loss
	// (fail closed). Cleared by reset().
	static constexpr uint32_t CANCELLED_WINDOW = 256;
	LocalVector<uint64_t> cancelled_generations;
	uint32_t cancelled_next = 0;
	// Evicts unprotected RESIDENT nodes (least recently drawn or needed by a refined parent, then finest level, then
	// node index) until `p_pages` pages are
	// free or pending retirement. Returns the number of evictions; bounded by evictions_per_frame.
	uint32_t evict_for(uint32_t p_pages, uint32_t p_exclude_parent);

};

// Builds the residency table input from the runtime data (node payload counts, parents, heights).
bool make_node_infos(const GaussianSplatHlodRuntimeData &p_data, Vector<NodeResidency::NodeInfo> &r_infos);

} // namespace gs_hlod_runtime

#endif
