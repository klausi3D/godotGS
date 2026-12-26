#pragma once

#include <atomic>
#include <cstdint>

// What the HLOD route draws of a world whose splats a game edits (GaussianData in memory). The world never leaves the route
// for it and is never empty; where the picture lacks the edit, these counters say so. For all worlds of the process: written by
// GaussianSplatWorld3D on the main thread, read by the render stats.
//
//  - uncommitted: the splats have edits that no route draws yet (set_runtime_*, apply_brush_stroke()), until
//    commit_runtime_changes() or revert_runtime_changes().
//  - outdated: the splats changed after the drawn tree was baked. A small world without a tree of its own gets a new one from a
//    worker (lod/hlod_resident_auto_tree.h, BackgroundBuild) and stays outdated only when that is refused. A world with a baked
//    tree stays outdated until bake_hlod().
namespace gs_hlod_runtime_edit_state {

struct Count {
	std::atomic<int64_t> now{ 0 }; // worlds
	std::atomic<uint64_t> total{ 0 }; // how often a world got there
	void set(bool &r_counted, bool p_value) {
		if (r_counted != p_value) {
			r_counted = p_value;
			now.fetch_add(p_value ? 1 : -1, std::memory_order_relaxed);
			total.fetch_add(p_value ? 1 : 0, std::memory_order_relaxed);
		}
	}
};

inline Count uncommitted;
inline Count outdated;
// How long the last world that caught up was outdated: from the first frame that saw the edit until its new tree was submitted.
inline std::atomic<uint64_t> last_outdated_usec{ 0 };

} // namespace gs_hlod_runtime_edit_state
