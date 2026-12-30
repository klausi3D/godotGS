#ifndef GS_HLOD_SPLIT_VIEW_CAPTURE_H
#define GS_HLOD_SPLIT_VIEW_CAPTURE_H

#ifdef TESTS_ENABLED

#include "hlod_source_counters.h"

#include "core/math/transform_3d.h"
#include "core/variant/variant.h"

#include <atomic>

namespace gs_hlod_sources {

// GS-COMBINED-1 V1. Only the test that registers two viewports pays for copying
// their A1-A3 counters. The two rows belong to one renderer and one server frame.
// No scene objects, GPU resources or script containers cross the thread boundary.
class SplitViewCapture {
public:
	struct Row {
		uint64_t viewport_id = 0;
		uint64_t buffers_id = 0;
		Transform3D camera;
		uint64_t frame_count = 0;
		uint64_t main_view_frame_count = 0;
		uint64_t sort_dispatch_frame = UINT64_MAX;
		uint32_t sort_dispatches = 0;
		String hlod_reason;
		uint32_t world_records = 0;
		uint32_t instance_records = 0;
		ViewCounters sources;
	};

private:
	std::atomic<bool> enabled{ false };
	Mutex mutex;
	uint64_t viewports[2] = {};
	uint64_t targets[2] = {};
	uint64_t server_frame = UINT64_MAX;
	Row rows[2];
	uint32_t count = 0;
	bool closed = false;

public:
	bool active() const { return enabled.load(std::memory_order_relaxed); }

	bool configure(uint64_t p_left, uint64_t p_right, uint64_t p_left_target, uint64_t p_right_target) {
		MutexLock lock(mutex);
		count = 0;
		closed = false;
		server_frame = UINT64_MAX;
		rows[0] = Row();
		rows[1] = Row();
		viewports[0] = p_left;
		viewports[1] = p_right;
		targets[0] = p_left_target;
		targets[1] = p_right_target;
		const bool valid = p_left && p_right && p_left != p_right && p_left_target && p_right_target && p_left_target != p_right_target;
		enabled.store(valid, std::memory_order_relaxed);
		return valid || (!p_left && !p_right);
	}

	// Render thread, after the route has settled this view, before the next
	// view replaces its source counters. Never repair a duplicate with a later draw.
	template <typename Fill>
	void record(uint64_t p_frame, uint64_t p_target, uint64_t p_buffers, const Fill &p_fill) {
		MutexLock lock(mutex);
		if (!active()) {
			return;
		}
		if (p_frame != server_frame) {
			server_frame = p_frame;
			count = 0;
			closed = false;
		}
		if (closed || (p_target != targets[0] && p_target != targets[1])) {
			return;
		}
		const uint64_t viewport = p_target == targets[0] ? viewports[0] : viewports[1];
		if (!p_buffers || count == 2 || (count && (rows[0].viewport_id == viewport || rows[0].buffers_id == p_buffers))) {
			closed = true;
			return;
		}
		Row &row = rows[count++];
		row.viewport_id = viewport;
		row.buffers_id = p_buffers;
		if (!p_fill(row)) {
			closed = true;
		}
	}

	// Main thread after both views. Read the shared composite ledger here:
	// another renderer may have composited into the same view after this one.
	Array take(const SplatCompositeCounter &p_composites) {
		MutexLock lock(mutex);
		Array result;
		if (closed || count != 2) {
			return result;
		}
		closed = true;
		for (const Row &row : rows) {
			Dictionary d;
			d["viewport_id"] = int64_t(row.viewport_id);
			d["server_frame"] = int64_t(server_frame);
			d["camera_transform"] = row.camera;
			d["frame_count"] = int64_t(row.frame_count);
			d["main_view_frame_count"] = int64_t(row.main_view_frame_count);
			d["sort_dispatches_frame"] = int64_t(row.sort_dispatches);
			if (row.sort_dispatch_frame != UINT64_MAX) {
				d["sort_dispatch_frame"] = int64_t(row.sort_dispatch_frame);
			}
			const int64_t composites = p_composites.count(row.buffers_id, server_frame);
			if (composites >= 0) {
				d["splat_composite_passes_frame"] = composites;
			}
			d["hlod_reason"] = row.hlod_reason;
			d["hlod_world_draw_records"] = row.world_records;
			d["hlod_instance_draw_records"] = row.instance_records;
			const ViewCounters &view = row.sources;
			d["route_skip_reason"] = view.skip_reason;
			d["world_drawn_splats"] = int64_t(view.world_drawn_splats);
			d["dropped_sources"] = view.dropped_sources;
			Array sources;
			if (view.world_records) {
				sources.push_back("world");
			}
			if (view.object_records) {
				sources.push_back("objects");
			}
			d["sort_input_sources"] = sources;
			if (view.object_splats_valid && view.row_keys.size() == view.row_drawn_splats.size()) {
				Dictionary drawn;
				for (uint32_t i = 1; i < view.row_keys.size(); ++i) {
					drawn[int64_t(view.row_keys[i])] = int64_t(view.row_drawn_splats[i]);
				}
				d["object_drawn_splats_by_instance"] = drawn;
			}
			result.push_back(d);
		}
		return result;
	}
};

} // namespace gs_hlod_sources

#endif // TESTS_ENABLED
#endif // GS_HLOD_SPLIT_VIEW_CAPTURE_H
