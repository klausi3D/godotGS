#ifndef GS_HLOD_POOL_RESIZE_H
#define GS_HLOD_POOL_RESIZE_H

#include "hlod_budget_classes.h"

namespace gs_hlod_budget {

inline Classes pool_classes_for_view(ClassInputs p_inputs, uint64_t p_grid, uint64_t p_pixels, uint32_t p_seed) {
	p_inputs.view_bytes = p_grid;
	p_inputs.view_pixels = p_pixels;
	p_inputs.overlap_records = p_seed;
	return budget_classes(p_inputs);
}

// The first possible overlap growth is a request for seed + 1 records. Price
// its padded capacity once, bounded by the same R_F ceiling as the admission.
// This sets a target for the settled pool. Whether a replacement fits alongside
// retiring storage is decided by the live ledger at the actual growth.
inline uint64_t pool_growth_target(const Classes &p_classes, uint32_t p_padded) {
	if (p_padded <= p_classes.inputs.overlap_records) { return 0u; }
	ClassInputs grown = p_classes.inputs;
	grown.overlap_records = p_padded;
	const uint64_t target = budget_classes(grown).overlap;
	return target - MIN(target, p_classes.overlap);
}

inline uint64_t frame_class_reserve(const Classes &p_classes, uint64_t p_region_atlas_bytes,
		uint64_t p_stride, uint32_t p_page_splats, uint64_t p_page_bookkeeping_bytes,
		uint64_t p_growth_target, uint64_t p_root_pages) {
	const uint64_t page_cost = sat_add(sat_mul(p_page_splats, p_stride + p_classes.inputs.scratch_bytes_per_record), p_page_bookkeeping_bytes);
	const uint64_t mandatory = sat_mul(p_root_pages, page_cost);
	const uint64_t optional = p_classes.w - MIN(p_classes.w, mandatory);
	const uint64_t world = p_classes.w - MIN(p_growth_target, optional);
	const uint64_t pool_atlas = sat_mul(sat_mul(world / MAX<uint64_t>(1u, page_cost), p_page_splats), p_stride);
	return p_classes.g - MIN(sat_add(pool_atlas, p_region_atlas_bytes), p_classes.g);
}

} // namespace gs_hlod_budget

#endif // GS_HLOD_POOL_RESIZE_H
