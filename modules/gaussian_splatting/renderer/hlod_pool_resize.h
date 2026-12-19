#ifndef GS_HLOD_POOL_RESIZE_H
#define GS_HLOD_POOL_RESIZE_H

#include "hlod_budget_classes.h"
#include "hlod_contract_lifecycle.h"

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

// Only price an extra overlap step if the class can still hold K, a
// complete root and the configured object tail. The physical atlas, CPU
// views, scratch and any retiring allocations remain separate hard limits.
inline bool pool_holds_splat_reserve(const Classes &p_classes, uint64_t p_stride, uint32_t p_page_splats,
		uint64_t p_page_bookkeeping_bytes, uint64_t p_root_pages, uint32_t p_tail_percent) {
	if (!p_page_splats || !p_classes.frame_fits) { return false; }
	const uint64_t cost = sat_add(sat_mul(p_page_splats, sat_add(p_stride, p_classes.inputs.scratch_bytes_per_record)), p_page_bookkeeping_bytes);
	const uint64_t pages = p_classes.w / MAX<uint64_t>(1u, cost);
	const uint64_t k = p_classes.inputs.splat_reserve;
	const uint64_t need = k / p_page_splats + uint64_t(k % p_page_splats != 0u);
	return gs_hlod_bundle::place_object_tail(UINT64_MAX, pages, p_tail_percent).world_pages >= sat_add(need, p_root_pages);
}

static constexpr uint64_t TEXTURE_ALIGNMENT_SLACK_BYTES = 8u * 65536u;

// Grid buffers remain priced separately. A measured saving can fund only
// the extra growth, never extra pages beyond the original pool. Protect
// alignment on both sides of a resize and keep the full class margin.
inline uint64_t pool_growth_credit(uint64_t p_pixels, uint64_t p_grid_textures, uint64_t p_scratch, uint64_t p_extra) {
	if (!p_grid_textures || !p_scratch) { return 0u; }
	const uint64_t estimate = sat_mul(p_pixels, VIEW_BYTES_PER_PIXEL_ESTIMATE);
	const uint64_t actual = sat_add(sat_add(p_grid_textures, p_scratch), 2u * TEXTURE_ALIGNMENT_SLACK_BYTES);
	return estimate > actual && estimate != UINT64_MAX ? MIN(p_extra, estimate - actual) : 0u;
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
