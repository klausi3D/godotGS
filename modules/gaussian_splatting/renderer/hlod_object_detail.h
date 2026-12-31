#ifndef GS_HLOD_OBJECT_DETAIL_H
#define GS_HLOD_OBJECT_DETAIL_H

#include "../core/gaussian_splat_hlod_merge.h"
#include "../core/gs_chunk_constants.h"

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
			atlas += count;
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
	params.merge_grid = 512; // Start finer than a 256 x 256 surface in a full chunk.
	params.preserve_layers = true;
	params.max_eps_steps = 40; // 1.25^40 cells span more than the chunk even at grid 512.
	gs_hlod::InteriorBakeScratch scratch;
	gs_hlod::InteriorBakeResult result;
	Error code = OK;
	if (!gs_hlod::bake_interior_node(&input, 1, p_bounds.position, p_bounds.size[p_bounds.size.max_axis_index()],
				0.0, params, scratch, result, nullptr, &code)) {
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
