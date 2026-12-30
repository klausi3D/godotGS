#ifndef GS_HLOD_VIEW_TEXTURE_COSTS_H
#define GS_HLOD_VIEW_TEXTURE_COSTS_H

#include "core/math/vector2i.h"
#include "servers/rendering/rendering_device.h"

namespace gs_hlod_budget {

// The two sizes of a view. What is allocated, priced, compared with the grid or remembered for a retry goes by `allocated`; `drawn` is what
// the view rasters, selects its detail for and composites. Both are set by view_extent() alone, once for each provisioned view.
struct ViewExtent {
	Vector2i drawn;
	Vector2i allocated; // In neither direction smaller than `drawn`.
	// The grid for a frame of `p_drawn` pixels. A frame this extent was not made for gets a grid of its own size.
	Vector2i grid_for(const Vector2i &p_drawn) const { return p_drawn == drawn ? allocated : p_drawn; }
};
// A view that fits in both directions into the grid that is held draws into a part of it: nothing is allocated, and nothing that is priced
// by the size changes. So a resolution that goes down and up again costs no memory and no pool. `p_give_back`: a grid of its own instead.
inline ViewExtent view_extent(const Vector2i &p_requested, const Vector2i &p_held, bool p_give_back) {
	const bool fits = p_requested.x > 0 && p_requested.y > 0 && p_held.x >= p_requested.x && p_held.y >= p_requested.y;
	return { p_requested, fits && !p_give_back ? p_held : p_requested };
}
// How long a grid outlasts the last view that filled it.
static constexpr uint64_t GRID_KEEP_USEC = 10000000;
// Never while a view of this frame or the last one fills it. At once when the world has room only without it. Otherwise after a while, if
// it is worth it: the smaller grid fits beside it, or the view lacks pages, which only the larger grid's room can give it, and the pool
// could not give way for the smaller grid first (provision_hlod_route_frame). Without a need tidying up is not worth it.
inline bool gives_grid_back(bool p_filled_lately, uint64_t p_unfilled_usec, bool p_worth_it, bool p_in_the_way) {
	return !p_filled_lately && (p_in_the_way || (p_unfilled_usec > GRID_KEEP_USEC && p_worth_it));
}

// One local grid always creates the same five render targets for an output format.
// The compositor normalizes its destination to a 2D scratch texture. Keep the two
// remaining image flags in the key too. No entry owns GPU resources.
struct ViewTextureLayout {
	uint64_t device = 0;
	Vector2i extent;
	RD::DataFormat output = RD::DATA_FORMAT_MAX;
	RD::DataFormat destination = RD::DATA_FORMAT_MAX;
	bool resolve = false;
	bool discardable = false;

	bool valid() const {
		return device != 0 && extent.x > 0 && extent.y > 0 && output != RD::DATA_FORMAT_MAX && destination != RD::DATA_FORMAT_MAX;
	}
	bool operator==(const ViewTextureLayout &p_other) const {
		return device == p_other.device && extent == p_other.extent && output == p_other.output &&
				destination == p_other.destination && resolve == p_other.resolve && discardable == p_other.discardable;
	}
};

class ViewTextureCosts {
	struct Sample {
		ViewTextureLayout layout;
		uint64_t grid = 0;
		uint64_t scratch = 0;
	};
	static constexpr uint32_t CAPACITY = 8;
	Sample samples[CAPACITY];
	uint32_t next = 0;

public:
	void record(const ViewTextureLayout &p_layout, uint64_t p_grid, uint64_t p_scratch) {
		if (!p_layout.valid() || !p_grid || !p_scratch) { return; }
		for (Sample &sample : samples) {
			if (sample.layout == p_layout) {
				sample.grid = MAX(sample.grid, p_grid);
				sample.scratch = MAX(sample.scratch, p_scratch);
				return;
			}
		}
		samples[next] = { p_layout, p_grid, p_scratch };
		next = (next + 1u) % CAPACITY;
	}

	// The full old grid stays in the ledger. Only a live scratch of the exact
	// requested layout can avoid a new allocation. A miss means no estimate.
	uint64_t outstanding(const ViewTextureLayout &p_layout, bool p_held) const {
		if (!p_layout.valid()) { return 0u; }
		for (const Sample &sample : samples) {
			if (sample.layout == p_layout) {
				if (p_held) { return sample.grid; }
				return sample.grid > UINT64_MAX - sample.scratch ? UINT64_MAX : sample.grid + sample.scratch;
			}
		}
		return 0u;
	}
};

} // namespace gs_hlod_budget

#endif // GS_HLOD_VIEW_TEXTURE_COSTS_H
