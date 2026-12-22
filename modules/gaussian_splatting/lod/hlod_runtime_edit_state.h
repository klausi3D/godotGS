#pragma once

#include <atomic>
#include <cstdint>

// Runtime-edit parity on the HLOD route (P0, owner decisions 2026-12-19; edits on the route itself are
// docs/architecture/adr-hlod-streaming.md section 14.5 and its follow-ups). Runtime edits of a world's payload no longer make the HLOD route leave
// the world; what the route then draws is reported loudly instead:
//
//  - overlay pending: the payload carries an uncommitted runtime overlay (GaussianData::edit_state: set_runtime_*,
//    apply_brush_stroke, ...). No route draws that overlay; the HLOD route draws the base payload, as the chunk route
//    does, and the node warns once per episode. Render stats hlod_runtime_overlay_pending (worlds now) and
//    hlod_runtime_overlay_pending_total (episodes).
//  - tree stale after commit: the payload was edited in place after its tree was baked (commit_runtime_changes(), a
//    GaussianData setter), and no tree for the edit is drawn yet. A baked (v3) world keeps drawing the snapshot of the
//    tree it had (the old world) until bake_hlod() runs; a resident world without a tree whose automatic rebake was
//    refused keeps its old candidate. Never an empty world. Render stats hlod_tree_stale_after_commit (worlds now) and
//    hlod_tree_stale_after_commit_total (episodes).
//
// Process-wide, all worlds. Written by GaussianSplatWorld3D on the main thread, read by the render stats.
namespace gs_hlod_runtime_edit_state {

inline std::atomic<int64_t> &overlay_pending_worlds() {
	static std::atomic<int64_t> count{ 0 };
	return count;
}

inline std::atomic<uint64_t> &overlay_pending_total() {
	static std::atomic<uint64_t> count{ 0 };
	return count;
}

inline std::atomic<int64_t> &tree_stale_after_commit_worlds() {
	static std::atomic<int64_t> count{ 0 };
	return count;
}

inline std::atomic<uint64_t> &tree_stale_after_commit_total() {
	static std::atomic<uint64_t> count{ 0 };
	return count;
}

} // namespace gs_hlod_runtime_edit_state
