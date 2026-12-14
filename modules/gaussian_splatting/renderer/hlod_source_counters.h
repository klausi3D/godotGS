#ifndef GS_HLOD_SOURCE_COUNTERS_H
#define GS_HLOD_SOURCE_COUNTERS_H

// #1313 (GS-COMBINED-1 A1-A3, docs/architecture/adr-one-route-many-producers.md section 9): per-source counters of one main
// view on the HLOD route. They are read from the draw list the route actually uploaded for that view (the list the one depth
// sort and the raster consume), never from what the selection or the admission intended. A view the route refused publishes
// its refusal key and zero drawn splats, so a missing source can never read as drawn.
//
// The splat composite count (A2: "no second splat composite pass") is process-wide: it counts every executed splat
// composite per viewport and server frame, whichever renderer issued it, so a second producer compositing into the same
// view is visible to the renderer whose stats are read.
//
// Pure (no RenderingDevice) apart from the composite counter's mutex, so the counting rules are CPU doctests
// (tests/test_hlod_source_counters.h); the GPU cases (tests/test_hlod_present_target_gpu.cpp) show them moving with a scene.

#include "core/os/mutex.h"
#include "core/string/ustring.h"
#include "core/templates/hash_map.h"
#include "core/templates/local_vector.h"
#include "gaussian_gpu_layout.h"

#include <cstdint>

namespace gs_hlod_sources {

// Counts the splats each object row submitted in an uploaded draw list. p_draws[p_first, p_first + p_count) are the object
// records (DrawnNodeGPU::instance_id = row, chunk_id = p_world_nodes + region chunk); p_chunk_splats(k) is region chunk k's
// payload splat count (the ChunkMetaGPU the GPU reads). r_row_splats is resized to p_rows and zeroed first, so a row the list
// does not name reads 0 (not drawn), never absent. Returns false, with r_row_splats cleared, when a record names a row or a
// chunk outside the bundle: the list then cannot be attributed and nothing is published (fail closed).
template <typename TChunkSplats>
inline bool count_object_drawn_splats(const DrawnNodeGPU *p_draws, uint32_t p_first, uint32_t p_count, uint32_t p_world_nodes,
		uint32_t p_region_chunks, uint32_t p_rows, const TChunkSplats &p_chunk_splats, LocalVector<uint64_t> &r_row_splats) {
	r_row_splats.resize(p_rows);
	for (uint32_t row = 0; row < p_rows; ++row) {
		r_row_splats[row] = 0;
	}
	for (uint32_t i = 0; i < p_count; ++i) {
		const DrawnNodeGPU &draw = p_draws[p_first + i];
		// Row 0 is the world's row: an object record never names it.
		if (draw.instance_id == 0 || draw.instance_id >= p_rows || draw.chunk_id < p_world_nodes ||
				draw.chunk_id - p_world_nodes >= p_region_chunks) {
			r_row_splats.clear();
			return false;
		}
		r_row_splats[draw.instance_id] += uint64_t(p_chunk_splats(draw.chunk_id - p_world_nodes));
	}
	return true;
}

// One main view's counters, as the route left them for that view.
struct ViewCounters {
	// hlod_main_view_sequence of the view these describe; 0 = no main view reached the route yet.
	uint64_t main_view_sequence = 0;
	// "none" when the view drew; otherwise the key it was refused with (hlod_reason of that view), or NOT_COMPOSITED.
	String skip_reason;
	// Splats of the world records in the uploaded list (sum of the drawn nodes' payloads).
	uint64_t world_drawn_splats = 0;
	uint32_t world_records = 0;
	uint32_t object_records = 0;
	// Per object row (row 0 = the world's row, unused); valid only when object_splats_valid.
	LocalVector<uint64_t> row_drawn_splats;
	// The instance key (the node's ObjectID) of each row, as of the uploaded list.
	LocalVector<uint64_t> row_keys;
	bool object_splats_valid = false;
	// Sources this view was given that drew nothing in it: objects the budget rule refused and unprepared_objects, plus on
	// a refused or lost view the world (when present) and every visible object that view did not draw.
	uint32_t dropped_sources = 0;
	// The scene's visible objects in this view's frustum that the prepared bundle has no row for (refused at registration,
	// held out by a pending rebuild, refused by the sort identity): no later step of the view can see them.
	uint32_t unprepared_objects = 0;
	// Every producer the view was given before any of them was tested against it (an incomplete view drops them all).
	uint32_t submitted_sources = 0;
	// The view's splat image was composited into its viewport.
	bool composited = false;

	static constexpr const char *INCOMPLETE = "hlod_view_incomplete";
	static constexpr const char *NOT_COMPOSITED = "hlod_view_not_composited";

	void begin(uint64_t p_main_view_sequence, uint32_t p_submitted_sources = 0, uint32_t p_unprepared_objects = 0) {
		main_view_sequence = p_main_view_sequence;
		submitted_sources = p_submitted_sources;
		unprepared_objects = p_unprepared_objects;
		composited = false;
		// Until the route draws or refuses this view, it is reported as not drawn (never as "none").
		skip_reason = INCOMPLETE;
		world_drawn_splats = 0;
		world_records = object_records = 0;
		row_drawn_splats.clear();
		row_keys.clear();
		object_splats_valid = false;
		dropped_sources = 0;
	}

	// The uploaded list did not reach the viewport: its producers are dropped and nothing of it reads as drawn. The first
	// cause stays the skip reason. A second call finds no record and changes nothing, so no producer counts twice.
	void lose_drawn(const String &p_reason) {
		if (world_records > 0) {
			++dropped_sources;
		}
		if (object_records > 0) {
			uint32_t objects = 0;
			for (uint32_t row = 1; row < row_drawn_splats.size(); ++row) {
				objects += row_drawn_splats[row] > 0 ? 1u : 0u;
				row_drawn_splats[row] = 0;
			}
			// A list that could not be attributed to its rows: every row counts (fail closed).
			dropped_sources += object_splats_valid ? objects : MAX(row_keys.size(), 2u) - 1u;
		}
		world_drawn_splats = 0;
		world_records = object_records = 0;
		if (skip_reason == "none") {
			skip_reason = p_reason;
		}
	}

	// The end of the main view, whatever exit it took: the one place every loss after the list's upload ends up.
	void settle() {
		if (skip_reason == INCOMPLETE) {
			world_drawn_splats = 0;
			world_records = object_records = 0;
			row_drawn_splats.clear();
			object_splats_valid = false;
			dropped_sources = submitted_sources + unprepared_objects;
		} else if (!composited && (world_records > 0 || object_records > 0)) {
			lose_drawn(NOT_COMPOSITED);
		}
	}
};

// The splat composites executed per (viewport, server frame). The last FRAMES server frames are held, so a reader one or two
// frames late still finds its frame. A view registers itself when it starts (observe), so one that composites nothing reads 0;
// a viewport not seen in that frame, and an older frame, read as unknown (-1), never as 0.
// Server frame numbers start again with a new RenderingServer, so a slot can hold entries of an earlier one under the same
// number. They cannot pass for a current view: the key is the viewport's ObjectID, which is never used twice.
class SplatCompositeCounter {
public:
	static constexpr uint32_t FRAMES = 8;

private:
	struct Slot {
		uint64_t frame = UINT64_MAX;
		HashMap<uint64_t, uint32_t> counts;
	};
	mutable Mutex mutex;
	Slot slots[FRAMES];

	void _add(uint64_t p_viewport, uint64_t p_frame, uint32_t p_composites) {
		MutexLock lock(mutex);
		Slot &slot = slots[p_frame % FRAMES];
		if (slot.frame != p_frame) {
			slot.frame = p_frame;
			slot.counts.clear();
		}
		uint32_t *count = slot.counts.getptr(p_viewport);
		if (count) {
			*count += p_composites;
		} else {
			slot.counts.insert(p_viewport, p_composites);
		}
	}

public:
	// A main view of p_viewport starts in p_frame. Keeps what earlier views of the frame already counted.
	void observe(uint64_t p_viewport, uint64_t p_frame) { _add(p_viewport, p_frame, 0u); }
	void note(uint64_t p_viewport, uint64_t p_frame) { _add(p_viewport, p_frame, 1u); }
	// Composites into p_viewport during p_frame; -1 when the viewport was not seen in it or the frame is no longer held.
	int64_t count(uint64_t p_viewport, uint64_t p_frame) const {
		MutexLock lock(mutex);
		const Slot &slot = slots[p_frame % FRAMES];
		if (slot.frame != p_frame) {
			return -1;
		}
		const uint32_t *count = slot.counts.getptr(p_viewport);
		return count ? int64_t(*count) : -1;
	}
};

inline SplatCompositeCounter &splat_composites() {
	static SplatCompositeCounter counter;
	return counter;
}

// L3 (GR-08): lights the scene had that the splat lighting did not bind. Without a cluster the raster binds at most
// p_max_omni / p_max_spot lights (TileRenderer::MAX_OMNI_LIGHTS / MAX_SPOT_LIGHTS); the clustered path binds every light
// the engine clustered.
inline uint32_t lights_dropped(uint32_t p_scene_omni, uint32_t p_bound_omni, uint32_t p_scene_spot, uint32_t p_bound_spot) {
	return (p_scene_omni > p_bound_omni ? p_scene_omni - p_bound_omni : 0u) +
			(p_scene_spot > p_bound_spot ? p_scene_spot - p_bound_spot : 0u);
}

} // namespace gs_hlod_sources

#endif // GS_HLOD_SOURCE_COUNTERS_H
