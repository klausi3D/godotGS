#ifndef GS_HLOD_VIEW_TEXTURE_COSTS_H
#define GS_HLOD_VIEW_TEXTURE_COSTS_H

#include "core/math/vector2i.h"
#include "servers/rendering/rendering_device.h"

namespace gs_hlod_budget {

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
