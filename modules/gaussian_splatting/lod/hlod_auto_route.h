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
// There is no opt-out (one-route PR-13, C1c). A world that does not take the route is in memory without a tree, and drawn from
// there while no node instance is visible, or it is refused by name below.
// - Node instances do not change the decision: since PR1b they are rows of the world's HLOD bundle.
namespace gs_hlod_auto_route {

struct WorldInputs {
	bool import_failed = false; // The world is empty because its import failed.
	bool has_hlod_tree = false; // GaussianSplatWorld::has_hlod_tree()
	// GaussianSplatWorld::has_resident_gaussian_data(). A tree over a file-backed (streamable) payload - what a generic
	// ResourceSaver::save() and the world importer write for a streamable source - cannot be snapshotted (the runtime
	// cut needs the resident payload), so such a world is not an HLOD-route world. It keeps its route, but not silently
	// (N1, #1549/#1503): it reports FILE_BACKED_TREE_REASON, is counted and warned once with the way to a paged bake.
	// Loading its whole payload into memory to take the route anyway would be the unbounded full load the paged format
	// exists to avoid.
	bool resident_payload = false;
	bool paged = false; // GaussianSplatWorld::has_hlod_paged_source()
	// The splats are only in a file of the old streamable format or in a plain GSQ file (a chunk payload source, no
	// payload in memory).
	bool file_backed = false;
	// The world node's global transform is one the HLOD route places the world by: rigid with a positive uniform scale
	// (gs_hlod_world_placement::transform_supported(), renderer/hlod_world_placement.h; one-route PR-8, CLN-RT03-1).
	// Non-uniform scale, shear and reflections are refused with hlod_world_transform_unsupported; the node names the remedy
	// (GaussianSplatWorld3D.bake_transform(), core/gs_world_transform_bake.h).
	bool rigid_transform = true;
};

struct WorldPlan {
	bool capture_snapshot = false;
	// The submission's hlod_reason when no snapshot is captured. Empty for a world the HLOD route does not concern (a payload
	// in memory without a tree): such a world reports exactly what it reported before the automatic route.
	String reason;
};

// The reason of a world whose HLOD tree is over a file-backed payload (see WorldInputs::resident_payload). The world is
// not drawn; a V4 paged package of it takes the HLOD route
// (GaussianSplatWorld.save_hlod_paged()). Counted by file_backed_tree_refusals() (render stat
// hlod_file_backed_tree_refusals_total). Spelled in plan_world() as a literal so the refusal table can derive it.
static constexpr const char *FILE_BACKED_TREE_REASON = "hlod_file_backed_tree_needs_paged_bake";

// The reason of a file-backed world without an HLOD tree. It is not drawn. The importer turns the source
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

// The reason of the empty world that stands for a failed import (lod/hlod_world_route_check.h). Spelled as a literal in
// plan_world(), as above.
static constexpr const char *IMPORT_FAILED_REASON = "hlod_world_import_failed";

inline WorldPlan plan_world(const WorldInputs &p_in) {
	WorldPlan plan;
	if (p_in.import_failed) {
		// IMPORT_FAILED_REASON
		plan.reason = "hlod_world_import_failed";
		return plan;
	}
	// The splats are only in a file of the old format: nothing draws them, whether the cut runs or not. Loud, never silent.
	if (p_in.file_backed && !p_in.has_hlod_tree && !p_in.resident_payload && !p_in.paged) {
		// FILE_BACKED_WORLD_REASON
		plan.reason = "hlod_file_backed_world_needs_paged_package";
		return plan;
	}
	if (p_in.has_hlod_tree && !p_in.resident_payload && !p_in.paged) {
		// FILE_BACKED_TREE_REASON
		plan.reason = "hlod_file_backed_tree_needs_paged_bake";
		return plan;
	}
	if (!(p_in.has_hlod_tree && p_in.resident_payload) && !p_in.paged) {
		return plan;
	}
	if (!p_in.rigid_transform) {
		plan.reason = "hlod_world_transform_unsupported";
		return plan;
	}
	plan.capture_snapshot = true;
	return plan;
}

} // namespace gs_hlod_auto_route
