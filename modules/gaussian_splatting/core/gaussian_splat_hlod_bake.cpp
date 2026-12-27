#include "gaussian_splat_hlod_bake.h"
#include "gaussian_splat_hlod_bake_admission.h"
#include "gaussian_splat_hlod_bake_bounds.h"
#include "gaussian_splat_hlod_job.h"
#include "gaussian_splat_hlod_quality.h"

#include "gs_vector_alloc.h"

#include "core/math/math_funcs.h"
#include "core/os/os.h"

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <utility>

namespace gs_hlod {

namespace {

#ifdef TESTS_ENABLED
std::atomic<bool> leaf_centre_snap_enabled{ true };
#endif

// Neighbours of the cell-relative float form tried on either side when it does not reconstruct exactly itself.
constexpr int kSnapSearchSteps = 2;

using bake_bounds::BoundsAccumulator;
using bake_bounds::add_payload_bounds;
using bake_bounds::payload_radius;
using bake_bounds::round_down_offset;
using bake_bounds::round_up;
using bake_bounds::round_up_offset;

// Preserve the merge helper's owned payload without copying it into new storage.
// SELECTED uses genuinely fallible Vector storage; only the winning payload survives.
struct NodePayload {
	SplatList merged;
	QualityPayload selected;
	bool use_selected = false;
	SplatSpan span() const { return use_selected ? selected.span() : merged.span(); }
	uint32_t size() const { return use_selected ? selected.size() : merged.size(); }
};

struct BuildNode {
	GaussianSplatHlodCell cell;
	uint32_t begin = 0u; // range in the permutation
	uint32_t end = 0u;
	uint32_t flags = 0u;
	uint32_t parent = kNoParent; // build index
	LocalVector<uint32_t> children; // build indices, in octant order
	// #1741: the node sits beside an overfull sibling, so it splits once if it holds more than a quarter leaf in at
	// least two octants; its children are leaves (see the octant loop).
	bool beside = false;
#ifdef TESTS_ENABLED
	bool fine = false;
#endif
};

inline bool finite_gaussian(const Gaussian &p_g) {
	const float v[] = { p_g.position.x, p_g.position.y, p_g.position.z, p_g.scale.x, p_g.scale.y, p_g.scale.z,
		p_g.rotation.x, p_g.rotation.y, p_g.rotation.z, p_g.rotation.w, p_g.opacity, p_g.sh_dc.r, p_g.sh_dc.g,
		p_g.sh_dc.b, p_g.sh_dc.a, p_g.sh_1[0].x, p_g.sh_1[0].y, p_g.sh_1[0].z, p_g.sh_1[1].x, p_g.sh_1[1].y,
		p_g.sh_1[1].z, p_g.sh_1[2].x, p_g.sh_1[2].y, p_g.sh_1[2].z, p_g.area, p_g.normal.x, p_g.normal.y,
		p_g.normal.z, p_g.stroke_age, p_g.brush_axes.x, p_g.brush_axes.y };
	for (float f : v) {
		if (!Math::is_finite(f)) {
			return false;
		}
	}
	return true;
}

inline uint64_t spread21(uint64_t p_v) {
	p_v &= 0x1fffffu;
	p_v = (p_v | (p_v << 32u)) & 0x1f00000000ffffull;
	p_v = (p_v | (p_v << 16u)) & 0x1f0000ff0000ffull;
	p_v = (p_v | (p_v << 8u)) & 0x100f00f00f00f00full;
	p_v = (p_v | (p_v << 4u)) & 0x10c30c30c30c30c3ull;
	p_v = (p_v | (p_v << 2u)) & 0x1249249249249249ull;
	return p_v;
}

} // namespace

bool bake_allocation_probe(uint64_t p_bytes, const char *p_where) {
	if (p_bytes == 0u) {
		return true; // nothing is allocated, so nothing can fail (and the test seam stays armed)
	}
#if defined(TESTS_ENABLED)
	if (gs_vector_alloc_consume_forced_failure(p_where)) {
		return false;
	}
#endif
	if (p_bytes > uint64_t(SIZE_MAX)) {
		return false;
	}
	void *probe = memalloc(size_t(p_bytes));
	if (probe == nullptr) {
		return false;
	}
	memfree(probe);
	return true;
}

bool choose_root_cell(const double p_origin[3], const double p_min[3], const double p_max[3],
		GaussianSplatHlodCell &r_cell, bool &r_origin_centred) {
	double extent = 0.0;
	bool straddles = false;
	for (int a = 0; a < 3; a++) {
		if (!std::isfinite(p_min[a]) || !std::isfinite(p_max[a]) || p_min[a] > p_max[a]) {
			return false;
		}
		extent = MAX(extent, p_max[a] - p_min[a]);
		// Cells are half-open [i 2^e, (i + 1) 2^e): a centre exactly on the plane is in cell 0.
		straddles = straddles || (p_min[a] - p_origin[a] < 0.0 && p_max[a] - p_origin[a] >= 0.0);
	}
	if (straddles) {
		// The smallest e with every centre in [O - 2^e, O + 2^e).
		for (int32_t e = kMinCellExponent; e <= kMaxCellExponent; e++) {
			const double half = std::ldexp(1.0, e);
			bool covers = true;
			for (int a = 0; a < 3 && covers; a++) {
				covers = (p_min[a] - p_origin[a]) >= -half && (p_max[a] - p_origin[a]) < half;
			}
			if (covers) {
				r_cell = GaussianSplatHlodCell();
				r_cell.e = e;
				r_origin_centred = true;
				return true;
			}
		}
		return false;
	}
	int32_t e = kMinCellExponent;
	if (extent > 0.0) {
		int exp2 = 0;
		std::frexp(extent, &exp2); // extent in [2^(exp2-1), 2^exp2)
		e = MAX<int32_t>(kMinCellExponent, exp2 - 1);
	}
	for (; e <= kMaxCellExponent; e++) {
		const double edge = std::ldexp(1.0, e);
		int64_t idx[3] = { 0, 0, 0 };
		bool covers = true;
		for (int a = 0; a < 3 && covers; a++) {
			const double lo = std::floor((p_min[a] - p_origin[a]) / edge);
			const double hi = std::floor((p_max[a] - p_origin[a]) / edge);
			covers = lo == hi && std::fabs(lo) < double(kMaxCellIndexMagnitude);
			idx[a] = covers ? int64_t(lo) : 0;
		}
		if (covers) {
			r_cell.e = e;
			r_cell.ix = idx[0];
			r_cell.iy = idx[1];
			r_cell.iz = idx[2];
			r_origin_centred = false;
			return true;
		}
	}
	return false;
}

bool leaf_axis_exact(float p_position, double p_cell_center) {
	const float relative = float(double(p_position) - p_cell_center);
	if (!std::isfinite(p_position) || !std::isfinite(relative)) {
		return false;
	}
	const float payload_center = float(p_cell_center);
	return float(payload_center + relative) == p_position && float(double(relative) + p_cell_center) == p_position;
}

bool snap_leaf_axis(float p_position, double p_cell_center, float &r_snapped) {
	r_snapped = p_position;
	if (leaf_axis_exact(p_position, p_cell_center)) {
		return true;
	}
	const float relative = float(double(p_position) - p_cell_center);
	const float payload_center = float(p_cell_center);
	if (!std::isfinite(p_position) || !std::isfinite(relative) || !std::isfinite(payload_center)) {
		return false;
	}
	bool found = false;
	double best = 0.0;
	auto consider = [&](float p_relative) {
		const float candidate = float(payload_center + p_relative);
		if (!leaf_axis_exact(candidate, p_cell_center)) {
			return;
		}
		const double distance = std::fabs(double(candidate) - double(p_position));
		if (!found || distance < best) { // the first found wins a tie: deterministic
			found = true;
			best = distance;
			r_snapped = candidate;
		}
	};
	consider(relative);
	float below = relative;
	float above = relative;
	for (int k = 0; k < kSnapSearchSteps; ++k) {
		below = std::nextafter(below, -INFINITY);
		above = std::nextafter(above, INFINITY);
		consider(below);
		consider(above);
	}
	return found;
}

namespace {

// Moves the centre of one leaf splat with cell centre p_center to the route's exact form (snap_leaf_axis()) and counts
// the move in r_result.
void snap_leaf_centre(Gaussian &r_g, const double p_center[3], BakeResult &r_result) {
	bool moved = false;
	bool unsnapped = false;
	for (int a = 0; a < 3; ++a) {
		const float p = r_g.position[a];
		float snapped = p;
		if (!snap_leaf_axis(p, p_center[a], snapped)) {
			unsnapped = true;
			continue;
		}
		if (snapped == p) {
			continue;
		}
		const float relative = std::fabs(float(double(p) - p_center[a]));
		const double ulp = double(std::nextafter(relative, INFINITY)) - double(relative);
		r_result.max_snap_ulps = MAX(r_result.max_snap_ulps, std::fabs(double(snapped) - double(p)) / ulp);
		r_g.position[a] = snapped;
		moved = true;
	}
	r_result.snapped_leaf_splats += moved ? 1u : 0u;
	r_result.unsnapped_leaf_splats += unsnapped ? 1u : 0u;
}

} // namespace

#ifdef TESTS_ENABLED
void set_leaf_centre_snap_enabled_for_test(bool p_enabled) {
	leaf_centre_snap_enabled.store(p_enabled);
}
void CoverageScale::observe(const Gaussian &p_g) {
	const double x = std::abs(double(p_g.scale.x)), y = std::abs(double(p_g.scale.y)), z = std::abs(double(p_g.scale.z));
	// D squared without the common factor 36. A degenerate footprint vetoes a fine split.
	const double area = MAX(x * y, MAX(x * z, y * z));
	add({ area, MAX(area, DBL_MIN) });
}
#endif

bool bake_world(const BakeInput &p_input, const BakeParams &p_params, BakeResult &r_result, String *r_error,
		Error *r_code) {
	const uint64_t t_start = OS::get_singleton()->get_ticks_usec();
	const bool merge_only_job = active_offline_job && p_params.mode == BakeParams::MERGE_ONLY;
	bake_admission::ResultRollback rollback((p_params.forced_root || merge_only_job) ? &r_result : nullptr);
	auto fail = [&](const String &p_message, Error p_code = ERR_INVALID_DATA) {
		if (r_error) {
			*r_error = p_message;
		}
		if (r_code) {
			*r_code = p_code;
		}
		return false;
	};
	// Every splat-count-sized resize goes through here (bake_allocation_probe()). The vectors are
	// empty, so LocalVector::reserve() allocates exactly p_count elements, the size probed.
	auto resize_or_fail = [&](auto &r_vec, uint64_t p_count, const char *p_where) {
		const uint64_t bytes = p_count > uint64_t(UINT32_MAX) ? UINT64_MAX : p_count * uint64_t(sizeof(*r_vec.ptr()));
		if (p_count > uint64_t(UINT32_MAX) || !bake_allocation_probe(bytes, p_where)) {
			return fail(vformat("HLOD bake cannot allocate %s (%d elements).", String(p_where), p_count), ERR_OUT_OF_MEMORY);
		}
		r_vec.resize(uint32_t(p_count));
		return true;
	};
	r_result = BakeResult();
	if (p_params.mode != BakeParams::MERGE_ONLY && p_params.mode != BakeParams::QUALITY_SELECTION) {
		return fail("Unknown HLOD bake mode.");
	}
	const bool quality_selection = p_params.mode == BakeParams::QUALITY_SELECTION;
#ifdef TESTS_ENABLED
	const bool candidate = p_params.interior.coverage_candidate;
	if ((candidate && (quality_selection || p_params.leaf_max_splats != kMaxNodeSplats)) ||
			(p_params.fine_root && (!candidate || !p_params.forced_root || p_input.count < kMaxNodeSplats / 16u ||
					p_input.count > kMaxNodeSplats / 4u))) {
		return fail("Coverage experiment needs a standard merge-only bake and a bounded fine root.");
	}
	// #1582 controls, test builds only: the C++ switch, or GS_HLOD_BAKE_SNAP_CONTROL=0 for a scripted visual comparison.
	const bool snap = leaf_centre_snap_enabled.load() && OS::get_singleton()->get_environment("GS_HLOD_BAKE_SNAP_CONTROL") != "0";
#else
	constexpr bool snap = true;
#endif
	const uint32_t n = p_input.count;
	const uint32_t sh_count = p_input.sh_high_order_count;
	if (n == 0u || p_input.gaussians == nullptr) {
		return fail("HLOD bake needs at least one splat.");
	}
	if (quality_selection && (p_input.sh_first_order_count > 3u || sh_count > 21u)) {
		return fail("HLOD quality metric supports compact SH0 through SH4 only.");
	}
	if (sh_count > 0u && p_input.sh_high_order == nullptr) {
		return fail("HLOD bake input declares SH coefficients but provides none.");
	}
	const uint32_t leaf_max = p_params.leaf_max_splats;
	const uint32_t leaf_quarter = MAX(leaf_max / 4u, 1u);
	if (active_offline_job && quality_selection &&
	    (n > active_offline_job->input || leaf_max != kMaxNodeSplats ||
	     p_params.interior.node_max_splats != kMaxNodeSplats || p_params.interior.reduction != 4.0)) {
		return fail("Offline job requires the frozen quality-rule parameters and admitted input count.");
	}
	if (merge_only_job) {
		String reason;
		const Error admission = bake_admission::merge_only_job(p_input, p_params, *active_offline_job, &reason);
		if (admission != OK) {
			return fail(reason, admission);
		}
	}
	if (leaf_max == 0u || leaf_max > kMaxNodeSplats) {
		return fail(vformat("HLOD leaf size %d is outside [1, %d].", leaf_max, kMaxNodeSplats));
	}

	// Validate and bound the centres.
	double lo[3] = { DBL_MAX, DBL_MAX, DBL_MAX };
	double hi[3] = { -DBL_MAX, -DBL_MAX, -DBL_MAX };
	for (uint32_t i = 0; i < n; i++) {
		if ((i & 4095u) == 0u && offline_job_check() != OK) {
			return fail("Offline HLOD job stopped.", offline_job_check());
		}
		const Gaussian &g = p_input.gaussians[i];
		if (!finite_gaussian(g)) {
			return fail(vformat("HLOD bake refuses splat %d: a field is not finite.", i));
		}
		if (sh_count > 0u) {
			const Vector3 *sh = p_input.sh_high_order + uint64_t(i) * sh_count;
			for (uint32_t c = 0; c < sh_count; c++) {
				if (!Math::is_finite(sh[c].x) || !Math::is_finite(sh[c].y) || !Math::is_finite(sh[c].z)) {
					return fail(vformat("HLOD bake refuses splat %d: an SH coefficient is not finite.", i));
				}
			}
		}
		const double p[3] = { g.position.x, g.position.y, g.position.z };
		for (int a = 0; a < 3; a++) {
			lo[a] = MIN(lo[a], p[a]);
			hi[a] = MAX(hi[a], p[a]);
		}
	}
	GaussianSplatHlodTree &tree = r_result.tree;
	tree.origin[0] = tree.origin[1] = tree.origin[2] = 0.0; // the world frame's origin
	GaussianSplatHlodCell root_cell;
	bool origin_centred = false;
	if (p_params.forced_root) {
		root_cell = *p_params.forced_root;
		if (!bake_admission::forced_root_contains(root_cell, tree.origin, lo, hi)) {
			return fail("HLOD forced root is invalid or does not contain every centre in its half-open cube.");
		}
	} else if (!choose_root_cell(tree.origin, lo, hi, root_cell, origin_centred)) {
		return fail("HLOD bake cannot place the content on the world lattice.");
	}
	tree.bake_rule_version = quality_selection ? kQualityBakeRuleVersion : kBakeRuleVersion;
	tree.sh_high_order_count = sh_count;

	// ---------------------------------------------------------------- tree build (§6.1)
	LocalVector<uint32_t> perm;
	if (!resize_or_fail(perm, n, "gs_hlod::bake_world perm")) {
		return false;
	}
	for (uint32_t i = 0; i < n; i++) {
		perm[i] = i;
	}
	LocalVector<uint32_t> scratch_perm;
	if (!resize_or_fail(scratch_perm, n, "gs_hlod::bake_world scratch_perm")) {
		return false;
	}
	LocalVector<BuildNode> build;
	if (active_offline_job) {
		if (!resize_or_fail(build, active_offline_job->nodes, "gs_hlod::offline build nodes")) {
			return false;
		}
		build.resize(0);
	}
	build.push_back(BuildNode());
	build[0].begin = 0u;
	build[0].end = n;
#ifdef TESTS_ENABLED
	build[0].fine = p_params.fine_root;
#endif
	build[0].cell = root_cell;
	build[0].flags = origin_centred ? kNodeFlagOriginCentredRoot : 0u;
	LocalVector<uint32_t> stack;
	stack.push_back(0u);
	uint32_t index_split_groups = 0u;

	// Corner and edge of a build node's region (the origin-centred root is [O - 2^e, O + 2^e)).
	auto region = [&](const BuildNode &p_node, double r_corner[3], double &r_edge) {
		if ((p_node.flags & kNodeFlagOriginCentredRoot) != 0u) {
			const double half = std::ldexp(1.0, p_node.cell.e);
			r_edge = 2.0 * half;
			for (int a = 0; a < 3; a++) {
				r_corner[a] = tree.origin[a] - half;
			}
			return;
		}
		r_edge = std::ldexp(1.0, p_node.cell.e);
		r_corner[0] = tree.origin[0] + double(p_node.cell.ix) * r_edge;
		r_corner[1] = tree.origin[1] + double(p_node.cell.iy) * r_edge;
		r_corner[2] = tree.origin[2] + double(p_node.cell.iz) * r_edge;
	};
	// The lattice cell of octant p_octant of a build node.
	auto octant_cell = [&](const BuildNode &p_node, uint32_t p_octant) {
		GaussianSplatHlodCell c;
		const int64_t b[3] = { int64_t(p_octant & 1u), int64_t((p_octant >> 1u) & 1u), int64_t((p_octant >> 2u) & 1u) };
		if ((p_node.flags & kNodeFlagOriginCentredRoot) != 0u) {
			c.e = p_node.cell.e;
			c.ix = b[0] - 1;
			c.iy = b[1] - 1;
			c.iz = b[2] - 1;
			return c;
		}
		c.e = p_node.cell.e - 1;
		c.ix = p_node.cell.ix * 2 + b[0];
		c.iy = p_node.cell.iy * 2 + b[1];
		c.iz = p_node.cell.iz * 2 + b[2];
		return c;
	};
	bool node_limit_hit = false;
	auto add_child = [&](uint32_t p_parent, const GaussianSplatHlodCell &p_cell, uint32_t p_begin, uint32_t p_end,
	                     uint32_t p_flags) {
		if (active_offline_job && build.size() >= active_offline_job->nodes) {
			node_limit_hit = true;
			return 0u; // Valid placeholder only; the enclosing loop fails before consuming it.
		}
		BuildNode child;
		child.cell = p_cell;
		child.begin = p_begin;
		child.end = p_end;
		child.flags = p_flags;
		child.parent = p_parent;
		const uint32_t id = build.size();
		build.push_back(child);
		build[p_parent].children.push_back(id);
		return id;
	};

	while (!stack.is_empty()) {
		if (node_limit_hit || offline_job_check() != OK) {
			return fail("Offline HLOD node/deadline/cancellation limit.",
			            node_limit_hit ? ERR_OUT_OF_MEMORY : offline_job_check());
		}
		const uint32_t id = stack[stack.size() - 1u];
		stack.resize(stack.size() - 1u);
		const uint32_t begin = build[id].begin;
		const uint32_t end = build[id].end;
		const uint32_t count = end - begin;
#ifdef TESTS_ENABLED
		const bool fine = build[id].fine;
#else
		constexpr bool fine = false;
#endif
		const bool beside = build[id].beside || fine;
		if (!fine && count <= (beside ? leaf_quarter : leaf_max)) {
			continue; // leaf
		}
		const GaussianSplatHlodCell cell = build[id].cell;
		// Shared-cell children of an origin-centred root keep its flag so they name its cube.
		const uint32_t shared_cell_flags = build[id].flags & kNodeFlagOriginCentredRoot;
		double corner[3];
		double edge;
		region(build[id], corner, edge);
		const bool finest = (build[id].flags & kNodeFlagOriginCentredRoot) == 0u && cell.e <= kMinCellExponent;

		bool identical = true;
		const Vector3 first = p_input.gaussians[perm[begin]].position;
		for (uint32_t i = begin + 1u; i < end && identical; i++) {
			identical = memcmp(&p_input.gaussians[perm[i]].position, &first, sizeof(Vector3)) == 0;
		}

		if (beside && (identical || finest)) {
			continue; // A leaf after all: it fits leaf_max, and its splats cannot be told apart by position.
		}
		if (identical || finest) {
			// Index-split group (§6.1): order by (full-precision Morton code in the cell, source
			// index), cut into ceil(N / leaf_max) leaves sharing the cell; more than 8 leaves get
			// intermediate nodes on the same cell so no node has more than 8 children.
			index_split_groups++;
			LocalVector<uint64_t> keys;
			if (!resize_or_fail(keys, count, "gs_hlod::bake_world index_split_keys")) {
				return false;
			}
			for (uint32_t i = 0; i < count; i++) {
				const Vector3 &p = p_input.gaussians[perm[begin + i]].position;
				uint64_t code = 0u;
				const double pv[3] = { p.x, p.y, p.z };
				for (int a = 0; a < 3; a++) {
					const double t = (pv[a] - corner[a]) / edge * 2097152.0;
					const uint64_t q = uint64_t(CLAMP(t, 0.0, 2097151.0));
					code |= spread21(q) << uint32_t(a);
				}
				keys[i] = code;
			}
			LocalVector<uint32_t> order;
			if (!resize_or_fail(order, count, "gs_hlod::bake_world index_split_order")) {
				return false;
			}
			for (uint32_t i = 0; i < count; i++) {
				order[i] = i;
			}
			const uint64_t *k = keys.ptr();
			const uint32_t *src = perm.ptr() + begin;
			std::sort(order.ptr(), order.ptr() + count, [k, src](uint32_t p_a, uint32_t p_b) {
				return k[p_a] < k[p_b] || (k[p_a] == k[p_b] && src[p_a] < src[p_b]);
			});
			for (uint32_t i = 0; i < count; i++) {
				scratch_perm[i] = src[order[i]];
			}
			memcpy(perm.ptr() + begin, scratch_perm.ptr(), sizeof(uint32_t) * count);

			// Groups of chunks: a frontier of (node, first chunk, chunk count).
			const uint32_t chunks = (count + leaf_max - 1u) / leaf_max;
			struct Group {
				uint32_t node;
				uint32_t first;
				uint32_t count;
			};
			LocalVector<Group> groups;
			groups.push_back({ id, 0u, chunks });
			while (!groups.is_empty()) {
				if (node_limit_hit || offline_job_check() != OK) {
					return fail("Offline HLOD node/deadline/cancellation limit.",
					            node_limit_hit ? ERR_OUT_OF_MEMORY : offline_job_check());
				}
				const Group grp = groups[groups.size() - 1u];
				groups.resize(groups.size() - 1u);
				if (grp.count <= kMaxChildren) {
					for (uint32_t c = 0; c < grp.count; c++) {
						const uint32_t chunk = grp.first + c;
						const uint32_t c_begin = begin + chunk * leaf_max;
						const uint32_t c_end = MIN(end, c_begin + leaf_max);
						add_child(grp.node, cell, c_begin, c_end, kNodeFlagSplitByIndex | shared_cell_flags);
					}
					continue;
				}
				// Split into 8 consecutive, nearly equal groups of chunks.
				for (uint32_t g = 0; g < kMaxChildren; g++) {
					const uint32_t g_first = grp.first + uint32_t(uint64_t(grp.count) * g / kMaxChildren);
					const uint32_t g_last = grp.first + uint32_t(uint64_t(grp.count) * (g + 1u) / kMaxChildren);
					if (g_last == g_first) {
						continue;
					}
					const uint32_t c_begin = begin + g_first * leaf_max;
					const uint32_t c_end = MIN(end, begin + g_last * leaf_max);
					const uint32_t child = add_child(grp.node, cell, c_begin, c_end, kNodeFlagSplitByIndex | shared_cell_flags);
					groups.push_back({ child, g_first, g_last - g_first });
				}
			}
			continue;
		}

		// Octant partition at the cell midpoint (stable counting sort, octant bit a = axis a).
#ifdef TESTS_ENABLED
		CoverageScale scales[kMaxChildren];
		bool one_group = true;
		const Gaussian &first_member = p_input.gaussians[perm[begin]];
#endif
		uint32_t bucket_count[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
		const double mid[3] = { corner[0] + 0.5 * edge, corner[1] + 0.5 * edge, corner[2] + 0.5 * edge };
		LocalVector<uint8_t> octant;
		if (!resize_or_fail(octant, count, "gs_hlod::bake_world octant")) {
			return false;
		}
		for (uint32_t i = 0; i < count; i++) {
			const Vector3 &p = p_input.gaussians[perm[begin + i]].position;
			const uint8_t o = uint8_t((double(p.x) >= mid[0] ? 1u : 0u) | (double(p.y) >= mid[1] ? 2u : 0u) | (double(p.z) >= mid[2] ? 4u : 0u));
			octant[i] = o;
			bucket_count[o]++;
#ifdef TESTS_ENABLED
			if (candidate) {
				const Gaussian &g = p_input.gaussians[perm[begin + i]];
				scales[o].observe(g);
				one_group &= gaussian_semantic_region(g.semantic) == gaussian_semantic_region(first_member.semantic) &&
						gaussian_get_dc_encoding(g.render_meta) == gaussian_get_dc_encoding(first_member.render_meta);
			}
#endif
		}
#ifdef TESTS_ENABLED
		// Avoid reducing a small multi-region node below its region/DC floor.
		if (fine && !one_group) { continue; }
		double coarse = 0.0;
		for (const CoverageScale &scale : scales) { coarse = MAX(coarse, scale.smallest); }
#endif
		uint32_t bucket_start[9];
		bucket_start[0] = 0u;
		for (int o = 0; o < 8; o++) {
			bucket_start[o + 1] = bucket_start[o] + bucket_count[o];
		}
		uint32_t cursor[8];
		for (int o = 0; o < 8; o++) {
			cursor[o] = bucket_start[o];
		}
		for (uint32_t i = 0; i < count; i++) {
			scratch_perm[cursor[octant[i]]++] = perm[begin + i];
		}
		memcpy(perm.ptr() + begin, scratch_perm.ptr(), sizeof(uint32_t) * count);

		// Children in octant order. Octants over leaf_max are subdivided; consecutive small
		// octants are grouped into one leaf while they fit (§6.1). The grouping depends only on
		// this cell's content.
		// #1741 parent rule: beside an overfull octant, which becomes a deep subtree, a leaf of up to leaf_max splats
		// would keep its full detail as soon as the parent refines, however far away (the selector refines a node
		// while its largest child is resolvable). So beside an overfull octant every octant over a quarter leaf is
		// split once more: such a sibling gets a merged level of its own and stays merged while the deep sibling
		// refines. The split goes one level only: the children of a beside node are leaves (grouped up to a quarter
		// leaf, a larger octant a leaf of its own), so a beside node merges only leaf splats and its 4:1 target is at
		// least a quarter of its splats, more than leaf_max / 16. A beside node whose splats all lie in one octant
		// stays a leaf: one child gains nothing, and a chain of single children would shrink the target 4:1 per link
		// until two semantic regions are refused. tiled_bake.cpp Planner::split applies the same rule.
		if (beside) {
			uint32_t occupied = 0u;
			for (uint32_t o = 0; o < 8u; o++) {
				occupied += bucket_count[o] > 0u ? 1u : 0u;
			}
			if (occupied < 2u) {
				continue; // a leaf; the stable partition left its order as it was
			}
		}
		bool overfull = beside;
		for (uint32_t o = 0; o < 8u; o++) {
			overfull = overfull || bucket_count[o] > leaf_max;
		}
		// Each occupied octant of a fine node is its own leaf. Grouping up to Q
		// would put all of them back in one leaf and make a unary chain.
		const uint32_t part = fine ? 0u : (overfull ? leaf_quarter : leaf_max);
		uint32_t group_begin = 0u, group_end = 0u, group_octants = 0u, group_octant = 0u;
		auto flush_group = [&]() {
			if (group_octants == 0u) {
				return;
			}
			GaussianSplatHlodCell child_cell = cell;
			uint32_t flags = kNodeFlagGroupedLeaf | shared_cell_flags;
			if (group_octants == 1u) {
				child_cell = octant_cell(build[id], group_octant);
				flags = 0u;
			}
			add_child(id, child_cell, begin + group_begin, begin + group_end, flags);
			group_octants = 0u;
		};
		for (uint32_t o = 0; o < 8u; o++) {
			const uint32_t c = bucket_count[o];
			if (c == 0u) {
				continue;
			}
#ifdef TESTS_ENABLED
			const bool split_fine = candidate && !beside && scales[o].fine(c, coarse);
#else
			constexpr bool split_fine = false;
#endif
			if (c > part || split_fine) {
				flush_group();
				const GaussianSplatHlodCell child_cell = octant_cell(build[id], o);
				const uint32_t child = add_child(id, child_cell, begin + bucket_start[o], begin + bucket_start[o + 1u], 0u);
				if (!node_limit_hit) {
#ifdef TESTS_ENABLED
					build[child].fine = split_fine;
#endif
					build[child].beside = overfull && !beside && c <= leaf_max; // one level: a beside node's children are leaves
				}
				stack.push_back(child);
				continue;
			}
			if (group_octants > 0u && (group_end - group_begin) + c > part) {
				flush_group();
			}
			if (group_octants == 0u) {
				group_begin = bucket_start[o];
				group_octant = o;
			}
			group_end = bucket_start[o + 1u];
			group_octants++;
		}
		flush_group();
	}
	if (node_limit_hit) {
		return fail("Offline HLOD node limit.", ERR_OUT_OF_MEMORY);
	}
	const uint64_t t_tree = OS::get_singleton()->get_ticks_usec();

	// ---------------------------------------------------------------- node table (BFS)
	LocalVector<uint32_t> bfs; // node index -> build index
	LocalVector<uint32_t> node_of_build;
	if (!resize_or_fail(node_of_build, build.size(), "gs_hlod::bake_world node_of_build")) {
		return false;
	}
	bfs.push_back(0u);
	node_of_build[0] = 0u;
	for (uint32_t i = 0; i < bfs.size(); i++) {
		const BuildNode &b = build[bfs[i]];
		for (uint32_t c = 0; c < b.children.size(); c++) {
			node_of_build[b.children[c]] = bfs.size();
			bfs.push_back(b.children[c]);
		}
	}
	const uint32_t node_count = bfs.size();
	if (!resize_or_fail(tree.nodes, node_count, "gs_hlod::bake_world nodes")) {
		return false;
	}
#ifdef TESTS_ENABLED
	if (p_params.capture) {
		p_params.capture->nodes.clear();
		p_params.capture->captured_bytes = 0u;
		p_params.capture->captured_nodes = 0u;
		if (!quality_selection || p_params.capture->max_bytes == 0u) {
			return fail("Candidate capture needs QUALITY_SELECTION and an explicit nonzero byte cap.");
		}
		if (!resize_or_fail(p_params.capture->nodes, node_count, "gs_hlod::bake_world capture nodes")) {
			return false;
		}
	}
#endif
	for (uint32_t i = 0; i < node_count; i++) {
		const BuildNode &b = build[bfs[i]];
		GaussianSplatHlodNode &node = tree.nodes[i];
		node = GaussianSplatHlodNode();
		node.cell = b.cell;
		node.parent = b.parent == kNoParent ? kNoParent : node_of_build[b.parent];
		node.child_count = b.children.size();
		node.first_child = b.children.is_empty() ? 0u : node_of_build[b.children[0]];
		node.flags = (b.children.is_empty() ? NODE_KIND_LEAF : NODE_KIND_MERGED) | b.flags;
	}

	// ---------------------------------------------------------------- leaves (§6.2)
	// Depth-first leaf order, so every subtree's leaves are contiguous; importance order inside.
	LocalVector<float> importance;
	if (!resize_or_fail(importance, n, "gs_hlod::bake_world importance")) {
		return false;
	}
	for (uint32_t i = 0; i < n; i++) {
		importance[i] = importance_area(p_input.gaussians[i]);
	}
	if (!resize_or_fail(r_result.leaf_gaussians, n, "gs_hlod::bake_world leaf_gaussians")) {
		return false;
	}
	if (sh_count > 0u && !resize_or_fail(r_result.leaf_sh_high_order, uint64_t(n) * sh_count, "gs_hlod::bake_world leaf_sh_high_order")) {
		return false;
	}
	if (!resize_or_fail(r_result.leaf_source_index, n, "gs_hlod::bake_world leaf_source_index")) {
		return false;
	}
	Vector<uint32_t> dfs_leaves, first_descendant_leaf, descendant_leaf_count;
	if (quality_selection) {
		if (!quality_resize_or_fail(dfs_leaves, node_count, "gs_hlod::quality dfs_leaves") ||
		    !quality_resize_or_fail(first_descendant_leaf, node_count, "gs_hlod::quality first_descendant_leaf") ||
		    !quality_resize_or_fail(descendant_leaf_count, node_count, "gs_hlod::quality descendant_leaf_count")) {
			return fail("Cannot allocate HLOD full-detail descendant ranges.", ERR_OUT_OF_MEMORY);
		}
	}
	uint32_t leaf_ordinal = 0u;
	uint32_t leaf_cursor = 0u;
	LocalVector<uint32_t> dfs;
	dfs.push_back(0u);
	while (!dfs.is_empty()) {
		const uint32_t node_index = dfs[dfs.size() - 1u];
		dfs.resize(dfs.size() - 1u);
		GaussianSplatHlodNode &node = tree.nodes[node_index];
		if (node.child_count > 0u) {
			for (uint32_t c = node.child_count; c > 0u; c--) {
				dfs.push_back(node.first_child + c - 1u);
			}
			continue;
		}
		const BuildNode &b = build[bfs[node_index]];
		uint32_t *range = perm.ptr() + b.begin;
		const uint32_t count = b.end - b.begin;
		const float *imp = importance.ptr();
		std::sort(range, range + count, [imp](uint32_t p_a, uint32_t p_b) {
			return imp[p_a] > imp[p_b] || (imp[p_a] == imp[p_b] && p_a < p_b);
		});
		if (quality_selection) {
			dfs_leaves.write[leaf_ordinal] = node_index;
			first_descendant_leaf.write[node_index] = leaf_ordinal++;
			descendant_leaf_count.write[node_index] = 1u;
		}
		node.payload_first = leaf_cursor;
		node.payload_count = count;
		// #1582: leaf centres in the route's exact cell-relative form, before any bound or interior is derived from them.
		double leaf_center[3];
		tree.node_cell_center(node, leaf_center);
		for (uint32_t i = 0; i < count; i++) {
			const uint32_t src = range[i];
			r_result.leaf_gaussians[leaf_cursor + i] = p_input.gaussians[src];
			if (snap) {
				snap_leaf_centre(r_result.leaf_gaussians[leaf_cursor + i], leaf_center, r_result);
			}
			r_result.leaf_source_index[leaf_cursor + i] = src;
			if (sh_count > 0u) {
				memcpy(r_result.leaf_sh_high_order.ptr() + uint64_t(leaf_cursor + i) * sh_count,
						p_input.sh_high_order + uint64_t(src) * sh_count, sizeof(Vector3) * sh_count);
			}
		}
		leaf_cursor += count;
	}
	tree.leaf_splat_count = n;

	// ---------------------------------------------------------------- interior merge (§6.3)
	// Bottom-up (reverse BFS). Every payload is node-relative: positions relative to the centre
	// of the node's cell; children are re-expressed relative to the parent's centre first.
	LocalVector<NodePayload> interior_payloads;
	if (!resize_or_fail(interior_payloads, node_count, "gs_hlod::bake_world interior_payloads")) {
		return false;
	}
	LocalVector<double> node_lo, node_hi; // world-frame bounds (double), 3 per node
	if (!resize_or_fail(node_lo, uint64_t(node_count) * 3u, "gs_hlod::bake_world node_lo") ||
			!resize_or_fail(node_hi, uint64_t(node_count) * 3u, "gs_hlod::bake_world node_hi")) {
		return false;
	}
	QualityScratch quality_scratch;
	uint64_t quality_bake_work_remaining = quality_resource_limits().bake_work;
	QualityPayload selected;
	const SplatSpan full_leaves = {r_result.leaf_gaussians.ptr(), r_result.leaf_sh_high_order.ptr(), n, sh_count};
	InteriorBakeScratch interior_scratch;
	InteriorBakeResult interior_result;
	SplatList children_frame;
	children_frame.sh_high_order_count = sh_count;
	LocalVector<SplatSpan> child_spans;
	uint64_t merge_usec = 0u, order_usec = 0u;

	uint64_t prepared_count = n;
	for (uint32_t node_index = node_count; node_index > 0u; node_index--) {
		if (offline_job_check() != OK) {
			return fail("Offline HLOD job stopped.", offline_job_check());
		}
		const uint32_t i = node_index - 1u;
		GaussianSplatHlodNode &node = tree.nodes[i];
		double center[3];
		tree.node_cell_center(node, center);
		BoundsAccumulator bounds;
		SplatSpan own;
		const double world_shift_leaf[3] = { 0.0, 0.0, 0.0 };
		double rel_shift[3]; // shift from the payload's frame to the world frame
		if (node.child_count == 0u) {
			own.gaussians = r_result.leaf_gaussians.ptr() + node.payload_first;
			own.sh_high_order = sh_count > 0u ? r_result.leaf_sh_high_order.ptr() + node.payload_first * sh_count : nullptr;
			own.count = node.payload_count;
			own.sh_high_order_count = sh_count;
			add_payload_bounds(own, world_shift_leaf, bounds); // absolute positions
			for (int a = 0; a < 3; a++) {
				rel_shift[a] = 0.0;
			}
		} else {
			uint32_t descendant_count = 0u;
			const uint32_t first_leaf = quality_selection ? first_descendant_leaf[node.first_child] : 0u;
			if (quality_selection) {
				for (uint32_t c = 0; c < node.child_count; ++c) {
					const uint32_t child = node.first_child + c;
					if (first_leaf > leaf_ordinal || descendant_count > leaf_ordinal - first_leaf ||
					    first_descendant_leaf[child] != first_leaf + descendant_count ||
					    descendant_leaf_count[child] > leaf_ordinal - first_leaf - descendant_count) {
						return fail("HLOD descendant leaf ranges are not contiguous.");
					}
					descendant_count += descendant_leaf_count[child];
				}
				first_descendant_leaf.write[i] = first_leaf;
				descendant_leaf_count.write[i] = descendant_count;
			}
			// Children in this node's frame.
			children_frame.clear();
			child_spans.resize(node.child_count);
			double max_child_error = 0.0;
			for (uint32_t c = 0; c < node.child_count; c++) {
				const uint32_t ci = node.first_child + c;
				const GaussianSplatHlodNode &child = tree.nodes[ci];
				max_child_error = MAX(max_child_error, double(child.geometric_error));
				SplatSpan src;
				double shift[3];
				if (child.child_count == 0u) {
					src.gaussians = r_result.leaf_gaussians.ptr() + child.payload_first;
					src.sh_high_order = sh_count > 0u ? r_result.leaf_sh_high_order.ptr() + child.payload_first * sh_count : nullptr;
					src.count = child.payload_count;
					for (int a = 0; a < 3; a++) {
						shift[a] = -center[a];
					}
				} else {
					src = interior_payloads[ci].span();
					double child_center[3];
					tree.node_cell_center(child, child_center);
					for (int a = 0; a < 3; a++) {
						shift[a] = child_center[a] - center[a];
					}
				}
				src.sh_high_order_count = sh_count;
				const uint32_t base = children_frame.size();
				const Error appended = children_frame.append(src, 0u, src.count,
						"gs_hlod::bake_world children_frame_gaussians", "gs_hlod::bake_world children_frame_sh_high_order");
				if (appended != OK) {
					return fail(vformat("HLOD node %d: cannot gather the children's payloads.", i),
							appended == ERR_OUT_OF_MEMORY ? ERR_OUT_OF_MEMORY : ERR_INVALID_DATA);
				}
				for (uint32_t k = base; k < children_frame.size(); k++) {
					Vector3 &p = children_frame.gaussians[k].position;
					p = Vector3(real_t(double(p.x) + shift[0]), real_t(double(p.y) + shift[1]), real_t(double(p.z) + shift[2]));
				}
				child_spans[c] = SplatSpan();
			}
			// Spans into the converted children (after all appends, so pointers are stable).
			uint32_t offset = 0u;
			for (uint32_t c = 0; c < node.child_count; c++) {
				const uint32_t ci = node.first_child + c;
				const uint32_t cnt = tree.nodes[ci].child_count == 0u ? tree.nodes[ci].payload_count : interior_payloads[ci].size();
				child_spans[c].gaussians = children_frame.gaussians.ptr() + offset;
				child_spans[c].sh_high_order = sh_count > 0u ? children_frame.sh_high_order.ptr() + uint64_t(offset) * sh_count : nullptr;
				child_spans[c].count = cnt;
				child_spans[c].sh_high_order_count = sh_count;
				offset += cnt;
			}
			const double edge = tree.node_cell_edge(node);
			// Reserve the largest possible winner BEFORE the merge or selection allocates it.
			const uint64_t winner_bound = MIN(uint64_t(kMaxNodeSplats), (uint64_t(offset) + 3u) / 4u);
			if (active_offline_job && winner_bound > active_offline_job->prepared - prepared_count) {
				return fail("Offline HLOD prepared-splat limit.", ERR_OUT_OF_MEMORY);
			}
			const Vector3 grid_origin(real_t(-0.5 * edge), real_t(-0.5 * edge), real_t(-0.5 * edge));
			String error;
			Error interior_code = ERR_INVALID_DATA;
			InteriorBakeParams interior = p_params.interior;
			interior.preserve_layers = !quality_selection;
			interior.interior_children = 0;
			for (uint32_t c = 0; c < node.child_count; ++c) {
				if (!tree.nodes[node.first_child + c].is_leaf()) {
					interior.interior_children |= uint8_t(1u << c);
				}
			}
			if (!bake_interior_node(child_spans.ptr(), node.child_count, grid_origin, edge, max_child_error,
						interior, interior_scratch, interior_result, &error, &interior_code)) {
				return fail(vformat("HLOD node %d: %s", i, error), interior_code == ERR_OUT_OF_MEMORY ? ERR_OUT_OF_MEMORY : ERR_INVALID_DATA);
			}
			if (interior_result.used_layer_merge) {
				tree.bake_rule_version = kLayerBakeRuleVersion;
			}
			merge_usec += interior_result.merge_usec;
			tree.bake_stats.region_keyed_interior_bytes += interior_result.region_keyed_interior_bytes;
			tree.bake_stats.single_region_interior_bytes += interior_result.single_region_interior_bytes;
			order_usec += interior_result.order_usec;
			NodePayload &chosen = interior_payloads[i];
			if (quality_selection) {
				Error quality_error = quality_select(tree, dfs_leaves, first_leaf, descendant_count, full_leaves,
				                                     interior_result.payload.size(), center, quality_scratch, selected);
				QualityBandResult quality;
				if (quality_error == OK) {
					quality_error = quality_compare_band(children_frame.span(), interior_result.payload.span(), selected.span(),
					                                p_input.sh_first_order_count, interior_result.geometric_error,
					                                quality_scratch, quality, &quality_bake_work_remaining);
				}
				if (quality_error != OK) {
					return fail(vformat("HLOD node %d: full-SH candidate quality evaluation failed (error %d).", i,
					                    quality_error),
					            quality_error);
				}
#ifdef TESTS_ENABLED
				if (CandidateCapture *capture = p_params.capture) {
					// Charge BEFORE copying: both candidates, payload plus SH, checked arithmetic.
					const uint64_t per_splat = sizeof(Gaussian) + uint64_t(sh_count) * sizeof(Vector3);
					const uint64_t splats = uint64_t(interior_result.payload.size()) + uint64_t(selected.size());
					if (per_splat != 0u && splats > (UINT64_MAX - capture->captured_bytes) / per_splat) {
						return fail("Candidate capture byte accounting overflowed.", ERR_OUT_OF_MEMORY);
					}
					const uint64_t charge = splats * per_splat;
					if (capture->captured_bytes + charge > capture->max_bytes) {
						return fail(vformat("Candidate capture exceeds its %d byte cap at node %d.", capture->max_bytes, i),
						            ERR_OUT_OF_MEMORY);
					}
					CandidateCapture::Node &kept = capture->nodes[i];
					kept.sat = interior_result.payload; // deep copy: the baker may still move the original
					kept.area = selected;               // shares the COW buffers; the baker may move its handle
					kept.use_merged = quality.use_merged;
					kept.captured = true;
					capture->captured_bytes += charge;
					++capture->captured_nodes;
				}
#endif
				chosen.use_selected = !quality.use_merged;
				if (quality.use_merged) {
					chosen.merged = std::move(interior_result.payload);
				} else {
					chosen.selected = std::move(selected);
					interior_result.payload.clear();
				}
				node.flags =
				        (node.flags & ~kNodeFlagKindMask) | (quality.use_merged ? NODE_KIND_MERGED : NODE_KIND_SELECTED);
				node.error_chosen = quality.use_merged ? quality.merged_error : quality.selected_error;
				node.error_rejected = quality.use_merged ? quality.selected_error : quality.merged_error;
			} else {
				chosen.merged = std::move(interior_result.payload);
			}
			node.geometric_error = round_up(interior_result.geometric_error);
			// Monotone after float rounding: a parent's error is at least twice its children's
			// in double; keep it >= every child after rounding too.
			for (uint32_t c = 0; c < node.child_count; c++) {
				node.geometric_error = MAX(node.geometric_error, tree.nodes[node.first_child + c].geometric_error);
			}
			own = interior_payloads[i].span();
			prepared_count += own.count;
			for (int a = 0; a < 3; a++) {
				rel_shift[a] = center[a];
			}
			add_payload_bounds(own, rel_shift, bounds);
			uint32_t tallest = 0u;
			for (uint32_t c = 0; c < node.child_count; c++) {
				const uint32_t ci = node.first_child + c;
				const double clo[3] = { node_lo[ci * 3u], node_lo[ci * 3u + 1u], node_lo[ci * 3u + 2u] };
				const double chi[3] = { node_hi[ci * 3u], node_hi[ci * 3u + 1u], node_hi[ci * 3u + 2u] };
				bounds.add(clo, chi);
				tallest = MAX(tallest, tree.nodes[ci].height);
			}
			node.height = tallest + 1u;
		}

		set_node_payload_semantics(node, own);
		// Store bounds relative to the cell centre, rounded outward; record the world bounds the
		// validator will reconstruct, so parents contain exactly what children store.
		for (int a = 0; a < 3; a++) {
			node.aabb_min[a] = round_down_offset(center[a], bounds.lo[a]);
			node.aabb_max[a] = round_up_offset(center[a], bounds.hi[a]);
			node_lo[i * 3u + a] = center[a] + double(node.aabb_min[a]);
			node_hi[i * 3u + a] = center[a] + double(node.aabb_max[a]);
		}
		const double mid[3] = { 0.5 * (node_lo[i * 3u] + node_hi[i * 3u]), 0.5 * (node_lo[i * 3u + 1u] + node_hi[i * 3u + 1u]),
			0.5 * (node_lo[i * 3u + 2u] + node_hi[i * 3u + 2u]) };
		double radius = payload_radius(own, rel_shift, mid);
		for (int a = 0; a < 3; a++) {
			radius = MAX(radius, 0.5 * (double(node.aabb_max[a]) - double(node.aabb_min[a])));
		}
		for (uint32_t c = 0; c < node.child_count; c++) {
			const uint32_t ci = node.first_child + c;
			const double cmid[3] = { 0.5 * (node_lo[ci * 3u] + node_hi[ci * 3u]), 0.5 * (node_lo[ci * 3u + 1u] + node_hi[ci * 3u + 1u]),
				0.5 * (node_lo[ci * 3u + 2u] + node_hi[ci * 3u + 2u]) };
			const double d[3] = { cmid[0] - mid[0], cmid[1] - mid[1], cmid[2] - mid[2] };
			radius = MAX(radius, std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]) + double(tree.nodes[ci].radius));
		}
		node.radius = round_up(radius);
	}

	// ---------------------------------------------------------------- interior section (BFS)
	uint64_t interior_total = 0u;
	for (uint32_t i = 0; i < node_count; i++) {
		interior_total += interior_payloads[i].size();
	}
	if (uint64_t(n) + interior_total > uint64_t(UINT32_MAX)) {
		return fail("HLOD payload exceeds the 32-bit splat index space.");
	}
	// The loader refuses an SH section over UINT32_MAX vectors; refuse to bake one it cannot load.
	if ((uint64_t(n) + interior_total) * uint64_t(sh_count) > uint64_t(UINT32_MAX)) {
		return fail("HLOD payload's SH section exceeds the 32-bit element count the loader accepts.");
	}
	tree.interior_splat_count = uint32_t(interior_total);
	if (!resize_or_fail(tree.interior_gaussians, tree.interior_splat_count, "gs_hlod::bake_world interior_gaussians")) {
		return false;
	}
	if (sh_count > 0u && !resize_or_fail(tree.interior_sh_high_order, uint64_t(tree.interior_splat_count) * sh_count,
								 "gs_hlod::bake_world interior_sh_high_order")) {
		return false;
	}
	uint32_t interior_cursor = 0u;
	for (uint32_t i = 0; i < node_count; i++) {
		GaussianSplatHlodNode &node = tree.nodes[i];
		if (node.child_count == 0u) {
			continue;
		}
		const SplatSpan payload = interior_payloads[i].span();
		node.payload_first = uint64_t(n) + interior_cursor;
		node.payload_count = payload.count;
		memcpy(tree.interior_gaussians.ptr() + interior_cursor, payload.gaussians, sizeof(Gaussian) * payload.count);
		if (sh_count > 0u) {
			memcpy(tree.interior_sh_high_order.ptr() + uint64_t(interior_cursor) * sh_count, payload.sh_high_order,
			       sizeof(Vector3) * payload.count * sh_count);
		}
		interior_cursor += payload.count;
	}
	tree.interior_resident = true;

	String reason;
	Error validation_error = OK;
#ifdef TESTS_ENABLED
	if (candidate) { tree.bake_rule_version = kCoverageCandidateRule; }
#endif
	if (!gs_hlod_validate_tree(tree, &reason, &validation_error)) {
		return fail(vformat("HLOD bake tree validation failed: %s", reason), validation_error);
	}
	const uint64_t t_end = OS::get_singleton()->get_ticks_usec();
	tree.bake_stats.tree_build_ms = double(t_tree - t_start) / 1000.0;
	tree.bake_stats.merge_ms = double(merge_usec) / 1000.0;
	tree.bake_stats.order_ms = double(order_usec) / 1000.0;
	tree.bake_stats.total_ms = double(t_end - t_start) / 1000.0;
	tree.bake_stats.index_split_groups = index_split_groups;
	tree.has_bake_stats = true;
	// The last merge, flattening and validation can cross the deadline or observe
	// cancellation after the loop's last poll. Never publish that job's output.
	if (merge_only_job) {
		const Error stopped = offline_job_check();
		if (stopped != OK) {
			return fail("Offline MERGE_ONLY job stopped before publishing the result.", stopped);
		}
	}
	rollback.commit();
	return true;
}

} // namespace gs_hlod
