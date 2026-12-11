#ifndef GS_HLOD_ROUTE_EXIT_H
#define GS_HLOD_ROUTE_EXIT_H

#include <cstdint>

// PR-11a-3b-2: how a frame leaves the HLOD route's publication (renderer/resident_instance_contract_publisher.cpp). Pure, so
// the mapping is a CPU doctest ("the route exit maps every refusal to brake, refusal or route change").
//
// - A frame the route owns (a world with a snapshot and its world route, or node instances, which take the route as an
//   objects-only bundle) is drawn by the route or ends loudly: a key in hlod_reason, a counter, a warning. It never enters
//   the resident direct publisher (path (b)); resident_direct_entries counts every entry that still happens.
// - Only a frame the route does not own (a bare renderer, a world without a snapshot and without node instances, the
//   opt-out) still enters path (b), until PR-11a-3d/e deletes it.
// - The emergency brake (hlod_emergency_brake) is the exit of a route-owned frame whose publication was refused by a
//   resource (a sort, atlas or candidate allocation, a memory limit, the byte ledger) or failed twice in the same frame.
//   It keeps hlod_reason at the concrete cause, reports BRAKE_REASON_PREFIX + brake_cause_name(cause), and then holds a
//   bundle whose contract is still current, else draws the node instances through an objects-only bundle without the world
//   (owner decision 8: a stale bundle is never bound), else leaves the frame empty.
namespace gs_hlod_route_exit {

// The result of GaussianSplatRenderer::try_publish_hlod_resident_contract().
enum class Outcome : uint8_t {
	PUBLISHED, // A bundle is published for this frame (world, held, or objects-only).
	NOT_ROUTE_OWNED, // The route does not own the frame: no world route and no node instance for an objects-only bundle.
	ROUTE_REFUSED, // The route owns the frame and refused it (hlod_reason names why); the frame is empty.
	SHADOW_ROWS_REFUSED, // The shadow-row contract changed within the frame (the shadow refusal states are set).
	NO_RENDER_TARGET, // A route-owned frame without a usable render target (owner decision 9): hlod_view_no_render_target.
};

// Where the publisher sends the frame after the edit decision (Package F1 keeps its own SKIP/F-2 branch before this).
enum class Exit : uint8_t {
	DRAW_ROUTE, // The route draws.
	SHADOW_ROWS_REFUSAL, // The shadow-row refusal (nothing drawn, shadow refusal states set).
	ROUTE_EMPTY, // A route-owned frame ends empty and loud: buffers cleared, never path (b).
	PATH_B, // Not route-owned: the resident direct publisher (counted in resident_direct_entries).
};

// B3 (plan section 2.0): only the shadow checks refuse the shadow rows. A route refusal (world_layout, any key) is a shadow
// refusal only where the frame latched its shadow rows (the latched rows cannot be replaced by any other publication).
inline bool refuses_shadow_rows(Outcome p_outcome, bool p_shadow_rows_latched, bool p_shadow_colour_refused) {
	if (p_shadow_colour_refused || p_outcome == Outcome::SHADOW_ROWS_REFUSED) {
		return true;
	}
	return p_outcome != Outcome::PUBLISHED && p_shadow_rows_latched;
}

inline Exit exit_for(Outcome p_outcome) {
	switch (p_outcome) {
		case Outcome::PUBLISHED:
			return Exit::DRAW_ROUTE;
		case Outcome::NOT_ROUTE_OWNED:
			return Exit::PATH_B;
		case Outcome::SHADOW_ROWS_REFUSED:
			return Exit::SHADOW_ROWS_REFUSAL;
		case Outcome::ROUTE_REFUSED:
		case Outcome::NO_RENDER_TARGET:
			return Exit::ROUTE_EMPTY;
	}
	return Exit::ROUTE_EMPTY; // Unreachable; a new outcome is route-owned until it says otherwise.
}

// The causes of the emergency brake. The concrete hlod_reason stays as the site set it (some are composed at run time);
// the cause is the stable category reported in hlod_emergency_brake_reason and owned in docs/reference/hlod_refusal_owners.json.
enum class BrakeCause : uint8_t {
	SORT_ALLOCATION_FAILED,
	RESOURCE_LEDGER_UNAVAILABLE,
	EXISTING_ATLAS_LIMIT,
	STREAM_ATLAS_NO_LEDGER_SHARE,
	CANDIDATE_MEMORY_LIMIT,
	EDIT_REQUIRES_STREAMED_ROUTE,
	CANDIDATE_ALLOCATION_FAILED,
	CANDIDATE_READINESS_OR_MEMORY_FAILED,
	PUBLICATION_FAILED,
	ROWS_UNAVAILABLE,
	SNAPSHOT_NO_LONGER_CURRENT,
	SAME_FRAME_REBUILD_FAILED,
	// PR-11a-3c4 (C-B3): the route-owned bytes exceed G at publication. Held only while the route's live bytes fit G (the
	// excess is bytes the device has not yet freed); a route over G itself is not held (objects-only).
	FRAME_OVER_BUDGET,
	COUNT,
};

static constexpr const char *BRAKE_REASON_PREFIX = "hlod_emergency_brake:";

// Derived by tests/ci/test_hlod_refusal_table.py (source hlod_emergency_brake_cause): every return is a string literal.
inline const char *brake_cause_name(BrakeCause p_cause) {
	switch (p_cause) {
		case BrakeCause::SORT_ALLOCATION_FAILED:
			return "sort_allocation_failed";
		case BrakeCause::RESOURCE_LEDGER_UNAVAILABLE:
			return "resource_ledger_unavailable";
		case BrakeCause::EXISTING_ATLAS_LIMIT:
			return "existing_atlas_limit";
		case BrakeCause::STREAM_ATLAS_NO_LEDGER_SHARE:
			return "stream_atlas_no_ledger_share";
		case BrakeCause::CANDIDATE_MEMORY_LIMIT:
			return "candidate_memory_limit";
		case BrakeCause::EDIT_REQUIRES_STREAMED_ROUTE:
			return "edit_requires_streamed_route";
		case BrakeCause::CANDIDATE_ALLOCATION_FAILED:
			return "candidate_allocation_failed";
		case BrakeCause::CANDIDATE_READINESS_OR_MEMORY_FAILED:
			return "candidate_readiness_or_memory_failed";
		case BrakeCause::PUBLICATION_FAILED:
			return "publication_failed";
		case BrakeCause::ROWS_UNAVAILABLE:
			return "rows_unavailable";
		case BrakeCause::SNAPSHOT_NO_LONGER_CURRENT:
			return "snapshot_no_longer_current";
		case BrakeCause::SAME_FRAME_REBUILD_FAILED:
			return "same_frame_rebuild_failed";
		case BrakeCause::FRAME_OVER_BUDGET:
			return "frame_over_budget";
		case BrakeCause::COUNT:
			break;
	}
	return nullptr;
}

// What the brake did with the frame (render stat hlod_emergency_brake_action).
enum class BrakeAction : uint8_t {
	NONE,
	HELD, // A bundle whose contract is still current stays published.
	OBJECTS_ONLY, // The node instances draw through an objects-only bundle without the world.
	EMPTY, // Nothing is drawn.
};

inline const char *brake_action_name(BrakeAction p_action) {
	switch (p_action) {
		case BrakeAction::NONE:
			return "none";
		case BrakeAction::HELD:
			return "held";
		case BrakeAction::OBJECTS_ONLY:
			return "objects_only";
		case BrakeAction::EMPTY:
			return "empty";
	}
	return "none";
}

// The brake's choice, given what is still possible: hold first (owner decision 8 allows it only for a current contract),
// then the node instances without the world (never for a world with committed edits: Package F1's F-2 branch draws those),
// else empty.
inline BrakeAction brake_action(bool p_contract_current, bool p_node_instances, bool p_edit_committed) {
	if (p_contract_current) {
		return BrakeAction::HELD;
	}
	if (p_node_instances && !p_edit_committed) {
		return BrakeAction::OBJECTS_ONLY;
	}
	return BrakeAction::EMPTY;
}

} // namespace gs_hlod_route_exit

#endif // GS_HLOD_ROUTE_EXIT_H
