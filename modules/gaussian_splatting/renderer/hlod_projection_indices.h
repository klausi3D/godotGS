#ifndef GS_HLOD_PROJECTION_INDICES_H
#define GS_HLOD_PROJECTION_INDICES_H

#include "hlod_world_instances.h"

namespace gs_hlod_bundle {

// The packed payload stores the invocation index, not the atlas index.
// A world cut visits each record at most once, but two rows can draw the
// same asset. Bound those visits before pricing scratch and again at draw.
// Keep the existing atlas ceiling even if the draw itself is smaller.
inline bool packed_projection_indices_fit(uint32_t p_atlas, uint32_t p_draw_bound, const InstanceRegion &p_region) {
	if (p_atlas > UINT16_MAX || p_region.records > p_atlas) {
		return false;
	}
	const uint64_t other_records = p_atlas - p_region.records;
	return p_draw_bound <= UINT16_MAX || p_region.row_splats <= UINT16_MAX - other_records;
}

} // namespace gs_hlod_bundle

#endif // GS_HLOD_PROJECTION_INDICES_H
