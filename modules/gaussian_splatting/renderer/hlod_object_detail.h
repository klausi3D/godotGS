#ifndef GS_HLOD_OBJECT_DETAIL_H
#define GS_HLOD_OBJECT_DETAIL_H

#include "../core/gaussian_splat_hlod_merge.h"
#include "../core/gs_chunk_constants.h"
#include "../core/gs_vector_alloc.h"

#include <algorithm>
#include <cmath>
#include <utility>

// Object and world use the same spatial merge. Only the chosen object representation
// enters the atlas. All passes (including light views) share its addresses and bounds.
namespace gs_object_detail {

struct Budget {
	uint64_t rows = UINT64_MAX; // Per-copy cost, after protecting the world.
	uint64_t atlas = UINT64_MAX; // One payload per distinct asset.
};

struct Source {
	uint32_t count = 0;
	uint32_t copies = 0;
	bool eligible = false;
};

inline uint32_t target(uint32_t p_count, uint32_t p_divisor) {
	return p_count / p_divisor + uint32_t(p_count % p_divisor != 0);
}

// Power-of-two divisors divide CHUNK_SIZE exactly: the sum of the chunk
// targets is ceil(asset_count / divisor), including the final short chunk.
// The policy is stable across frustum edges. Moving an object never rebakes it.
template <class Assets>
uint32_t choose(const Assets &p_assets, Budget p_budget) {
	if (p_budget.rows == UINT64_MAX && p_budget.atlas == UINT64_MAX) { return 1; }
	for (uint32_t divisor = 1; divisor <= gs_chunk::CHUNK_SIZE; divisor *= 2) {
		uint64_t rows = 0;
		uint64_t atlas = 0;
		for (const auto &asset : p_assets) {
			const Source &source = asset.detail_source;
			const uint64_t count = target(source.count, source.eligible ? divisor : 1);
			rows += count * source.copies;
			atlas += source.copies ? count : 0; // An object that no row draws goes with the next packing.
		}
		if (rows <= p_budget.rows && atlas <= p_budget.atlas) { return divisor; }
	}
	// Even one representative per chunk cannot cover these rows. Keep
	// the original explicit admission/refusal policy, never emit a prefix.
	return 1;
}

inline bool finite_payload(const LocalVector<Gaussian> &p_points, const LocalVector<Vector3> &p_sh) {
	for (const Gaussian &g : p_points) {
		if (!gaussian_render_fields_finite(g)) { return false; }
	}
	for (const Vector3 &v : p_sh) {
		if (!v.is_finite()) { return false; }
	}
	return true;
}

// Halves the p_count splats of p_chunks chunks along the longest side until each chunk is one place.
inline void split_by_place(const Vector3 *p_positions, uint32_t *p_order, uint32_t p_count, uint32_t p_chunks) {
	if (p_chunks < 2) { return; }
	const uint32_t middle = p_chunks / 2 * gs_chunk::CHUNK_SIZE;
	AABB box(p_positions[p_order[0]], Vector3());
	for (uint32_t i = 0; i < p_count; ++i) { box.expand_to(p_positions[p_order[i]]); }
	const int axis = box.size.max_axis_index();
	std::nth_element(p_order, p_order + middle, p_order + p_count, [&](uint32_t a, uint32_t b) {
		return p_positions[a][axis] < p_positions[b][axis] || (p_positions[a][axis] == p_positions[b][axis] && a < b);
	});
	split_by_place(p_positions, p_order, middle, p_chunks / 2);
	split_by_place(p_positions, p_order + middle, p_count - middle, p_chunks - p_chunks / 2);
}

// The order in which full chunks (only the last one is shorter) hold the splats by place. A position that is not finite has no
// place, and std::nth_element needs an order of all of them: then the order of the file stays, and reduce() refuses that chunk.
inline bool order_by_place(const Vector<Vector3> &p_positions, Vector<uint32_t> &r_order) {
	const uint32_t count = p_positions.size();
	if (!gs_resize_or_fail(r_order, int64_t(count), "HLOD instance merge order")) { return false; }
	uint32_t *order = r_order.ptrw();
	bool finite = true;
	for (uint32_t i = 0; i < count; ++i) {
		order[i] = i;
		finite = finite && p_positions[i].is_finite();
	}
	if (finite) { split_by_place(p_positions.ptr(), order, count, target(count, gs_chunk::CHUNK_SIZE)); }
	return true;
}

// The cell size at which p_points become at most p_goal splats, and few less. A share of the box would not do: one splat far
// away stretches the box, and the cells would swallow the object. So look for it in both directions.
inline Error find_cell(const gs_hlod::SplatSpan &p_points, const AABB &p_bounds, uint32_t p_goal, gs_hlod::MergeScratch &r_scratch, double &r_cell) {
	double too_fine = 0.0, fits = 0.0;
	r_cell = double(p_bounds.size[p_bounds.size.max_axis_index()]) / 512.0;
	for (int i = 0; i < 20 && r_cell > 0.0; ++i) {
		Error code = OK;
		const uint32_t count = gs_hlod::merged_count_at_eps(p_points, p_bounds.position, r_cell, r_scratch, &code);
		if (code == ERR_OUT_OF_MEMORY) { return code; } // Any other: more cells than the grid can number, so too fine as well.
		(count <= p_goal ? fits : too_fine) = r_cell;
		if (count <= p_goal && count >= p_goal - p_goal / 8) { break; }
		// On a surface the number of cells falls with the square of their size. Halve the interval when that does not help.
		const double guess = r_cell * std::sqrt(double(MIN(count, p_points.count)) / (p_goal * 0.94));
		if (fits == 0.0) { r_cell = MAX(guess, r_cell * 1.5); }
		else if (too_fine == 0.0) { r_cell = guess; }
		else if (fits < too_fine * 1.02) { break; }
		else { r_cell = i % 2 == 0 && guess > too_fine && guess < fits ? guess : std::sqrt(too_fine * fits); }
	}
	if (fits > 0.0) { r_cell = fits; }
	return OK;
}

// At most one 64K source chunk and the baker's bounded scratch. The input
// is an owned snapshot, never a pointer into editable GaussianData.
inline Error reduce(LocalVector<Gaussian> &r_points, LocalVector<Vector3> &r_sh, uint32_t p_high_order,
		const AABB &p_bounds, uint32_t p_divisor) {
	const uint32_t n = r_points.size();
	if (!n || n > gs_chunk::CHUNK_SIZE || uint64_t(n) * p_high_order != r_sh.size() ||
			!p_divisor || !p_bounds.is_finite() || !finite_payload(r_points, r_sh)) { return ERR_INVALID_DATA; }
	if (n == 1 || p_divisor == 1) { return OK; }
	const gs_hlod::SplatSpan input{ r_points.ptr(), r_sh.ptr(), n, p_high_order };
	gs_hlod::InteriorBakeParams params;
	params.node_max_splats = target(n, p_divisor);
	params.reduction = 1.0; // The explicit target is the only reduction.
	params.merge_grid = 1; // The baker starts at the cell found here.
	params.preserve_layers = true;
	params.max_eps_steps = 40;
	gs_hlod::InteriorBakeScratch scratch;
	gs_hlod::InteriorBakeResult result;
	double cell = 0.0;
	Error code = find_cell(input, p_bounds, params.node_max_splats, scratch.merge, cell);
	if (code != OK) { return code; }
	if (!gs_hlod::bake_interior_node(&input, 1, p_bounds.position, cell, 0.0, params, scratch, result, nullptr, &code)) {
		return code == OK ? ERR_INVALID_DATA : code;
	}
	if (!result.payload.size() || result.payload.size() > params.node_max_splats ||
			uint64_t(result.payload.size()) * p_high_order != result.payload.sh_high_order.size() ||
			!finite_payload(result.payload.gaussians, result.payload.sh_high_order)) { return ERR_INVALID_DATA; }
	r_points = std::move(result.payload.gaussians);
	r_sh = std::move(result.payload.sh_high_order);
	return OK;
}

} // namespace gs_object_detail

#endif // GS_HLOD_OBJECT_DETAIL_H
