#pragma once

#include "core/string/ustring.h"

#include <atomic>
#include <cstdint>

// The automatic HLOD route (docs/architecture/adr-one-route-many-producers.md §4.7, maintainer decision 5,
// 2026-11-04). A GaussianSplatWorld3D whose world can carry an HLOD snapshot (an HLOD tree over a resident payload, or
// a V4 paged package) takes the HLOD route by default, together with the node instances (rows 1..N of the same bundle), with no
// project setting changed. Pure, so the routing matrix is a CPU doctest; GaussianSplatWorld3D::_register_shared_renderer()
// reads the inputs and applies the plan.
//
// - rendering/gaussian_splatting/lod/hlod_runtime_cut_enabled (default true) is the explicit opt-out. false restores
//   the routing of a WORLD from before the automatic route: no snapshot is captured, route_policy decides the backend and
//   a V4 paged world loads its payload into memory and takes the resident route (hlod_paged_requires_runtime_cut).
//   Since PR-1 of ADR one-route section 12.7 (owner decision OD-2) it no longer keeps node instances without a world cut
//   off the HLOD route: they take it as an objects-only bundle (renderer/hlod_objects_only.h).
// - rendering/gaussian_splatting/streaming/route_policy is not an opt-out. Its default is streaming, and a value set
//   equal to a default is indistinguishable from an unset one (docs/architecture/gaussian-project-settings-contract.md),
//   so "streaming" cannot mean "no HLOD". It keeps deciding the backend of every world that does not take the HLOD route.
// - Node instances do not change the decision: since PR1b they are rows of the world's HLOD bundle.
namespace gs_hlod_auto_route {

struct WorldInputs {
	bool cut_enabled = true; // lod/hlod_runtime_cut_enabled
	bool has_hlod_tree = false; // GaussianSplatWorld::has_hlod_tree()
	// GaussianSplatWorld::has_resident_gaussian_data(). A tree over a file-backed (streamable) payload - what a generic
	// ResourceSaver::save() and the world importer write for a streamable source - cannot be snapshotted (the runtime
	// cut needs the resident payload), so such a world is not an HLOD-route world. It keeps its route, but not silently
	// (N1, #1549/#1503): it reports FILE_BACKED_TREE_REASON, is counted and warned once with the way to a paged bake.
	// Loading its whole payload into memory to take the route anyway would be the unbounded full load the paged format
	// exists to avoid.
	bool resident_payload = false;
	bool paged = false; // GaussianSplatWorld::has_hlod_paged_source(), after the paged fallback load (if any) ran
	// The splats are only in a file of the old streamable format or in a plain GSQ file (a chunk payload source, no
	// payload in memory).
	bool file_backed = false;
	// The world node's global transform is one the HLOD route places the world by: rigid with a positive uniform scale
	// (gs_hlod_world_placement::transform_supported(), renderer/hlod_world_placement.h; one-route PR-8, CLN-RT03-1).
	// Non-uniform scale, shear and reflections are refused with hlod_world_transform_unsupported; the node names the remedy
	// (GaussianSplatWorld3D.bake_transform(), core/gs_world_transform_bake.h).
	bool rigid_transform = true;
	bool route_policy_streaming = true; // route_policy == streaming (the project default)
	// A setup of this world that the HLOD route never serves, known at submission (nullptr, or one of the keys of
	// GaussianSplatWorld3D::_hlod_auto_route_refusal(); owners in docs/reference/hlod_refusal_owners.json). None today:
	// painterly was the last one and is refused renderer-wide since PR-11b (OD-4a), never by the route.
	const char *domain_refusal = nullptr;
	// The node was demoted (see "Sticky demotion" below): it keeps the route it had without the automatic route until
	// it is applied again. The cause is the caller's; the plan only needs to know.
	bool demoted = false;
};

struct WorldPlan {
	bool capture_snapshot = false;
	// The submission's hlod_reason when no snapshot is captured. Empty for a world the HLOD route does not concern (the opt-out
	// set, or a payload in memory without a tree): such a world reports exactly what it reported before the automatic route.
	String reason;
};

// Prefix of the reason a world with an HLOD tree reports when the automatic route keeps it on the chunk-streaming route.
static constexpr const char *AUTO_ROUTE_UNAVAILABLE_PREFIX = "hlod_auto_route_unavailable:";
// Prefix of the reason of a demoted world (the cause follows).
static constexpr const char *AUTO_ROUTE_DEMOTED_PREFIX = "hlod_auto_route_demoted:";
// The reason of a world whose HLOD tree is over a file-backed payload (see WorldInputs::resident_payload). The world draws
// on the route it has without the tree (route_policy's), never the HLOD route; a V4 paged package of it does
// (GaussianSplatWorld.save_hlod_paged()). Counted by file_backed_tree_refusals() (render stat
// hlod_file_backed_tree_refusals_total). Spelled in plan_world() as a literal so the refusal table can derive it.
static constexpr const char *FILE_BACKED_TREE_REASON = "hlod_file_backed_tree_needs_paged_bake";

// The reason of a file-backed world without an HLOD tree. Only the chunk route draws it, and only alone. The importer turns the source
// into a V4 paged package; so do bake_hlod() followed by save_hlod_paged(), and GaussianSplatHlodAutoTree.build(). Spelled as a literal in plan_world(), as above.
static constexpr const char *FILE_BACKED_WORLD_REASON = "hlod_file_backed_world_needs_paged_package";

// Process-wide count of world submissions refused with FILE_BACKED_WORLD_REASON (render stat
// hlod_file_backed_world_refusals_total).
inline std::atomic<uint64_t> &file_backed_world_refusals() {
	static std::atomic<uint64_t> count{ 0 };
	return count;
}

// Process-wide count of world submissions refused the HLOD route with FILE_BACKED_TREE_REASON (render stat
// hlod_file_backed_tree_refusals_total). Incremented by GaussianSplatWorld3D, read by the render stats.
inline std::atomic<uint64_t> &file_backed_tree_refusals() {
	static std::atomic<uint64_t> count{ 0 };
	return count;
}

inline WorldPlan plan_world(const WorldInputs &p_in) {
	WorldPlan plan;
	if (!p_in.cut_enabled) {
		return plan;
	}
	if (p_in.file_backed && !p_in.has_hlod_tree && !p_in.resident_payload && !p_in.paged) {
		// Reported, not enforced: route_policy still decides what draws this world (FILE_BACKED_WORLD_REASON).
		plan.reason = "hlod_file_backed_world_needs_paged_package";
		return plan;
	}
	if (p_in.has_hlod_tree && !p_in.resident_payload && !p_in.paged) {
		// A tree the route cannot snapshot: loud, never silent (FILE_BACKED_TREE_REASON).
		plan.reason = "hlod_file_backed_tree_needs_paged_bake";
		return plan;
	}
	if (!(p_in.has_hlod_tree && p_in.resident_payload) && !p_in.paged) {
		return plan;
	}
	if (p_in.demoted) {
		return plan; // The caller states hlod_auto_route_demoted:<cause>; a paged world loaded its payload for it.
	}
	if (!p_in.rigid_transform) {
		plan.reason = "hlod_world_transform_unsupported";
		return plan;
	}
	// Under the default streaming policy a world whose setup the HLOD route never serves keeps the chunk route it has
	// without a snapshot: the HLOD route would fall back to a canonical resident copy, which the atlas budget thins
	// where the chunk route streams. Under route_policy = resident the world is on the resident backend either way, and
	// the HLOD publisher serves these setups with its canonical leaves and resumes the cut when they end (unchanged).
	// A paged world here could not load its payload (its own reason is already set); it has no other route.
	if (p_in.route_policy_streaming && p_in.domain_refusal != nullptr && !p_in.paged) {
		plan.reason = String(AUTO_ROUTE_UNAVAILABLE_PREFIX) + p_in.domain_refusal;
		return plan;
	}
	plan.capture_snapshot = true;
	return plan;
}

// The submission's residency hint: a captured snapshot takes the HLOD route, which runs on the resident backend;
// every other world keeps route_policy's hint.
inline bool residency_hint_resident(bool p_route_policy_streaming, bool p_snapshot_captured) {
	return p_snapshot_captured || !p_route_policy_streaming;
}

// Sticky demotion. Some refusals only appear once the world is on the route. Quantization over a tree with mixed DC
// encodings was the last one that occurs; since decision N5 such a tree packs quantized (renderer/hlod_node_pack.h,
// admit_mixed_dc()) and the publisher's refusal is not reached any more; it goes with the capture's flag at the next world
// rebuild. (Painterly, a domain that started after the submission, demoted here until PR-11b; OD-4a refuses it
// renderer-wide and it never moves a world off the route.) Where the world has a canonical copy
// that serves the frame (a whole-tree resident bundle) the publisher's own fallback draws it. Where it has none (a
// streamed or paged world), or where that copy is a resident one the atlas budget thins (a world too large for its whole
// tree), the world would draw less than without the automatic route. Such a refusal demotes the world: the renderer asks
// once, the node resubmits it without a snapshot (a paged world loads its payload into memory, within
// lod/hlod_paged_materialize_ram_budget_mb; over it the node refuses the demotion and the world keeps this route), and it
// stays on that route until it is applied again. A view the route does not serve (orthographic, multi-view/XR) never
// demotes: see RefusalInputs::view_only. Re-promotion is a follow-up. A request belongs to the snapshot that was refused: the
// director queues it only while that snapshot is still the world's submitted one, and the node accepts it only for the
// submission generation the callback was bound to, so a set_world()/apply_world() in between makes it stale.
enum class RefusalStage {
	FRAME, // a per-view refusal in prepare_hlod_frame()
	PUBLISH, // a refusal while the bundle is published (try_publish_hlod_resident_contract())
};

struct RefusalInputs {
	RefusalStage stage = RefusalStage::FRAME;
	const char *reason = nullptr;
	bool main_view = true; // FRAME: the pass is the camera's main view (shadow and manual passes never demote)
	// The world has no canonical copy that serves the frame: it streams (FRAME), or it is paged or too large for its
	// whole tree (PUBLISH).
	bool no_canonical_copy = false;
	bool committed_edit = false; // an edited world is served by the streamer only; it is never demoted to unedited data
	// FRAME: the refusal is a property of this view (orthographic, multi-view/XR, no render target), not of the world's
	// setup. MF-1 (production review 2026-11-25): such a refusal never demotes. Demoting for one view moved the world off
	// the HLOD route for every view until apply_world(), and loaded a paged world's whole payload into memory. The refused
	// view draws no world splats, loudly (hlod_reason, hlod_last_refusal_reason, hlod_refused_views, a warning); the other
	// views keep the route. Serving these views on the route itself is follow-up F5.
	bool view_only = false;
};

// The cause to demote for, or nullptr.
inline const char *demotion_cause(const RefusalInputs &p_in) {
	if (p_in.reason == nullptr || p_in.committed_edit) {
		return nullptr;
	}
	const String reason = p_in.reason;
	if (reason == "hlod_quantized_mixed_dc_node") {
		// Only for a snapshot that did not pass admit_mixed_dc(): the canonical copy is the resident one, which a paged world does
		// not have and a large world gets thinned. master quantizes it on the chunk route or loads it into memory.
		return p_in.stage == RefusalStage::PUBLISH ? "quantized_mixed_dc_node" : nullptr;
	}
	if (!p_in.no_canonical_copy) {
		return nullptr;
	}
	if (p_in.stage == RefusalStage::FRAME) {
		if (!p_in.main_view) {
			return nullptr;
		}
		// unsupported_view_or_material is a property of the view (orthographic, multi-view/XR, no render target) since
		// PR-11b removed painterly from that gate: a view never demotes (MF-1).
		return nullptr;
	}
	// PUBLISH: GaussianSplatRenderer::hlod_streaming_unsupported_reason() keys.
	if (reason == "unsupported_instance_transform_domain") { return "unsupported_instance_transform_domain"; }
	return nullptr;
}

// One demotion request per submitted snapshot: the first refusal asks, later frames do not ask again. A new snapshot
// (the world applied again, or replaced) re-arms it (install_snapshot()).
struct DemotionLatch {
	bool requested = false;
	String cause;
	bool request(const char *p_cause) {
		if (requested || p_cause == nullptr) {
			return false;
		}
		requested = true;
		cause = p_cause;
		return true;
	}
	void rearm() {
		requested = false;
		cause = String();
	}
};

// The renderer installs a submitted snapshot into r_held. The comparison with the held snapshot is the only way to see a
// replacement, so it runs here, before r_held is overwritten: a different, valid snapshot re-arms the latch (a demoted
// world resubmits without one, which keeps the latch and its cause). Returns whether the snapshot changed. Templated on
// the reference type so that the order is a CPU doctest.
template <typename TSnapshotRef>
inline bool install_snapshot(TSnapshotRef &r_held, const TSnapshotRef &p_next, DemotionLatch &r_latch) {
	const bool changed = r_held != p_next;
	if (changed && p_next.is_valid()) {
		r_latch.rearm();
	}
	r_held = p_next;
	return changed;
}

} // namespace gs_hlod_auto_route
