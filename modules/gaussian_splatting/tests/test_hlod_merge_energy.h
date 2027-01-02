#pragma once
// #1741: merged HLOD levels must keep the coverage (brightness) of what they replace.
// The oracle rasterises the coverage 1 - prod(1 - alpha_i G_i) of flat splats seen along their normal, for the
// members of a merge and for its result, and for whole levels against their leaves. It is independent of the
// merge's own estimate of that coverage.

#include "test_gaussian_splat_hlod.h"

#include <cmath>

namespace TestHlodMergeEnergy {

struct Lcg {
	uint64_t state;
	explicit Lcg(uint64_t p_seed) :
			state(p_seed * 6364136223846793005ull + 1442695040888963407ull) {}
	double next() { // [0, 1)
		state = state * 6364136223846793005ull + 1442695040888963407ull;
		return double(state >> 11) * (1.0 / 9007199254740992.0);
	}
	double range(double p_lo, double p_hi) { return p_lo + (p_hi - p_lo) * next(); }
};

inline Gaussian flat_splat(double p_x, double p_y, double p_sx, double p_sy, double p_alpha) {
	Gaussian g;
	g.position = Vector3(real_t(p_x), real_t(p_y), 0.0f);
	g.scale = Vector3(real_t(p_sx), real_t(p_sy), real_t(1e-4));
	g.rotation = Quaternion();
	g.opacity = float(p_alpha);
	g.sh_dc = Color(0.5f, 0.5f, 0.5f, 1.0f);
	return g;
}

// Draws x, y, then alpha, in that order (the order of evaluation of function arguments is unspecified).
inline Gaussian random_flat_splat(Lcg &r_rng, double p_x0, double p_x1, double p_y0, double p_y1, double p_s, double p_a0,
		double p_a1) {
	const double x = r_rng.range(p_x0, p_x1);
	const double y = r_rng.range(p_y0, p_y1);
	const double alpha = r_rng.range(p_a0, p_a1);
	return flat_splat(x, y, p_s, p_s, alpha);
}


// Coverage of p_splats seen along z on [p_lo, p_hi]^2 at p_n x p_n samples.
inline double raster_coverage(const Gaussian *p_splats, uint32_t p_count, double p_lo, double p_hi, uint32_t p_n) {
	LocalVector<double> transmittance;
	transmittance.resize(p_n * p_n);
	for (uint32_t i = 0; i < p_n * p_n; ++i) {
		transmittance[i] = 1.0;
	}
	const double step = (p_hi - p_lo) / double(p_n);
	for (uint32_t s = 0; s < p_count; ++s) {
		const Gaussian &g = p_splats[s];
		double cov[6];
		TestGaussianSplatHlod::hlod_covariance(g, cov);
		const double a = cov[0], b = cov[1], d = cov[3];
		const double det = a * d - b * b;
		if (!(det > 0.0)) {
			continue;
		}
		const double ia = d / det, ib = -b / det, id = a / det;
		const double rx = 4.0 * std::sqrt(a), ry = 4.0 * std::sqrt(d);
		const double cx = double(g.position.x), cy = double(g.position.y);
		const int x0 = MAX(0, int(std::floor((cx - rx - p_lo) / step))), x1 = MIN(int(p_n) - 1, int(std::ceil((cx + rx - p_lo) / step)));
		const int y0 = MAX(0, int(std::floor((cy - ry - p_lo) / step))), y1 = MIN(int(p_n) - 1, int(std::ceil((cy + ry - p_lo) / step)));
		const double alpha = CLAMP(double(g.opacity), 0.0, 1.0);
		for (int y = y0; y <= y1; ++y) {
			const double dy = p_lo + (double(y) + 0.5) * step - cy;
			for (int x = x0; x <= x1; ++x) {
				const double dx = p_lo + (double(x) + 0.5) * step - cx;
				const double q = ia * dx * dx + 2.0 * ib * dx * dy + id * dy * dy;
				transmittance[uint32_t(y) * p_n + uint32_t(x)] *= 1.0 - alpha * std::exp(-0.5 * q);
			}
		}
	}
	double covered = 0.0;
	for (uint32_t i = 0; i < p_n * p_n; ++i) {
		covered += 1.0 - transmittance[i];
	}
	return covered * step * step;
}

enum class ClusterKind { DENSE_GROUND, MEDIUM, SPARSE, STRIP };

// Members of one merge cell inside the unit square, as the cases of the #1741 measurement.
inline void make_cluster(ClusterKind p_kind, uint32_t p_count, Lcg &r_rng, LocalVector<Gaussian> &r_out) {
	r_out.clear();
	for (uint32_t i = 0; i < p_count; ++i) {
		const double inv = 1.0 / std::sqrt(double(p_count));
		switch (p_kind) {
			case ClusterKind::DENSE_GROUND: {
				const double s = 0.7 * inv;
				r_out.push_back(random_flat_splat(r_rng, 0.0, 1.0, 0.0, 1.0, s, 0.8, 0.99));
			} break;
			case ClusterKind::MEDIUM: {
				const double s = 0.4 * inv;
				r_out.push_back(random_flat_splat(r_rng, 0.0, 1.0, 0.0, 1.0, s, 0.5, 0.9));
			} break;
			case ClusterKind::SPARSE: {
				r_out.push_back(random_flat_splat(r_rng, 0.0, 1.0, 0.0, 1.0, 0.05, 0.2, 0.6));
			} break;
			case ClusterKind::STRIP: {
				r_out.push_back(random_flat_splat(r_rng, 0.0, 1.0, 0.495, 0.505, 0.04, 0.6, 0.95));
			} break;
		}
	}
}

// #1741 parent rule. Counts the leaves that sit beside a subtree and hold more than a quarter leaf (r_dense), and the
// parents that have both a leaf and a subtree (r_mixed, so a test can show it saw the case it guards).
inline void leaves_beside_subtrees(const GaussianSplatHlodTree &p_tree, uint32_t p_leaf_max, uint32_t &r_dense, uint32_t &r_mixed) {
	r_dense = r_mixed = 0u;
	for (const GaussianSplatHlodNode &n : p_tree.nodes) {
		bool subtree = false, leaf = false;
		for (uint32_t c = n.first_child; c < n.first_child + n.child_count; ++c) {
			subtree = subtree || !p_tree.nodes[c].is_leaf();
			leaf = leaf || p_tree.nodes[c].is_leaf();
		}
		if (!subtree || !leaf) {
			continue;
		}
		++r_mixed;
		for (uint32_t c = n.first_child; c < n.first_child + n.child_count; ++c) {
			r_dense += p_tree.nodes[c].is_leaf() && p_tree.nodes[c].payload_count > MAX(p_leaf_max / 4u, 1u) ? 1u : 0u;
		}
	}
}

} // namespace TestHlodMergeEnergy

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] a sat merge keeps the coverage of its members (#1741)") {
	using namespace TestHlodMergeEnergy;
	// Today's rule alpha = min(1 - exp(-M / C), 0.99) with k <= 1.25 kept 0.66 to 0.97 of it (#1741), which compounds
	// level by level. The bound leaves room for the estimate, not for a lost share of the light.
	const ClusterKind kinds[] = { ClusterKind::DENSE_GROUND, ClusterKind::MEDIUM, ClusterKind::SPARSE, ClusterKind::STRIP };
	const char *names[] = { "dense ground", "medium", "sparse", "strip" };
	const uint32_t counts[] = { 4u, 16u, 64u };
	double ratio_sum = 0.0;
	uint32_t cases = 0u;
	for (uint32_t k = 0; k < 4u; ++k) {
		for (uint32_t c = 0; c < 3u; ++c) {
			for (uint64_t seed = 1; seed <= 3; ++seed) {
				Lcg rng(seed * 97u + k * 13u + c);
				LocalVector<Gaussian> members;
				make_cluster(kinds[k], counts[c], rng, members);
				LocalVector<uint32_t> index;
				for (uint32_t i = 0; i < members.size(); ++i) {
					index.push_back(i);
				}
				const gs_hlod::SplatSpan span = TestGaussianSplatHlod::hlod_span(members);
				Gaussian merged;
				gs_hlod::merge_cell_sat(span, index.ptr(), index.size(), merged, nullptr, nullptr);
				const double before = raster_coverage(members.ptr(), members.size(), -1.5, 2.5, 320u);
				const double after = raster_coverage(&merged, 1u, -1.5, 2.5, 320u);
				const double ratio = after / before;
				CAPTURE(names[k]);
				CAPTURE(counts[c]);
				CAPTURE(seed);
				CAPTURE(ratio);
				CHECK(ratio >= 0.80);
				CHECK(ratio <= 1.10);
				ratio_sum += ratio;
				++cases;
			}
		}
	}
	const double mean = ratio_sum / double(cases);
	CAPTURE(mean);
	CHECK(mean >= 0.95);
	CHECK(mean <= 1.05);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] how much coarser merge levels of a dense ground darken, at the border and inside (#1741)") {
	using namespace TestHlodMergeEnergy;
	// A dense, opaque ground of 4096 leaves in the unit square; each level merges the previous one at twice the cell
	// size, as the bake's interior levels do, six levels deep. Seen from above, measured twice: over a window that
	// includes the border (merged splats that spill over the edge count) and over the interior [0.25, 0.75]^2 only,
	// where a splat that spills into a neighbour covers what is covered already. The levels still darken there.
	// Measured with this rule (24 Dec): 1.00 / 0.980 / 0.946 / 0.902 / 0.866 / 0.839 with the border and 1.00 / 0.975 /
	// 0.933 / 0.877 / 0.820 / 0.770 inside, for depth 1 to 6 (the review model of the rule before #1741: 0.48 at depth
	// 4). The floors sit 0.02 below the measured values, so a step back towards the old loss fails; they do not claim
	// the levels keep the brightness.
	static constexpr double kBorderFloor[6] = { 0.98, 0.96, 0.925, 0.88, 0.845, 0.82 };
	static constexpr double kInsideFloor[6] = { 0.98, 0.955, 0.91, 0.855, 0.80, 0.75 };
	Lcg rng(1741u);
	LocalVector<Gaussian> leaves;
	for (uint32_t i = 0; i < 4096u; ++i) {
		leaves.push_back(random_flat_splat(rng, 0.0, 1.0, 0.0, 1.0, 0.7 / 64.0, 0.8, 0.99));
	}
	const double reference = raster_coverage(leaves.ptr(), leaves.size(), -0.25, 1.25, 768u);
	const double reference_inside = raster_coverage(leaves.ptr(), leaves.size(), 0.25, 0.75, 512u);
	gs_hlod::MergeScratch scratch;
	gs_hlod::SplatList level;
	level.gaussians = leaves;
	double eps = 1.0 / 64.0;
	for (uint32_t depth = 1; depth <= 6u; ++depth, eps *= 2.0) {
		gs_hlod::SplatList coarser;
		const gs_hlod::SplatSpan span = level.span();
		if (gs_hlod::merge_at_eps(span, Vector3(0, 0, 0), eps, scratch, coarser) != OK || coarser.size() == 0u) {
			FAIL("merge_at_eps failed at level ", depth);
			return;
		}
		const double covered = raster_coverage(coarser.gaussians.ptr(), coarser.size(), -0.25, 1.25, 768u) / reference;
		const double inside = raster_coverage(coarser.gaussians.ptr(), coarser.size(), 0.25, 0.75, 512u) / reference_inside;
		MESSAGE("#1741 ground level ", depth, ": ", coarser.size(), " splats, coverage ", covered, " of the leaves, inside ",
				inside);
		CAPTURE(depth);
		CAPTURE(coarser.size());
		CAPTURE(covered);
		CAPTURE(inside);
		CHECK(covered <= 1.10);
		CHECK(inside <= 1.10);
		CHECK(covered >= kBorderFloor[depth - 1u]);
		CHECK(inside >= kInsideFloor[depth - 1u]);
		level.gaussians = coarser.gaussians;
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] the sampled coverage of a large cell does not depend on the order of its members (#1741)") {
	using namespace TestHlodMergeEnergy;
	// #1741 review: one large splat over 1,023 small ones, more than the 512 members summed exactly. Dividing the
	// sampled overlap by the full mass gave alpha 0.735 or 0.99 by the order of the members. The canonical order and
	// the ratio estimate make every order give the same merged splat (up to the rounding of the moment sums).
	Lcg rng(17412u);
	LocalVector<Gaussian> members;
	for (uint32_t i = 0; i < 1023u; ++i) {
		members.push_back(random_flat_splat(rng, 0.0, 4.0, 0.0, 4.0, 0.05, 0.6, 0.6));
	}
	members.push_back(flat_splat(2.0, 2.0, 1.5, 1.5, 0.6));
	const gs_hlod::SplatSpan span = TestGaussianSplatHlod::hlod_span(members);
	Gaussian reference;
	bool have_reference = false;
	for (uint32_t order = 0; order < 4u; ++order) {
		LocalVector<uint32_t> index;
		for (uint32_t i = 0; i < members.size(); ++i) {
			index.push_back(i);
		}
		if (order == 1u) { // the large splat first
			std::swap(index[0], index[members.size() - 1u]);
		} else if (order >= 2u) { // shuffled
			Lcg shuffle(order);
			for (uint32_t i = members.size() - 1u; i > 0u; --i) {
				std::swap(index[i], index[uint32_t(shuffle.next() * double(i + 1u))]);
			}
		}
		Gaussian merged;
		gs_hlod::merge_cell_sat(span, index.ptr(), index.size(), merged, nullptr, nullptr);
		CAPTURE(order);
		CAPTURE(merged.opacity);
		if (!have_reference) {
			reference = merged;
			have_reference = true;
			continue;
		}
		// The moment fit sums in member order, so the last bits may differ; the sampled estimate itself does not.
		CHECK(Math::abs(double(merged.opacity) - double(reference.opacity)) <= 1e-5);
		CHECK((merged.scale - reference.scale).length() <= 1e-5 * reference.scale.length());
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] the sampled coverage of a line and of a lattice stays near the exact value (#1741)") {
	using namespace TestHlodMergeEnergy;
	// #1741 review: a stride over a spatial order never paired near neighbours, so a line along x or an exact lattice
	// came out at 0.25 to 1.9 of the exact value (alpha 0.50 instead of 0.99). The hash order with 512 sampled members
	// keeps lines and lattices of 1,024 and 4,096 members within 0.95 to 1.05 (lane F, 24 Dec, eight hash salts in
	// golden_merge_energy.py); the bound leaves a margin of 0.02. The exact value is summed here over all pairs with the
	// same formula, in the plane of the splats (x, y).
	const double sigma = 0.05;
	const double u[3] = { 1.0, 0.0, 0.0 }, v[3] = { 0.0, 1.0, 0.0 };
	for (uint32_t n : { 1024u, 4096u }) {
		for (bool lattice : { false, true }) {
			LocalVector<Gaussian> members;
			const uint32_t side = uint32_t(std::lround(std::sqrt(double(n))));
			for (uint32_t i = 0; i < n; ++i) {
				const double x = lattice ? double(i % side) * sigma : double(i) * sigma;
				const double y = lattice ? double(i / side) * sigma : 0.0;
				members.push_back(flat_splat(x, y, sigma, sigma, 0.9));
			}
			LocalVector<uint32_t> index;
			for (uint32_t i = 0; i < n; ++i) {
				index.push_back(i);
			}
			const gs_hlod::SplatSpan span = TestGaussianSplatHlod::hlod_span(members);
			const double sampled = gs_hlod::members_coverage(span, index.ptr(), n, u, v);
			// Exact: isotropic members of equal size, so integral(G_i G_j) = 2 pi s^2 s^2 / (2 s^2) exp(-d^2 / (4 s^2)).
			const double s2 = double(members[0].scale.x) * double(members[0].scale.x);
			double mass = 0.0, overlap = 0.0;
			for (uint32_t i = 0; i < n; ++i) {
				const double ai = double(members[i].opacity);
				mass += ai * 2.0 * Math::PI * s2;
				for (uint32_t j = i + 1u; j < n; ++j) {
					const double dx = double(members[i].position.x) - double(members[j].position.x);
					const double dy = double(members[i].position.y) - double(members[j].position.y);
					const double q = (dx * dx + dy * dy) / (2.0 * s2);
					if (q <= 60.0) {
						overlap += ai * double(members[j].opacity) * Math::PI * s2 * std::exp(-0.5 * q);
					}
				}
			}
			const double rho = 2.0 * overlap / mass;
			const double exact = mass * (-std::expm1(-rho)) / rho;
			CAPTURE(n);
			CAPTURE(lattice);
			CAPTURE(sampled / exact);
			CHECK(sampled / exact >= 0.93);
			CHECK(sampled / exact <= 1.07);
		}
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] no leaf beside a deeper sibling keeps more than a quarter leaf (#1741)") {
	using namespace TestHlodMergeEnergy;
	// A 64 m ground of moderate density with a dense 8 m patch in one corner. The cells around the patch have one
	// overfull octant (the patch) and small ones. Before #1741 the small ones were grouped into one leaf of up to
	// leaf_max splats, which keeps its full detail as soon as the parent refines for the patch's sake.
	Lcg rng(17411u);
	LocalVector<Gaussian> ground;
	for (uint32_t i = 0; i < 3000u; ++i) {
		ground.push_back(random_flat_splat(rng, 0.0, 64.0, 0.0, 64.0, 0.5, 0.9, 0.9));
	}
	for (uint32_t i = 0; i < 3000u; ++i) {
		ground.push_back(random_flat_splat(rng, 0.0, 8.0, 0.0, 8.0, 0.08, 0.9, 0.9));
	}
	for (uint32_t leaf_max : { 256u, 1024u }) {
		CAPTURE(leaf_max);
		gs_hlod::BakeResult baked;
		String reason;
		if (!TestGaussianSplatHlod::hlod_bake(ground, leaf_max, baked, &reason)) {
			FAIL("bake failed: ", reason);
			return;
		}
		uint32_t dense = 0u, mixed = 0u;
		leaves_beside_subtrees(baked.tree, leaf_max, dense, mixed);
		CAPTURE(mixed);
		CHECK(mixed > 0u); // the fixture has the case
		CHECK(dense == 0u);
		CHECK(baked.leaf_gaussians.size() == ground.size());
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] a supported sheet retains projected mass without boosting its rim (#1972)") {
	using namespace gs_hlod;
	// Nine cells, four equal samples per cell. Only the middle one has four neighbours.
	for (int control = 0; control < 3; ++control) {
		const float s = control == 1 ? 0.002f : 0.004f; // disjoint or touching
		LocalVector<Gaussian> members;
		for (int i = 0; i < 6; ++i) {
			for (int j = 0; j < 6; ++j) {
				Gaussian g;
				g.position = Vector3((i + 0.5f) / 128, 0.1f, (j + 0.5f) / 128);
				g.scale = Vector3(s, 0.3f * s, s);
				g.rotation = Quaternion();
				g.opacity = 0.9f;
				members.push_back(g);
			}
		}
		const SplatSpan child = TestGaussianSplatHlod::hlod_span(members);
		InteriorBakeScratch scratch;
		InteriorBakeResult results[2];
		String error;
		for (int pass = 0; pass < 2; ++pass) {
			InteriorBakeParams options;
			options.interior_children = control == 2 ? 1 : 0; // never refit proxies
			options.coverage_candidate = pass == 1;
			if (!bake_interior_node(&child, 1, Vector3(), 1.0, 0.0, options, scratch, results[pass], &error) ||
					results[pass].payload.gaussians.size() != 9u) {
				FAIL("expected nine merge cells ", error);
				return;
			}
		}
		uint32_t changed = 0;
		for (const Gaussian &g : results[1].payload.gaussians) {
			// Importance ordering can change. Join on the unchanged centre.
			const Gaussian *original = nullptr;
			for (const Gaussian &other : results[0].payload.gaussians) {
				if (other.position == g.position) { original = &other; }
			}
			if (!original) { FAIL("centre moved"); return; }
			if (control != 0 || g.position.x != 3.0f / 128 || g.position.z != 3.0f / 128) {
				CHECK(g.scale == original->scale);
				CHECK(g.rotation == original->rotation);
				CHECK(g.opacity == original->opacity);
				continue;
			}
			++changed;
			CHECK(g.opacity == members[0].opacity);
			CHECK(g.scale == members[0].scale * 2);
			double cov[6];
			TestGaussianSplatHlod::hlod_covariance(g, cov);
			for (double mu : { 1.0, 1.6 / 9.0, 0.0 }) {
				const double area = std::sqrt(cov[0] * (mu * mu * cov[5] + (1 - mu * mu) * cov[3]));
				const double reference = 4.0 * s * s * std::sqrt(mu * mu + 0.09 * (1 - mu * mu));
				CHECK(std::abs(area / reference - 1.0) < 1e-5);
			}
		}
		CHECK(changed == (control == 0 ? 1u : 0u));
	}
}
