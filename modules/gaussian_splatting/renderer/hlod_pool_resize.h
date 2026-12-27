#ifndef GS_HLOD_POOL_RESIZE_H
#define GS_HLOD_POOL_RESIZE_H

#include "hlod_budget_classes.h"
#include "hlod_contract_lifecycle.h"

namespace gs_hlod_budget {

// A streamed claim contains at most one id per nonempty page run. Even
// before pricing the bundle, G cannot buy more than this many atlas
// pages at the selected format. Count only the atlas stride here.
inline uint32_t stream_claim_bound(uint64_t p_g, uint64_t p_stride, uint32_t p_page_splats) {
	if (!p_stride || !p_page_splats) { return UINT32_MAX; }
	return uint32_t(MIN<uint64_t>(UINT32_MAX, p_g / p_stride / p_page_splats));
}

// What becomes of the drawing pool when another one is needed (settings, objects, edits, budget, a view that wants pages).
enum class PoolChoice : uint8_t {
	FULL, // Build the pool priced beside everything the device still holds.
	COARSEST, // Build one of the coarsest cut the view needs; it is refined once the bytes before it are gone.
	WAIT, // Build nothing: the drawing pool draws on.
	RELEASE_FIRST, // Only without the drawing pool does anything fit: it goes, and the view is dark until its bytes are freed.
};
struct PoolChange {
	uint64_t beside_pages = 0; // The pool that fits beside everything now.
	uint64_t later_pages = 0; // The pool that fits once the drawing pool and the retiring bytes are gone.
	uint64_t wanted_pages = 0; // What is loaded now, or asked for: a smaller pool loses detail.
	uint64_t coarsest_pages = 0; // The coarsest cut the view needs.
	uint64_t coarsest_bytes = 0; // What a pool of that cut adds to the device.
	uint64_t drawing_bytes = 0; // The drawing pool; 0: nothing draws.
	uint64_t used_bytes = 0; // Everything of the route on the device, the drawing pool and the retiring bytes included.
	uint64_t retiring_bytes = 0;
	uint64_t limit = 0;
	bool budget_lowered = false; // Under the drawing pool, by an admitted budget.
};
// The drawing pool is released only when no other choice is left, and only for a pool that then fits: a retry after a release that
// did not help would find the same sizes again. The pool pricing and the budget check both ask here.
inline PoolChoice choose_pool(const PoolChange &p_in) {
	const bool draws = p_in.beside_pages >= p_in.coarsest_pages && p_in.beside_pages > 0;
	if (draws && p_in.beside_pages >= MIN(p_in.wanted_pages, p_in.later_pages)) { return PoolChoice::FULL; }
	const bool later = p_in.later_pages >= p_in.coarsest_pages && p_in.later_pages > 0;
	const bool within = p_in.used_bytes <= p_in.limit;
	if (later) {
		if (within && p_in.coarsest_bytes <= p_in.limit - p_in.used_bytes) { return PoolChoice::COARSEST; }
		// Over a budget that was lowered: by one such pool at a time, within the margin, and only if it is the smaller one.
		if (p_in.budget_lowered && p_in.retiring_bytes == 0 && p_in.coarsest_bytes <= p_in.limit / 100u * MARGIN_PERCENT &&
				(within || p_in.coarsest_bytes < p_in.drawing_bytes)) { return PoolChoice::COARSEST; }
	}
	if (draws) { return PoolChoice::FULL; }
	if (p_in.retiring_bytes > 0) { return PoolChoice::WAIT; }
	return later ? PoolChoice::RELEASE_FIRST : PoolChoice::WAIT;
}

// Room that came free since the pool was last priced: an unloaded object or world, a larger budget, a smaller storage. A pool that
// lacks pages is priced again for it, once per such step: small swings ask for nothing.
inline bool pool_room_grew(uint64_t p_room, uint64_t p_room_at_last_price, uint64_t p_limit) {
	return p_room > p_room_at_last_price && p_room - p_room_at_last_price >= MAX<uint64_t>(1u, p_limit / 100u * MARGIN_PERCENT);
}

// A whole tree needs no streamed claims. Recheck just the class arithmetic
// on a stream decision, including when a previously fitting root is lost.
inline WorldDecision admit_with_page_claims(const Classes &p_base, const WorldInputs &p_world,
		WorldAdmission p_current, uint64_t p_claim_bytes) {
	const WorldDecision base = admit_world(p_base, p_world, p_current);
	if (base.kind != WorldAdmission::STREAM || !p_claim_bytes) { return base; }
	// STREAM proves O, F and the margin fit. Only CPU bytes change, so
	// consume that amount of W directly, without repricing the sorter.
	Classes streamed = p_base;
	streamed.inputs.cpu_view_bytes = sat_add(streamed.inputs.cpu_view_bytes, p_claim_bytes);
	streamed.f = sat_add(streamed.f, p_claim_bytes);
	streamed.frame_fits = p_claim_bytes <= streamed.w;
	streamed.w = streamed.frame_fits ? streamed.w - p_claim_bytes : 0u;
	return admit_world(streamed, p_world, p_current);
}

// The first admission may predate the packed instance region. Reprice O
// from the rows in this bundle, just as on a later world admission.
inline void price_packed_objects(ClassInputs &r_inputs, uint64_t p_records, uint64_t p_stride, uint64_t p_rows, uint64_t p_row_bytes) {
	r_inputs.object_records = p_records;
	r_inputs.object_region_bytes = sat_mul(p_records, p_stride);
	r_inputs.object_rows_bytes = sat_mul(MAX<uint64_t>(1u, p_rows), p_row_bytes);
}

// An objects-only frame has no outstanding world seed to pay.
inline bool first_common_storage(uint32_t p_seed, uint32_t p_combined) {
	return p_seed != 0 && p_combined > p_seed;
}

// Reuse the admission's ten-percent window as optional object slack.
// Never ask for that padding as measured demand or as a world cap.
inline uint32_t first_object_window(uint32_t p_seed, uint32_t p_admitted, uint32_t p_exact, uint32_t p_padded) {
	const uint64_t window = uint64_t(p_seed) + p_seed / 10u;
	if (!first_common_storage(p_seed, p_exact) || p_exact > p_admitted || window > p_admitted || window < p_padded) { return p_padded; }
	return uint32_t(window);
}

// The first joint request can already exceed the seed's entire
// ten-percent window with normal object slack. In that case the
// admission priced ten percent on the actual sum. Offer it only
// when fully funded, otherwise retain the old padded/exact choice.
template <typename Fits>
inline uint32_t first_combined_offer(uint32_t p_seed, uint32_t p_held, uint32_t p_admitted,
		uint32_t p_exact, uint32_t p_padded, const Fits &p_fits) {
	const uint64_t window = uint64_t(p_exact) + p_exact / 10u;
	if ((p_held && p_held != p_seed) || !first_common_storage(p_seed, p_exact) ||
			p_padded <= uint64_t(p_seed) + p_seed / 10u || window <= p_padded || window > p_admitted) {
		return p_padded;
	}
	return p_fits(uint32_t(window)) ? uint32_t(window) : p_padded;
}

// The world may use the funded part of the shared first window
// outside the visible objects' growth allowance. Its own measured
// share is separate: borrowed room is never carried into the next
// frame or added to the next object request.
inline uint32_t current_world_share(uint32_t p_seed, uint32_t p_admitted, uint32_t p_physical,
		uint32_t p_world, uint32_t p_object_growth) {
	const uint32_t held = MIN(p_admitted, p_physical);
	const uint64_t window = uint64_t(p_seed) + p_seed / 10u;
	const uint32_t funded = window <= held && window > p_object_growth ?
			uint32_t(window) - p_object_growth : 0u;
	return MIN(held, MAX(p_world, funded));
}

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

// The overlap records of a streamed view under a budget that does not hold both: every page of the world and all records the view may
// ask for (`p_wished.overlap_records`, within the overlap cap). The records first, as long as the pages of max_splats (K, the complete
// root and the object tail) fit beside them; else both wishes are cut in the same proportion. UINT64_MAX: both fit. 0: no room at all.
// p_fixed_bytes: what the bundle holds besides its pages. The share follows from the budget, the view's size, max_splats and the
// objects, never from the camera: a scene that moves builds nothing.
inline uint64_t shared_overlap_records(const ClassInputs &p_wished, uint64_t p_stride, uint32_t p_page_splats, uint64_t p_page_bookkeeping_bytes,
		uint64_t p_root_pages, uint64_t p_world_pages, uint32_t p_tail_percent, uint64_t p_fixed_bytes) {
	const Classes wished = budget_classes(p_wished);
	ClassInputs none = p_wished;
	none.overlap_records = 0;
	const Classes bare = budget_classes(none);
	if (!p_page_splats || !bare.frame_fits) { return 0u; }
	const uint64_t cost = sat_add(sat_mul(p_page_splats, sat_add(p_stride, p_wished.scratch_bytes_per_record)), p_page_bookkeeping_bytes);
	const uint64_t room = bare.w - MIN(bare.w, p_fixed_bytes), records = wished.overlap;
	if (sat_add(records, sat_mul(p_world_pages, cost)) <= room) { return UINT64_MAX; }
	const uint64_t drawn = sat_add(p_wished.splat_reserve / p_page_splats + uint64_t(p_wished.splat_reserve % p_page_splats != 0u), p_root_pages);
	const uint32_t rest = 100u - MIN(p_tail_percent, 90u);
	const uint64_t pages = sat_mul(MIN(p_world_pages, sat_mul(drawn, 100u) / rest + 1u), cost);
	if (sat_add(records, pages) <= room) { return wished.overlap_records; }
	return overlap_records_within(uint64_t(double(room) * (double(records) / (double(records) + double(pages)))), p_wished.overlap_sort);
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
