#pragma once

// HLOD slice S1a (ADR docs/architecture/adr-hlod-streaming.md at 74bf3699702): the `sat` merge,
// the world-aligned octree bake, the .gsplatworld v3 format and the importer bake (tests 3 and 4
// of the ADR's §8).
//
// The merge golden numbers come from the ADR's Python prototype (`hlod.merge_rep(rep, bmin, eps,
// 'sat')`, with the single-child identity fix) run on the same fixture, which this file
// regenerates bit-exactly: positions, scales and opacities are built from a 32-bit hash with float
// operations that are exact (power-of-two scaling) or single IEEE roundings, so Python (numpy
// float32) and C++ produce identical inputs.

#include "test_macros.h"

#include "../core/gaussian_splat_hlod_bake.h"
#include "../core/gaussian_splat_hlod_job.h"
#include "../core/gaussian_splat_hlod_merge.h"
#include "../core/gaussian_splat_hlod_quality.h"
#include "../core/gaussian_splat_hlod_tree.h"
#include "hlod_leaf_snap_oracle.h"
#include "../core/gaussian_splat_world.h"
#include "../core/gs_vector_alloc.h"
#include "../io/gaussian_splat_world_io.h"
#include "../io/resource_importer_gsplatworld.h"
#include "../lod/hlod_runtime_cut.h"

#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/compression.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_saver.h"
#include "core/error/error_macros.h"
#include "core/math/geometry_3d.h"
#include "core/math/math_funcs.h"
#include "core/math/projection.h"
#include "core/os/os.h"

#include <algorithm>
#include <cmath>
#include <cfloat>
#include <cstring>
#include <limits>
#include <string>

namespace TestGaussianSplatHlod {

inline uint32_t hlod_fixture_hash(uint32_t p_x) {
	p_x ^= p_x >> 16u;
	p_x *= 0x7feb352du;
	p_x ^= p_x >> 15u;
	p_x *= 0x846ca68bu;
	p_x ^= p_x >> 16u;
	return p_x;
}

inline float hlod_fixture_unit(uint32_t p_i, uint32_t p_k, uint32_t p_seed) {
	return float(hlod_fixture_hash(p_i * 8u + p_k + p_seed) >> 8u) * (1.0f / 16777216.0f);
}

// p_ground flat splats on a 32 m x 32 m patch centred on the origin (quadtree-like content) and
// p_crown volumetric splats in a 4 m cube (octree-like content). Mirrors golden_merge.py fixture().
inline void hlod_make_fixture(uint32_t p_ground, uint32_t p_crown, LocalVector<Gaussian> &r_out) {
	static const Quaternion quats[5] = {
		Quaternion(0.0f, 0.0f, 0.0f, 1.0f),
		Quaternion(0.6f, 0.0f, 0.0f, 0.8f),
		Quaternion(0.0f, 0.6f, 0.0f, 0.8f),
		Quaternion(0.0f, 0.0f, 0.6f, 0.8f),
		Quaternion(0.5f, 0.5f, 0.5f, 0.5f),
	};
	r_out.clear();
	r_out.resize(p_ground + p_crown);
	for (uint32_t i = 0; i < p_ground; i++) {
		float u[8];
		for (uint32_t k = 0; k < 8u; k++) {
			u[k] = hlod_fixture_unit(i, k, 0x1000u);
		}
		Gaussian g;
		g.position = Vector3((u[0] - 0.5f) * 32.0f, (u[1] - 0.5f) * 0.03125f, (u[2] - 0.5f) * 32.0f);
		g.scale = Vector3((1.0f + u[3]) * 0.0625f, 0.00390625f, (1.0f + u[4]) * 0.0625f);
		g.rotation = quats[0];
		g.opacity = 0.25f + u[5] * 0.5f;
		g.sh_dc = Color((u[6] - 0.5f) * 2.0f, (u[7] - 0.5f) * 2.0f, (u[5] - 0.5f) * 2.0f, 1.0f);
		g.render_meta = gaussian_set_dc_encoding(0u, GAUSSIAN_DC_ENCODING_LINEAR_RGB);
		r_out[i] = g;
	}
	for (uint32_t i = 0; i < p_crown; i++) {
		float u[8];
		for (uint32_t k = 0; k < 8u; k++) {
			u[k] = hlod_fixture_unit(i, k, 0x2000u);
		}
		Gaussian g;
		g.position = Vector3(8.0f + (u[0] - 0.5f) * 4.0f, 3.0f + (u[1] - 0.5f) * 4.0f, 8.0f + (u[2] - 0.5f) * 4.0f);
		g.scale = Vector3((1.0f + u[3]) * 0.015625f, (1.0f + u[4]) * 0.015625f, (1.0f + u[5]) * 0.015625f);
		g.rotation = quats[hlod_fixture_hash(i + 0x3000u) % 5u];
		g.opacity = 0.25f + u[6] * 0.5f;
		g.sh_dc = Color((u[7] - 0.5f) * 2.0f, (u[3] - 0.5f) * 2.0f, (u[4] - 0.5f) * 2.0f, 1.0f);
		g.render_meta = gaussian_set_dc_encoding(0u, GAUSSIAN_DC_ENCODING_LINEAR_RGB);
		r_out[p_ground + i] = g;
	}
}

inline gs_hlod::SplatSpan hlod_span(const LocalVector<Gaussian> &p_g) {
	gs_hlod::SplatSpan s;
	s.gaussians = p_g.ptr();
	s.count = p_g.size();
	return s;
}

inline void hlod_bounds(const LocalVector<Gaussian> &p_g, Vector3 &r_min, Vector3 &r_max) {
	r_min = p_g[0].position;
	r_max = p_g[0].position;
	for (uint32_t i = 1; i < p_g.size(); i++) {
		r_min = r_min.min(p_g[i].position);
		r_max = r_max.max(p_g[i].position);
	}
}

// Covariance of a splat, packed xx, xy, xz, yy, yz, zz, computed independently of the merge code
// (Godot's Basis from the quaternion).
inline void hlod_covariance(const Gaussian &p_g, double r_cov[6]) {
	const Basis r(p_g.rotation.normalized());
	const double s2[3] = { double(p_g.scale.x) * p_g.scale.x, double(p_g.scale.y) * p_g.scale.y, double(p_g.scale.z) * p_g.scale.z };
	auto entry = [&](int i, int j) {
		return double(r.rows[i][0]) * s2[0] * r.rows[j][0] + double(r.rows[i][1]) * s2[1] * r.rows[j][1] + double(r.rows[i][2]) * s2[2] * r.rows[j][2];
	};
	r_cov[0] = entry(0, 0);
	r_cov[1] = entry(0, 1);
	r_cov[2] = entry(0, 2);
	r_cov[3] = entry(1, 1);
	r_cov[4] = entry(1, 2);
	r_cov[5] = entry(2, 2);
}

inline bool hlod_close(double p_got, double p_want, double p_rel, double p_abs = 1e-9) {
	return std::fabs(p_got - p_want) <= MAX(p_abs, p_rel * std::fabs(p_want));
}

struct HlodMergeGolden {
	double divisor; // eps = extent / divisor
	uint32_t count;
	double sum_alpha;
	double sum_w;
	double wmean[3];
	double sum_trace;
	double sum_dc[3];
};

// tests/golden_merge_energy.py on hlod_make_fixture(6000, 4000): the energy merge of #1741 (with the single-child
// identity) at three cell sizes, anchored at the fixture's centre bbox min. The script's --old reproduces the previous
// table, the rule 1 - exp(-M / C) of the earlier prototype that was not kept, digit for digit (1615.26034 / 76.5241084 /
// 4.91692078 sum_alpha), which checks the script itself. The rows are the script's --sampled mode, the engine's sample
// of the members above 256 (canonical order, ratio estimate; the 16 m and 4 m rows changed with the #1741 review fix).
// Without --sampled the script sums all pairs: the 4 m row then gives sum_alpha 5.170896709 (0.9 % below; per cell over
// 256 members the sampled alpha is within -0.7 % to +5.1 % of the exact one).
static const HlodMergeGolden kHlodMergeGolden[] = {
	{ 64.0, 3708, 1886.705091, 26.28274558, { 0.4622095347, 0.1221398603, 0.273926905 }, 126.3223398, { -9.440530914, -19.25367507, 247.353317 } },
	{ 16.0, 267, 83.43453594, 25.30770133, { 0.3379292969, 0.1120673782, 0.146954722 }, 175.4191288, { -2.464098134, -0.6098703043, 44.56494222 } },
	{ 4.0, 17, 5.217806876, 25.37083957, { 0.4021718386, 0.1317004335, 0.2060942505 }, 181.354352, { -0.01317858661, 0.6570416284, 3.104749963 } },
};

inline bool hlod_bake(const LocalVector<Gaussian> &p_g, uint32_t p_leaf_max, gs_hlod::BakeResult &r_result, String *r_error = nullptr) {
	gs_hlod::BakeInput input;
	input.gaussians = p_g.ptr();
	input.count = p_g.size();
	gs_hlod::BakeParams params;
	params.leaf_max_splats = p_leaf_max;
	return gs_hlod::bake_world(input, params, r_result, r_error);
}

// World-space bounds of a node's cell region.
inline void hlod_cell_region(const GaussianSplatHlodTree &p_tree, const GaussianSplatHlodNode &p_node, double r_lo[3], double r_hi[3]) {
	double c[3];
	p_tree.node_cell_center(p_node, c);
	const double half = 0.5 * p_tree.node_cell_edge(p_node);
	for (int a = 0; a < 3; a++) {
		r_lo[a] = c[a] - half;
		r_hi[a] = c[a] + half;
	}
}

// World-space extent of the root node, in double (the tree validator's containment frame).
inline void hlod_root_extent(const GaussianSplatHlodTree &p_tree, double r_lo[3], double r_hi[3]) {
	double c[3];
	p_tree.node_cell_center(p_tree.nodes[0], c);
	for (int a = 0; a < 3; a++) {
		r_lo[a] = c[a] + double(p_tree.nodes[0].aabb_min[a]);
		r_hi[a] = c[a] + double(p_tree.nodes[0].aabb_max[a]);
	}
}

inline bool hlod_aabb_encloses(const AABB &p_bounds, const double p_lo[3], const double p_hi[3]) {
	for (int a = 0; a < 3; a++) {
		const double begin = double(p_bounds.position[a]);
		if (!(p_bounds.size[a] >= 0.0f) || begin > p_lo[a] || begin + double(p_bounds.size[a]) < p_hi[a]) {
			return false;
		}
	}
	return true;
}

// Long splats rotated so their long (local y) axis lies along world x: three sigma reaches
// x = +-6 m while GaussianData::get_aabb(), which ignores rotation, spans only x = +-0.03 m.
inline void hlod_make_needle_fixture(LocalVector<Gaussian> &r_out) {
	hlod_make_fixture(0u, 2u, r_out);
	for (uint32_t i = 0; i < r_out.size(); i++) {
		r_out[i].position = Vector3(0.0f, 0.25f * float(i), 0.0f);
		r_out[i].scale = Vector3(0.01f, 2.0f, 0.01f);
		r_out[i].rotation = Quaternion(Vector3(0.0f, 0.0f, 1.0f), Math::PI * 0.5f);
	}
}

inline String hlod_temp_path(const String &p_prefix) {
	return OS::get_singleton()->get_temp_path().path_join("godotgs_hlod_" + p_prefix + "_" + itos(OS::get_singleton()->get_ticks_usec()) + ".gsplatworld");
}

inline PackedByteArray hlod_read_file(const String &p_path) {
	return FileAccess::get_file_as_bytes(p_path);
}

inline bool hlod_write_file(const String &p_path, const PackedByteArray &p_bytes) {
	Ref<FileAccess> f = FileAccess::open(p_path, FileAccess::WRITE);
	if (f.is_null()) {
		return false;
	}
	f->store_buffer(p_bytes.ptr(), p_bytes.size());
	return f->get_error() == OK;
}

inline Ref<GaussianSplatWorld> hlod_make_world(const LocalVector<Gaussian> &p_g) {
	Ref<GaussianData> data;
	data.instantiate();
	LocalVector<Vector3> no_sh;
	data->set_gaussian_payload(p_g, no_sh, 0u, 0u, false, false);
	Ref<GaussianSplatWorld> world;
	world.instantiate();
	world->set_gaussian_data(data);
	return world;
}

inline bool hlod_nodes_equal(const GaussianSplatHlodNode &p_a, const GaussianSplatHlodNode &p_b) {
	return p_a.cell == p_b.cell && p_a.aabb_min == p_b.aabb_min && p_a.aabb_max == p_b.aabb_max && p_a.radius == p_b.radius &&
			p_a.geometric_error == p_b.geometric_error && p_a.error_chosen == p_b.error_chosen &&
			p_a.error_rejected == p_b.error_rejected && p_a.parent == p_b.parent && p_a.first_child == p_b.first_child &&
			p_a.child_count == p_b.child_count && p_a.height == p_b.height && p_a.payload_first == p_b.payload_first &&
			p_a.payload_count == p_b.payload_count && p_a.flags == p_b.flags;
}

} // namespace TestGaussianSplatHlod

// ------------------------------------------------------------------------------------------------
// Merge math (§6.3)
// ------------------------------------------------------------------------------------------------

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] fixture matches the golden generator") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> g;
	hlod_make_fixture(6000u, 4000u, g);
	Vector3 lo, hi;
	hlod_bounds(g, lo, hi);
	// golden_merge.py prints these from its own float32 fixture; equality proves the inputs match.
	CHECK(lo.x == doctest::Approx(-15.985193252563477).epsilon(1e-9));
	CHECK(lo.y == doctest::Approx(-0.015615437179803848).epsilon(1e-9));
	CHECK(lo.z == doctest::Approx(-15.984203338623047).epsilon(1e-9));
	CHECK(hi.x == doctest::Approx(15.996135711669922).epsilon(1e-9));
	CHECK(hi.y == doctest::Approx(4.999905586242676).epsilon(1e-9));
	CHECK(hi.z == doctest::Approx(15.992788314819336).epsilon(1e-9));
	double sum_alpha = 0.0;
	double sum_pos[3] = { 0.0, 0.0, 0.0 };
	for (uint32_t i = 0; i < g.size(); i++) {
		sum_alpha += g[i].opacity;
		sum_pos[0] += g[i].position.x;
		sum_pos[1] += g[i].position.y;
		sum_pos[2] += g[i].position.z;
	}
	CHECK(hlod_close(sum_alpha, 5007.777240276337, 1e-12));
	CHECK(hlod_close(sum_pos[0], 32489.254411697388, 1e-12));
	CHECK(hlod_close(sum_pos[1], 11831.794323716313, 1e-12));
	CHECK(hlod_close(sum_pos[2], 31583.17022752762, 1e-12));
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] sat merge matches the ADR prototype at three cell sizes") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> g;
	hlod_make_fixture(6000u, 4000u, g);
	Vector3 lo, hi;
	hlod_bounds(g, lo, hi);
	const double extent = double(MAX(hi.x - lo.x, MAX(hi.y - lo.y, hi.z - lo.z)));
	const gs_hlod::SplatSpan rep = hlod_span(g);
	gs_hlod::MergeScratch scratch;

	for (const HlodMergeGolden &golden : kHlodMergeGolden) {
		const double eps = extent / golden.divisor;
		CAPTURE(golden.divisor);
		// The count is an exact integer function of the same float inputs on both sides.
		CHECK_EQ(gs_hlod::merged_count_at_eps(rep, lo, eps, scratch), golden.count);

		gs_hlod::SplatList merged;
		gs_hlod::merge_at_eps(rep, lo, eps, scratch, merged);
		if ((merged.size()) != (golden.count)) {
			FAIL("merged.size() == golden.count");
			return;
		}

		double sum_alpha = 0.0, sum_w = 0.0, sum_trace = 0.0;
		double wmean[3] = { 0.0, 0.0, 0.0 };
		double sum_dc[3] = { 0.0, 0.0, 0.0 };
		for (uint32_t i = 0; i < merged.size(); i++) {
			const Gaussian &m = merged.gaussians[i];
			const double w = double(gs_hlod::importance_area(m));
			double cov[6];
			hlod_covariance(m, cov);
			sum_alpha += m.opacity;
			sum_w += w;
			sum_trace += cov[0] + cov[3] + cov[5];
			wmean[0] += w * m.position.x;
			wmean[1] += w * m.position.y;
			wmean[2] += w * m.position.z;
			sum_dc[0] += m.sh_dc.r;
			sum_dc[1] += m.sh_dc.g;
			sum_dc[2] += m.sh_dc.b;
		}
		// Tolerances: the prototype keeps float64 moments, the payload stores float32 splats.
		CHECK(hlod_close(sum_alpha, golden.sum_alpha, 1e-5));
		CHECK(hlod_close(sum_w, golden.sum_w, 1e-4));
		CHECK(hlod_close(sum_trace, golden.sum_trace, 1e-4));
		for (int k = 0; k < 3; k++) {
			CHECK(hlod_close(wmean[k] / sum_w, golden.wmean[k], 1e-4, 1e-5));
			CHECK(hlod_close(sum_dc[k], golden.sum_dc[k], 1e-4, 1e-4));
		}
	}

	// Element-wise spot checks at eps = extent / 64 (prototype outputs 0 and 1).
	gs_hlod::SplatList merged;
	gs_hlod::merge_at_eps(rep, lo, extent / 64.0, scratch, merged);
	if (!(merged.size() > 1u)) {
		FAIL("merged.size() > 1u");
		return;
	}
	const Gaussian &m0 = merged.gaussians[0];
	CHECK(hlod_close(m0.position.x, -15.9293487, 1e-6));
	CHECK(hlod_close(m0.position.y, -4.751232668e-03, 1e-5));
	CHECK(hlod_close(m0.position.z, -15.7893009, 1e-6));
	CHECK(hlod_close(m0.opacity, 0.7543362379, 1e-6)); // #1741 (golden_merge_energy.py); 0.559557923 before
	double cov0[6];
	hlod_covariance(m0, cov0);
	const double want0[6] = { 0.0124825005, 0.000189462875, -0.000553487887, 5.44239143e-05, -0.000114415145, 0.0068942961 };
	for (int k = 0; k < 6; k++) {
		CHECK(hlod_close(cov0[k], want0[k], 1e-4, 1e-9));
	}
	CHECK(hlod_close(m0.sh_dc.r, -0.258357171, 1e-5));
	CHECK(hlod_close(m0.sh_dc.g, 0.228524302, 1e-5));
	CHECK(hlod_close(m0.sh_dc.b, 0.018841644, 1e-5));
	// Prototype output 1 is a single-splat cell: copied unchanged (identity, decision 8d), so it
	// is bit-identical to one input splat, opacity 0.632249177 included.
	const Gaussian &m1 = merged.gaussians[1];
	CHECK(hlod_close(m1.opacity, 0.632249177, 1e-6));
	bool found = false;
	for (uint32_t i = 0; i < g.size() && !found; i++) {
		found = memcmp(&g[i], &m1, sizeof(Gaussian)) == 0;
	}
	CHECK_MESSAGE(found, "A single-child cell must be a bit-exact copy of its child.");
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] merge preserves every pass-through splat and SH when there are no merge cells") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> g;
	hlod_make_fixture(0u, 3u, g);
	LocalVector<Vector3> sh;
	sh.resize(g.size() * 12u);
	for (uint32_t i = 0; i < g.size(); i++) {
		g[i].scale = Vector3(2.0f, 2.0f, 2.0f);
	}
	for (uint32_t i = 0; i < sh.size(); i++) {
		sh[i] = Vector3(float(i), float(i + 1u), float(i + 2u));
	}
	gs_hlod::SplatSpan span = hlod_span(g);
	span.sh_high_order = sh.ptr();
	span.sh_high_order_count = 12u;
	gs_hlod::MergeScratch scratch;
	gs_hlod::SplatList merged;
	CHECK_EQ(gs_hlod::merged_count_at_eps(span, Vector3(), 0.125, scratch), g.size());
	gs_hlod::merge_at_eps(span, Vector3(), 0.125, scratch, merged);
	CHECK(scratch.entries.is_empty());
	if (merged.size() != g.size() || merged.sh_high_order.size() != sh.size()) {
		FAIL("all pass-through payload and SH must be retained");
		return;
	}
	CHECK(memcmp(merged.gaussians.ptr(), g.ptr(), g.size() * sizeof(Gaussian)) == 0);
	CHECK(memcmp(merged.sh_high_order.ptr(), sh.ptr(), sh.size() * sizeof(Vector3)) == 0);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] moment matching preserves the weighted moments before inflation") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> g;
	hlod_make_fixture(0u, 64u, g);
	LocalVector<uint32_t> members;
	for (uint32_t i = 0; i < g.size(); i++) {
		members.push_back(i);
	}

	// Reference moments computed independently here (double, Basis-based covariance).
	double want_mean[3] = { 0.0, 0.0, 0.0 };
	double want_cov[6] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 };
	double want_mass = 0.0;
	double ws = 0.0;
	auto weight = [&](const Gaussian &p_s, double &r_area) {
		float s[3] = { Math::abs(p_s.scale.x), Math::abs(p_s.scale.y), Math::abs(p_s.scale.z) };
		std::sort(s, s + 3);
		r_area = double(s[2]) * s[1];
		return double(p_s.opacity) * r_area + 1e-20;
	};
	for (uint32_t i = 0; i < g.size(); i++) {
		double area;
		const double w = weight(g[i], area);
		ws += w;
		want_mean[0] += w * g[i].position.x;
		want_mean[1] += w * g[i].position.y;
		want_mean[2] += w * g[i].position.z;
	}
	for (int k = 0; k < 3; k++) {
		want_mean[k] /= ws;
	}
	for (uint32_t i = 0; i < g.size(); i++) {
		double area;
		const double w = weight(g[i], area);
		double c[6];
		hlod_covariance(g[i], c);
		const double d[3] = { g[i].position.x - want_mean[0], g[i].position.y - want_mean[1], g[i].position.z - want_mean[2] };
		want_cov[0] += w * (c[0] + d[0] * d[0]);
		want_cov[1] += w * (c[1] + d[0] * d[1]);
		want_cov[2] += w * (c[2] + d[0] * d[2]);
		want_cov[3] += w * (c[3] + d[1] * d[1]);
		want_cov[4] += w * (c[4] + d[1] * d[2]);
		want_cov[5] += w * (c[5] + d[2] * d[2]);
		want_mass += double(g[i].opacity) * 2.0 * 3.14159265358979323846 * area;
	}
	for (int k = 0; k < 6; k++) {
		want_cov[k] /= ws;
	}

	Gaussian out;
	gs_hlod::CellMergeMoments moments;
	gs_hlod::merge_cell_sat(hlod_span(g), members.ptr(), members.size(), out, nullptr, &moments);
	for (int k = 0; k < 3; k++) {
		CHECK(hlod_close(moments.mean[k], want_mean[k], 1e-12, 1e-12));
		CHECK(hlod_close(double(out.position[k]), want_mean[k], 1e-6, 1e-6));
	}
	for (int k = 0; k < 6; k++) {
		CHECK(hlod_close(moments.covariance[k], want_cov[k], 1e-9, 1e-12));
	}
	CHECK(hlod_close(moments.alpha_mass, want_mass, 1e-9));
	// No inflation here (a 4 m cube of 2-4 cm splats covers far less than the merged footprint):
	// the emitted covariance IS the second moment, to float precision.
	CHECK(moments.inflation == 1.0);
	double out_cov[6];
	hlod_covariance(out, out_cov);
	for (int k = 0; k < 6; k++) {
		CHECK(hlod_close(out_cov[k], want_cov[k], 1e-5, 1e-7));
	}
	// #1741: alpha carries the members' coverage seen along the merged normal, alpha C = E. Bounded here independently
	// of the estimator: with P the members projected into the plane of the two largest merged axes, Mp = sum a_i 2 pi
	// sqrt(det P_i) and O = sum_{i<j} a_i a_j integral(P_i P_j) (closed form), the union satisfies Mp - O <= E <= Mp
	// (inclusion-exclusion), and so does M (1 - e^-rho) / rho >= M (1 - rho / 2). Tilted members project to less than
	// their own largest cross-section, so Mp < M: the previous rule, alpha = 1 - exp(-M / C), counted the unprojected
	// sum and carried about M here, above the union.
	{
		const Basis axes(out.rotation.normalized());
		int order[3] = { 0, 1, 2 };
		const double sc[3] = { Math::abs(double(out.scale.x)), Math::abs(double(out.scale.y)), Math::abs(double(out.scale.z)) };
		std::sort(order, order + 3, [&](int p_a, int p_b) { return sc[p_a] > sc[p_b]; });
		const Vector3 u = axes.get_column(order[0]);
		const Vector3 v = axes.get_column(order[1]);
		struct P2 {
			double x, y, a, b, d, alpha;
		};
		LocalVector<P2> p2;
		double mp = 0.0;
		for (uint32_t i = 0; i < g.size(); i++) {
			double c[6];
			hlod_covariance(g[i], c);
			auto quad = [&](const Vector3 &p_l, const Vector3 &p_r) {
				return double(p_l.x) * (c[0] * p_r.x + c[1] * p_r.y + c[2] * p_r.z) + double(p_l.y) * (c[1] * p_r.x + c[3] * p_r.y + c[4] * p_r.z) +
						double(p_l.z) * (c[2] * p_r.x + c[4] * p_r.y + c[5] * p_r.z);
			};
			const P2 p{ double(g[i].position.dot(u)), double(g[i].position.dot(v)), quad(u, u), quad(u, v), quad(v, v), double(g[i].opacity) };
			mp += p.alpha * 2.0 * Math::PI * std::sqrt(p.a * p.d - p.b * p.b);
			p2.push_back(p);
		}
		double overlap = 0.0;
		for (uint32_t i = 0; i < p2.size(); i++) {
			for (uint32_t j = i + 1; j < p2.size(); j++) {
				const double sa = p2[i].a + p2[j].a, sb = p2[i].b + p2[j].b, sd = p2[i].d + p2[j].d, det = sa * sd - sb * sb;
				const double dx = p2[i].x - p2[j].x, dy = p2[i].y - p2[j].y;
				const double di = p2[i].a * p2[i].d - p2[i].b * p2[i].b, dj = p2[j].a * p2[j].d - p2[j].b * p2[j].b;
				overlap += p2[i].alpha * p2[j].alpha * 2.0 * Math::PI * std::sqrt(di * dj / det) *
						std::exp(-0.5 * (sd * dx * dx - 2.0 * sb * dx * dy + sa * dy * dy) / det);
			}
		}
		const double carried = double(out.opacity) * moments.capacity;
		CHECK(mp < moments.alpha_mass);
		CHECK(carried <= mp * (1.0 + 1e-5));
		CHECK(carried >= (mp - overlap) * (1.0 - 1e-5));
		CHECK(overlap < 0.05 * mp); // spread out: the bracket is tight
	}

	// Sixteen coincident unit splats at alpha 0.5. Their exact coverage is 2 pi sum_k C(16, k) (-1)^(k+1) 0.5^k / k
	// = 16.89 (radially, 1 - (1 - a e^-u)^n integrates term by term). The merge saturates alpha at 0.99 and widens the two
	// largest axes until it carries its estimate of that coverage, within kEnergyMaxInflation; the smallest axis stays.
	// Before #1741 the axes stopped at 1.25 and the merged splat carried 9.72, 0.58 of the exact value.
	LocalVector<Gaussian> stacked;
	for (uint32_t i = 0; i < 16u; i++) {
		Gaussian s;
		s.position = Vector3(1.0f, 2.0f, 3.0f);
		s.scale = Vector3(1.0f, 1.0f, 1.0f);
		s.opacity = 0.5f;
		stacked.push_back(s);
	}
	uint32_t stacked_members[16];
	for (uint32_t i = 0; i < 16u; i++) {
		stacked_members[i] = i;
	}
	Gaussian stacked_out;
	gs_hlod::CellMergeMoments stacked_moments;
	gs_hlod::merge_cell_sat(hlod_span(stacked), stacked_members, 16u, stacked_out, nullptr, &stacked_moments);
	// k = sqrt(E / (0.99 C)) with E = M (1 - e^-rho) / rho, M = 16 x 0.5 x 2 pi, rho = 2 x 120 pairs x 0.25 x pi / M = 3.75.
	const double stacked_rho = 3.75;
	const double stacked_k = std::sqrt(16.0 * 0.5 * (1.0 - std::exp(-stacked_rho)) / stacked_rho / 0.99);
	CHECK(hlod_close(stacked_moments.inflation, stacked_k, 1e-9)); // 1.4506
	CHECK(stacked_moments.inflation <= gs_hlod::kEnergyMaxInflation);
	// Before inflation the second moment is the children's (identity covariance).
	CHECK(hlod_close(stacked_moments.covariance[0], 1.0, 1e-9));
	CHECK(hlod_close(stacked_moments.covariance[3], 1.0, 1e-9));
	CHECK(hlod_close(stacked_moments.covariance[5], 1.0, 1e-9));
	float axes[3] = { stacked_out.scale.x, stacked_out.scale.y, stacked_out.scale.z };
	std::sort(axes, axes + 3);
	CHECK(hlod_close(axes[0], 1.0, 1e-6));
	CHECK(hlod_close(axes[1], stacked_moments.inflation, 1e-6));
	CHECK(hlod_close(axes[2], stacked_moments.inflation, 1e-6));
	CHECK(hlod_close(stacked_out.opacity, 0.99, 1e-6));
	{
		double exact = 0.0, binomial = 1.0;
		for (int k = 1; k <= 16; ++k) {
			binomial = binomial * double(16 - k + 1) / double(k);
			exact += (k % 2 ? 1.0 : -1.0) * binomial * std::pow(0.5, k) / double(k);
		}
		exact *= 2.0 * Math::PI;
		const double carried = double(stacked_out.opacity) * 2.0 * Math::PI * double(axes[1]) * double(axes[2]);
		CAPTURE(exact);
		CAPTURE(carried);
		CHECK(carried <= exact);
		CHECK(carried >= 0.75 * exact); // 0.78 today: pairwise overlap undercounts a 16-fold stack
	}
	CHECK(stacked_out.position.is_equal_approx(Vector3(1.0f, 2.0f, 3.0f)));

	// A single member is copied bit-exactly (identity), SH included.
	LocalVector<Gaussian> one;
	one.push_back(g[7]);
	LocalVector<Vector3> one_sh;
	one_sh.push_back(Vector3(0.1f, 0.2f, 0.3f));
	one_sh.push_back(Vector3(-0.4f, 0.5f, -0.6f));
	gs_hlod::SplatSpan one_span = hlod_span(one);
	one_span.sh_high_order = one_sh.ptr();
	one_span.sh_high_order_count = 2u;
	uint32_t only = 0u;
	Gaussian one_out;
	Vector3 one_out_sh[2];
	gs_hlod::merge_cell_sat(one_span, &only, 1u, one_out, one_out_sh);
	CHECK(memcmp(&one_out, &one[0], sizeof(Gaussian)) == 0);
	CHECK(one_out_sh[0] == one_sh[0]);
	CHECK(one_out_sh[1] == one_sh[1]);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] merge never mixes DC encodings in one cell") {
	using namespace TestGaussianSplatHlod;
	// Four small splats in one 1 m cell: two LINEAR_RGB, two LEGACY_BIAS (worlds merged from
	// several assets carry both, core/gaussian_splat_merge_utils.cpp).
	LocalVector<Gaussian> g;
	for (uint32_t i = 0; i < 4u; i++) {
		Gaussian s;
		s.position = Vector3(0.1f + 0.2f * float(i), 0.5f, 0.5f);
		s.scale = Vector3(0.01f, 0.01f, 0.01f);
		s.opacity = 0.5f;
		const bool linear = i < 2u;
		s.sh_dc = linear ? Color(0.4f, 0.4f, 0.4f, 1.0f) : Color(-2.0f, -2.0f, -2.0f, 1.0f);
		s.render_meta = gaussian_set_dc_encoding(0u, linear ? GAUSSIAN_DC_ENCODING_LINEAR_RGB : GAUSSIAN_DC_ENCODING_LEGACY_BIAS);
		g.push_back(s);
	}
	gs_hlod::MergeScratch scratch;
	CHECK_EQ(gs_hlod::merged_count_at_eps(hlod_span(g), Vector3(0, 0, 0), 1.0, scratch), 2u);
	gs_hlod::SplatList merged;
	gs_hlod::merge_at_eps(hlod_span(g), Vector3(0, 0, 0), 1.0, scratch, merged);
	if (merged.size() != 2u) {
		FAIL("expected one merged splat per encoding");
		return;
	}
	for (uint32_t i = 0; i < 2u; i++) {
		const Gaussian &m = merged.gaussians[i];
		const bool linear = gaussian_get_dc_encoding(m.render_meta) == GAUSSIAN_DC_ENCODING_LINEAR_RGB;
		// Each output averages only its own colour space.
		CHECK(hlod_close(m.sh_dc.r, linear ? 0.4 : -2.0, 1e-6));
	}
	CHECK(gaussian_get_dc_encoding(merged.gaussians[0].render_meta) != gaussian_get_dc_encoding(merged.gaussians[1].render_meta));
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] Dense layers keep oblique opaque sheets apart and bound repeated optical mass") {
	using namespace TestGaussianSplatHlod;
	using namespace gs_hlod;
	LocalVector<Gaussian> input;
	LocalVector<Vector3> high;
	const Quaternion q(Vector3(1, 2, 3).normalized(), 0.79f);
	const Vector3 origin(45, 37, 91);
	const Vector3 center = origin + Vector3(0.25f, 0.375f, 0.625f);
	const Vector3 n = q.xform(Vector3(0, 0, 1));
	for (int group = 0; group < 4; ++group) {
		for (int i = 0; i < 8; ++i) {
			Gaussian g;
			g.position = center + (group == 1 ? 0.025f * n : Vector3());
			g.scale = Vector3(0.09f, 0.075f, 0.008f);
			// Equivalent planes with opposite normal signs must share a frame.
			g.rotation = q * (group == 2 ? Quaternion(Vector3(0, 1, 0), 1.57f) : Quaternion());
			if (i & 1) {
				g.rotation = g.rotation * Quaternion(1, 0, 0, 0);
			}
			g.opacity = 0.95f;
			g.sh_dc = Color(group, 0, 0);
			g.sh_1[0] = Vector3(group, 1, 2);
			g.normal = Vector3(group + 1, 2, 3).normalized();
			for (int c = 0; c < 5; ++c) {
				high.push_back(Vector3(group, c, group - c));
			}
			if (group == 3) {
				g.semantic = gaussian_pack_semantic(7, 0, true);
			}
			input.push_back(g);
		}
	}
	SplatSpan span = hlod_span(input);
	span.sh_high_order_count = 5u;
	span.sh_high_order = high.ptr();
	InteriorBakeParams params;
	params.preserve_layers = true;
	InteriorBakeScratch scratch;
	InteriorBakeResult result;
	for (int pass = 0; pass < 2; ++pass) {
		params.interior_children = uint8_t(pass);
		if (!bake_interior_node(&span, 1, origin, 64.0, 0.0, params, scratch, result, nullptr) || result.payload.size() != 4) {
			FAIL("Expected four tilted layers");
			return;
		}
		CHECK(result.used_layer_merge);
		CHECK(result.geometric_error == 1.0);
		if (result.payload.sh_high_order_count != 5 || result.payload.sh_high_order.size() != 20) {
			FAIL("Missing layer SH2 coefficients");
			return;
		}
		uint32_t seen = 0;
		for (uint32_t j = 0; j < result.payload.size(); ++j) {
			const Gaussian &g = result.payload.gaussians[j];
			const int group = int(g.sh_dc.r);
			if (group < 0 || group > 3) {
				FAIL("Unknown proxy provenance");
				return;
			}
			seen |= 1u << group;
			CHECK(g.sh_dc == Color(group, 0, 0));
			CHECK(g.sh_1[0] == Vector3(group, 1, 2));
			CHECK(g.normal == input[8 * group].normal);
			for (uint32_t c = 0; c < 5; ++c) {
				CHECK(result.payload.sh_high_order[5 * j + c] == high[40 * group + c]);
			}
			CHECK(gaussian_semantic_region(g.semantic) == (group == 3 ? 7 : 0));
			CHECK(g.position.is_equal_approx(input[8 * group].position));
			CHECK(hlod_close(g.scale.x, 0.008, 1e-6));
			CHECK(hlod_close(g.scale.y, 0.075 * (pass ? 1.05 : 1.10), 1e-6));
			CHECK(hlod_close(g.scale.z, 0.09 * (pass ? 1.25 : 1.10), 1e-6));
			CHECK(g.scale.z <= 0.09f * float(kSatMaxInflation));
			CHECK(g.scale.y <= 0.075f * float(kSatMaxInflation));
			CHECK(hlod_close(g.opacity, 0.99, 1e-6));
		}
		CHECK(seen == 15u);
	}

	// No saturation for a pair at 0.5. Check the output integral directly by
	// summing the unreflected series against 2 Li2(1/2) = pi^2/6 - log(2)^2.
	LocalVector<Gaussian> pair;
	for (int i = 0; i < 8; ++i) {
		Gaussian g = input[i];
		if (i >= 2) {
			g.position.x += 1.0f;
		}
		g.opacity = 0.5f;
		pair.push_back(g);
	}
	const SplatSpan medium = hlod_span(pair);
	if (!bake_interior_node(&medium, 1, origin, 64.0, 0.0, params, scratch, result, nullptr) || result.payload.size() != 2) {
		FAIL("Expected one pair and one denser sibling");
		return;
	}
	CHECK(result.used_layer_merge);
	const Gaussian &unsaturated = result.payload.gaussians[1];
	CHECK(unsaturated.position.is_equal_approx(center));
	CHECK(unsaturated.scale.is_equal_approx(Vector3(0.008f, 0.075f, 0.09f)));
	// #1741: the merge keeps the pair's coverage. Two coincident splats at 0.5 cover 1 - (1 - 0.5 G)^2, which integrates
	// to (2 x 0.5 - 0.25 / 2) C = 0.875 C. The pairwise estimate gives alpha = (1 - e^-rho) / rho with rho = 2 x 0.25 x
	// (C / 2) / (2 x 0.5 C) = 1/4, 0.88480; its optical depth Li2(0.8848) = 1.262 already exceeds the pair's
	// 2 Li2(1/2) = 1.164, so the layer rule does not raise it. (Before: alpha 0.848 from Li2(alpha) = 2 Li2(1/2).)
	CHECK(hlod_close(unsaturated.opacity, (1.0 - std::exp(-0.25)) / 0.25, 1e-6));

	// Two sheets, only one slot. No amount of in-plane subdivision can help.
	LocalVector<Gaussian> few;
	for (int i : { 0, 1, 8, 9 }) {
		few.push_back(input[i]);
	}
	const SplatSpan tight = hlod_span(few);
	if (!bake_interior_node(&tight, 1, origin, 64.0, 0.0, params, scratch, result, nullptr) || result.payload.size() != 1) {
		FAIL("Expected the original quarter-size merge");
		return;
	}
	CHECK_FALSE(result.used_layer_merge);
	const uint32_t ids[] = { 0, 1, 2, 3 };
	Gaussian legacy;
	merge_cell_sat(tight, ids, 4, legacy, nullptr);
	CHECK(memcmp(&legacy, &result.payload.gaussians[0], sizeof(Gaussian)) == 0);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] Dense layers include overlaps across thinner neighbours in either direction") {
	using namespace TestGaussianSplatHlod;
	using namespace gs_hlod;
	for (int direction : { -1, 1 }) {
		LocalVector<Gaussian> input;
		for (int i = 0; i < 16; ++i) {
			Gaussian g;
			g.position = Vector3(0.5f, 0.5f, 0.5f + 0.02f * direction * (i < 3 ? i : 0));
			g.scale = i < 3 ? Vector3(0.22f, 0.21f, i == 0 ? 0.05f : 0.002f) : Vector3(0.03f, 0.03f, 0.03f);
			g.opacity = 0.9f;
			input.push_back(g);
		}
		const SplatSpan span = hlod_span(input);
		InteriorBakeParams params;
		params.preserve_layers = true;
		InteriorBakeScratch scratch;
		InteriorBakeResult result;
		if (!bake_interior_node(&span, 1, Vector3(), 64, 0, params, scratch, result, nullptr)) {
			FAIL("Expected three separated sheets and one ordinary merge");
			return;
		}
		CHECK(result.used_layer_merge);
		CHECK(result.payload.size() == 4u);
		int unchanged = 0;
		for (const Gaussian &g : result.payload.gaussians) {
			for (int i = 0; i < 3; ++i) {
				unchanged += memcmp(&input[i], &g, sizeof(Gaussian)) == 0;
			}
		}
		CHECK(unchanged == 3);
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] Dense layers detect contact across an eps boundary without crossing it in the fit") {
	using namespace TestGaussianSplatHlod;
	using namespace gs_hlod;
	for (int separation = 0; separation < 3; ++separation) {
		LocalVector<Gaussian> input;
		for (int i = 0; i < 32; ++i) {
			const bool upper = (i & 1) != 0;
			Gaussian g;
			g.position = Vector3(0.01f + 0.05f * (i / 2), 0.5f, 1.0f + (upper ? 0.002f : -0.002f));
			g.scale = Vector3(0.07f, 0.07f, 0.01f);
			g.opacity = 0.9f;
			g.semantic = gaussian_pack_semantic(separation == 1 && upper ? 7 : 0, 0, true);
			g.render_meta = gaussian_set_dc_encoding(0u, separation == 2 && upper ? GAUSSIAN_DC_ENCODING_LINEAR_RGB : GAUSSIAN_DC_ENCODING_LEGACY_BIAS);
			input.push_back(g);
		}
		const SplatSpan span = hlod_span(input);
		InteriorBakeParams params;
		params.preserve_layers = true;
		InteriorBakeScratch scratch;
		InteriorBakeResult result;
		if (!bake_interior_node(&span, 1, Vector3(), 64, 0, params, scratch, result, nullptr)) {
			FAIL("Expected an interior merge");
			return;
		}
		CHECK(result.used_layer_merge == (separation == 0));
		CHECK(result.geometric_error == 1.0);
		// Seven tangent bins per side at fine pitch exceed the quarter cap.
		// The second subdivision yields four per side within the original cells.
		CHECK(result.payload.size() == (separation == 0 ? 8u : 2u));
		int lower = 0;
		for (const Gaussian &g : result.payload.gaussians) {
			CHECK(g.position.z == input[g.position.z > 1 ? 1 : 0].position.z);
			lower += g.position.z < 1;
		}
		CHECK(lower == (separation == 0 ? 4 : 1));
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] Dense layers respect the tangent aspect limit after rotation") {
	using namespace TestGaussianSplatHlod;
	using namespace gs_hlod;
	for (float wide : { 0.125f, 0.126f }) {
		LocalVector<Gaussian> input;
		Gaussian g;
		g.position = Vector3(0.25f, 0.5f, 0.125f);
		g.scale = Vector3(0.0625f, 0.006f, wide);
		g.rotation = Quaternion(Vector3(1, -3, 5).normalized(), 1.24f);
		g.opacity = 0.95f;
		for (int i = 0; i < 8; ++i) {
			input.push_back(g);
		}
		const SplatSpan span = hlod_span(input);
		InteriorBakeParams params;
		params.preserve_layers = true;
		InteriorBakeScratch scratch;
		InteriorBakeResult result;
		if (!bake_interior_node(&span, 1, Vector3(), 64, 0, params, scratch, result, nullptr) || result.payload.size() != 1) {
			FAIL("Expected one tilted proxy");
			return;
		}
		const bool compact = wide == 0.125f;
		CHECK(result.used_layer_merge == compact);
		// Eight coincident splats at 0.95. The layer merge keeps its 1.10 limit; the plain merge widens until it carries
		// the pairwise coverage estimate E = n a C (1 - e^-rho) / rho, rho = (n - 1) a / 2, at alpha 0.99 (#1741; before:
		// 1.25, the old limit).
		const double rho = 7.0 * 0.95 / 2.0;
		const double energy_k = std::sqrt(8.0 * 0.95 * (1.0 - std::exp(-rho)) / rho / 0.99);
		CHECK(hlod_close(result.payload.gaussians[0].scale.z, wide * (compact ? 1.10 : energy_k), 1e-5));
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] Dense layers keep gaps when centre spread dominates the proxy fit") {
	using namespace TestGaussianSplatHlod;
	using namespace gs_hlod;
	// Four isolated contacts but only two available slots. Neither 1/16 m
	// nor 1/4 m tangent bins fit. The 1/2 m bins each span an opening.
	LocalVector<Gaussian> input;
	for (float x : { 0.01f, 0.18f, 0.65f, 0.88f }) {
		Gaussian g;
		g.position = Vector3(x, 0.5f, 0.5f);
		g.scale = Vector3(0.05f, 0.04f, 0.005f);
		g.opacity = 0.9f;
		input.push_back(g);
		input.push_back(g);
	}
	const SplatSpan span = hlod_span(input);
	InteriorBakeParams params;
	params.preserve_layers = true;
	params.interior_children = 1;
	InteriorBakeScratch scratch;
	InteriorBakeResult result;
	if (!bake_interior_node(&span, 1, Vector3(), 64, 0, params, scratch, result, nullptr) || result.payload.size() != 2) {
		FAIL("Expected two interior merges");
		return;
	}
	CHECK(result.used_layer_merge);
	CHECK(result.geometric_error == 1.0);
	int left = 0;
	for (const Gaussian &g : result.payload.gaussians) {
		left += g.position.x < 0.5f;
		const double half_gap = g.position.x < 0.5f ? 0.085 : 0.115;
		const double wide = std::sqrt(0.05 * 0.05 + half_gap * half_gap);
		// k == 1: the two fit axes are the plain moment fit (sqrt(0.05^2 + half_gap^2) and 0.04), not inflated. This is
		// what keeps the gap here: a fit widened into the gap fails these two lines. Since #1741 the opacity line below
		// no longer tells a kept gap from a filled one (alpha saturates at 0.99 either way; the true coverage at the gap
		// centre is 0.615 left and 0.232 right).
		CHECK(hlod_close(g.scale.z, wide, 1e-6));
		CHECK(hlod_close(g.scale.y, 0.04, 1e-6));
		// #1741: alpha = min(E / C, 0.99) with the pairwise coverage estimate E = M (1 - e^-rho) / rho of the two
		// coincident pairs, M = 4 x 0.9 x 2 pi 0.05 x 0.04, rho = 0.9 (1/2 + exp(-d^2 / (4 x 0.05^2))) for the pair
		// distance d = 2 half_gap. The fit keeps k = 1 (a repeated layer merge), so E / C = 1.44 (left) and 1.15 (right)
		// exceed the capacity C = 2 pi wide 0.04 and alpha saturates. (Before: 1 - exp(-M / C), 0.839 and 0.762.)
		const double d = 2.0 * half_gap;
		const double rho = 0.9 * (0.5 + std::exp(-d * d / (4.0 * 0.05 * 0.05)));
		const double energy_alpha = 4.0 * 0.9 * 0.05 / wide * (1.0 - std::exp(-rho)) / rho;
		CHECK(energy_alpha > 1.0);
		CHECK(hlod_close(g.opacity, MIN(energy_alpha, 0.99), 1e-6));
	}
	CHECK(left == 1);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] importance order is opacity x area, ties by index") {
	LocalVector<Gaussian> g;
	g.resize(4);
	g[0].opacity = 0.5f;
	g[0].scale = Vector3(1.0f, 1.0f, 0.1f); // 0.5
	g[1].opacity = 1.0f;
	g[1].scale = Vector3(0.1f, 2.0f, 1.0f); // 2.0 (largest two axes 2 x 1)
	g[2].opacity = 0.25f;
	g[2].scale = Vector3(2.0f, 1.0f, 1.0f); // 0.5, tie with 0 -> after it
	g[3].opacity = 1.0f;
	g[3].scale = Vector3(4.0f, 0.1f, 0.1f); // 0.4 (largest axis is long, area small)
	LocalVector<uint32_t> order;
	CHECK(gs_hlod::importance_order(TestGaussianSplatHlod::hlod_span(g), order));
	if ((order.size()) != (4u)) {
		FAIL("order.size() == 4u");
		return;
	}
	CHECK_EQ(order[0], 1u);
	CHECK_EQ(order[1], 0u);
	CHECK_EQ(order[2], 2u);
	CHECK_EQ(order[3], 3u);
}

// ------------------------------------------------------------------------------------------------
// Bake (§6.1, §6.2): tree invariants, coincident centres, lattice stability
// ------------------------------------------------------------------------------------------------

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] bake: every splat in exactly one leaf, bounds nest, error is monotone, deterministic") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> g;
	hlod_make_fixture(24000u, 16000u, g);
	gs_hlod::BakeResult result;
	String error;
	// Small leaves so the tree is several levels deep on a 40k fixture.
	if (!(hlod_bake(g, 2048u, result, &error))) {
		FAIL(error.utf8().get_data());
		return;
	}
	const GaussianSplatHlodTree &tree = result.tree;
	String reason;
	CHECK_MESSAGE(gs_hlod_validate_tree(tree, &reason), reason.utf8().get_data());
	if (tree.nodes.size() <= 10u) {
		FAIL("the 40k fixture must bake to more than 10 nodes");
		return;
	}
	CHECK(tree.nodes[0].height >= 3u);

	// Coverage: the leaf section is a permutation of the input, bit-exact.
	if ((result.leaf_gaussians.size()) != (g.size())) {
		FAIL("result.leaf_gaussians.size() == g.size()");
		return;
	}
	if ((result.leaf_source_index.size()) != (g.size())) {
		FAIL("result.leaf_source_index.size() == g.size()");
		return;
	}
	LocalVector<uint8_t> seen;
	seen.resize(g.size());
	memset(seen.ptr(), 0, seen.size());
	// #1582: bit-exact except for the bake's leaf centre snap (independent oracle, hlod_leaf_snap_oracle.h).
	LocalVector<double> centers;
	if (!gs_test_leaf_snap::leaf_centers(tree, centers)) {
		FAIL("the leaves do not tile the leaf section");
		return;
	}
	bool exact = true;
	for (uint32_t i = 0; i < g.size(); i++) {
		const uint32_t src = result.leaf_source_index[i];
		if (!(src < g.size())) {
			FAIL("src < g.size()");
			return;
		}
		CHECK_EQ(seen[src], 0u);
		seen[src] = 1u;
		exact = exact && gs_test_leaf_snap::leaf_matches_input(result.leaf_gaussians[i], g[src], centers.ptr() + uint64_t(i) * 3u);
	}
	CHECK(exact);

	// The origin-centred root: the fixture straddles the planes through the origin.
	CHECK((tree.nodes[0].flags & gs_hlod::kNodeFlagOriginCentredRoot) != 0u);

	uint64_t leaf_splats = 0u;
	uint32_t grouped = 0u;
	for (uint32_t i = 0; i < tree.nodes.size(); i++) {
		const GaussianSplatHlodNode &n = tree.nodes[i];
		CAPTURE(i);
		CHECK(n.payload_count <= gs_hlod::kMaxNodeSplats);
		double center[3];
		tree.node_cell_center(n, center);
		const Gaussian *payload = n.child_count == 0u ? result.leaf_gaussians.ptr() + n.payload_first
													  : tree.interior_gaussians.ptr() + (n.payload_first - tree.leaf_splat_count);
		// Leaves hold absolute positions here (the runtime frame); interior payloads are node-relative.
		const double shift[3] = { n.child_count == 0u ? 0.0 : center[0], n.child_count == 0u ? 0.0 : center[1], n.child_count == 0u ? 0.0 : center[2] };
		for (uint32_t k = 0; k < n.payload_count; k++) {
			const Gaussian &s = payload[k];
			// Importance order inside the node.
			if (k > 0u) {
				CHECK(gs_hlod::importance_area(payload[k - 1u]) >= gs_hlod::importance_area(s));
			}
			// Node bounds contain the node's own payload at three sigma (§6.1, test 3).
			double cov[6];
			hlod_covariance(s, cov);
			const double half[3] = { 3.0 * std::sqrt(cov[0]), 3.0 * std::sqrt(cov[3]), 3.0 * std::sqrt(cov[5]) };
			const double p[3] = { s.position.x + shift[0], s.position.y + shift[1], s.position.z + shift[2] };
			for (int a = 0; a < 3; a++) {
				const double lo = center[a] + n.aabb_min[a];
				const double hi = center[a] + n.aabb_max[a];
				CHECK(p[a] - half[a] >= lo - 1e-5 * MAX(1.0, std::fabs(lo)));
				CHECK(p[a] + half[a] <= hi + 1e-5 * MAX(1.0, std::fabs(hi)));
			}
		}
		if (n.child_count == 0u) {
			CHECK(n.payload_count <= 2048u);
			CHECK(n.geometric_error == 0.0f);
			leaf_splats += n.payload_count;
			grouped += (n.flags & gs_hlod::kNodeFlagGroupedLeaf) != 0u ? 1u : 0u;
			// Every leaf centre lies inside its cell region (grouped leaves: the parent's cell).
			double lo[3], hi[3];
			hlod_cell_region(tree, n, lo, hi);
			for (uint32_t k = 0; k < n.payload_count; k++) {
				const Vector3 &p = payload[k].position;
				CHECK((p.x >= lo[0] && p.x < hi[0] && p.y >= lo[1] && p.y < hi[1] && p.z >= lo[2] && p.z < hi[2]));
			}
			continue;
		}
		// Interior: at most a quarter of the children, eps >= twice the children's and >= edge / 64.
		uint64_t child_total = 0u;
		for (uint32_t c = n.first_child; c < n.first_child + n.child_count; c++) {
			child_total += tree.nodes[c].payload_count;
			CHECK(n.geometric_error >= 2.0f * tree.nodes[c].geometric_error);
			CHECK(tree.nodes[c].parent == i);
		}
		CHECK(uint64_t(n.payload_count) <= (child_total + 3u) / 4u);
		CHECK(double(n.geometric_error) >= tree.node_cell_edge(n) / 64.0 * (1.0 - 1e-6));
	}
	CHECK_EQ(leaf_splats, uint64_t(g.size()));
	CHECK(grouped > 0u);
	// Interior overhead within the ADR's 35% bound (test 3).
	CHECK(tree.interior_splat_count <= uint32_t(0.35 * g.size()));
	MESSAGE(vformat("fixture 40k: %d nodes, height %d, interior overhead %.1f%%", tree.nodes.size(), tree.nodes[0].height,
			100.0 * tree.interior_splat_count / g.size()));

	// Deterministic: a second bake is byte-identical in table and payload.
	gs_hlod::BakeResult again;
	if (!(hlod_bake(g, 2048u, again))) {
		FAIL("hlod_bake(g, 2048u, again)");
		return;
	}
	if ((again.tree.nodes.size()) != (tree.nodes.size())) {
		FAIL("again.tree.nodes.size() == tree.nodes.size()");
		return;
	}
	bool same = true;
	for (uint32_t i = 0; i < tree.nodes.size(); i++) {
		same = same && hlod_nodes_equal(tree.nodes[i], again.tree.nodes[i]);
	}
	CHECK(same);
	if ((again.tree.interior_gaussians.size()) != (tree.interior_gaussians.size())) {
		FAIL("again.tree.interior_gaussians.size() == tree.interior_gaussians.size()");
		return;
	}
	CHECK(memcmp(again.tree.interior_gaussians.ptr(), tree.interior_gaussians.ptr(), sizeof(Gaussian) * tree.interior_gaussians.size()) == 0);
	CHECK(memcmp(again.leaf_gaussians.ptr(), result.leaf_gaussians.ptr(), sizeof(Gaussian) * g.size()) == 0);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] bake: flat content subdivides as a quadtree, volume as an octree") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> ground, crown;
	hlod_make_fixture(30000u, 0u, ground);
	hlod_make_fixture(0u, 30000u, crown);
	// Centre the 4 m crown on (8, 8, 8), a corner shared by eight lattice cells, so the volume
	// straddles midplanes in all three axes.
	for (uint32_t i = 0; i < crown.size(); i++) {
		crown[i].position.y += 5.0f;
	}
	gs_hlod::BakeResult flat, volume;
	if (!(hlod_bake(ground, 1024u, flat))) {
		FAIL("hlod_bake(ground, 1024u, flat)");
		return;
	}
	if (!(hlod_bake(crown, 1024u, volume))) {
		FAIL("hlod_bake(crown, 1024u, volume)");
		return;
	}
	// Ground lies in |y| < 2^-6 m: below the root, every octant split puts it on one side of the
	// y midplane, so no cell (other than the origin-centred root, which straddles y = 0) has
	// more than four occupied octants.
	uint32_t flat_max_children = 0u, volume_max_children = 0u;
	for (uint32_t i = 1; i < flat.tree.nodes.size(); i++) {
		const GaussianSplatHlodNode &n = flat.tree.nodes[i];
		if ((n.flags & (gs_hlod::kNodeFlagSplitByIndex | gs_hlod::kNodeFlagGroupedLeaf)) == 0u && n.child_count > 0u) {
			uint32_t octant_children = 0u;
			for (uint32_t c = n.first_child; c < n.first_child + n.child_count; c++) {
				octant_children += (flat.tree.nodes[c].flags & gs_hlod::kNodeFlagGroupedLeaf) == 0u ? 1u : 0u;
			}
			flat_max_children = MAX(flat_max_children, octant_children);
		}
	}
	for (uint32_t i = 0; i < volume.tree.nodes.size(); i++) {
		volume_max_children = MAX(volume_max_children, volume.tree.nodes[i].child_count);
	}
	CHECK(flat_max_children <= 4u);
	CHECK(flat_max_children >= 2u);
	CHECK(volume_max_children > 4u);
	// The crown (centred at (8, 8, 8)) does not straddle the origin planes: a plain lattice root,
	// the smallest lattice cell holding [6, 10]^3, which is [0, 16)^3.
	CHECK((volume.tree.nodes[0].flags & gs_hlod::kNodeFlagOriginCentredRoot) == 0u);
	CHECK(volume.tree.nodes[0].cell.e == 4);
	CHECK(volume.tree.nodes[0].child_count == 8u);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] bake: 40,000 coincident centres become an index-split group, no node over 16,384") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> g;
	hlod_make_fixture(0u, 40000u, g);
	for (uint32_t i = 0; i < g.size(); i++) {
		g[i].position = Vector3(5.25f, 1.5f, -2.0f); // bit-identical centres
	}
	gs_hlod::BakeResult result;
	String error;
	if (!(hlod_bake(g, gs_hlod::kMaxNodeSplats, result, &error))) {
		FAIL(error.utf8().get_data());
		return;
	}
	const GaussianSplatHlodTree &tree = result.tree;
	String reason;
	CHECK_MESSAGE(gs_hlod_validate_tree(tree, &reason), reason.utf8().get_data());
	uint32_t split_leaves = 0u;
	for (uint32_t i = 0; i < tree.nodes.size(); i++) {
		CHECK(tree.nodes[i].payload_count <= gs_hlod::kMaxNodeSplats);
		if (tree.nodes[i].child_count == 0u) {
			CHECK((tree.nodes[i].flags & gs_hlod::kNodeFlagSplitByIndex) != 0u);
			CHECK(tree.nodes[i].cell == tree.nodes[0].cell);
			split_leaves++;
		}
	}
	CHECK_EQ(split_leaves, 3u); // ceil(40,000 / 16,384)
	CHECK_EQ(tree.nodes[0].child_count, 3u);
	// Index order inside the group: (Morton code, source index) -> source index for identical centres.
	CHECK_EQ(result.leaf_source_index.size(), 40000u);

	// More chunks than eight children: intermediate nodes on the same cell keep fan-out <= 8.
	LocalVector<Gaussian> many;
	hlod_make_fixture(0u, 12000u, many);
	for (uint32_t i = 0; i < many.size(); i++) {
		many[i].position = Vector3(-3.0f, 0.5f, 7.0f);
	}
	gs_hlod::BakeResult grouped;
	if (!(hlod_bake(many, 1000u, grouped))) {
		FAIL("hlod_bake(many, 1000u, grouped)");
		return;
	}
	CHECK_MESSAGE(gs_hlod_validate_tree(grouped.tree, &reason), reason.utf8().get_data());
	uint32_t leaves = 0u;
	for (uint32_t i = 0; i < grouped.tree.nodes.size(); i++) {
		CHECK(grouped.tree.nodes[i].child_count <= gs_hlod::kMaxChildren);
		leaves += grouped.tree.nodes[i].child_count == 0u ? 1u : 0u;
	}
	CHECK_EQ(leaves, 12u);
	CHECK(grouped.tree.nodes[0].height >= 2u);
}

namespace TestGaussianSplatHlod {

// Depth of each node (root = 0).
inline void hlod_depths(const GaussianSplatHlodTree &p_tree, LocalVector<uint32_t> &r_depth) {
	r_depth.resize(p_tree.nodes.size());
	for (uint32_t i = 0; i < p_tree.nodes.size(); i++) {
		r_depth[i] = i == 0u ? 0u : r_depth[p_tree.nodes[i].parent] + 1u;
	}
}

// True when p_node of tree A has an identical counterpart in tree B: same cell, flags, size,
// error, bounds and payload bytes (leaf payloads compared as the source splats they hold).
inline bool hlod_node_survives(const gs_hlod::BakeResult &p_a, const GaussianSplatHlodNode &p_node, const gs_hlod::BakeResult &p_b) {
	for (uint32_t j = 0; j < p_b.tree.nodes.size(); j++) {
		const GaussianSplatHlodNode &nb = p_b.tree.nodes[j];
		if (!(nb.cell == p_node.cell) || nb.flags != p_node.flags || nb.payload_count != p_node.payload_count ||
				nb.geometric_error != p_node.geometric_error || !(nb.aabb_min == p_node.aabb_min) || !(nb.aabb_max == p_node.aabb_max)) {
			continue;
		}
		if (p_node.child_count == 0u) {
			if (memcmp(p_a.leaf_gaussians.ptr() + p_node.payload_first, p_b.leaf_gaussians.ptr() + nb.payload_first,
						sizeof(Gaussian) * p_node.payload_count) == 0) {
				return true;
			}
		} else if (memcmp(p_a.tree.interior_gaussians.ptr() + (p_node.payload_first - p_a.tree.leaf_splat_count),
						   p_b.tree.interior_gaussians.ptr() + (nb.payload_first - p_b.tree.leaf_splat_count),
						   sizeof(Gaussian) * p_node.payload_count) == 0) {
			return true;
		}
	}
	return false;
}

} // namespace TestGaussianSplatHlod

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] bake: the lattice is stable, adding a splat changes only the cells on its path") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> base;
	hlod_make_fixture(24000u, 16000u, base);
	gs_hlod::BakeResult a;
	if (!hlod_bake(base, 2048u, a)) {
		FAIL("base bake");
		return;
	}
	// The fixture spans [-16, 16) x [-0.016, 5] x [-16, 16): origin-centred root cube [-16, 16)^3.
	CHECK((a.tree.nodes[0].flags & gs_hlod::kNodeFlagOriginCentredRoot) != 0u);

	// Case 1: the new splat lies OUTSIDE the data bounds (y = 7 > 5) but inside the root cube. A
	// split at the data's bounding-box midpoint (the withdrawn prototype rule) moves split planes
	// everywhere; the lattice moves none. Case 2: inside the data bounds.
	const Vector3 additions[2] = { Vector3(-11.3f, 7.0f, 6.7f), Vector3(-11.3f, 0.002f, 6.7f) };
	for (int which = 0; which < 2; which++) {
		CAPTURE(which);
		LocalVector<Gaussian> edited = base;
		Gaussian extra = base[123];
		extra.position = additions[which];
		edited.push_back(extra);
		gs_hlod::BakeResult b;
		if (!hlod_bake(edited, 2048u, b)) {
			FAIL("edited bake");
			return;
		}
		CHECK(a.tree.nodes[0].cell == b.tree.nodes[0].cell);
		CHECK(a.tree.nodes[0].flags == b.tree.nodes[0].flags);
		// Every node off the new splat's path must exist unchanged in the edited bake.
		uint32_t compared = 0u, skipped = 0u, survived = 0u;
		for (uint32_t i = 0; i < a.tree.nodes.size(); i++) {
			const GaussianSplatHlodNode &na = a.tree.nodes[i];
			double lo[3], hi[3];
			hlod_cell_region(a.tree, na, lo, hi);
			const Vector3 &p = extra.position;
			if (p.x >= lo[0] && p.x < hi[0] && p.y >= lo[1] && p.y < hi[1] && p.z >= lo[2] && p.z < hi[2]) {
				skipped++;
				continue;
			}
			compared++;
			survived += hlod_node_survives(a, na, b) ? 1u : 0u;
		}
		CHECK_EQ(survived, compared);
		CHECK(compared > 10u);
		CHECK(skipped >= 2u); // the root and at least one cell under it
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] bake: growing the root re-addresses only the root's direct leaves") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> base;
	hlod_make_fixture(24000u, 16000u, base);
	gs_hlod::BakeResult a;
	if (!hlod_bake(base, 2048u, a)) {
		FAIL("base bake");
		return;
	}
	// A splat outside the root cube [-16, 16)^3: the origin-centred root grows to [-32, 32)^3.
	LocalVector<Gaussian> grown = base;
	Gaussian extra = base[7];
	extra.position = Vector3(3.0f, 20.0f, -2.0f);
	grown.push_back(extra);
	gs_hlod::BakeResult b;
	if (!hlod_bake(grown, 2048u, b)) {
		FAIL("grown bake");
		return;
	}
	CHECK(b.tree.nodes[0].cell.e == a.tree.nodes[0].cell.e + 1);
	// Every node at depth >= 2 is untouched (its cell, bounds and payload bytes). Depth-1 interior
	// nodes keep their address as lattice cells too (floor_half(-1) = -1); only the old root's
	// direct LEAVES (and its grouped / split leaves, addressed by the cube) may change.
	LocalVector<uint32_t> depth;
	hlod_depths(a.tree, depth);
	uint32_t deep = 0u, deep_survived = 0u, interior1 = 0u, interior1_survived = 0u;
	for (uint32_t i = 0; i < a.tree.nodes.size(); i++) {
		const GaussianSplatHlodNode &na = a.tree.nodes[i];
		if (depth[i] >= 2u) {
			deep++;
			deep_survived += hlod_node_survives(a, na, b) ? 1u : 0u;
		} else if (depth[i] == 1u && na.child_count > 0u) {
			interior1++;
			interior1_survived += hlod_node_survives(a, na, b) ? 1u : 0u;
		}
	}
	CHECK(deep > 10u);
	CHECK_EQ(deep_survived, deep);
	CHECK(interior1 > 0u);
	CHECK_EQ(interior1_survived, interior1);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] bake: lattice roots, node-relative precision far from the origin, fail-closed input") {
	using namespace TestGaussianSplatHlod;
	// Content in one lattice cell: the root is the smallest such cell.
	double origin[3] = { 0.0, 0.0, 0.0 };
	const double lo[3] = { 8.5, 3.25, 8.5 };
	const double hi[3] = { 11.0, 3.75, 9.0 };
	GaussianSplatHlodCell cell;
	bool centred = true;
	if (!(gs_hlod::choose_root_cell(origin, lo, hi, cell, centred))) {
		FAIL("gs_hlod::choose_root_cell(origin, lo, hi, cell, centred)");
		return;
	}
	CHECK_FALSE(centred);
	CHECK(cell.e == 2); // [8, 12) x [0, 4) x [8, 12)
	CHECK(cell.ix == 2);
	CHECK(cell.iy == 0);
	CHECK(cell.iz == 2);
	// Straddling the origin plane x = 0: no lattice cell holds it; origin-centred cube instead.
	const double lo2[3] = { -0.5, 0.25, 0.25 };
	const double hi2[3] = { 0.5, 0.75, 0.75 };
	if (!(gs_hlod::choose_root_cell(origin, lo2, hi2, cell, centred))) {
		FAIL("gs_hlod::choose_root_cell(origin, lo2, hi2, cell, centred)");
		return;
	}
	CHECK(centred);
	CHECK(cell.e == 0); // [-1, 1)^3

	// 1,000 km from the origin: node-relative storage keeps the payload at cell resolution.
	LocalVector<Gaussian> far;
	hlod_make_fixture(4000u, 4000u, far);
	for (uint32_t i = 0; i < far.size(); i++) {
		far[i].position += Vector3(1.0e6f, 0.0f, 1.0e6f);
	}
	gs_hlod::BakeResult result;
	if (!(hlod_bake(far, 1024u, result))) {
		FAIL("hlod_bake(far, 1024u, result)");
		return;
	}
	for (uint32_t i = 0; i < result.tree.nodes.size(); i++) {
		const GaussianSplatHlodNode &n = result.tree.nodes[i];
		if (n.child_count == 0u) {
			continue;
		}
		// Interior payloads are relative to the cell centre: their magnitude is bounded by the
		// cell, not by the 10^6 m offset.
		const double reach = 0.5 * result.tree.node_cell_edge(n) * 1.8 + 1.0;
		for (uint32_t k = 0; k < n.payload_count; k++) {
			const Vector3 &p = result.tree.interior_gaussians[uint32_t(n.payload_first - result.tree.leaf_splat_count) + k].position;
			CHECK(std::fabs(p.x) < reach);
			CHECK(std::fabs(p.z) < reach);
		}
	}

	// Fail closed on non-finite input and on an empty input.
	LocalVector<Gaussian> bad;
	hlod_make_fixture(100u, 0u, bad);
	bad[50].scale.y = NAN;
	gs_hlod::BakeResult bad_result;
	String error;
	CHECK_FALSE(hlod_bake(bad, 64u, bad_result, &error));
	CHECK(error.contains("not finite"));
	LocalVector<Gaussian> none;
	CHECK_FALSE(hlod_bake(none, 64u, bad_result, &error));
	CHECK_FALSE(hlod_bake(bad, 0u, bad_result, &error));
	CHECK_FALSE(hlod_bake(bad, gs_hlod::kMaxNodeSplats + 1u, bad_result, &error));
}

// ------------------------------------------------------------------------------------------------
// Node-table validator (§7), on a hand-built tree
// ------------------------------------------------------------------------------------------------

namespace TestGaussianSplatHlod {

// Lattice cell (e = 2, 1, 0, 1): [4, 8) x [0, 4) x [4, 8), centre (6, 2, 6).
//   node 0 root      merged    payload [10, 12)  children 1..2
//   node 1 leaf A    octant (1, 2, 0, 2)          payload [0, 4)
//   node 2 merged B  octant (1, 3, 0, 2)          payload [12, 15)  children 3..4
//   node 3 leaf C    octant (0, 6, 0, 4)          payload [4, 7)
//   node 4 leaf D    grouped, cell of B           payload [7, 10)
inline void hlod_make_valid_tree(GaussianSplatHlodTree &r_tree) {
	r_tree = GaussianSplatHlodTree();
	r_tree.leaf_splat_count = 10u;
	r_tree.interior_splat_count = 5u;
	r_tree.nodes.resize(5);
	LocalVector<GaussianSplatHlodNode> &n = r_tree.nodes;
	auto set = [&](uint32_t i, int32_t e, int64_t x, int64_t y, int64_t z) {
		n[i].cell.e = e;
		n[i].cell.ix = x;
		n[i].cell.iy = y;
		n[i].cell.iz = z;
	};
	// Bounds are node-relative; give every node the same world box [6.2, 6.8]^3 nested
	// generously inside its parent's.
	auto box = [&](uint32_t i, double p_lo, double p_hi) {
		double c[3];
		r_tree.node_cell_center(n[i], c);
		for (int a = 0; a < 3; a++) {
			n[i].aabb_min[a] = float(p_lo - c[a]);
			n[i].aabb_max[a] = float(p_hi - c[a]);
		}
		n[i].radius = float((p_hi - p_lo) * 0.9);
	};
	set(0, 2, 1, 0, 1);
	n[0].first_child = 1u;
	n[0].child_count = 2u;
	n[0].payload_first = 10u;
	n[0].payload_count = 2u;
	n[0].geometric_error = 1.0f;
	n[0].height = 2u;
	n[0].flags = gs_hlod::NODE_KIND_MERGED;
	box(0, 4.0, 8.0);

	set(1, 1, 2, 0, 2);
	n[1].parent = 0u;
	n[1].payload_first = 0u;
	n[1].payload_count = 4u;
	box(1, 4.5, 5.5);

	set(2, 1, 3, 0, 2);
	n[2].parent = 0u;
	n[2].first_child = 3u;
	n[2].child_count = 2u;
	n[2].payload_first = 12u;
	n[2].payload_count = 3u;
	n[2].geometric_error = 0.5f;
	n[2].height = 1u;
	n[2].flags = gs_hlod::NODE_KIND_SELECTED;
	box(2, 6.0, 7.5);

	set(3, 0, 6, 0, 4);
	n[3].parent = 2u;
	n[3].payload_first = 4u;
	n[3].payload_count = 3u;
	box(3, 6.2, 6.8);

	set(4, 1, 3, 0, 2);
	n[4].parent = 2u;
	n[4].payload_first = 7u;
	n[4].payload_count = 3u;
	n[4].flags = gs_hlod::kNodeFlagGroupedLeaf;
	box(4, 6.1, 7.0);
}

} // namespace TestGaussianSplatHlod

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][MalformedCorpus] node-table validator accepts a valid tree and rejects every broken invariant") {
	using namespace TestGaussianSplatHlod;
	GaussianSplatHlodTree valid;
	hlod_make_valid_tree(valid);
	String reason;
	if (!(gs_hlod_validate_tree(valid, &reason))) {
		FAIL(reason.utf8().get_data());
		return;
	}

	struct Mutation {
		const char *name;
		void (*apply)(GaussianSplatHlodTree &);
	};
	static const Mutation mutations[] = {
		{ "root has a parent", [](GaussianSplatHlodTree &t) { t.nodes[0].parent = 1u; } },
		{ "parent after child (cycle)", [](GaussianSplatHlodTree &t) { t.nodes[1].parent = 3u; } },
		{ "child points to another parent", [](GaussianSplatHlodTree &t) { t.nodes[3].parent = 0u; } },
		{ "child range past the table", [](GaussianSplatHlodTree &t) { t.nodes[2].child_count = 3u; } },
		{ "child range before the parent", [](GaussianSplatHlodTree &t) { t.nodes[2].first_child = 1u; } },
		{ "orphan (child count too small)", [](GaussianSplatHlodTree &t) { t.nodes[0].child_count = 1u; } },
		{ "too many children", [](GaussianSplatHlodTree &t) { t.nodes[0].child_count = 9u; } },
		{ "child cell not an octant", [](GaussianSplatHlodTree &t) { t.nodes[1].cell.ix = 4; } },
		{ "child cell two levels down", [](GaussianSplatHlodTree &t) { t.nodes[3].cell.e = -1; } },
		{ "grouped leaf not on the parent cell", [](GaussianSplatHlodTree &t) { t.nodes[4].cell.ix = 2; } },
		{ "grouped node with children", [](GaussianSplatHlodTree &t) { t.nodes[2].flags |= gs_hlod::kNodeFlagGroupedLeaf; } },
		{ "origin-centred flag below the root", [](GaussianSplatHlodTree &t) { t.nodes[3].flags |= gs_hlod::kNodeFlagOriginCentredRoot; } },
		{ "origin-centred root with an index", [](GaussianSplatHlodTree &t) { t.nodes[0].flags |= gs_hlod::kNodeFlagOriginCentredRoot; } },
		{ "negative overlap footprint", [](GaussianSplatHlodTree &t) { t.nodes[1].overlap_footprint = -1.0f; } },
		{ "NaN overlap footprint", [](GaussianSplatHlodTree &t) { t.nodes[1].overlap_footprint = NAN; } },
		{ "cell exponent below the 2^-16 m floor", [](GaussianSplatHlodTree &t) { t.nodes[3].cell.e = -17; } },
		{ "cell index beyond 2^52", [](GaussianSplatHlodTree &t) { t.nodes[1].cell.iz = int64_t(1) << 53; } },
		{ "empty payload", [](GaussianSplatHlodTree &t) { t.nodes[1].payload_count = 0u; } },
		{ "oversized payload", [](GaussianSplatHlodTree &t) { t.nodes[1].payload_count = gs_hlod::kMaxNodeSplats + 1u; } },
		{ "leaf payload overlap", [](GaussianSplatHlodTree &t) { t.nodes[3].payload_first = 3u; } },
		{ "leaf payload gap", [](GaussianSplatHlodTree &t) { t.nodes[4].payload_count = 2u; } },
		{ "leaf payload in the interior range", [](GaussianSplatHlodTree &t) { t.nodes[1].payload_first = 10u; } },
		{ "interior payload in the leaf range", [](GaussianSplatHlodTree &t) { t.nodes[0].payload_first = 8u; } },
		{ "payload past the end", [](GaussianSplatHlodTree &t) { t.nodes[2].payload_first = 14u; } },
		{ "payload offset overflow", [](GaussianSplatHlodTree &t) { t.nodes[2].payload_first = UINT64_MAX - 1u; } },
		{ "interior count does not match", [](GaussianSplatHlodTree &t) { t.interior_splat_count = 6u; } },
		{ "leaf count does not match", [](GaussianSplatHlodTree &t) { t.leaf_splat_count = 11u; } },
		{ "more nodes than splats", [](GaussianSplatHlodTree &t) { t.leaf_splat_count = 2u; t.interior_splat_count = 2u; } },
		{ "leaf with interior kind", [](GaussianSplatHlodTree &t) { t.nodes[1].flags = gs_hlod::NODE_KIND_MERGED; } },
		{ "interior with leaf kind", [](GaussianSplatHlodTree &t) { t.nodes[2].flags = gs_hlod::NODE_KIND_LEAF; } },
		{ "reserved kind", [](GaussianSplatHlodTree &t) { t.nodes[0].flags = gs_hlod::NODE_KIND_RESERVED; } },
		{ "unknown flag bit", [](GaussianSplatHlodTree &t) { t.nodes[0].flags |= 0x100u; } },
		{ "leaf with geometric error", [](GaussianSplatHlodTree &t) { t.nodes[1].geometric_error = 0.1f; } },
		{ "interior without geometric error", [](GaussianSplatHlodTree &t) { t.nodes[2].geometric_error = 0.0f; } },
		{ "non-monotone error", [](GaussianSplatHlodTree &t) { t.nodes[2].geometric_error = 2.0f; } },
		{ "NaN bound", [](GaussianSplatHlodTree &t) { t.nodes[3].aabb_max.y = NAN; } },
		{ "infinite radius", [](GaussianSplatHlodTree &t) { t.nodes[0].radius = INFINITY; } },
		{ "negative radius", [](GaussianSplatHlodTree &t) { t.nodes[0].radius = -1.0f; } },
		{ "tiny positive leaf radius", [](GaussianSplatHlodTree &t) { t.nodes[1].radius = 0.001f; } },
		{ "zero radius for nonzero bounds", [](GaussianSplatHlodTree &t) { t.nodes[1].radius = 0.0f; } },
		{ "parent sphere excludes a child sphere", [](GaussianSplatHlodTree &t) { t.nodes[0].radius = 2.0f; } },
		{ "inverted AABB", [](GaussianSplatHlodTree &t) { t.nodes[4].aabb_min.x = t.nodes[4].aabb_max.x + 1.0f; } },
		{ "child outside parent", [](GaussianSplatHlodTree &t) { t.nodes[3].aabb_max.x += 2.0f; } },
		{ "wrong height", [](GaussianSplatHlodTree &t) { t.nodes[0].height = 1u; } },
		{ "leaf with height", [](GaussianSplatHlodTree &t) { t.nodes[1].height = 1u; } },
		{ "negative error", [](GaussianSplatHlodTree &t) { t.nodes[0].error_chosen = -0.5f; } },
		{ "non-finite origin", [](GaussianSplatHlodTree &t) { t.origin[1] = NAN; } },
		{ "bake rule version 0", [](GaussianSplatHlodTree &t) { t.bake_rule_version = 0u; } },
		{ "instance without a top-level tree", [](GaussianSplatHlodTree &t) { t.instances.push_back(GaussianSplatHlodInstance()); } },
	};
	for (const Mutation &m : mutations) {
		GaussianSplatHlodTree tree;
		hlod_make_valid_tree(tree);
		m.apply(tree);
		String why;
		CHECK_MESSAGE(!gs_hlod_validate_tree(tree, &why), m.name);
		CHECK_MESSAGE(!why.is_empty(), m.name);
	}

	// Instances: a valid top-level tree (one leaf) with one instance is accepted; a reference to a
	// missing node or a non-finite transform is not.
	GaussianSplatHlodTree with_instance;
	hlod_make_valid_tree(with_instance);
	GaussianSplatHlodNode top;
	top.cell = with_instance.nodes[0].cell;
	with_instance.top_level_nodes.push_back(top);
	GaussianSplatHlodInstance inst;
	inst.instance_key = 42u;
	inst.asset_uid = 7;
	with_instance.instances.push_back(inst);
	CHECK_MESSAGE(gs_hlod_validate_tree(with_instance, &reason), reason.utf8().get_data());
	with_instance.instances[0].top_level_node = 1u;
	CHECK_FALSE(gs_hlod_validate_tree(with_instance, &reason));
	with_instance.instances[0].top_level_node = 0u;
	with_instance.instances[0].origin[2] = INFINITY;
	CHECK_FALSE(gs_hlod_validate_tree(with_instance, &reason));

	GaussianSplatHlodTree empty;
	CHECK_FALSE(gs_hlod_validate_tree(empty, &reason));

	// One encoding per tree: a shared-cell child of an origin-centred root must carry the flag
	// (it names the root's cube), and a shared-cell child of a lattice cell must not.
	LocalVector<Gaussian> g;
	// #1741: the crown octant (16,000 crown + about 1,000 ground splats) is overfull, so the root groups only octants up
	// to a quarter leaf; 8,000 ground splats keep the other seven octants at about 1,000 each, and they still group.
	hlod_make_fixture(8000u, 16000u, g);
	gs_hlod::BakeResult baked;
	if (!hlod_bake(g, gs_hlod::kMaxNodeSplats, baked)) { // default leaves: small root octants group at the root
		FAIL("bake for the canonical-flag check");
		return;
	}
	CHECK_MESSAGE(gs_hlod_validate_tree(baked.tree, &reason), reason.utf8().get_data());
	// Widen the root's bounds (still valid) so the float rounding of the shifted child bounds
	// below cannot trip the containment check instead of the encoding rule.
	baked.tree.nodes[0].aabb_min -= Vector3(1.0f, 1.0f, 1.0f);
	baked.tree.nodes[0].aabb_max += Vector3(1.0f, 1.0f, 1.0f);
	CHECK_MESSAGE(gs_hlod_validate_tree(baked.tree, &reason), reason.utf8().get_data());
	bool found_shared = false;
	for (uint32_t i = 1; i < baked.tree.nodes.size(); i++) {
		GaussianSplatHlodNode &n = baked.tree.nodes[i];
		const bool shared = (n.flags & (gs_hlod::kNodeFlagSplitByIndex | gs_hlod::kNodeFlagGroupedLeaf)) != 0u;
		if (shared && n.parent == 0u) {
			found_shared = true;
			CHECK((n.flags & gs_hlod::kNodeFlagOriginCentredRoot) != 0u);
			// The other encoding: same address, no flag. Without the flag the address names the
			// lattice cell [O, O + 2^e), whose centre is half a cell away, so shift the
			// node-relative bounds to keep the world bounds identical: only the canonical-encoding
			// rule can reject this.
			const Vector3 keep_min = n.aabb_min;
			const Vector3 keep_max = n.aabb_max;
			const float half = float(std::ldexp(1.0, n.cell.e - 1));
			n.flags &= ~gs_hlod::kNodeFlagOriginCentredRoot;
			n.aabb_min -= Vector3(half, half, half);
			n.aabb_max -= Vector3(half, half, half);
			CHECK_FALSE(gs_hlod_validate_tree(baked.tree, &reason));
			n.flags |= gs_hlod::kNodeFlagOriginCentredRoot;
			n.aabb_min = keep_min;
			n.aabb_max = keep_max;
			break;
		}
	}
	CHECK(found_shared);
}

// ------------------------------------------------------------------------------------------------
// .gsplatworld v3 (§7): round trip, v1 compatibility, malformed files, importer
// ------------------------------------------------------------------------------------------------

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] v3 round trip: streamable, resident and compressed; tree-less worlds use v3") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> g;
	// More than one default leaf, placed ~1 km from the origin: leaves sit in lattice cells whose
	// centres are far from (0, 0, 0), so node-relative storage differs from absolute positions
	// and a reader that forgot a leaf's frame would be off by hundreds of metres.
	hlod_make_fixture(24000u, 16000u, g);
	for (uint32_t i = 0; i < g.size(); i++) {
		g[i].position += Vector3(1000.0f, 2.0f, -500.0f);
	}
	Ref<GaussianSplatWorld> world = hlod_make_world(g);
	const AABB user_bounds(Vector3(984, 1, -516), Vector3(32, 7, 32));
	world->set_bounds(user_bounds);
	Dictionary meta;
	meta["note"] = "hlod round trip";
	world->set_metadata(meta);

	// A tree-less world uses the plain v3 layout (version 3 on disk).
	const String v1_path = hlod_temp_path("v1");
	ResourceFormatSaverGaussianSplatWorld saver;
	if (!(saver.save(world, v1_path) == OK)) {
		FAIL("saver.save(world, v1_path) == OK");
		return;
	}
	{
		Ref<FileAccess> f = FileAccess::open(v1_path, FileAccess::READ);
		if (!(f.is_valid())) {
			FAIL("f.is_valid()");
			return;
		}
		f->seek(4);
		CHECK_EQ(f->get_32(), 3u);
	}

	if (!(world->bake_hlod() == OK)) {
		FAIL("world->bake_hlod() == OK");
		return;
	}
	if (!(world->has_hlod_tree())) {
		FAIL("world->has_hlod_tree()");
		return;
	}
	const GaussianSplatHlodTree &tree = world->get_hlod_tree();
	uint32_t leaf_nodes = 0u;
	for (uint32_t i = 0; i < tree.nodes.size(); i++) {
		leaf_nodes += tree.nodes[i].child_count == 0u ? 1u : 0u;
	}
	CHECK_EQ(uint32_t(world->get_chunk_count()), leaf_nodes);
	const Dictionary info = world->get_hlod_info();
	CHECK(bool(info["has_hlod"]));
	CHECK(int64_t(info["leaf_splat_count"]) == int64_t(g.size()));

	CHECK((tree.nodes[0].flags & gs_hlod::kNodeFlagOriginCentredRoot) == 0u);
	if (tree.nodes.size() < 3u) {
		FAIL("the round-trip world must have more than one leaf");
		return;
	}
	LocalVector<Gaussian> baked_leaf;
	LocalVector<Vector3> sh_unused;
	uint32_t f1 = 0, f2 = 0;
	if (!(world->get_gaussian_data()->capture_chunk_snapshot(0, g.size(), baked_leaf, sh_unused, f1, f2))) {
		FAIL("world->get_gaussian_data()->capture_chunk_snapshot(0, g.size(), baked_leaf, sh_unused, f1, f2)");
		return;
	}

	ResourceFormatLoaderGaussianSplatWorld loader;
	for (int mode = 0; mode < 3; mode++) {
		CAPTURE(mode);
		const String path = hlod_temp_path(vformat("rt%d", mode));
		Error save_err = ERR_BUG;
		if (mode == 0) {
			save_err = saver.save(world, path);
		} else if (mode == 1) {
			save_err = saver.save_resident_uncompressed(world, path);
		} else {
			save_err = saver.save_resident_compressed(world, path);
		}
		if (!(save_err == OK)) {
			FAIL("save_err == OK");
			return;
		}
		{
			Ref<FileAccess> f = FileAccess::open(path, FileAccess::READ);
			if (!(f.is_valid())) {
				FAIL("f.is_valid()");
				return;
			}
			f->seek(4);
			CHECK_EQ(f->get_32(), 3u);
		}
		Error load_err = ERR_BUG;
		Ref<GaussianSplatWorld> loaded = loader.load(path, "", &load_err);
		if (!(load_err == OK)) {
			FAIL("load_err == OK");
			return;
		}
		if (!(loaded.is_valid())) {
			FAIL("loaded.is_valid()");
			return;
		}
		if (!(loaded->has_hlod_tree())) {
			FAIL("loaded->has_hlod_tree()");
			return;
		}
		CHECK(loaded->get_metadata()["note"] == Variant("hlod round trip"));
		{
			// The header keeps the user's bounds, widened just enough to enclose the validated root.
			// These user bounds start at x = 984 m, inside the splats' three-sigma support.
			double lo[3], hi[3];
			hlod_root_extent(tree, lo, hi);
			const AABB user = user_bounds;
			const AABB got = loaded->get_bounds();
			CHECK_FALSE(hlod_aabb_encloses(user, lo, hi));
			CHECK(hlod_aabb_encloses(got, lo, hi));
			// bake_hlod() already published these bounds on the live world; the saver adds nothing.
			CHECK(got == world->get_bounds());
			for (int a = 0; a < 3; a++) {
				CAPTURE(a);
				const double want_lo = MIN(lo[a], double(user.position[a]));
				const double want_hi = MAX(hi[a], double(user.position[a]) + double(user.size[a]));
				const double begin = double(got.position[a]);
				const double end = begin + double(got.size[a]);
				CHECK(begin <= want_lo);
				CHECK(end >= want_hi);
				CHECK(begin >= want_lo - 4.0 * FLT_EPSILON * MAX(1.0, std::abs(want_lo)));
				CHECK(end <= want_hi + 4.0 * FLT_EPSILON * MAX(1.0, std::abs(want_hi)));
			}
		}
		const GaussianSplatHlodTree &t2 = loaded->get_hlod_tree();
		if ((t2.nodes.size()) != (tree.nodes.size())) {
			FAIL("t2.nodes.size() == tree.nodes.size()");
			return;
		}
		bool nodes_same = true;
		for (uint32_t i = 0; i < tree.nodes.size(); i++) {
			nodes_same = nodes_same && hlod_nodes_equal(tree.nodes[i], t2.nodes[i]);
		}
		CHECK(nodes_same);
		for (int a = 0; a < 3; a++) {
			CHECK(t2.origin[a] == tree.origin[a]);
		}
		// Interior payload: bit-exact (it is node-relative in memory and on disk).
		LocalVector<Gaussian> interior;
		LocalVector<Vector3> interior_sh;
		if (!(t2.read_interior_payload(interior, interior_sh) == OK)) {
			FAIL("t2.read_interior_payload(interior, interior_sh) == OK");
			return;
		}
		if ((interior.size()) != (tree.interior_gaussians.size())) {
			FAIL("interior.size() == tree.interior_gaussians.size()");
			return;
		}
		CHECK(memcmp(interior.ptr(), tree.interior_gaussians.ptr(), sizeof(Gaussian) * interior.size()) == 0);
		CHECK_EQ(mode == 0, loaded->is_streamable_payload());
		// Leaf payload: through the file-backed source (mode 0) or resident data, absolute
		// positions within float32 resolution of the cell; every other field bit-exact.
		LocalVector<Gaussian> leaf;
		LocalVector<Vector3> leaf_sh;
		uint32_t a1 = 0, a2 = 0;
		if (mode == 0) {
			if (!(loaded->get_chunk_payload_source()->capture_chunk_snapshot(0, g.size(), leaf, leaf_sh, a1, a2))) {
				FAIL("loaded->get_chunk_payload_source()->capture_chunk_snapshot(0, g.size(), leaf, leaf_sh, a1, a2)");
				return;
			}
		} else {
			if (!(loaded->get_gaussian_data()->capture_chunk_snapshot(0, g.size(), leaf, leaf_sh, a1, a2))) {
				FAIL("loaded->get_gaussian_data()->capture_chunk_snapshot(0, g.size(), leaf, leaf_sh, a1, a2)");
				return;
			}
		}
		if ((leaf.size()) != (baked_leaf.size())) {
			FAIL("leaf.size() == baked_leaf.size()");
			return;
		}
		// Absolute float32 -> node-relative float32 -> absolute float32: the stored value is exact
		// to the float32 resolution of the cell (edge x 2^-24, ADR §6.2) and the conversion back
		// adds one rounding of the absolute coordinate.
		uint32_t off_by_more = 0u;
		uint32_t moved = 0u;
		double worst_over_edge = 0.0;
		bool rest_same = true;
		for (uint32_t ni = 0; ni < t2.nodes.size(); ni++) {
			const GaussianSplatHlodNode &n = t2.nodes[ni];
			if (n.child_count != 0u) {
				continue;
			}
			const double edge = t2.node_cell_edge(n);
			for (uint32_t i = uint32_t(n.payload_first); i < uint32_t(n.payload_first) + n.payload_count && i < leaf.size(); i++) {
				for (int a = 0; a < 3; a++) {
					const double want = baked_leaf[i].position[a];
					const double tol = edge * std::ldexp(1.0, -23) + MAX(1.0, std::fabs(want)) * std::ldexp(1.0, -23);
					const double diff = std::fabs(double(leaf[i].position[a]) - want);
					off_by_more += diff > tol ? 1u : 0u;
					moved += diff > 0.0 ? 1u : 0u;
					worst_over_edge = MAX(worst_over_edge, diff / edge);
				}
				Gaussian x = leaf[i];
				x.position = baked_leaf[i].position;
				rest_same = rest_same && memcmp(&x, &baked_leaf[i], sizeof(Gaussian)) == 0;
			}
		}
		CHECK_EQ(off_by_more, 0u);
		const String moved_note = vformat("mode %d: %d of %d coordinates moved by the node-relative round trip; worst = ", mode, moved, leaf.size() * 3u) +
				String::num_scientific(worst_over_edge) + " x cell edge (2^-23 = 1.19e-07)";
		MESSAGE(moved_note);
		CHECK(rest_same);
		// The indexed read path applies the frames too.
		if (mode == 0) {
			const uint32_t picks[4] = { 0u, 17u, uint32_t(g.size() / 2u), uint32_t(g.size() - 1u) };
			LocalVector<Gaussian> picked;
			if (!(loaded->get_chunk_payload_source()->capture_indexed_chunk_snapshot(picks, 4u, picked, leaf_sh, a1, a2))) {
				FAIL("loaded->get_chunk_payload_source()->capture_indexed_chunk_snapshot(picks, 4u, picked, leaf_sh, a1, a2)");
				return;
			}
			for (int k = 0; k < 4; k++) {
				CHECK(picked[k].position.distance_to(baked_leaf[picks[k]].position) <= 1.0e-3f);
			}
		}
		// Re-saving a loaded world (file-backed interior included) gives the same tables.
		const String path2 = hlod_temp_path(vformat("rt%d_again", mode));
		if (!(saver.save(loaded, path2) == OK)) {
			FAIL("saver.save(loaded, path2) == OK");
			return;
		}
		Ref<GaussianSplatWorld> again = loader.load(path2, "", &load_err);
		if (!(again.is_valid())) {
			FAIL("again.is_valid()");
			return;
		}
		if ((again->get_hlod_tree().nodes.size()) != (tree.nodes.size())) {
			FAIL("again->get_hlod_tree().nodes.size() == tree.nodes.size()");
			return;
		}
		bool again_same = true;
		for (uint32_t i = 0; i < tree.nodes.size(); i++) {
			again_same = again_same && hlod_nodes_equal(tree.nodes[i], again->get_hlod_tree().nodes[i]);
		}
		CHECK(again_same);
		again.unref();
		loaded.unref();
		DirAccess::remove_absolute(path2);
		DirAccess::remove_absolute(path);
	}

	// v1 still loads (tree-less).
	Error v1_err = ERR_BUG;
	Ref<GaussianSplatWorld> v1 = loader.load(v1_path, "", &v1_err);
	CHECK(v1_err == OK);
	if (!(v1.is_valid())) {
		FAIL("v1.is_valid()");
		return;
	}
	CHECK_FALSE(v1->has_hlod_tree());
	v1.unref();
	DirAccess::remove_absolute(v1_path);

	// A new payload drops the tree (its leaves would index the old one), and saving then writes v1.
	world->set_gaussian_data(world->get_gaussian_data());
	CHECK_FALSE(world->has_hlod_tree());
	CHECK_EQ(world->get_chunk_count(), 0);

	// The 2D flag (set by the PLY loader for any PLY with normals) bakes and round-trips.
	LocalVector<Gaussian> small;
	hlod_make_fixture(2000u, 1000u, small);
	Ref<GaussianSplatWorld> flat_world = hlod_make_world(small);
	flat_world->get_gaussian_data()->set_2d_mode(true);
	if (flat_world->bake_hlod() != OK) {
		FAIL("a 2D-flagged world must bake");
		return;
	}
	CHECK(flat_world->get_2d_mode());
	const String flat_path = hlod_temp_path("flag2d");
	if (saver.save(flat_world, flat_path) != OK) {
		FAIL("saving a baked 2D-flagged world");
		return;
	}
	Error flat_err = ERR_BUG;
	Ref<GaussianSplatWorld> flat_loaded = loader.load_resident(flat_path, &flat_err);
	if (flat_loaded.is_null()) {
		FAIL("loading a baked 2D-flagged world");
		return;
	}
	CHECK(flat_loaded->has_hlod_tree());
	CHECK(flat_loaded->get_2d_mode());
	flat_loaded.unref();
	DirAccess::remove_absolute(flat_path);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][MalformedCorpus] v3 loader rejects malformed or oversized files") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> g;
	// More than one default (16,384-splat) leaf, so the table has a root and children.
	hlod_make_fixture(24000u, 16000u, g);
	Ref<GaussianSplatWorld> world = hlod_make_world(g);
	if (!(world->bake_hlod() == OK)) {
		FAIL("world->bake_hlod() == OK");
		return;
	}
	const String valid_path = hlod_temp_path("malformed_valid");
	ResourceFormatSaverGaussianSplatWorld saver;
	if (!(saver.save(world, valid_path) == OK)) {
		FAIL("saver.save(world, valid_path) == OK");
		return;
	}
	const PackedByteArray valid = hlod_read_file(valid_path);
	if (!(valid.size() > 192)) {
		FAIL("valid.size() > 192");
		return;
	}

	ResourceFormatLoaderGaussianSplatWorld loader;
	Error err = ERR_BUG;
	Ref<Resource> sanity = loader.load(valid_path, "", &err);
	if (!(err == OK)) {
		FAIL("err == OK");
		return;
	}
	if (!(sanity.is_valid())) {
		FAIL("sanity.is_valid()");
		return;
	}
	sanity.unref();

	auto u32_at = [](const PackedByteArray &p_b, int64_t p_off) {
		uint32_t v;
		memcpy(&v, p_b.ptr() + p_off, 4);
		return v;
	};
	auto u64_at = [](const PackedByteArray &p_b, int64_t p_off) {
		uint64_t v;
		memcpy(&v, p_b.ptr() + p_off, 8);
		return v;
	};
	const uint64_t node_table = u64_at(valid, 144);
	const uint32_t node_count = u32_at(valid, 152);
	if (node_count < 3u || node_table + uint64_t(node_count) * 128u > uint64_t(valid.size())) {
		FAIL("the fixture must bake to a root with children");
		return;
	}
	const int64_t node1 = int64_t(node_table) + 128; // a child of the root

	struct Patch {
		const char *name;
		int64_t offset;
		int width; // bytes
		uint64_t value;
	};
	const Patch patches[] = {
		{ "v3 reserved layout word", 108, 4, 1u },
		{ "unknown header flag", 8, 4, u32_at(valid, 8) | (1u << 20u) },
		{ "v1 version with the HLOD flag", 4, 4, 1u },
		{ "chunk count in a v3 file", 52, 4, 3u },
		{ "chunk table offset in a v3 file", 72, 8, 200u },
		{ "leaf count does not match the nodes", 12, 4, u32_at(valid, 12) - 1u },
		{ "interior count overflows 32 bits", 140, 4, 0xFFFFFFF0u },
		{ "interior count does not match", 140, 4, u32_at(valid, 140) + 1u },
		{ "bake rule version 0", 136, 4, 0u },
		{ "reserved header word", 180, 4, 1u },
		{ "reserved header qword", 184, 8, 1u },
		{ "node count 0", 152, 4, 0u },
		{ "node count larger than the payload", 152, 4, 0x7FFFFFFFu },
		{ "node table past the end", 144, 8, uint64_t(valid.size()) - 64u },
		{ "node table inside the header", 144, 8, 16u },
		{ "instance count without a table", 176, 4, 1u },
		{ "top-level nodes without a table", 156, 4, 2u },
		{ "gaussian offset inside the header", 56, 8, 120u },
		{ "origin is NaN", 112, 8, 0x7FF8000000000000ull },
		{ "node: cell exponent below 2^-16", node1 + 0, 1, uint64_t(uint8_t(int8_t(-17))) },
		{ "node: nine children", int64_t(node_table) + 1, 1, 9u },
		{ "node: unknown flag", node1 + 4, 4, 0x80u },
		{ "node: parent after itself", node1 + 72, 4, node_count - 1u },
		{ "node: payload count 0", node1 + 88, 4, 0u },
		{ "node: payload count over 16,384", node1 + 88, 4, 16385u },
		{ "node: payload start past the end", node1 + 80, 8, 0xFFFFFFFFFFull },
		{ "node: NaN bound", node1 + 32, 4, 0x7FC00000u },
		{ "node: tiny positive radius", node1 + 56, 4, 0x3A83126Fu },
		{ "node: zero radius", node1 + 56, 4, 0u },
		{ "node: root error negative", int64_t(node_table) + 60, 4, 0xBF800000u },
	};
	int index = 0;
	for (const Patch &patch : patches) {
		PackedByteArray bytes = valid;
		if (patch.offset + patch.width > bytes.size()) {
			FAIL(patch.name);
			continue;
		}
		memcpy(bytes.ptrw() + patch.offset, &patch.value, patch.width);
		const String path = hlod_temp_path(vformat("malformed_%d", index++));
		if (!(hlod_write_file(path, bytes))) {
			FAIL("hlod_write_file(path, bytes)");
			return;
		}
		Error load_err = OK;
		Ref<Resource> result = loader.load(path, "", &load_err);
		CHECK_MESSAGE(!result.is_valid(), patch.name);
		CHECK_MESSAGE((load_err == ERR_FILE_CORRUPT || load_err == ERR_OUT_OF_MEMORY), patch.name);
		DirAccess::remove_absolute(path);
	}
	// Truncations anywhere in the tables or payload.
	const int64_t cuts[] = { 150, 192 + 100, int64_t(node_table) + 50, int64_t(valid.size()) - 1 };
	for (int64_t cut : cuts) {
		PackedByteArray bytes = valid;
		bytes.resize(cut);
		const String path = hlod_temp_path(vformat("truncated_%d", int(cut)));
		if (!(hlod_write_file(path, bytes))) {
			FAIL("hlod_write_file(path, bytes)");
			return;
		}
		Error load_err = OK;
		CAPTURE(cut);
		CHECK_FALSE(loader.load(path, "", &load_err).is_valid());
		CHECK(load_err != OK);
		DirAccess::remove_absolute(path);
	}
	// Forced-resident loads go through the same validation.
	{
		PackedByteArray bytes = valid;
		const uint32_t zero = 0u;
		memcpy(bytes.ptrw() + node1 + 88, &zero, 4);
		const String path = hlod_temp_path("malformed_resident");
		if (!(hlod_write_file(path, bytes))) {
			FAIL("hlod_write_file(path, bytes)");
			return;
		}
		Error load_err = OK;
		CHECK_FALSE(loader.load_resident(path, &load_err).is_valid());
		CHECK(load_err == ERR_FILE_CORRUPT);
		DirAccess::remove_absolute(path);
	}
	DirAccess::remove_absolute(valid_path);
}

// The v3 header AABB becomes the world's bounds and, through GaussianSplatWorld3D, the engine's
// instance AABB. A finite header that is smaller than or disjoint from the validated root would
// let frustum culling hide valid splats, so the saver widens it and the loader refuses it.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD][MalformedCorpus] review-r3 header world bounds must enclose the validated root") {
	using namespace TestGaussianSplatHlod;
	auto encloses_aabb = [](const AABB &p_outer, const AABB &p_inner) {
		double lo[3], hi[3];
		for (int a = 0; a < 3; a++) {
			lo[a] = double(p_inner.position[a]);
			hi[a] = lo[a] + double(p_inner.size[a]);
		}
		return hlod_aabb_encloses(p_outer, lo, hi);
	};
	ResourceFormatSaverGaussianSplatWorld saver;
	ResourceFormatLoaderGaussianSplatWorld loader;
	LocalVector<Gaussian> g;
	hlod_make_needle_fixture(g);
	Ref<GaussianSplatWorld> world = hlod_make_world(g);
	if (world->bake_hlod() != OK) {
		FAIL("bake the needle producer");
		return;
	}
	double lo[3], hi[3];
	hlod_root_extent(world->get_hlod_tree(), lo, hi);
	// bake_hlod() publishes bounds that enclose the root on the live world, too.
	CHECK(hlod_aabb_encloses(world->get_bounds(), lo, hi));
	// Control: on this valid content GaussianData::get_aabb() misses the rotated three-sigma
	// support, so writing it verbatim reproduces the defect. The live setter now preserves
	// root enclosure before the saver is reached. The malformed byte corpus below still
	// independently tests every rejected on-disk bounds mutation.
	world->set_bounds(world->get_gaussian_data()->get_aabb());
	CHECK_FALSE(hlod_aabb_encloses(world->get_gaussian_data()->get_aabb(), lo, hi));
	CHECK(hlod_aabb_encloses(world->get_bounds(), lo, hi));
	CHECK(hi[0] - lo[0] > 10.0);

	// Producer: every payload mode writes header bounds that enclose the root and the world's bounds.
	for (int mode = 1; mode <= 3; mode++) {
		const String path = hlod_temp_path("bounds_producer_r3");
		if (saver.save_with_payload_mode(world, path, ResourceFormatSaverGaussianSplatWorld::PayloadSaveMode(mode)) != OK) {
			FAIL("save the needle producer");
			return;
		}
		for (bool resident : { false, true }) {
			CAPTURE(mode);
			CAPTURE(resident);
			Error err = ERR_BUG;
			Ref<GaussianSplatWorld> loaded;
			if (resident) {
				loaded = loader.load_resident(path, &err);
			} else {
				loaded = loader.load(path, "", &err);
			}
			if (loaded.is_null() || err != OK) {
				FAIL("the valid needle producer must load");
				DirAccess::remove_absolute(path);
				return;
			}
			CHECK(hlod_aabb_encloses(loaded->get_bounds(), lo, hi));
			CHECK(encloses_aabb(loaded->get_bounds(), world->get_bounds()));
		}
		DirAccess::remove_absolute(path);
	}

	// Malformed: only the header bounds change; the node table and payload stay valid.
	const String valid_path = hlod_temp_path("bounds_valid_r3");
	if (saver.save(world, valid_path) != OK) {
		FAIL("save the needle mutation base");
		return;
	}
	const PackedByteArray valid = hlod_read_file(valid_path);
	if (valid.size() < 192) {
		FAIL("the needle mutation base is shorter than the v3 header");
		return;
	}
	float pos[3], size[3];
	memcpy(pos, valid.ptr() + 28, sizeof(pos));
	memcpy(size, valid.ptr() + 40, sizeof(size));
	// The writer rounds the root's low x edge outward by at most one float step.
	CHECK(double(pos[0]) <= lo[0]);
	CHECK(double(std::nextafter(pos[0], INFINITY)) > lo[0]);
	struct BoundsCase {
		const char *name;
		int offset; // 28 + 4 * axis for position, 40 + 4 * axis for size
		float value;
		bool loads;
	};
	const BoundsCase cases[] = {
		{ "control: header widened beyond the root", 28, pos[0] - 100.0f, true },
		{ "NaN position", 28, NAN, false },
		{ "infinite position", 32, -INFINITY, false },
		{ "infinite size", 40, INFINITY, false },
		{ "negative size", 48, -1.0f, false },
		{ "zero size on the root's long axis", 40, 0.0f, false },
		{ "half the root's extent", 40, size[0] * 0.5f, false },
		{ "finite but disjoint from the root", 28, pos[0] + 1000.0f, false },
		// x is the axis where the header edge is the root's own edge (the world bounds are inside it).
		{ "low edge one float ULP inside the root", 28, std::nextafter(pos[0], INFINITY), false },
	};
#ifdef TOOLS_ENABLED
	Ref<ResourceImporterGSplatWorld> importer;
	importer.instantiate();
	HashMap<StringName, Variant> options;
	const String import_base = hlod_temp_path("bounds_import_r3");
#endif
	int index = 0;
	for (const BoundsCase &c : cases) {
		CAPTURE(c.name);
		PackedByteArray bytes = valid;
		memcpy(bytes.ptrw() + c.offset, &c.value, sizeof(float));
		if (c.offset == 28 && c.loads) {
			const float widened = size[0] + 200.0f;
			memcpy(bytes.ptrw() + 40, &widened, sizeof(float));
		}
		const String path = hlod_temp_path(vformat("bounds_r3_%d", index++));
		if (!hlod_write_file(path, bytes)) {
			FAIL("write the header-bounds mutation");
			return;
		}
		Error err = ERR_BUG;
		Ref<GaussianSplatWorld> streamed = loader.load(path, "", &err);
		CHECK(streamed.is_valid() == c.loads);
		CHECK(err == (c.loads ? OK : ERR_FILE_CORRUPT));
		streamed.unref();
		Ref<GaussianSplatWorld> resident = loader.load_resident(path, &err);
		CHECK(resident.is_valid() == c.loads);
		CHECK(err == (c.loads ? OK : ERR_FILE_CORRUPT));
		resident.unref();
#ifdef TOOLS_ENABLED
		CHECK((importer->import(ResourceUID::INVALID_ID, path, import_base, options, nullptr, nullptr, nullptr) == OK) == c.loads);
		DirAccess::remove_absolute(import_base + ".gsplatworld");
#endif
		DirAccess::remove_absolute(path);
	}
	DirAccess::remove_absolute(valid_path);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][MalformedCorpus] review-r2 rejects payloads inconsistent with node bounds in every storage mode") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> g;
	hlod_make_fixture(18000u, 2000u, g);
	LocalVector<Vector3> sh;
	sh.resize(g.size() * 12u);
	for (Vector3 &v : sh) {
		v = Vector3(0.125f, -0.25f, 0.5f);
	}
	Ref<GaussianSplatWorld> world = hlod_make_world(g);
	world->get_gaussian_data()->set_gaussian_payload(g, sh, 3u, 12u, false, false);
	if (world->bake_hlod() != OK || world->get_hlod_tree().interior_splat_count == 0u) {
		FAIL("producer must bake both leaf and interior payloads");
		return;
	}
	auto u64_at = [](const PackedByteArray &b, int64_t off) {
		uint64_t value;
		memcpy(&value, b.ptr() + off, sizeof(value));
		return value;
	};
	ResourceFormatSaverGaussianSplatWorld saver;
	ResourceFormatLoaderGaussianSplatWorld loader;
	for (int mode = 1; mode <= 3; mode++) {
		const String path = hlod_temp_path("payload_review_r2");
		if (saver.save_with_payload_mode(world, path, ResourceFormatSaverGaussianSplatWorld::PayloadSaveMode(mode)) != OK) {
			FAIL("save producer control");
			return;
		}
		const PackedByteArray valid = hlod_read_file(path);
		Error err = ERR_BUG;
		if (loader.load(path, "", &err).is_null() || err != OK) {
			FAIL("unmodified producer must load");
			return;
		}
		uint32_t flags;
		memcpy(&flags, valid.ptr() + 8, 4);
		const bool compressed = (flags & (1u << 4u)) != 0u;
		const uint64_t offset = u64_at(valid, 56);
		const uint64_t total = uint64_t(g.size()) + world->get_hlod_tree().interior_splat_count;
		PackedByteArray raw;
		raw.resize(total * sizeof(Gaussian));
		const uint64_t old_blob_size = compressed ? u64_at(valid, offset) : raw.size();
		if (compressed) {
			if (Compression::decompress(raw.ptrw(), raw.size(), valid.ptr() + offset + 8u, old_blob_size, Compression::MODE_GZIP) != raw.size()) {
				FAIL("decompress producer payload for mutation");
				return;
			}
		} else {
			memcpy(raw.ptrw(), valid.ptr() + offset, raw.size());
		}
#ifdef TOOLS_ENABLED
		Ref<ResourceImporterGSplatWorld> importer;
		importer.instantiate();
		HashMap<StringName, Variant> options;
		const String import_base = hlod_temp_path("payload_previous_r2");
		if (importer->import(ResourceUID::INVALID_ID, path, import_base, options, nullptr, nullptr, nullptr) != OK) {
			FAIL("establish previous valid import");
			return;
		}
		const PackedByteArray previous = hlod_read_file(import_base + ".gsplatworld");
#endif
		const size_t fields[] = { offsetof(Gaussian, position), offsetof(Gaussian, scale), offsetof(Gaussian, opacity),
			offsetof(Gaussian, sh_dc), offsetof(Gaussian, sh_1), offsetof(Gaussian, normal), offsetof(Gaussian, brush_axes) };
		for (int interior = 0; interior < 2; interior++) {
			for (uint32_t field = 0; field < std::size(fields) + 2u; field++) {
				if (interior && field == std::size(fields) + 1u) {
					continue; // Parent spheres also have independently checked child containment.
				}
				CAPTURE(mode);
				CAPTURE(interior);
				CAPTURE(field);
				PackedByteArray bytes = valid;
				PackedByteArray mutated = raw;
				const uint64_t first = interior ? g.size() : 0u;
				const float bad = field < 2u ? 1e20f : NAN;
				if (field < std::size(fields)) {
					memcpy(mutated.ptrw() + first * sizeof(Gaussian) + fields[field], &bad, sizeof(bad));
				}
				if (compressed) {
					PackedByteArray blob;
					blob.resize(Compression::get_max_compressed_buffer_size(mutated.size(), Compression::MODE_GZIP));
					const int64_t blob_size = Compression::compress(blob.ptrw(), mutated.ptr(), mutated.size(), Compression::MODE_GZIP);
					if (blob_size <= 0) {
						FAIL("recompress mutated payload");
						return;
					}
					const int64_t delta = blob_size - int64_t(old_blob_size);
					bytes.resize(valid.size() + delta);
					memcpy(bytes.ptrw(), valid.ptr(), offset);
					memcpy(bytes.ptrw() + offset, &blob_size, 8);
					memcpy(bytes.ptrw() + offset + 8u, blob.ptr(), blob_size);
					const uint64_t suffix = offset + 8u + old_blob_size;
					memcpy(bytes.ptrw() + suffix + delta, valid.ptr() + suffix, valid.size() - suffix);
					const int section_offsets[] = { 64, 72, 88, 144, 160, 168 };
					for (int header_offset : section_offsets) {
						const uint64_t old_offset = u64_at(valid, header_offset);
						if (old_offset >= suffix) {
							const uint64_t new_offset = old_offset + delta;
							memcpy(bytes.ptrw() + header_offset, &new_offset, 8);
						}
					}
				} else {
					memcpy(bytes.ptrw() + offset, mutated.ptr(), mutated.size());
				}
				if (field == std::size(fields)) {
					memcpy(bytes.ptrw() + u64_at(bytes, 64) + first * 12u * sizeof(Vector3), &bad, sizeof(bad));
				}
				if (field == std::size(fields) + 1u) {
					// Keep a structurally valid table, but shrink one sphere below its own
					// payload support. AABB-only validation must not pass this mutation.
					GaussianSplatHlodTree table = world->get_hlod_tree();
					uint32_t node_index = 0u;
					while (node_index < table.nodes.size() && table.nodes[node_index].payload_first != first) {
						node_index++;
					}
					if (node_index == table.nodes.size()) {
						FAIL("find referenced payload node");
						return;
					}
					GaussianSplatHlodNode &node = table.nodes[node_index];
					double half_extent = 0.0;
					for (int a = 0; a < 3; a++) {
						half_extent = MAX(half_extent, 0.5 * (double(node.aabb_max[a]) - double(node.aabb_min[a])));
					}
					node.radius = std::nextafter(float(half_extent), INFINITY);
					String reason;
					if (!gs_hlod_validate_tree(table, &reason)) {
						FAIL("sphere mutation must retain a valid node table");
						return;
					}
					memcpy(bytes.ptrw() + u64_at(bytes, 144) + uint64_t(node_index) * 128u + 56u, &node.radius, 4);
				}
				if (!hlod_write_file(path, bytes)) {
					FAIL("write mutated payload");
					return;
				}
				CHECK_FALSE(loader.load(path, "", &err).is_valid());
				CHECK(err == ERR_FILE_CORRUPT);
				CHECK_FALSE(loader.load_resident(path, &err).is_valid());
				CHECK(err == ERR_FILE_CORRUPT);
#ifdef TOOLS_ENABLED
				CHECK(importer->import(ResourceUID::INVALID_ID, path, import_base, options, nullptr, nullptr, nullptr) == ERR_FILE_CORRUPT);
				CHECK(bool(hlod_read_file(import_base + ".gsplatworld") == previous));
#endif
			}
		}
#ifdef TOOLS_ENABLED
		DirAccess::remove_absolute(import_base + ".gsplatworld");
#endif
		DirAccess::remove_absolute(path);
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][MalformedCorpus] review-r2 rejects invalid metadata rather than silently discarding it") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> g;
	hlod_make_fixture(30u, 10u, g);
	Ref<GaussianSplatWorld> world = hlod_make_world(g);
	Dictionary metadata;
	metadata["note"] = "valid dictionary control";
	world->set_metadata(metadata);
	if (world->bake_hlod() != OK) {
		FAIL("bake metadata control");
		return;
	}
	ResourceFormatSaverGaussianSplatWorld saver;
	ResourceFormatLoaderGaussianSplatWorld loader;
	for (int mode = 1; mode <= 3; mode++) {
		const String path = hlod_temp_path("metadata_review_r2");
		if (saver.save_with_payload_mode(world, path, ResourceFormatSaverGaussianSplatWorld::PayloadSaveMode(mode)) != OK) {
			FAIL("save metadata control");
			return;
		}
		const PackedByteArray valid = hlod_read_file(path);
		uint64_t offset, size;
		memcpy(&offset, valid.ptr() + 88, 8);
		memcpy(&size, valid.ptr() + 96, 8);
		Error err = ERR_BUG;
		Ref<GaussianSplatWorld> control = loader.load(path, "", &err);
		if (size < 4u || control.is_null() || err != OK || control->get_metadata() != metadata) {
			FAIL("producer dictionary must round-trip");
			return;
		}
		const char *invalid[] = { "{bad", "null", "[]", "42" };
		for (const char *json : invalid) {
			CAPTURE(mode);
			CAPTURE(json);
			PackedByteArray bytes = valid;
			memset(bytes.ptrw() + offset, ' ', size);
			memcpy(bytes.ptrw() + offset, json, strlen(json));
			if (!hlod_write_file(path, bytes)) {
				FAIL("write invalid metadata");
				return;
			}
			CHECK_FALSE(loader.load(path, "", &err).is_valid());
			CHECK(err == ERR_FILE_CORRUPT);
			CHECK_FALSE(loader.load_resident(path, &err).is_valid());
			CHECK(err == ERR_FILE_CORRUPT);
		}
		// Invalid UTF-8 inside a quoted value remains syntactically valid JSON if
		// a permissive decoder silently replaces it, so parsing alone is not enough.
		const int marker = String::utf8(reinterpret_cast<const char *>(valid.ptr() + offset), size).find("valid dictionary control");
		if (marker < 0) {
			FAIL("find producer metadata value");
			return;
		}
		PackedByteArray bytes = valid;
		bytes.ptrw()[offset + marker] = 0xffu;
		if (!hlod_write_file(path, bytes)) {
			FAIL("write invalid metadata UTF-8");
			return;
		}
		CHECK_FALSE(loader.load(path, "", &err).is_valid());
		CHECK(err == ERR_FILE_CORRUPT);
		CHECK_FALSE(loader.load_resident(path, &err).is_valid());
		CHECK(err == ERR_FILE_CORRUPT);
		DirAccess::remove_absolute(path);
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] review-r3 save refuses metadata that cannot round-trip as JSON") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> g;
	hlod_make_fixture(30u, 10u, g);
	Ref<GaussianSplatWorld> world = hlod_make_world(g);
	if (world->bake_hlod() != OK) {
		FAIL("bake metadata round-trip control");
		return;
	}
	ResourceFormatSaverGaussianSplatWorld saver;
	ResourceFormatLoaderGaussianSplatWorld loader;
	const String path = hlod_temp_path("metadata_review_r3");
	// Control: finite floats (top level and nested) save and reload.
	Dictionary finite;
	finite["scale"] = 0.5;
	Array nested;
	nested.push_back(-2.25);
	finite["nested"] = nested;
	world->set_metadata(finite);
	if (saver.save(world, path) != OK) {
		FAIL("save finite metadata control");
		return;
	}
	Error err = ERR_BUG;
	Ref<GaussianSplatWorld> control = loader.load(path, "", &err);
	CHECK(err == OK);
	CHECK(control.is_valid());
	const PackedByteArray previous = hlod_read_file(path);
	control.unref();

	const double non_finite[] = { NAN, INFINITY, -INFINITY };
	for (double value : non_finite) {
		for (bool in_array : { false, true }) {
			CAPTURE(value);
			CAPTURE(in_array);
			Dictionary bad;
			if (in_array) {
				Array arr;
				arr.push_back(value);
				bad["nested"] = arr;
			} else {
				bad["scale"] = value;
			}
			world->set_metadata(bad);
			for (int mode = 1; mode <= 3; mode++) {
				CAPTURE(mode);
				ERR_PRINT_OFF;
				const Error save_err = saver.save_with_payload_mode(world, path, ResourceFormatSaverGaussianSplatWorld::PayloadSaveMode(mode));
				ERR_PRINT_ON;
				CHECK(save_err == ERR_INVALID_DATA);
				// The refused save must not replace the previous, loadable file.
				CHECK(bool(hlod_read_file(path) == previous));
			}
		}
	}
	DirAccess::remove_absolute(path);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][MalformedCorpus] review-r2 rejects finite doubles that overflow runtime node coordinates") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> g;
	hlod_make_fixture(30u, 10u, g);
	gs_hlod::BakeResult baked;
	if (!hlod_bake(g, gs_hlod::kMaxNodeSplats, baked)) {
		FAIL("bake runtime coordinate control");
		return;
	}
	String reason;
	const double origins[] = { DBL_MAX, double(FLT_MAX) * 2.0, -DBL_MAX };
	for (double origin : origins) {
		GaussianSplatHlodTree tree = baked.tree;
		tree.origin[0] = origin;
		CHECK_FALSE(gs_hlod_validate_tree(tree, &reason));
	}
	GaussianSplatHlodTree tree = baked.tree;
	tree.origin[0] = 1e6;
	CHECK(gs_hlod_validate_tree(tree, &reason));
	// Both endpoints can be finite while the real_t AABB size overflows.
	tree = baked.tree;
	tree.nodes[0].aabb_min.x = -FLT_MAX;
	tree.nodes[0].aabb_max.x = FLT_MAX;
	tree.nodes[0].radius = FLT_MAX;
	CHECK_FALSE(gs_hlod_validate_tree(tree, &reason));
	Ref<GaussianSplatWorld> world = hlod_make_world(g);
	if (world->bake_hlod() != OK) {
		FAIL("bake serialized runtime coordinate control");
		return;
	}
	const String path = hlod_temp_path("coordinates_review_r2");
	ResourceFormatSaverGaussianSplatWorld saver;
	ResourceFormatLoaderGaussianSplatWorld loader;
	if (saver.save(world, path) != OK) {
		FAIL("save runtime coordinate control");
		return;
	}
	PackedByteArray bytes = hlod_read_file(path);
	const double bad = DBL_MAX;
	memcpy(bytes.ptrw() + 112, &bad, sizeof(bad));
	if (!hlod_write_file(path, bytes)) {
		FAIL("write runtime coordinate mutation");
		return;
	}
	Error err = ERR_BUG;
	CHECK_FALSE(loader.load(path, "", &err).is_valid());
	CHECK(err == ERR_FILE_CORRUPT);
	CHECK_FALSE(loader.load_resident(path, &err).is_valid());
	CHECK(err == ERR_FILE_CORRUPT);
	DirAccess::remove_absolute(path);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] review-r2 valid tight isotropic rotated and far-offset payloads round-trip") {
	using namespace TestGaussianSplatHlod;
	ResourceFormatSaverGaussianSplatWorld saver;
	ResourceFormatLoaderGaussianSplatWorld loader;
	for (int fixture = 0; fixture < 3; fixture++) {
		LocalVector<Gaussian> g;
		hlod_make_fixture(0u, fixture == 2 ? 2u : 1u, g);
		for (uint32_t i = 0; i < g.size(); i++) {
			g[i].position = fixture == 2 ? Vector3(1000000.0f + float(i) * 0.0625f, 0, 0) : Vector3();
			g[i].scale = fixture == 1 ? Vector3(0.01f, 0.25f, 0.0625f) : Vector3(0.01f, 0.01f, 0.01f);
			g[i].rotation = fixture == 1 ? Quaternion(Vector3(1, 2, 3).normalized(), 0.37f) : Quaternion();
		}
		Ref<GaussianSplatWorld> world = hlod_make_world(g);
		if (world->bake_hlod() != OK) {
			FAIL("bake tight payload producer");
			return;
		}
		LocalVector<Gaussian> expected;
		LocalVector<Vector3> expected_sh;
		uint32_t first_order = 0, high_order = 0;
		if (!world->get_gaussian_data()->capture_chunk_snapshot(0, g.size(), expected, expected_sh, first_order, high_order)) {
			FAIL("capture producer payload order");
			return;
		}
		for (int mode = 1; mode <= 3; mode++) {
			CAPTURE(fixture);
			CAPTURE(mode);
			const String path = hlod_temp_path("tight_control_review_r2");
			if (saver.save_with_payload_mode(world, path, ResourceFormatSaverGaussianSplatWorld::PayloadSaveMode(mode)) != OK) {
				FAIL("save tight producer control");
				return;
			}
			for (bool resident : { false, true }) {
				Error err = ERR_BUG;
				Ref<GaussianSplatWorld> loaded;
				if (resident) {
					loaded = loader.load_resident(path, &err);
				} else {
					loaded = loader.load(path, "", &err);
				}
				if (loaded.is_null() || err != OK) {
					FAIL("valid tight producer must load in every payload mode");
					return;
				}
				Ref<ChunkPayloadSource> source = loaded->get_chunk_payload_source();
				LocalVector<Gaussian> actual;
				LocalVector<Vector3> actual_sh;
				bool captured = false;
				if (loaded->has_resident_gaussian_data()) {
					captured = loaded->get_gaussian_data()->capture_chunk_snapshot(0, g.size(), actual, actual_sh, first_order, high_order);
				} else if (source.is_valid()) {
					captured = source->capture_chunk_snapshot(0, g.size(), actual, actual_sh, first_order, high_order);
				}
				if (!captured) {
					FAIL("loaded tight payload must remain readable");
					return;
				}
				if (actual.size() != expected.size()) {
					FAIL("loaded tight payload cardinality differs from the producer");
					return;
				}
				for (uint32_t i = 0; i < actual.size(); i++) {
					CHECK(actual[i].position == expected[i].position);
					CHECK(actual[i].scale == expected[i].scale);
					CHECK(actual[i].rotation == expected[i].rotation);
				}
			}
			DirAccess::remove_absolute(path);
		}
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][MalformedCorpus] v3 rejects overlapping sections and preserves a prior import") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> g;
	hlod_make_fixture(3000u, 1000u, g);
	LocalVector<Vector3> sh;
	sh.resize(g.size() * 12u);
	for (uint32_t i = 0; i < sh.size(); i++) {
		sh[i] = Vector3(0.125f, -0.25f, 0.5f);
	}
	Ref<GaussianSplatWorld> world = hlod_make_world(g);
	world->get_gaussian_data()->set_gaussian_payload(g, sh, 3u, 12u, false, false);
	Dictionary metadata;
	metadata["note"] = "section extent control";
	world->set_metadata(metadata);
	if (world->bake_hlod() != OK) {
		FAIL("bake SH3 section fixture");
		return;
	}
	auto u64_at = [](const PackedByteArray &p_bytes, int p_offset) {
		uint64_t value;
		memcpy(&value, p_bytes.ptr() + p_offset, sizeof(value));
		return value;
	};
	auto patch_u64 = [](PackedByteArray &r_bytes, int p_offset, uint64_t p_value) {
		memcpy(r_bytes.ptrw() + p_offset, &p_value, sizeof(p_value));
	};
	ResourceFormatSaverGaussianSplatWorld saver;
	ResourceFormatLoaderGaussianSplatWorld loader;
	for (int mode = 0; mode < 3; mode++) {
		const String valid_path = hlod_temp_path("section_control");
		if (saver.save_with_payload_mode(world, valid_path,
				ResourceFormatSaverGaussianSplatWorld::PayloadSaveMode(mode + 1)) != OK) {
			FAIL("save section control");
			return;
		}
		const PackedByteArray valid = hlod_read_file(valid_path);
		if (valid.size() <= 192) {
			FAIL("complete producer-generated v3 header required");
			return;
		}
		const uint64_t gaussian_offset = u64_at(valid, 56);
		const uint64_t sh_offset = u64_at(valid, 64);
		const uint64_t node_offset = u64_at(valid, 144);
		const uint64_t metadata_offset = u64_at(valid, 88);
		const uint64_t metadata_size = u64_at(valid, 96);
		Error err = ERR_BUG;
		Ref<GaussianSplatWorld> control = loader.load(valid_path, "", &err);
		if (control.is_null() || err != OK) {
			FAIL("unpatched producer control must load");
			return;
		}
		CHECK(control->has_hlod_tree());
		control.unref();
#ifdef TOOLS_ENABLED
		Ref<ResourceImporterGSplatWorld> importer;
		importer.instantiate();
		HashMap<StringName, Variant> options;
		options[StringName(ResourceImporterGSplatWorld::OPTION_WORLD_FORMAT)] = int(ResourceImporterGSplatWorld::OUTPUT_FORMAT_STREAMABLE); // the case is about the old output
		const String import_base = hlod_temp_path("section_previous");
		if (importer->import(ResourceUID::INVALID_ID, valid_path, import_base, options, nullptr, nullptr, nullptr) != OK) {
			FAIL("establish previous good import");
			return;
		}
		const PackedByteArray previous = hlod_read_file(import_base + ".gsplatworld");
		if (previous != valid) {
			FAIL("the positive importer control must publish the complete producer file");
			return;
		}
#endif
		struct Patch {
			const char *name;
			int offset;
			uint64_t value;
		};
		const Patch patches[] = {
			{ "SH in header", 64, 0u },
			{ "SH overlaps last header byte", 64, 191u },
			{ "SH in Gaussian section", 64, gaussian_offset },
			{ "SH overlaps last Gaussian byte", 64, sh_offset - 1u },
			{ "SH overlaps first node byte", 64, sh_offset + 1u },
			{ "Gaussian in SH section", 56, sh_offset },
			{ "metadata in header", 88, 0u },
			{ "metadata in Gaussian section", 88, gaussian_offset },
			{ "metadata in SH section", 88, sh_offset },
			{ "metadata in node table", 88, node_offset },
		};
		for (const Patch &patch : patches) {
			INFO("mode ", mode, ", mutation ", std::string(patch.name));
			PackedByteArray corrupted = valid;
			patch_u64(corrupted, patch.offset, patch.value);
			const String bad_path = hlod_temp_path("section_overlap");
			if (!hlod_write_file(bad_path, corrupted)) {
				FAIL("write section mutation");
				return;
			}
			err = ERR_BUG;
			Ref<GaussianSplatWorld> rejected = loader.load(bad_path, "", &err);
			CHECK(rejected.is_null());
			CHECK(err == ERR_FILE_CORRUPT);
			rejected.unref();
			err = ERR_BUG;
			rejected = loader.load_resident(bad_path, &err);
			CHECK(rejected.is_null());
			CHECK(err == ERR_FILE_CORRUPT);
			rejected.unref();
#ifdef TOOLS_ENABLED
			CHECK(importer->import(ResourceUID::INVALID_ID, bad_path, import_base, options, nullptr, nullptr, nullptr) != OK);
			const bool previous_unchanged = hlod_read_file(import_base + ".gsplatworld") == previous;
			CHECK(previous_unchanged);
#endif
			DirAccess::remove_absolute(bad_path);
		}
		// Ordering is not the contract: move metadata before the Gaussian section, disjointly.
		PackedByteArray reordered = valid.slice(0, 192);
		reordered.append_array(valid.slice(metadata_offset, metadata_offset + metadata_size));
		reordered.append_array(valid.slice(192, metadata_offset));
		patch_u64(reordered, 56, gaussian_offset + metadata_size);
		patch_u64(reordered, 64, sh_offset + metadata_size);
		patch_u64(reordered, 144, node_offset + metadata_size);
		patch_u64(reordered, 88, 192u);
		const String reordered_path = hlod_temp_path("section_reordered");
		if (!hlod_write_file(reordered_path, reordered)) {
			FAIL("write reordered control");
			return;
		}
		err = ERR_BUG;
		Ref<GaussianSplatWorld> reordered_world = loader.load(reordered_path, "", &err);
		CHECK(err == OK);
		if (reordered_world.is_valid()) {
			CHECK(reordered_world->get_metadata() == metadata);
		} else {
			FAIL("disjoint reordered sections must load");
		}
		reordered_world.unref();
		DirAccess::remove_absolute(reordered_path);
#ifdef TOOLS_ENABLED
		DirAccess::remove_absolute(import_base + ".gsplatworld");
#endif
		DirAccess::remove_absolute(valid_path);
	}
}

namespace TestGaussianSplatHlod {

struct HlodSnapshotEdit {
	bool after_capture = false;
	bool fired = false;

	static void edit(void *p_userdata, const Ref<GaussianData> &p_data, bool p_after_capture) {
		HlodSnapshotEdit *probe = static_cast<HlodSnapshotEdit *>(p_userdata);
		if (probe->fired || probe->after_capture != p_after_capture) {
			return;
		}
		probe->fired = true;
		if (p_after_capture) {
			LocalVector<Gaussian> leaf;
			LocalVector<Vector3> sh;
			uint32_t first = 0u, high = 0u;
			if (p_data->capture_chunk_snapshot(0, p_data->get_count(), leaf, sh, first, high)) {
				p_data->set_gaussian_payload(leaf, sh, 3u, 0u, true, false);
			}
		} else {
			Gaussian edited = p_data->get_gaussian(0);
			edited.opacity = 0.01f;
			p_data->set_gaussian(0, edited);
		}
	}

	explicit HlodSnapshotEdit(bool p_after_capture) : after_capture(p_after_capture) {
		ResourceFormatSaverGaussianSplatWorld::hlod_snapshot_test_userdata = this;
		ResourceFormatSaverGaussianSplatWorld::hlod_snapshot_test_hook = edit;
	}
	~HlodSnapshotEdit() {
		ResourceFormatSaverGaussianSplatWorld::hlod_snapshot_test_hook = nullptr;
		ResourceFormatSaverGaussianSplatWorld::hlod_snapshot_test_userdata = nullptr;
	}
};

} // namespace TestGaussianSplatHlod

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] radius validation accepts isotropic spheres and resident chunks enclose their AABB") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> g;
	hlod_make_fixture(0u, 1u, g);
	g[0].position = Vector3();
	g[0].scale = Vector3(0.125f, 0.125f, 0.125f);
	g[0].rotation = Quaternion();
	Ref<GaussianSplatWorld> world = hlod_make_world(g);
	if (world->bake_hlod() != OK || world->get_hlod_tree().nodes.size() != 1u) {
		FAIL("single isotropic splat must bake to one leaf");
		return;
	}
	const GaussianSplatHlodTree &tree = world->get_hlod_tree();
	const GaussianSplatHlodNode &leaf = tree.nodes[0];
	String reason;
	CHECK_MESSAGE(gs_hlod_validate_tree(tree, &reason), reason.utf8().get_data());
	CHECK(leaf.radius < tree.node_world_aabb(leaf).size.length() * 0.5f);
	for (int axis = 0; axis < 3; axis++) {
		CHECK(double(leaf.radius) >= 0.5 * (double(leaf.aabb_max[axis]) - double(leaf.aabb_min[axis])));
	}
	const Vector<StaticChunk> &chunks = world->get_static_chunks();
	if (chunks.size() != 1) {
		FAIL("resident world must have one HLOD leaf chunk");
		return;
	}
	CHECK(chunks[0].radius >= chunks[0].bounds.size.length() * 0.5f);
	// A diagonal-plane overlap cannot disappear just because the serialized sphere is tight.
	const Vector3 normal = Vector3(1, 1, 1).normalized();
	const float distance = chunks[0].bounds.size.length() * 0.5f;
	const Plane boundary(normal, normal.dot(chunks[0].center) - distance);
	CHECK(boundary.distance_to(chunks[0].center) <= chunks[0].radius);
	CHECK(boundary.distance_to(chunks[0].center) > leaf.radius);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] resident chunk radius survives far-offset center rounding") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> g;
	hlod_make_fixture(0u, 2u, g);
	for (uint32_t i = 0; i < g.size(); i++) {
		g[i].position = Vector3(1000000.0f + float(i) * 0.0625f, 0, 0);
		g[i].scale = Vector3(0.01f, 0.01f, 0.01f);
		g[i].rotation = Quaternion();
	}
	Ref<GaussianSplatWorld> world = hlod_make_world(g);
	if (world->bake_hlod() != OK || world->get_static_chunks().size() != 1) {
		FAIL("far-offset pair must bake to one leaf chunk");
		return;
	}
	const StaticChunk &chunk = world->get_static_chunks()[0];
	const Plane boundary(Vector3(-1, 0, 0), -g[1].position.x);
	CHECK(boundary.distance_to(g[1].position) == 0.0f);
	CHECK(boundary.distance_to(chunk.center) <= chunk.radius);
	// Bound every exact stored corner about the emitted float center, not a rounded midpoint.
	const GaussianSplatHlodTree &tree = world->get_hlod_tree();
	const GaussianSplatHlodNode &leaf = tree.nodes[0];
	double cell_center[3];
	tree.node_cell_center(leaf, cell_center);
	for (uint32_t corner = 0; corner < 8u; corner++) {
		double distance_squared = 0.0;
		for (int a = 0; a < 3; a++) {
			const double endpoint = cell_center[a] + double((corner & (1u << a)) != 0u ? leaf.aabb_max[a] : leaf.aabb_min[a]);
			const double delta = endpoint - double(chunk.center[a]);
			distance_squared += delta * delta;
		}
		CHECK(double(chunk.radius) >= std::sqrt(distance_squared));
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] save rejects edits before snapshot and freezes metadata after snapshot") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> g;
	hlod_make_fixture(3000u, 1000u, g);
	ResourceFormatSaverGaussianSplatWorld saver;
	ResourceFormatLoaderGaussianSplatWorld loader;
	for (bool after_capture : { false, true }) {
		Ref<GaussianSplatWorld> world = hlod_make_world(g);
		if (world->bake_hlod() != OK) {
			FAIL("bake snapshot control");
			return;
		}
		const String path = hlod_temp_path(after_capture ? "snapshot_metadata" : "snapshot_stale");
		if (saver.save(world, path) != OK) {
			FAIL("save snapshot control");
			return;
		}
		const PackedByteArray before = hlod_read_file(path);
		{
			HlodSnapshotEdit edit(after_capture);
			CHECK(saver.save(world, path) == (after_capture ? OK : ERR_INVALID_DATA));
			CHECK(edit.fired);
		}
		// An edit after capture may not change the coherent old snapshot on disk.
		const bool unchanged = hlod_read_file(path) == before;
		CHECK(unchanged);
		Error err = ERR_BUG;
		Ref<GaussianSplatWorld> loaded = loader.load_resident(path, &err);
		CHECK(err == OK);
		if (loaded.is_null() || loaded->get_gaussian_data().is_null()) {
			FAIL("resident snapshot control load");
			DirAccess::remove_absolute(path);
			return;
		}
		CHECK_FALSE(loaded->get_gaussian_data()->get_2d_mode());
		CHECK_EQ(loaded->get_gaussian_data()->get_sh_degree(), 0u);
		loaded.unref();
		DirAccess::remove_absolute(path);
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] a failed bake leaves the world untouched; an edited payload is not saved with a stale tree") {
	using namespace TestGaussianSplatHlod;
	ResourceFormatSaverGaussianSplatWorld saver;
	// Failure: non-finite input. The world keeps its payload, chunks and (absent) tree.
	LocalVector<Gaussian> bad;
	hlod_make_fixture(3000u, 1000u, bad);
	bad[10].opacity = NAN;
	Ref<GaussianSplatWorld> broken = hlod_make_world(bad);
	const Ref<GaussianData> before = broken->get_gaussian_data();
	const int chunks_before = broken->get_chunk_count();
	CHECK(broken->bake_hlod() == ERR_INVALID_DATA);
	CHECK(broken->get_gaussian_data() == before);
	CHECK_EQ(broken->get_chunk_count(), chunks_before);
	CHECK_FALSE(broken->has_hlod_tree());

	// Staleness: an in-place edit of the baked payload must not be saved with the old tree.
	LocalVector<Gaussian> g;
	hlod_make_fixture(24000u, 16000u, g);
	Ref<GaussianSplatWorld> world = hlod_make_world(g);
	if (world->bake_hlod() != OK) {
		FAIL("bake");
		return;
	}
	CHECK(world->is_hlod_payload_current());
	const String path = hlod_temp_path("stale");
	CHECK(saver.save(world, path) == OK);
	Gaussian edited = g[0];
	edited.opacity = 0.01f;
	world->get_gaussian_data()->set_gaussian(5, edited);
	CHECK_FALSE(world->is_hlod_payload_current());
	CHECK(saver.save(world, path) == ERR_INVALID_DATA);
	// Re-baking makes it current again.
	CHECK(world->bake_hlod() == OK);
	CHECK(world->is_hlod_payload_current());
	CHECK(saver.save(world, path) == OK);
	// A resident load records the loaded payload as current.
	ResourceFormatLoaderGaussianSplatWorld loader;
	Error err = ERR_BUG;
	Ref<GaussianSplatWorld> loaded = loader.load_resident(path, &err);
	if (loaded.is_null()) {
		FAIL("resident load");
		return;
	}
	CHECK(loaded->is_hlod_payload_current());
	loaded.unref();
	DirAccess::remove_absolute(path);
}

namespace TestGaussianSplatHlod {

class HlodBakeObserver : public Object {
public:
	GaussianSplatWorld *world = nullptr;
	int notifications = 0;
	bool edit_payload = false;
	bool saw_complete_bake = false;

	void on_changed() {
		if (++notifications != 1 || !edit_payload) {
			return;
		}
		saw_complete_bake = world->has_hlod_tree() && world->is_hlod_payload_current() && world->get_chunk_count() > 0;
		Ref<GaussianData> data = world->get_gaussian_data();
		if (data.is_valid() && data->get_count() > 0) {
			Gaussian edited = data->get_gaussian(0);
			edited.opacity = 0.01f;
			data->set_gaussian(0, edited);
		}
	}
};

struct HlodBakeEdit {
	bool change_2d;
	bool fired = false;
	explicit HlodBakeEdit(bool p_change_2d) : change_2d(p_change_2d) {
		GaussianSplatWorld::hlod_bake_test_userdata = this;
		GaussianSplatWorld::hlod_bake_test_hook = [](void *p_userdata, GaussianSplatWorld *p_world) {
			HlodBakeEdit *edit = static_cast<HlodBakeEdit *>(p_userdata);
			edit->fired = true;
			Ref<GaussianData> data = p_world->get_gaussian_data();
			if (edit->change_2d) {
				data->set_2d_mode(true);
			} else {
				Gaussian g = data->get_gaussian(0);
				g.opacity = 0.01f;
				data->set_gaussian(0, g);
			}
		};
	}
	~HlodBakeEdit() {
		GaussianSplatWorld::hlod_bake_test_hook = nullptr;
		GaussianSplatWorld::hlod_bake_test_userdata = nullptr;
	}
};

} // namespace TestGaussianSplatHlod

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] bake rejects payload and 2D edits after its snapshot without losing the edit") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> g;
	hlod_make_fixture(3000u, 1000u, g);
	for (bool change_2d : { false, true }) {
		Ref<GaussianSplatWorld> world = hlod_make_world(g);
		if (world->bake_hlod() != OK) {
			FAIL("bake race control");
			return;
		}
		const Ref<GaussianData> original = world->get_gaussian_data();
		const PackedInt32Array chunks = world->get_chunk_sizes();
		const Dictionary tree_info = world->get_hlod_info();
		HlodBakeObserver *observer = memnew(HlodBakeObserver);
		world->connect(SNAME("changed"), callable_mp(observer, &HlodBakeObserver::on_changed));
		{
			HlodBakeEdit edit(change_2d);
			CHECK(world->bake_hlod() == ERR_INVALID_DATA);
			CHECK(edit.fired);
		}
		CHECK(world->get_gaussian_data() == original);
		CHECK(world->get_chunk_sizes() == chunks);
		CHECK(world->get_hlod_info() == tree_info);
		CHECK_FALSE(world->is_hlod_payload_current());
		if (change_2d) {
			CHECK(world->get_2d_mode());
		} else {
			CHECK(world->get_gaussian_data()->get_gaussian(0).opacity == 0.01f);
		}
		CHECK_EQ(observer->notifications, 0);
		world->disconnect(SNAME("changed"), callable_mp(observer, &HlodBakeObserver::on_changed));
		memdelete(observer);
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] replacing a file-backed payload invalidates its tree and leaf chunks") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> g;
	hlod_make_fixture(3000u, 1000u, g);
	ResourceFormatSaverGaussianSplatWorld saver;
	ResourceFormatLoaderGaussianSplatWorld loader;
	const String old_path = hlod_temp_path("source_replace_old");
	const String new_path = hlod_temp_path("source_replace_new");
	const String saved_path = hlod_temp_path("source_replace_saved");
	Ref<GaussianSplatWorld> original = hlod_make_world(g);
	if (original->bake_hlod() != OK || saver.save(original, old_path) != OK) {
		FAIL("original source replacement fixture");
		return;
	}
	for (Gaussian &gaussian : g) {
		gaussian.opacity = 0.01f;
	}
	Ref<GaussianSplatWorld> replacement = hlod_make_world(g);
	if (replacement->bake_hlod() != OK || saver.save(replacement, new_path) != OK) {
		FAIL("replacement source fixture");
		return;
	}
	Error err = ERR_BUG;
	Ref<GaussianSplatWorld> world = loader.load(old_path, old_path, &err);
	if (err != OK || world.is_null()) {
		FAIL("load original file-backed source");
		return;
	}
	Ref<GaussianSplatWorld> source_world = loader.load(new_path, new_path, &err);
	if (err != OK || source_world.is_null()) {
		FAIL("load replacement file-backed source");
		return;
	}
	CHECK(world->get_gaussian_data().is_null());
	CHECK(world->has_hlod_tree());
	world->set_chunk_payload_source(world->get_chunk_payload_source());
	CHECK(world->has_hlod_tree());
	world->set_chunk_payload_source(source_world->get_chunk_payload_source());
	CHECK_FALSE(world->has_hlod_tree());
	CHECK_EQ(world->get_chunk_count(), 0);
	world->set_static_chunks(source_world->get_static_chunks());
	if (saver.save(world, saved_path) != OK) {
		FAIL("save replaced source without an obsolete tree");
		return;
	}
	Ref<GaussianSplatWorld> loaded = loader.load_resident(saved_path, &err);
	if (err != OK || loaded.is_null() || loaded->get_gaussian_data().is_null()) {
		FAIL("reload replacement leaf payload");
		return;
	}
	CHECK_FALSE(loaded->has_hlod_tree());
	CHECK(loaded->get_gaussian_data()->get_gaussian(0).opacity == 0.01f);
	loaded.unref();
	world.unref();
	source_world.unref();
	DirAccess::remove_absolute(old_path);
	DirAccess::remove_absolute(new_path);
	DirAccess::remove_absolute(saved_path);
}

// Resident counterpart of the file-backed case above: set_gaussian_data() with another payload
// must drop the leaf chunks with the tree, or the next submission pairs the new payload with the
// old leaf index ranges and bounds.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] replacing a resident payload invalidates its tree and leaf chunks") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> g;
	hlod_make_fixture(24000u, 16000u, g);
	LocalVector<Gaussian> small;
	hlod_make_fixture(200u, 100u, small);
	Ref<GaussianData> replacement;
	replacement.instantiate();
	LocalVector<Vector3> no_sh;
	replacement->set_gaussian_payload(small, no_sh, 0u, 0u, false, false);

	// Baked in memory.
	Ref<GaussianSplatWorld> world = hlod_make_world(g);
	if (world->bake_hlod() != OK || world->get_chunk_count() < 2) {
		FAIL("bake a multi-leaf resident world");
		return;
	}
	world->set_gaussian_data(replacement);
	CHECK_FALSE(world->has_hlod_tree());
	CHECK_EQ(world->get_chunk_count(), 0);
	CHECK(world->get_gaussian_data() == replacement);

	// Loaded resident from a v3 file.
	Ref<GaussianSplatWorld> baked = hlod_make_world(g);
	ResourceFormatSaverGaussianSplatWorld saver;
	const String path = hlod_temp_path("resident_replace");
	if (baked->bake_hlod() != OK || saver.save_resident_uncompressed(baked, path) != OK) {
		FAIL("save a baked resident world");
		return;
	}
	ResourceFormatLoaderGaussianSplatWorld loader;
	Error err = ERR_BUG;
	Ref<GaussianSplatWorld> loaded = loader.load_resident(path, &err);
	DirAccess::remove_absolute(path);
	if (err != OK || loaded.is_null() || !loaded->has_hlod_tree() || loaded->get_chunk_count() < 2) {
		FAIL("load the baked resident world");
		return;
	}
	loaded->set_gaussian_data(replacement);
	CHECK_FALSE(loaded->has_hlod_tree());
	CHECK_EQ(loaded->get_chunk_count(), 0);

	// Control: a tree-less world keeps the chunks its producer set (behaviour unchanged).
	Ref<GaussianSplatWorld> plain = hlod_make_world(g);
	plain->set_static_chunks(baked->get_static_chunks());
	const int plain_chunks = plain->get_chunk_count();
	CHECK(plain_chunks >= 2);
	plain->set_gaussian_data(plain->get_gaussian_data());
	CHECK_EQ(plain->get_chunk_count(), plain_chunks);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] a rejected file-backed bake preserves streaming and emits no changes") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> bad;
	hlod_make_fixture(3000u, 1000u, bad);
	bad[10].opacity = NAN;
	ResourceFormatSaverGaussianSplatWorld saver;
	const String path = hlod_temp_path("failed_streamable_bake");
	if (saver.save_with_payload_mode(hlod_make_world(bad), path,
			ResourceFormatSaverGaussianSplatWorld::SAVE_PAYLOAD_STREAMABLE_UNCOMPRESSED) != OK) {
		FAIL("save streamable failure fixture");
		return;
	}
	ResourceFormatLoaderGaussianSplatWorld loader;
	Error err = ERR_BUG;
	Ref<GaussianSplatWorld> world = loader.load(path, path, &err);
	if (world.is_null() || err != OK || !world->is_streamable_payload()) {
		FAIL("load a file-backed failure fixture");
		world.unref();
		DirAccess::remove_absolute(path);
		return;
	}
	Ref<ChunkPayloadSource> source = world->get_chunk_payload_source();
	const PackedInt32Array chunks = world->get_chunk_sizes();
	const Array chunk_bounds = world->get_chunk_aabbs();
	const AABB bounds = world->get_bounds();
	HlodBakeObserver *observer = memnew(HlodBakeObserver);
	world->connect(SNAME("changed"), callable_mp(observer, &HlodBakeObserver::on_changed));
	CHECK(world->bake_hlod() == ERR_INVALID_DATA);
	CHECK(world->is_streamable_payload());
	CHECK_FALSE(world->has_resident_gaussian_data());
	CHECK(world->get_chunk_payload_source() == source);
	CHECK(world->get_chunk_sizes() == chunks);
	CHECK(world->get_chunk_aabbs() == chunk_bounds);
	CHECK(world->get_bounds() == bounds);
	CHECK_FALSE(world->has_hlod_tree());
	CHECK_EQ(observer->notifications, 0);
	world->disconnect(SNAME("changed"), callable_mp(observer, &HlodBakeObserver::on_changed));
	memdelete(observer);
	world.unref();
	source.unref();
	DirAccess::remove_absolute(path);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] bake notifications publish complete state and cannot bless callback edits") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> g;
	hlod_make_fixture(24000u, 16000u, g);
	Ref<GaussianSplatWorld> world = hlod_make_world(g);
	HlodBakeObserver *observer = memnew(HlodBakeObserver);
	observer->world = world.ptr();
	observer->edit_payload = true;
	world->connect(SNAME("changed"), callable_mp(observer, &HlodBakeObserver::on_changed));
	CHECK(world->bake_hlod() == OK);
	CHECK_EQ(observer->notifications, 1);
	CHECK(observer->saw_complete_bake);
	CHECK_FALSE(world->is_hlod_payload_current());
	world->disconnect(SNAME("changed"), callable_mp(observer, &HlodBakeObserver::on_changed));
	memdelete(observer);
	ResourceFormatSaverGaussianSplatWorld saver;
	const String path = hlod_temp_path("callback_stale_bake");
	CHECK(saver.save(world, path) == ERR_INVALID_DATA);
	DirAccess::remove_absolute(path);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] review-r4 editor reimport reloads the complete world state") {
	using namespace TestGaussianSplatHlod;
	// A is loaded and cached; B then overwrites A's file, as an editor reimport does.
	LocalVector<Gaussian> ga;
	hlod_make_fixture(24000u, 16000u, ga);
	LocalVector<Gaussian> gb;
	hlod_make_fixture(14000u, 8000u, gb);
	for (uint32_t i = 0; i < gb.size(); i++) {
		gb[i].position += Vector3(40.0f, 1.0f, -25.0f);
	}
	Ref<GaussianSplatWorld> world_a = hlod_make_world(ga);
	Ref<GaussianSplatWorld> world_b = hlod_make_world(gb);
	Dictionary meta_b;
	meta_b["note"] = "reimported";
	world_b->set_metadata(meta_b);
	if (world_a->bake_hlod() != OK || world_b->bake_hlod() != OK) {
		FAIL("bake the reload fixtures");
		return;
	}
	using Saver = ResourceFormatSaverGaussianSplatWorld;
	Saver saver;
	// Cached file-backed world reimported as resident, and cached resident world reimported as
	// file-backed (the file source must be replaced, not kept or dropped).
	for (int cached_streamable = 0; cached_streamable < 2; cached_streamable++) {
		CAPTURE(cached_streamable);
		const Saver::PayloadSaveMode mode_a = cached_streamable ? Saver::SAVE_PAYLOAD_STREAMABLE_UNCOMPRESSED : Saver::SAVE_PAYLOAD_RESIDENT_UNCOMPRESSED;
		const Saver::PayloadSaveMode mode_b = cached_streamable ? Saver::SAVE_PAYLOAD_RESIDENT_UNCOMPRESSED : Saver::SAVE_PAYLOAD_STREAMABLE_UNCOMPRESSED;
		const String path = hlod_temp_path(vformat("reload%d", cached_streamable));
		const String resave_cached = hlod_temp_path(vformat("reload%d_cached", cached_streamable));
		const String resave_fresh = hlod_temp_path(vformat("reload%d_fresh", cached_streamable));
		if (saver.save_with_payload_mode(world_a, path, mode_a) != OK) {
			FAIL("save the cached world");
			return;
		}
		Ref<GaussianSplatWorld> cached = ResourceLoader::load(path, "GaussianSplatWorld", ResourceFormatLoader::CACHE_MODE_IGNORE);
		if (cached.is_null() || !cached->has_hlod_tree() || cached->is_streamable_payload() != bool(cached_streamable)) {
			FAIL("load the cached world");
			DirAccess::remove_absolute(path);
			return;
		}
		if (saver.save_with_payload_mode(world_b, path, mode_b) != OK) {
			FAIL("overwrite the cached world's file");
			DirAccess::remove_absolute(path);
			return;
		}
		// The body of Resource::reload_from_file(), which returns early for paths outside res://.
		Ref<Resource> reimported = ResourceLoader::load(path, "GaussianSplatWorld", ResourceFormatLoader::CACHE_MODE_IGNORE);
		Ref<GaussianSplatWorld> fresh = ResourceLoader::load(path, "GaussianSplatWorld", ResourceFormatLoader::CACHE_MODE_IGNORE);
		if (reimported.is_null() || fresh.is_null() || !fresh->has_hlod_tree()) {
			FAIL("load the reimported world");
			DirAccess::remove_absolute(path);
			return;
		}
		HlodBakeObserver *observer = memnew(HlodBakeObserver);
		cached->connect(SNAME("changed"), callable_mp(observer, &HlodBakeObserver::on_changed));
		CHECK(cached->copy_from(reimported) == OK);
		reimported.unref();
		CHECK_EQ(observer->notifications, 1);
		cached->disconnect(SNAME("changed"), callable_mp(observer, &HlodBakeObserver::on_changed));
		memdelete(observer);

		// Payload mode and payload metadata.
		CHECK_EQ(cached->get_payload_mode(), fresh->get_payload_mode());
		CHECK_EQ(cached->is_streamable_payload(), fresh->is_streamable_payload());
		CHECK_EQ(cached->is_streamable_payload(), !bool(cached_streamable));
		CHECK_EQ(cached->has_resident_gaussian_data(), fresh->has_resident_gaussian_data());
		CHECK_EQ(cached->has_chunk_payload_source(), fresh->has_chunk_payload_source());
		CHECK_EQ(cached->get_resident_only_reason(), fresh->get_resident_only_reason());
		CHECK_EQ(cached->get_splat_count(), fresh->get_splat_count());
		CHECK_EQ(cached->get_splat_count(), gb.size());
		CHECK_EQ(cached->get_sh_degree(), fresh->get_sh_degree());
		CHECK_EQ(cached->get_sh_first_order_count(), fresh->get_sh_first_order_count());
		CHECK_EQ(cached->get_sh_high_order_count(), fresh->get_sh_high_order_count());
		CHECK_EQ(cached->get_2d_mode(), fresh->get_2d_mode());
		CHECK(cached->get_bounds() == fresh->get_bounds());
		CHECK(cached->get_metadata() == fresh->get_metadata());
		// Leaf chunks.
		const Vector<StaticChunk> &cached_chunks = cached->get_static_chunks();
		const Vector<StaticChunk> &fresh_chunks = fresh->get_static_chunks();
		CHECK_GT(fresh_chunks.size(), 1);
		if (cached_chunks.size() != fresh_chunks.size()) {
			FAIL_CHECK("reloaded leaf chunk count ", cached_chunks.size(), " != fresh ", fresh_chunks.size());
		} else {
			bool chunks_equal = true;
			for (int i = 0; i < fresh_chunks.size(); i++) {
				chunks_equal = chunks_equal && cached_chunks[i].bounds == fresh_chunks[i].bounds &&
						cached_chunks[i].center == fresh_chunks[i].center && cached_chunks[i].radius == fresh_chunks[i].radius &&
						cached_chunks[i].indices == fresh_chunks[i].indices;
			}
			CHECK(chunks_equal);
		}
		// Tree: node table, counts, interior payload location.
		CHECK(cached->has_hlod_tree());
		CHECK(cached->is_hlod_payload_current());
		CHECK(cached->get_hlod_info() == fresh->get_hlod_info());
		const GaussianSplatHlodTree &ct = cached->get_hlod_tree();
		const GaussianSplatHlodTree &ft = fresh->get_hlod_tree();
		bool nodes_equal = ct.nodes.size() == ft.nodes.size();
		for (uint32_t i = 0; nodes_equal && i < ft.nodes.size(); i++) {
			nodes_equal = hlod_nodes_equal(ct.nodes[i], ft.nodes[i]);
		}
		CHECK(nodes_equal);
		CHECK_EQ(ct.leaf_splat_count, ft.leaf_splat_count);
		CHECK_EQ(ct.interior_splat_count, ft.interior_splat_count);
		CHECK_EQ(ct.interior_resident, ft.interior_resident);
		CHECK_EQ(ct.interior_file_path, ft.interior_file_path);
		CHECK_EQ(ct.interior_gaussian_offset, ft.interior_gaussian_offset);
		CHECK_EQ(ct.interior_sh_offset, ft.interior_sh_offset);
		CHECK(std::memcmp(ct.origin, ft.origin, sizeof(ct.origin)) == 0);
		// Everything the format round-trips: re-saving the reloaded and a fresh load gives one file.
		CHECK(saver.save(cached, resave_cached) == OK);
		CHECK(saver.save(fresh, resave_fresh) == OK);
		const PackedByteArray cached_bytes = hlod_read_file(resave_cached);
		CHECK_FALSE(cached_bytes.is_empty());
		CHECK(cached_bytes == hlod_read_file(resave_fresh));

		cached.unref();
		fresh.unref();
		DirAccess::remove_absolute(path);
		DirAccess::remove_absolute(resave_cached);
		DirAccess::remove_absolute(resave_fresh);
	}
}

#ifdef TOOLS_ENABLED
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] review-r2 producer rejects non-finite render extensions and preserves valid plain fallback") {
	using namespace TestGaussianSplatHlod;
	ResourceFormatSaverGaussianSplatWorld saver;
	ResourceFormatLoaderGaussianSplatWorld loader;
	Ref<ResourceImporterGSplatWorld> importer;
	importer.instantiate();
	HashMap<StringName, Variant> options;
	options[StringName(ResourceImporterGSplatWorld::OPTION_WORLD_FORMAT)] = int(ResourceImporterGSplatWorld::OUTPUT_FORMAT_STREAMABLE); // the case is about the old output
	for (int field = 0; field < 4; field++) {
		CAPTURE(field);
		LocalVector<Gaussian> bad;
		hlod_make_fixture(0u, 1u, bad);
		switch (field) {
			case 0: bad[0].normal.x = NAN; break;
			case 1: bad[0].area = NAN; break;
			case 2: bad[0].stroke_age = NAN; break;
			case 3: bad[0].brush_axes.x = NAN; break;
		}
		Ref<GaussianSplatWorld> world = hlod_make_world(bad);
		const Ref<GaussianData> before = world->get_gaussian_data();
		const int chunks_before = world->get_chunk_count();
		const AABB bounds_before = world->get_bounds();
		CHECK(world->bake_hlod() == ERR_INVALID_DATA);
		CHECK(world->get_gaussian_data() == before);
		CHECK(world->get_chunk_count() == chunks_before);
		CHECK(world->get_bounds() == bounds_before);
		CHECK_FALSE(world->has_hlod_tree());
		for (int mode = 1; mode <= 3; mode++) {
			CAPTURE(mode);
			const String source_path = hlod_temp_path("extension_fallback_source");
			const String base = hlod_temp_path("extension_fallback_previous");
			LocalVector<Gaussian> good;
			hlod_make_fixture(0u, 1u, good);
			if (saver.save(hlod_make_world(good), source_path) != OK ||
					importer->import(ResourceUID::INVALID_ID, source_path, base, options, nullptr, nullptr, nullptr) != OK) {
				FAIL("establish a previous good import");
				return;
			}
			if (saver.save_with_payload_mode(hlod_make_world(bad), source_path,
						ResourceFormatSaverGaussianSplatWorld::PayloadSaveMode(mode)) != OK) {
				FAIL("save legal tree-less v3 source");
				return;
			}
			const PackedByteArray source_bytes = hlod_read_file(source_path);
			Error err = ERR_BUG;
			if (loader.load(source_path, "", &err).is_null() || err != OK) {
				FAIL("plain v3 remains legal input for the existing plain-copy fallback");
				return;
			}
			Variant metadata;
			CHECK(importer->import(ResourceUID::INVALID_ID, source_path, base, options, nullptr, nullptr, &metadata) == OK);
			CHECK(String(Dictionary(metadata).get("hlod_skip_reason", "")) == "bake_failed");
			CHECK(FileAccess::exists(base + ".gsplatworld"));
			CHECK(bool(hlod_read_file(base + ".gsplatworld") == source_bytes));
			CHECK(bool(hlod_read_file(source_path) == source_bytes));
			Ref<GaussianSplatWorld> fallback = loader.load(base + ".gsplatworld", "", &err);
			CHECK(fallback.is_valid());
			CHECK(err == OK);
			if (fallback.is_valid()) {
				CHECK_FALSE(fallback->has_hlod_tree());
			}
			DirAccess::remove_absolute(base + ".gsplatworld");
			DirAccess::remove_absolute(source_path);
		}
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] importer falls back to the plain copy when the bake fails, and never replaces a good import with a corrupt v3 source") {
	using namespace TestGaussianSplatHlod;
	ResourceFormatSaverGaussianSplatWorld saver;
	Ref<ResourceImporterGSplatWorld> importer;
	importer.instantiate();
	HashMap<StringName, Variant> options;
	options[StringName(ResourceImporterGSplatWorld::OPTION_WORLD_FORMAT)] = int(ResourceImporterGSplatWorld::OUTPUT_FORMAT_STREAMABLE); // the case is about the old output

	// A plain v3 source the bake refuses (non-finite opacity) still imports, tree-less, with a reason.
	LocalVector<Gaussian> bad;
	hlod_make_fixture(3000u, 1000u, bad);
	bad[10].opacity = NAN;
	const String bad_source = hlod_temp_path("import_bad_source");
	if (saver.save(hlod_make_world(bad), bad_source) != OK) {
		FAIL("save bad source");
		return;
	}
	const String bad_base = OS::get_singleton()->get_temp_path().path_join("godotgs_hlod_import_bad_" + itos(OS::get_singleton()->get_ticks_usec()));
	Variant bad_md;
	CHECK(importer->import(ResourceUID::INVALID_ID, bad_source, bad_base, options, nullptr, nullptr, &bad_md) == OK);
	CHECK(String(Dictionary(bad_md)["hlod_skip_reason"]) == String("bake_failed"));
	CHECK(hlod_read_file(bad_base + ".gsplatworld") == hlod_read_file(bad_source));

	// A good import exists; re-importing a corrupt v3 source over it fails and leaves it intact.
	LocalVector<Gaussian> g;
	hlod_make_fixture(24000u, 16000u, g);
	const String good_source = hlod_temp_path("import_good_source");
	if (saver.save(hlod_make_world(g), good_source) != OK) {
		FAIL("save good source");
		return;
	}
	const String base = OS::get_singleton()->get_temp_path().path_join("godotgs_hlod_import_keep_" + itos(OS::get_singleton()->get_ticks_usec()));
	if (importer->import(ResourceUID::INVALID_ID, good_source, base, options, nullptr, nullptr, nullptr) != OK) {
		FAIL("good import");
		return;
	}
	const PackedByteArray good_import = hlod_read_file(base + ".gsplatworld");
	PackedByteArray corrupt = good_import;
	const uint32_t zero = 0u;
	memcpy(corrupt.ptrw() + 152, &zero, 4); // node_count = 0
	const String corrupt_source = hlod_temp_path("import_corrupt_v3");
	if (!hlod_write_file(corrupt_source, corrupt)) {
		FAIL("write corrupt source");
		return;
	}
	CHECK(importer->import(ResourceUID::INVALID_ID, corrupt_source, base, options, nullptr, nullptr, nullptr) != OK);
	CHECK(hlod_read_file(base + ".gsplatworld") == good_import);

	// A plain header can pass the importer probe yet fail full SH validation.
	// Neither the fallback nor an in-place import may publish/delete that source.
	PackedByteArray corrupt_plain = hlod_read_file(good_source);
	if (corrupt_plain.size() < 104) {
		FAIL("producer-generated plain header required");
		return;
	}
	const uint32_t high_order_without_flag = 1u;
	memcpy(corrupt_plain.ptrw() + 24, &high_order_without_flag, 4);
	const String corrupt_plain_source = hlod_temp_path("import_corrupt_plain");
	if (!hlod_write_file(corrupt_plain_source, corrupt_plain)) {
		FAIL("write corrupt v1 source");
		return;
	}
	CHECK(importer->import(ResourceUID::INVALID_ID, corrupt_plain_source, base, options, nullptr, nullptr, nullptr) != OK);
	const bool retained_previous_import = hlod_read_file(base + ".gsplatworld") == good_import;
	CHECK(retained_previous_import);
	CHECK(importer->import(ResourceUID::INVALID_ID, corrupt_plain_source,
			corrupt_plain_source.get_basename(), options, nullptr, nullptr, nullptr) != OK);
	const bool retained_source = hlod_read_file(corrupt_plain_source) == corrupt_plain;
	CHECK(retained_source);

	DirAccess::remove_absolute(corrupt_plain_source);
	DirAccess::remove_absolute(corrupt_source);
	DirAccess::remove_absolute(base + ".gsplatworld");
	DirAccess::remove_absolute(good_source);
	DirAccess::remove_absolute(bad_base + ".gsplatworld");
	DirAccess::remove_absolute(bad_source);
}

// #1149 review: every splat-count-sized bake allocation is probed fallibly (LocalVector aborts on a
// failed memrealloc). Real memory pressure cannot be produced in a test, so each probe is failed
// through the label-matched gs_vector_alloc seam (TESTS_ENABLED only). Every label must fire: an
// armed label that stays armed means the site was renamed or bypassed and the case went vacuous.
static const char *const kHlodBakeAllocationSites[] = {
        "GaussianSplatWorld::bake_hlod snapshot_gaussians",
        "GaussianSplatWorld::bake_hlod snapshot_sh_high_order",
        "gs_hlod::bake_world perm",
        "gs_hlod::bake_world scratch_perm",
        "gs_hlod::bake_world octant",
        "gs_hlod::bake_world index_split_keys",
        "gs_hlod::bake_world index_split_order",
        "gs_hlod::bake_world node_of_build",
        "gs_hlod::bake_world nodes",
        "gs_hlod::bake_world importance",
        "gs_hlod::bake_world leaf_gaussians",
        "gs_hlod::bake_world leaf_sh_high_order",
        "gs_hlod::bake_world leaf_source_index",
        "gs_hlod::bake_world interior_payloads",
        "gs_hlod::bake_world node_lo",
        "gs_hlod::bake_world node_hi",
        // Interior merge (per node; not a small constant, see gaussian_splat_hlod_merge.h).
        "gs_hlod::bake_world children_frame_gaussians",
        "gs_hlod::bake_world children_frame_sh_high_order",
        "gs_hlod::bake_interior_node reference_gaussians",
        "gs_hlod::bake_interior_node reference_sh_high_order",
        "gs_hlod::bucket_cells pass_through",
        "gs_hlod::bucket_cells cells",
        "gs_hlod::bucket_cells entries",
        "gs_hlod::merge_at_eps merged_gaussians",
        "gs_hlod::merge_at_eps merged_sh_high_order",
        "gs_hlod::merge_at_eps members",
        "gs_hlod::importance_order order",
        "gs_hlod::importance_order keys",
        "gs_hlod::bake_interior_node payload_gaussians",
        "gs_hlod::bake_interior_node payload_sh_high_order",
        "gs_hlod::bake_world interior_gaussians",
        "gs_hlod::bake_world interior_sh_high_order",
        "GaussianSplatWorld::bake_hlod baked_gaussians",
        "GaussianSplatWorld::bake_hlod baked_sh_high_order",
        "gs_hlod::quality dfs_leaves",
        "gs_hlod::quality first_descendant_leaf",
        "gs_hlod::quality descendant_leaf_count",
        "gs_hlod::quality leaf_shares",
        "gs_hlod::quality selected_gaussians",
        "gs_hlod::quality selected_sh",
        "gs_hlod::quality selected_order",
        "gs_hlod::quality ordered_gaussians",
        "gs_hlod::quality ordered_sh",
        "gs_hlod::quality projected_reference",
        "gs_hlod::quality projected_merged",
        "gs_hlod::quality projected_selected",
        "gs_hlod::quality reference_image",
        "gs_hlod::quality candidate_image",
};

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] a bake allocation failure returns ERR_OUT_OF_MEMORY and leaves the world unchanged") {
	using namespace TestGaussianSplatHlod;
	// Over one leaf (octant partition, interior nodes), with SH, and a cluster of identical
	// centres over one leaf (index-split group), so every probed site is reached.
	LocalVector<Gaussian> g;
	hlod_make_fixture(9000u, 6000u, g);
	const Gaussian twin = g[0];
	for (uint32_t i = 0; i < 17000u; i++) {
		g.push_back(twin);
	}
	LocalVector<Vector3> sh;
	sh.resize(g.size() * 12u);
	for (Vector3 &v : sh) {
		v = Vector3(0.125f, -0.25f, 0.5f);
	}
	Ref<GaussianSplatWorld> world = hlod_make_world(g);
	world->get_gaussian_data()->set_gaussian_payload(g, sh, 3u, 12u, false, false);
	const Ref<GaussianData> original = world->get_gaussian_data();
	const uint64_t revision = original->get_content_revision();
	const int chunks = world->get_chunk_count();
	const AABB bounds = world->get_bounds();

	for (const char *site : kHlodBakeAllocationSites) {
		INFO(site);
		gs_vector_alloc_force_failure_at(site);
		ERR_PRINT_OFF;
		const Error err = String(site).begins_with("gs_hlod::quality ")
		        ? world->test_bake_hlod_quality() : world->bake_hlod();
		ERR_PRINT_ON;
		const bool fired = !gs_vector_alloc_forced_failure_is_armed();
		gs_vector_alloc_clear_forced_failure();
		CHECK(fired);
		CHECK(err == ERR_OUT_OF_MEMORY);
		CHECK(world->get_gaussian_data() == original);
		CHECK(original->get_content_revision() == revision);
		CHECK(original->get_count() == int(g.size()));
		CHECK_FALSE(world->has_hlod_tree());
		CHECK(world->get_chunk_count() == chunks);
		CHECK(world->get_bounds() == bounds);
	}

	// Control: with memory available the same world bakes (no behaviour change).
	if (world->bake_hlod() != OK) {
		FAIL("control bake");
		return;
	}
	CHECK(world->has_hlod_tree());
	CHECK(world->get_hlod_tree().interior_splat_count > 0u);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] importer falls back to the plain copy when a bake allocation fails") {
	using namespace TestGaussianSplatHlod;
	ResourceFormatSaverGaussianSplatWorld saver;
	Ref<ResourceImporterGSplatWorld> importer;
	importer.instantiate();
	HashMap<StringName, Variant> options;
	options[StringName(ResourceImporterGSplatWorld::OPTION_WORLD_FORMAT)] = int(ResourceImporterGSplatWorld::OUTPUT_FORMAT_STREAMABLE); // the case is about the old output
	LocalVector<Gaussian> g;
	// Over one leaf, so the bake reaches the interior merge.
	hlod_make_fixture(12000u, 6000u, g);
	const String source = hlod_temp_path("import_oom_source");
	if (saver.save(hlod_make_world(g), source) != OK) {
		FAIL("save source");
		return;
	}
	for (const char *site : { "GaussianSplatWorld::bake_hlod snapshot_gaussians", "gs_hlod::bake_world leaf_gaussians",
				 "gs_hlod::bake_interior_node payload_gaussians" }) {
		INFO(site);
		const String base = OS::get_singleton()->get_temp_path().path_join("godotgs_hlod_import_oom_" + itos(OS::get_singleton()->get_ticks_usec()));
		Variant md;
		gs_vector_alloc_force_failure_at(site);
		ERR_PRINT_OFF;
		const Error err = importer->import(ResourceUID::INVALID_ID, source, base, options, nullptr, nullptr, &md);
		ERR_PRINT_ON;
		const bool fired = !gs_vector_alloc_forced_failure_is_armed();
		gs_vector_alloc_clear_forced_failure();
		CHECK(fired);
		CHECK(err == OK);
		CHECK(String(Dictionary(md).get("hlod_skip_reason", "")) == String("bake_failed"));
		CHECK(hlod_read_file(base + ".gsplatworld") == hlod_read_file(source));
		DirAccess::remove_absolute(base + ".gsplatworld");
	}
	DirAccess::remove_absolute(source);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] importer bakes a plain v3 source into a v3 HLOD copy; source untouched; same tree as bake_hlod()") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> g;
	hlod_make_fixture(9000u, 6000u, g);
	Ref<GaussianSplatWorld> source = hlod_make_world(g);
	source->set_bounds(AABB(Vector3(-16, -1, -16), Vector3(32, 7, 32)));
	const String source_path = hlod_temp_path("import_source");
	ResourceFormatSaverGaussianSplatWorld saver;
	if (!(saver.save(source, source_path) == OK)) {
		FAIL("saver.save(source, source_path) == OK");
		return;
	}
	const PackedByteArray source_before = hlod_read_file(source_path);
	{
		Ref<FileAccess> f = FileAccess::open(source_path, FileAccess::READ);
		if (!(f.is_valid())) {
			FAIL("f.is_valid()");
			return;
		}
		f->seek(4);
		CHECK_EQ(f->get_32(), 3u);
	}

	Ref<ResourceImporterGSplatWorld> importer;
	importer.instantiate();
	CHECK_EQ(importer->get_format_version(), 8); // 8: the default output is a paged V4 package (N1).
	const String save_base = OS::get_singleton()->get_temp_path().path_join("godotgs_hlod_import_" + itos(OS::get_singleton()->get_ticks_usec()));
	HashMap<StringName, Variant> options;
	options[StringName(ResourceImporterGSplatWorld::OPTION_WORLD_FORMAT)] = int(ResourceImporterGSplatWorld::OUTPUT_FORMAT_STREAMABLE); // the case is about the old output
	Variant metadata;
	if (!(importer->import(ResourceUID::INVALID_ID, source_path, save_base, options, nullptr, nullptr, &metadata) == OK)) {
		FAIL("importer->import(ResourceUID::INVALID_ID, source_path, save_base, options, nullptr, nullptr, &metadata) == OK");
		return;
	}
	const String imported_path = save_base + ".gsplatworld";

	// The source is only read.
	CHECK(hlod_read_file(source_path) == source_before);
	// The imported copy is v3 with a tree.
	{
		Ref<FileAccess> f = FileAccess::open(imported_path, FileAccess::READ);
		if (!(f.is_valid())) {
			FAIL("f.is_valid()");
			return;
		}
		f->seek(4);
		CHECK_EQ(f->get_32(), 3u);
	}
	if (!(metadata.get_type() == Variant::DICTIONARY)) {
		FAIL("metadata.get_type() == Variant::DICTIONARY");
		return;
	}
	const Dictionary md = metadata;
	CHECK(bool(Dictionary(md["hlod"])["has_hlod"]));
	CHECK(String(md["hlod_skip_reason"]).is_empty());
	CHECK(bool(md["streamable"]));

	ResourceFormatLoaderGaussianSplatWorld loader;
	Error err = ERR_BUG;
	Ref<GaussianSplatWorld> imported = loader.load(imported_path, "", &err);
	if (!(imported.is_valid())) {
		FAIL("imported.is_valid()");
		return;
	}
	if (!(imported->has_hlod_tree())) {
		FAIL("imported->has_hlod_tree()");
		return;
	}

	// bake_hlod() on the runtime-built world gives the same tree as the importer (test 4).
	Ref<GaussianSplatWorld> runtime = hlod_make_world(g);
	if (!(runtime->bake_hlod() == OK)) {
		FAIL("runtime->bake_hlod() == OK");
		return;
	}
	const GaussianSplatHlodTree &a = imported->get_hlod_tree();
	const GaussianSplatHlodTree &b = runtime->get_hlod_tree();
	if ((a.nodes.size()) != (b.nodes.size())) {
		FAIL("a.nodes.size() == b.nodes.size()");
		return;
	}
	bool same = true;
	for (uint32_t i = 0; i < a.nodes.size(); i++) {
		same = same && hlod_nodes_equal(a.nodes[i], b.nodes[i]);
	}
	CHECK(same);

	// Re-importing a v3 file copies it unchanged (no second bake).
	Variant metadata2;
	const String save_base2 = save_base + "_again";
	if (!(importer->import(ResourceUID::INVALID_ID, imported_path, save_base2, options, nullptr, nullptr, &metadata2) == OK)) {
		FAIL("importer->import(ResourceUID::INVALID_ID, imported_path, save_base2, options, nullptr, nullptr, &metadata2) == OK");
		return;
	}
	CHECK(hlod_read_file(save_base2 + ".gsplatworld") == hlod_read_file(imported_path));
	CHECK(String(Dictionary(metadata2)["hlod_skip_reason"]) == String("source_already_hlod"));

	imported.unref();
	DirAccess::remove_absolute(save_base2 + ".gsplatworld");
	DirAccess::remove_absolute(imported_path);
	DirAccess::remove_absolute(source_path);
}
#endif // TOOLS_ENABLED

// Camera-frustum property on what the engine is handed. GaussianSplatWorld3D::_update_bounds()
// publishes world->get_bounds() (when it has volume) as the instance AABB, and RendererSceneCull
// keeps an instance when that AABB intersects the camera's convex frustum. The camera below sees
// only needle support that GaussianData::get_aabb(), the bounds a verbatim header would carry,
// misses. RendererSceneCull itself is not reachable here: under --gs-gpu-test the [SceneTree]
// listener uses the dummy rasterizer, which creates no GaussianSplatStorage, so a world node's
// instance never enters the scenario indexer.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] review-r3 loaded v3 world bounds keep valid splats inside a camera frustum") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> g;
	hlod_make_needle_fixture(g);
	Ref<GaussianSplatWorld> source = hlod_make_world(g);
	if (source->bake_hlod() != OK) {
		FAIL("bake the needle producer");
		return;
	}
	double lo[3], hi[3];
	hlod_root_extent(source->get_hlod_tree(), lo, hi);
	// static_cast, not real_t(lo[0]): GCC parses the functional casts as a function declaration.
	const AABB root(Vector3(static_cast<real_t>(lo[0]), static_cast<real_t>(lo[1]), static_cast<real_t>(lo[2])),
			Vector3(real_t(hi[0] - lo[0]), real_t(hi[1] - lo[1]), real_t(hi[2] - lo[2])));

	Projection projection;
	projection.set_perspective(70.0f, 1.0f, 0.1f, 100.0f);
	// Looking down -z from (4, 0, 5): sees x in [0.5, 7.5] m at z = 0.
	const Vector<Plane> near_planes = projection.get_projection_planes(Transform3D(Basis(), Vector3(4.0f, 0.0f, 5.0f)));
	const Vector<Plane> far_planes = projection.get_projection_planes(Transform3D(Basis(), Vector3(50.0f, 0.0f, 5.0f)));
	const Vector<Vector3> near_points = Geometry3D::compute_convex_mesh_points(near_planes.ptr(), near_planes.size());
	const Vector<Vector3> far_points = Geometry3D::compute_convex_mesh_points(far_planes.ptr(), far_planes.size());
	auto in_near = [&](const AABB &p_box) {
		return p_box.intersects_convex_shape(near_planes.ptr(), near_planes.size(), near_points.ptr(), near_points.size());
	};
	auto in_far = [&](const AABB &p_box) {
		return p_box.intersects_convex_shape(far_planes.ptr(), far_planes.size(), far_points.ptr(), far_points.size());
	};
	// Controls: the validated splat support is in view; the verbatim-header bounds are not.
	CHECK(in_near(root));
	const AABB payload_aabb = source->get_gaussian_data()->get_aabb();
	CHECK_FALSE(in_near(payload_aabb));
	// The live world bake_hlod() returns, rendered without a save and reload.
	CHECK(source->get_bounds().has_volume());
	CHECK(in_near(source->get_bounds()));
	CHECK_FALSE(in_far(source->get_bounds()));
	// The actual post-bake setter must retain root visibility before saving.
	source->set_bounds(payload_aabb);
	CHECK(in_near(source->get_bounds()));
	CHECK_FALSE(in_far(source->get_bounds()));

	ResourceFormatSaverGaussianSplatWorld saver;
	ResourceFormatLoaderGaussianSplatWorld loader;
	for (int mode = 1; mode <= 3; mode++) {
		const String path = hlod_temp_path("frustum_r3");
		if (saver.save_with_payload_mode(source, path, ResourceFormatSaverGaussianSplatWorld::PayloadSaveMode(mode)) != OK) {
			FAIL("save the needle producer");
			return;
		}
		CAPTURE(mode);
		Error err = ERR_BUG;
		Ref<GaussianSplatWorld> loaded = loader.load(path, "", &err);
		if (loaded.is_null() || err != OK) {
			FAIL("the needle producer must load");
			DirAccess::remove_absolute(path);
			return;
		}
		// Repeat the public mutation on the actual loaded world, not only the source.
		loaded->set_bounds(payload_aabb);
		const AABB published = loaded->get_bounds();
		// _update_bounds() falls back to GaussianData::get_aabb() for bounds without volume.
		CHECK(published.has_volume());
		CHECK(in_near(published));
		// A view 50 m away misses it, so the frustum test discriminates.
		CHECK_FALSE(in_far(published));
		loaded.unref();
		DirAccess::remove_absolute(path);
	}
}

// PR #1200 review: every payload clone states its antialiased-training semantics. bake_hlod()
// used the defaulted setter argument and retagged antialiased worlds as classic, so a later
// GSF v3 save wrote semantic bit 1 clear.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] bake_hlod and world copies keep the antialiased training flag") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> g;
	hlod_make_fixture(6000u, 4000u, g);
	for (bool antialiased : { false, true }) {
		Ref<GaussianData> data;
		data.instantiate();
		LocalVector<Vector3> no_sh;
		data->set_gaussian_payload(g, no_sh, 0u, 0u, false, antialiased);
		Ref<GaussianSplatWorld> world;
		world.instantiate();
		world->set_gaussian_data(data);
		CHECK(world->get_antialiased() == antialiased);
		if (world->bake_hlod() != OK) {
			FAIL("bake_hlod() failed");
			return;
		}
		const Ref<GaussianData> baked = world->get_gaussian_data();
		if (baked.is_null() || baked == data) {
			FAIL("bake_hlod() did not publish a new payload");
			return;
		}
		CHECK(baked->get_antialiased() == antialiased);
		CHECK(world->get_antialiased() == antialiased);
		Ref<GaussianSplatWorld> copy;
		copy.instantiate();
		CHECK(copy->copy_from(world) == OK);
		CHECK(copy->get_antialiased() == antialiased);
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][HLODIntegrity] validation allocation failures retain typed errors and atomic publication") {
	using namespace TestGaussianSplatHlod;
	const char *sites[] = { "gs_hlod_validate_tree leaf_ranges", "gs_hlod_validate_tree interior_ranges" };
	GaussianSplatHlodTree table;
	hlod_make_valid_tree(table);
	String reason;
	Error code = ERR_BUG;
	if (!gs_hlod_validate_tree(table, &reason, &code)) {
		FAIL("valid table control: ", reason.utf8().get_data());
		return;
	}
	CHECK(code == OK);
	for (const char *site : sites) {
		INFO(site);
		gs_vector_alloc_force_failure_at(site);
		ERR_PRINT_OFF;
		const bool accepted = gs_hlod_validate_tree(table, &reason, &code);
		ERR_PRINT_ON;
		const bool fired = !gs_vector_alloc_forced_failure_is_armed();
		gs_vector_alloc_clear_forced_failure();
		CHECK(fired);
		CHECK_FALSE(accepted);
		CHECK(code == ERR_OUT_OF_MEMORY);
		CHECK_FALSE(reason.is_empty());
	}
	if (table.nodes.is_empty()) {
		FAIL("validated table must contain a root");
		return;
	}
	table.nodes[0].payload_count = 0;
	CHECK_FALSE(gs_hlod_validate_tree(table, &reason, &code));
	CHECK(code == ERR_INVALID_DATA);

	// The real default baker must have both leaf and interior ranges, unlike a
	// one-leaf fixture whose zero-sized interior allocation would never be needed.
	LocalVector<Gaussian> g;
	hlod_make_fixture(9000u, 9000u, g);
	Ref<GaussianSplatWorld> world = hlod_make_world(g);
	const Ref<GaussianData> original = world->get_gaussian_data();
	if (original.is_null()) {
		FAIL("real fixture must expose GaussianData");
		return;
	}
	const uint64_t revision = original->get_content_revision();
	const AABB before_bounds = world->get_bounds();
	const PackedInt32Array before_chunks = world->get_chunk_sizes();
	for (const char *site : sites) {
		INFO(site);
		gs_vector_alloc_force_failure_at(site);
		ERR_PRINT_OFF;
		code = world->bake_hlod();
		ERR_PRINT_ON;
		const bool fired = !gs_vector_alloc_forced_failure_is_armed();
		gs_vector_alloc_clear_forced_failure();
		CHECK(fired);
		CHECK(code == ERR_OUT_OF_MEMORY);
		CHECK(world->get_gaussian_data() == original);
		CHECK(original->get_content_revision() == revision);
		CHECK(world->get_bounds() == before_bounds);
		CHECK(world->get_chunk_sizes() == before_chunks);
		CHECK_FALSE(world->has_hlod_tree());
	}
	if (world->bake_hlod() != OK || world->get_hlod_tree().interior_splat_count == 0u) {
		FAIL("real default bake with interior payload");
		return;
	}
	const Ref<GaussianData> baked = world->get_gaussian_data();
	if (baked.is_null()) {
		FAIL("successful bake must publish GaussianData");
		return;
	}
	const uint64_t baked_revision = baked->get_content_revision();
	const Dictionary baked_info = world->get_hlod_info();
	Ref<GaussianSplatWorld> malformed;
	malformed.instantiate();
	if (malformed->copy_from(world) != OK || world->get_hlod_tree().nodes.is_empty()) {
		FAIL("copy the valid world for a separate malformed-data control");
		return;
	}
	GaussianSplatHlodTree invalid_tree = world->get_hlod_tree();
	invalid_tree.nodes[0].payload_count = 0u;
	malformed->set_hlod_tree(std::move(invalid_tree));
	ResourceFormatSaverGaussianSplatWorld saver;
	ResourceFormatLoaderGaussianSplatWorld loader;
	for (int mode = 1; mode <= 3; ++mode) {
		CAPTURE(mode);
		const String path = hlod_temp_path("integrity_oom");
		const auto payload_mode = ResourceFormatSaverGaussianSplatWorld::PayloadSaveMode(mode);
		if (saver.save_with_payload_mode(world, path, payload_mode) != OK) {
			FAIL("establish valid output before injected save failure");
			return;
		}
		const PackedByteArray saved = hlod_read_file(path);
		if (saved.is_empty()) {
			FAIL("valid saved output must contain bytes");
			DirAccess::remove_absolute(path);
			return;
		}
		for (const char *site : sites) {
			INFO(site);
			gs_vector_alloc_force_failure_at(site);
			ERR_PRINT_OFF;
			code = saver.save_with_payload_mode(world, path, payload_mode);
			ERR_PRINT_ON;
			const bool save_fired = !gs_vector_alloc_forced_failure_is_armed();
			gs_vector_alloc_clear_forced_failure();
			CHECK(save_fired);
			CHECK(code == ERR_OUT_OF_MEMORY);
			CHECK(hlod_read_file(path) == saved);
			CHECK(world->get_gaussian_data() == baked);
			CHECK(baked->get_content_revision() == baked_revision);
			CHECK(world->get_hlod_info() == baked_info);
			gs_vector_alloc_force_failure_at(site);
			ERR_PRINT_OFF;
			Ref<GaussianSplatWorld> failed = loader.load(path, "", &code);
			ERR_PRINT_ON;
			const bool load_fired = !gs_vector_alloc_forced_failure_is_armed();
			gs_vector_alloc_clear_forced_failure();
			CHECK(load_fired);
			CHECK(failed.is_null());
			CHECK(code == ERR_OUT_OF_MEMORY);
			CHECK(hlod_read_file(path) == saved);
		}
		// A genuine malformed table must retain the data-error mapping, not OOM.
		ERR_PRINT_OFF;
		const Error malformed_save = saver.save_with_payload_mode(malformed, path, payload_mode);
		ERR_PRINT_ON;
		CHECK(malformed_save == ERR_INVALID_DATA);
		CHECK(hlod_read_file(path) == saved);
		if (saved.size() < 192) {
			FAIL("valid v3 file needs the complete header");
			DirAccess::remove_absolute(path);
			return;
		}
		uint64_t node_offset = 0u;
		memcpy(&node_offset, saved.ptr() + 144, sizeof(node_offset));
		if (node_offset > uint64_t(saved.size()) - 92u) {
			FAIL("valid v3 root record must contain payload_count");
			DirAccess::remove_absolute(path);
			return;
		}
		PackedByteArray bad_bytes = saved;
		const uint32_t zero = 0u;
		memcpy(bad_bytes.ptrw() + node_offset + 88u, &zero, sizeof(zero));
		const String malformed_path = hlod_temp_path("integrity_malformed");
		if (!hlod_write_file(malformed_path, bad_bytes)) {
			FAIL("write the isolated malformed table");
			DirAccess::remove_absolute(path);
			return;
		}
		ERR_PRINT_OFF;
		const Ref<Resource> malformed_load = loader.load(malformed_path, "", &code);
		ERR_PRINT_ON;
		CHECK(malformed_load.is_null());
		CHECK(code == ERR_FILE_CORRUPT);
		DirAccess::remove_absolute(malformed_path);
		Ref<GaussianSplatWorld> loaded = loader.load(path, "", &code);
		CHECK(loaded.is_valid());
		CHECK(code == OK);
		loaded.unref();
		DirAccess::remove_absolute(path);
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][HLODIntegrity] live bounds keep the root and requested box or reject atomically") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> g;
	hlod_make_needle_fixture(g);
	Ref<GaussianSplatWorld> world = hlod_make_world(g);
	if (world->bake_hlod() != OK) {
		FAIL("real needle bake");
		return;
	}
	const Ref<GaussianData> data = world->get_gaussian_data();
	if (data.is_null() || world->get_hlod_tree().nodes.is_empty()) {
		FAIL("successful needle bake must publish data and a root");
		return;
	}
	const uint64_t revision = data->get_content_revision();
	const Dictionary tree_info = world->get_hlod_info();
	const Array chunks = world->get_chunk_aabbs();
	double root_lo[3], root_hi[3];
	hlod_root_extent(world->get_hlod_tree(), root_lo, root_hi);
	HlodBakeObserver *observer = memnew(HlodBakeObserver);
	world->connect(SNAME("changed"), callable_mp(observer, &HlodBakeObserver::on_changed));
	// Includes a point at the origin, a disjoint point, a plane, and cancellation
	// across many orders of magnitude (the runtime end may not collapse to zero).
	const AABB requests[] = {
		data->get_aabb(), AABB(), AABB(Vector3(32, 16, 8), Vector3()),
		AABB(Vector3(-32, -16, -8), Vector3(2, 0, 4)),
		AABB(Vector3(-1.0e30f, -16, -8), Vector3(1, 4, 8)),
	};
	for (const AABB &requested : requests) {
		const int notifications = observer->notifications;
		world->set_bounds(requested);
		const AABB got = world->get_bounds();
		CHECK(observer->notifications == notifications + 1);
		CHECK(hlod_aabb_encloses(got, root_lo, root_hi));
		for (int a = 0; a < 3; ++a) {
			CHECK(Math::is_finite(got.position[a]));
			CHECK(Math::is_finite(got.size[a]));
			CHECK(Math::is_finite(got.get_end()[a]));
			CHECK(double(got.position[a]) <= double(requested.position[a]));
			CHECK(double(got.get_end()[a]) >= root_hi[a]);
			CHECK(double(got.position[a]) + double(got.size[a]) >= double(requested.position[a]) + double(requested.size[a]));
			CHECK(got.get_end()[a] >= requested.get_end()[a]);
		}
		CHECK(world->get_gaussian_data() == data);
		CHECK(data->get_content_revision() == revision);
		CHECK(world->get_hlod_info() == tree_info);
		CHECK(world->get_chunk_aabbs() == chunks);
	}
	const AABB before = world->get_bounds();
	const int notifications = observer->notifications;
	const real_t largest = std::numeric_limits<real_t>::max();
	const AABB invalid[] = {
		AABB(Vector3(NAN, 0, 0), Vector3(1, 1, 1)),
		AABB(Vector3(), Vector3(INFINITY, 1, 1)),
		AABB(Vector3(), Vector3(-1, 1, 1)),
		AABB(Vector3(largest, 0, 0), Vector3(largest, 1, 1)),
		AABB(Vector3(-largest, 0, 0), Vector3(1, 1, 1)),
	};
	for (const AABB &requested : invalid) {
		ERR_PRINT_OFF;
		world->set_bounds(requested);
		ERR_PRINT_ON;
		CHECK(world->get_bounds() == before);
		CHECK(observer->notifications == notifications);
	}
	GaussianSplatHlodTree replacement = world->get_hlod_tree();
	replacement.origin[0] = NAN;
	const uint32_t replacement_nodes = replacement.nodes.size();
	ERR_PRINT_OFF;
	world->set_hlod_tree(std::move(replacement));
	ERR_PRINT_ON;
	CHECK(replacement.nodes.size() == replacement_nodes); // failure did not consume caller ownership
	CHECK(world->get_bounds() == before);
	CHECK(world->get_hlod_info() == tree_info);
	CHECK(world->get_gaussian_data() == data);
	CHECK(data->get_content_revision() == revision);
	CHECK(world->get_chunk_aabbs() == chunks);
	CHECK(observer->notifications == notifications);
	world->disconnect(SNAME("changed"), callable_mp(observer, &HlodBakeObserver::on_changed));
	memdelete(observer);

	// The unchanged file predicate evaluates header endpoints in double. A valid
	// translated table can pass it while a float runtime AABB overflows. Publication
	// must fail closed, not return an apparently successful world with no HLOD tree.
	world->set_bounds(data->get_aabb());
	ResourceFormatSaverGaussianSplatWorld saver;
	ResourceFormatLoaderGaussianSplatWorld loader;
	const String path = hlod_temp_path("integrity_runtime_end");
	if (saver.save(world, path) != OK) {
		FAIL("save valid needle for runtime endpoint admission");
		return;
	}
	const PackedByteArray saved = hlod_read_file(path);
	if (saved.size() < 192) {
		FAIL("runtime endpoint control requires a v3 header");
		DirAccess::remove_absolute(path);
		return;
	}
	const float translated_position = 1.0e32f;
	const double translated_origin = double(translated_position);
	for (bool overflow : { false, true }) {
		PackedByteArray bytes = saved;
		const float extent = overflow ? std::numeric_limits<float>::max() : 1024.0f;
		memcpy(bytes.ptrw() + 28, &translated_position, sizeof(translated_position));
		memcpy(bytes.ptrw() + 40, &extent, sizeof(extent));
		memcpy(bytes.ptrw() + 112, &translated_origin, sizeof(translated_origin));
		if (!hlod_write_file(path, bytes)) {
			FAIL("write translated runtime endpoint control");
			DirAccess::remove_absolute(path);
			return;
		}
		const bool should_load = !overflow || sizeof(real_t) > sizeof(float);
		for (bool resident : { false, true }) {
			CAPTURE(overflow);
			CAPTURE(resident);
			Error code = ERR_BUG;
			ERR_PRINT_OFF;
			Ref<GaussianSplatWorld> loaded;
			if (resident) {
				loaded = loader.load_resident(path, &code);
			} else {
				loaded = loader.load(path, "", &code);
			}
			ERR_PRINT_ON;
			CHECK(loaded.is_valid() == should_load);
			CHECK(code == (should_load ? OK : ERR_FILE_CORRUPT));
			if (loaded.is_valid()) {
				CHECK(loaded->has_hlod_tree());
				CHECK(Math::is_finite(loaded->get_bounds().get_end().x));
			}
		}
	}
	DirAccess::remove_absolute(path);

	Ref<GaussianSplatWorld> plain = hlod_make_world(g);
	const AABB plain_bounds(Vector3(7, 8, 9), Vector3(-1, 0, 2));
	plain->set_bounds(plain_bounds);
	CHECK(plain->get_bounds() == plain_bounds); // no-HLOD behavior is unchanged
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][HLODIntegrity] representable positive bounds union reaches the largest float") {
	using namespace TestGaussianSplatHlod;
	GaussianSplatHlodTree tree;
	hlod_make_valid_tree(tree);
	tree.origin[0] = std::ldexp(1.0, 103);
	String reason;
	Error validation_error = ERR_BUG;
	if (!gs_hlod_validate_tree(tree, &reason, &validation_error) || tree.nodes.is_empty()) {
		FAIL("positive-range control must be a valid tree: ", reason.utf8().get_data());
		return;
	}
	CHECK(validation_error == OK);
	double root_lo[3], root_hi[3];
	hlod_root_extent(tree, root_lo, root_hi);
	if (root_lo[0] != std::ldexp(1.0, 103) || root_hi[0] != root_lo[0]) {
		FAIL("the control requires exact world X endpoints at 2^103");
		return;
	}
	Ref<GaussianSplatWorld> world;
	world.instantiate();
	world->set_hlod_tree(std::move(tree));
	if (!world->has_hlod_tree()) {
		FAIL("valid positive-range tree must be installed");
		return;
	}
	HlodBakeObserver *observer = memnew(HlodBakeObserver);
	world->connect(SNAME("changed"), callable_mp(observer, &HlodBakeObserver::on_changed));
	const AABB requested(Vector3(std::numeric_limits<float>::max(), 0, 0), Vector3());
	// With float real_t, an upward-rounded tight extent overflows when added to
	// 2^103. The conservative interval [0, FLT_MAX] is nevertheless representable.
	ERR_PRINT_OFF;
	world->set_bounds(requested);
	ERR_PRINT_ON;
	const AABB actual = world->get_bounds();
	CHECK(observer->notifications == 1);
	CHECK(hlod_aabb_encloses(actual, root_lo, root_hi));
	for (int axis = 0; axis < 3; ++axis) {
		CHECK(Math::is_finite(actual.position[axis]));
		CHECK(Math::is_finite(actual.size[axis]));
		CHECK(Math::is_finite(actual.get_end()[axis]));
		CHECK(actual.size[axis] >= real_t(0));
		CHECK(double(actual.position[axis]) <= root_lo[axis]);
		CHECK(double(actual.get_end()[axis]) >= root_hi[axis]);
		CHECK(actual.position[axis] <= requested.position[axis]);
		CHECK(actual.get_end()[axis] >= requested.get_end()[axis]);
		CHECK(double(actual.position[axis]) + double(actual.size[axis]) >= double(requested.get_end()[axis]));
	}
	world->disconnect(SNAME("changed"), callable_mp(observer, &HlodBakeObserver::on_changed));
	memdelete(observer);
}

namespace TestGaussianSplatHlod {

// Observe the actual engine diagnostic channel; never suppress valid-path errors.
struct ScopedWorldProbeErrors : public ErrorHandlerList {
	Vector<String> messages;

	static void capture(void *p_userdata, const char *, const char *, int, const char *p_error,
			const char *p_message, bool, ErrorHandlerType p_type) {
		if (p_type != ERR_HANDLER_ERROR) {
			return;
		}
		ScopedWorldProbeErrors *self = static_cast<ScopedWorldProbeErrors *>(p_userdata);
		String message = p_error ? String::utf8(p_error) : String();
		if (p_message && p_message[0]) {
			message += String(" | ") + String::utf8(p_message);
		}
		self->messages.push_back(message);
	}

	ScopedWorldProbeErrors() {
		errfunc = capture;
		userdata = this;
		add_error_handler(this);
	}
	~ScopedWorldProbeErrors() { remove_error_handler(this); }
	ScopedWorldProbeErrors(const ScopedWorldProbeErrors &) = delete;
	ScopedWorldProbeErrors &operator=(const ScopedWorldProbeErrors &) = delete;
};

struct ScopedWorldProbeFile {
	String path;
	explicit ScopedWorldProbeFile(const String &p_name) : path(hlod_temp_path(p_name)) {}
	~ScopedWorldProbeFile() { DirAccess::remove_absolute(path); }
};

inline bool hlod_has_world_extension(const List<String> &p_extensions) {
	for (const String &extension : p_extensions) {
		if (extension == "gsplatworld") {
			return true;
		}
	}
	return false;
}

} // namespace TestGaussianSplatHlod

#ifdef TOOLS_ENABLED
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] a failed importer HLOD bake is an error-level diagnostic with its cause in the metadata (MF-2)") {
	using namespace TestGaussianSplatHlod;
	ResourceFormatSaverGaussianSplatWorld saver;
	Ref<ResourceImporterGSplatWorld> importer;
	importer.instantiate();
	HashMap<StringName, Variant> options;
	options[StringName(ResourceImporterGSplatWorld::OPTION_WORLD_FORMAT)] = int(ResourceImporterGSplatWorld::OUTPUT_FORMAT_STREAMABLE); // the case is about the old output
	LocalVector<Gaussian> bad;
	hlod_make_fixture(3000u, 1000u, bad);
	bad[10].opacity = NAN; // The bake refuses non-finite opacity with ERR_INVALID_DATA.
	ScopedWorldProbeFile source("import_bake_failure_loud_source");
	if (saver.save(hlod_make_world(bad), source.path) != OK) {
		FAIL("save bad source");
		return;
	}
	ScopedWorldProbeFile output("import_bake_failure_loud_dest.gsplatworld");
	const String base = output.path.get_basename(); // The importer appends ".gsplatworld".
	Variant metadata;
	Error imported = ERR_BUG;
	uint32_t bake_errors = 0;
	{
		ScopedWorldProbeErrors errors;
		imported = importer->import(ResourceUID::INVALID_ID, source.path, base, options, nullptr, nullptr, &metadata);
		for (const String &message : errors.messages) {
			if (message.contains("could not bake an HLOD tree")) {
				++bake_errors;
			}
		}
	}
	// The back-compat fallback stays (adr-hlod-streaming.md: a world that imported before the bump still imports) ...
	CHECK(imported == OK);
	CHECK(String(Dictionary(metadata).get("hlod_skip_reason", "")) == "bake_failed");
	// ... but it is an error-level diagnostic that logging verbosity cannot filter, and its cause is queryable.
	CHECK_MESSAGE(bake_errors == 1, "a failed HLOD bake must print exactly one error-level diagnostic; got ", bake_errors);
	CHECK(int64_t(Dictionary(metadata).get("hlod_bake_error", -1)) == int64_t(ERR_INVALID_DATA));
	// Control: a source that bakes reports no bake error and no diagnostic.
	LocalVector<Gaussian> good;
	hlod_make_fixture(24000u, 16000u, good); // The fixture the existing good-import test bakes.
	if (saver.save(hlod_make_world(good), source.path) != OK) {
		FAIL("save good source");
		return;
	}
	Variant good_metadata;
	uint32_t good_bake_errors = 0;
	{
		ScopedWorldProbeErrors errors;
		CHECK(importer->import(ResourceUID::INVALID_ID, source.path, base, options, nullptr, nullptr, &good_metadata) == OK);
		for (const String &message : errors.messages) {
			if (message.contains("could not bake an HLOD tree")) {
				++good_bake_errors;
			}
		}
	}
	CHECK(good_bake_errors == 0);
	CHECK(String(Dictionary(good_metadata).get("hlod_skip_reason", "missing")).is_empty());
	CHECK(int64_t(Dictionary(good_metadata).get("hlod_bake_error", -1)) == int64_t(OK));
}
#endif // TOOLS_ENABLED

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][HLODIntegrity] finite maximum bounds survive revalidation and reload") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> g;
	hlod_make_needle_fixture(g);
	Ref<GaussianSplatWorld> baked = hlod_make_world(g);
	if (baked->bake_hlod() != OK || baked->get_hlod_tree().nodes.size() != 1u) {
		FAIL("the reload control needs one real baked leaf");
		return;
	}
	GaussianSplatHlodTree tree = baked->get_hlod_tree();
	tree.origin[0] += std::ldexp(1.0, 102);
	for (uint32_t i = 0; i < g.size(); ++i) {
		g[i].position.x = real_t(std::ldexp(1.0, 102));
	}
	Ref<GaussianSplatWorld> world = hlod_make_world(g);
	world->set_hlod_tree(std::move(tree));
	if (!world->has_hlod_tree()) {
		FAIL("the translated tree and source payload must be installed");
		return;
	}
	double root_lo[3], root_hi[3];
	hlod_root_extent(world->get_hlod_tree(), root_lo, root_hi);
	if (root_lo[0] != std::ldexp(1.0, 102) || root_hi[0] != root_lo[0]) {
		FAIL("the control requires exact world X endpoints at 2^102");
		return;
	}
	const Ref<GaussianData> data = world->get_gaussian_data();
	const uint64_t revision = data->get_content_revision();
	const AABB requested(Vector3(std::numeric_limits<float>::max(), 0, 0), Vector3());
	ScopedWorldProbeErrors errors;
	world->set_bounds(requested);
	const AABB actual = world->get_bounds();
	CHECK(hlod_aabb_encloses(actual, root_lo, root_hi));
	CHECK(actual.get_end().x == requested.position.x);
	CHECK(Math::is_finite(actual.get_end().x));
	// At 2^102 the old tight interval ends at FLT_MAX in float, but its
	// double endpoint exceeds FLT_MAX and is rejected on the next validation.
	CHECK(double(actual.position.x) + double(actual.size.x) <= double(std::numeric_limits<real_t>::max()));
	world->set_bounds(actual);
	CHECK(world->get_bounds() == actual);
	CHECK(errors.messages.is_empty());
	CHECK(world->get_gaussian_data() == data);
	CHECK(data->get_content_revision() == revision);

	ScopedWorldProbeFile file("finite_max_bounds_reload");
	ResourceFormatSaverGaussianSplatWorld saver;
	ResourceFormatLoaderGaussianSplatWorld loader;
	if (saver.save(world, file.path) != OK) {
		FAIL("save the accepted finite maximum bounds through the public saver");
		return;
	}
	for (bool resident : { false, true }) {
		CAPTURE(resident);
		Error code = ERR_BUG;
		Ref<GaussianSplatWorld> loaded;
		if (resident) {
			loaded = loader.load_resident(file.path, &code);
		} else {
			loaded = loader.load(file.path, "", &code);
		}
		if (code != OK || loaded.is_null()) {
			FAIL("accepted finite maximum bounds must reload, error=", int(code));
			continue;
		}
		CHECK(loaded->has_hlod_tree());
		CHECK(loaded->get_bounds() == actual);
		CHECK(hlod_aabb_encloses(loaded->get_bounds(), root_lo, root_hi));
		CHECK(loaded->is_payload_source_backed() == !resident);
		loaded->set_bounds(loaded->get_bounds());
		CHECK(loaded->get_bounds() == actual);
		LocalVector<Gaussian> payload;
		LocalVector<Vector3> sh;
		uint32_t first = 0u, high = 0u;
		bool captured = false;
		if (resident && loaded->get_gaussian_data().is_valid()) {
			captured = loaded->get_gaussian_data()->capture_chunk_snapshot(0, g.size(), payload, sh, first, high);
		} else if (!resident && loaded->get_chunk_payload_source().is_valid()) {
			captured = loaded->get_chunk_payload_source()->capture_chunk_snapshot(0, g.size(), payload, sh, first, high);
		}
		if (!captured || payload.size() != g.size()) {
			FAIL("reload must preserve the complete source payload");
			continue;
		}
		CHECK(memcmp(payload.ptr(), g.ptr(), g.size() * sizeof(Gaussian)) == 0);
		CHECK(sh.is_empty());
		CHECK(first == 0u);
		CHECK(high == 0u);
		CHECK(loaded->is_payload_source_backed() == !resident);
	}
	CHECK(errors.messages.is_empty());
	CHECK(world->get_gaussian_data() == data);
	CHECK(data->get_content_revision() == revision);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] world public metadata probes preserve custom format ownership") {
	using namespace TestGaussianSplatHlod;
	ResourceFormatSaverGaussianSplatWorld saver;
	LocalVector<Gaussian> fixture;
	hlod_make_fixture(32u, 32u, fixture);
	for (bool baked : { false, true }) {
		CAPTURE(baked);
		Ref<GaussianSplatWorld> world = hlod_make_world(fixture);
		if (baked && world->bake_hlod() != OK) {
			FAIL("produce the HLOD metadata-probe control");
			return;
		}
		GaussianData::SaveSnapshot expected;
		if (world->get_gaussian_data()->capture_save_snapshot(expected) != OK) {
			FAIL("capture the actual producer payload");
			return;
		}
		CHECK(world->get_base_extension() == String("gsplatworld"));
		List<String> load_extensions;
		ResourceLoader::get_recognized_extensions_for_type("GaussianSplatWorld", &load_extensions);
		CHECK(hlod_has_world_extension(load_extensions));
		List<String> save_extensions;
		ResourceSaver::get_recognized_extensions(world, &save_extensions);
		CHECK(hlod_has_world_extension(save_extensions));

		for (int mode = 1; mode <= 3; ++mode) {
			CAPTURE(mode);
			ScopedWorldProbeFile source("public_probe_source");
			ScopedWorldProbeFile resaved("public_probe_resaved");
			ScopedWorldProbeErrors errors;
			if (saver.save_with_payload_mode(world, source.path,
					ResourceFormatSaverGaussianSplatWorld::PayloadSaveMode(mode)) != OK) {
				FAIL("write the authentic plain/HLOD payload-mode control");
				return;
			}
			const PackedByteArray source_before = hlod_read_file(source.path);
			// Raw GSPW does not embed a UID. An editor-generated .import remains its
			// separate source of UID authority, covered by the native editor import test.
			CHECK(ResourceLoader::get_resource_uid(source.path) == ResourceUID::INVALID_ID);
			for (bool add_types : { false, true }) {
				List<String> dependencies;
				ResourceLoader::get_dependencies(source.path, &dependencies, add_types);
				CHECK(dependencies.is_empty());
			}
			Error load_error = ERR_BUG;
			Ref<GaussianSplatWorld> loaded = ResourceLoader::load(source.path, "GaussianSplatWorld",
					ResourceFormatLoader::CACHE_MODE_IGNORE, &load_error);
			if (loaded.is_null() || load_error != OK) {
				FAIL("public ResourceLoader must load the custom producer file");
				return;
			}
			CHECK(loaded->get_splat_count() == fixture.size());
			CHECK(loaded->has_hlod_tree() == baked);
			CHECK(loaded->get_sh_degree() == 0u);
			if (loaded->materialize_resident_gaussian_data() != OK || loaded->get_gaussian_data().is_null()) {
				FAIL("materialize the public loader payload");
				return;
			}
			GaussianData::SaveSnapshot actual;
			if (loaded->get_gaussian_data()->capture_save_snapshot(actual) != OK ||
					actual.get_gaussians().size() != expected.get_gaussians().size()) {
				FAIL("the public load must preserve producer payload cardinality");
				return;
			}
			for (int i = 0; i < expected.get_gaussians().size(); ++i) {
				const Gaussian &got = actual.get_gaussians()[i];
				const Gaussian &want = expected.get_gaussians()[i];
				CHECK(got.position == want.position);
				CHECK(got.scale == want.scale);
				CHECK(got.rotation == want.rotation);
				CHECK(got.opacity == want.opacity);
				CHECK(got.sh_dc == want.sh_dc);
				CHECK(got.render_meta == want.render_meta);
			}
			// Generic ResourceSaver must still route to the registered custom saver,
			// even though get_base_extension also advertises its preferred suffix.
			if (ResourceSaver::save(loaded, resaved.path) != OK) {
				FAIL("public ResourceSaver must retain custom GSPW output");
				return;
			}
			const PackedByteArray resaved_bytes = hlod_read_file(resaved.path);
			if (resaved_bytes.size() < 4) {
				FAIL("public saver output must contain the format magic");
				return;
			}
			CHECK(resaved_bytes[0] == 'G');
			CHECK(resaved_bytes[1] == 'S');
			CHECK(resaved_bytes[2] == 'P');
			CHECK(resaved_bytes[3] == 'W');
			CHECK(ResourceLoader::get_resource_uid(resaved.path) == ResourceUID::INVALID_ID);
			List<String> dependencies;
			ResourceLoader::get_dependencies(resaved.path, &dependencies, true);
			CHECK(dependencies.is_empty());
			Ref<GaussianSplatWorld> reloaded = ResourceLoader::load(resaved.path, "GaussianSplatWorld",
					ResourceFormatLoader::CACHE_MODE_IGNORE, &load_error);
			CHECK(load_error == OK);
			if (reloaded.is_null()) {
				FAIL("public saver output must load through the public loader");
				return;
			}
			CHECK(reloaded->get_splat_count() == fixture.size());
			CHECK(reloaded->has_hlod_tree() == baked);
			CHECK(hlod_read_file(source.path) == source_before);
			for (const String &message : errors.messages) {
				INFO(message.utf8().get_data());
			}
			CHECK(errors.messages.is_empty());
		}
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][MalformedCorpus] world public metadata probes do not bypass malformed payload rejection") {
	using namespace TestGaussianSplatHlod;
	ResourceFormatSaverGaussianSplatWorld saver;
	ResourceFormatLoaderGaussianSplatWorld raw_loader;
	LocalVector<Gaussian> fixture;
	hlod_make_fixture(32u, 32u, fixture);
	for (bool baked : { false, true }) {
		CAPTURE(baked);
		Ref<GaussianSplatWorld> world = hlod_make_world(fixture);
		if (baked && world->bake_hlod() != OK) {
			FAIL("produce the malformed HLOD sibling");
			return;
		}
		for (int mode = 1; mode <= 3; ++mode) {
			CAPTURE(mode);
			ScopedWorldProbeFile source("public_probe_malformed");
			if (saver.save_with_payload_mode(world, source.path,
					ResourceFormatSaverGaussianSplatWorld::PayloadSaveMode(mode)) != OK) {
				FAIL("produce the valid file before the SH-degree mutation");
				return;
			}
			PackedByteArray malformed = hlod_read_file(source.path);
			if (malformed.size() < 20) {
				FAIL("the authentic producer header must contain sh_degree");
				return;
			}
			const uint32_t unsupported_degree = 5u;
			memcpy(malformed.ptrw() + 16, &unsupported_degree, sizeof(unsupported_degree));
			if (!hlod_write_file(source.path, malformed)) {
				FAIL("write the single-field malformed sibling");
				return;
			}
			Error load_error = OK;
			CHECK(raw_loader.load(source.path, "", &load_error).is_null());
			CHECK(load_error == ERR_FILE_CORRUPT);
			ScopedWorldProbeErrors errors;
			// Expected malformed-load diagnostics are still emitted to the handler;
			// only console printing is disabled for this negative control.
			ERR_PRINT_OFF;
			Ref<Resource> rejected = ResourceLoader::load(source.path, "GaussianSplatWorld",
					ResourceFormatLoader::CACHE_MODE_IGNORE, &load_error);
			ERR_PRINT_ON;
			CHECK(rejected.is_null());
			CHECK(load_error == ERR_FILE_CORRUPT);
			CHECK_FALSE(errors.messages.is_empty());
			for (const String &message : errors.messages) {
				CHECK_FALSE(message.contains("Unrecognized binary resource file"));
			}
			CHECK(hlod_read_file(source.path) == malformed);
		}
	}
}

// CPU-only cut falsifier. These inputs go through the real bake, including its leaf
// permutation and interior merge. No hand-authored hierarchy stands in for that producer.
namespace TestGaussianSplatHlod {

inline Ref<GaussianSplatWorld> hlod_cut_fixture(uint32_t p_degree)
{
	LocalVector<Gaussian> input;
	hlod_make_fixture(256u, 128u, input);
	const uint32_t high = p_degree < 2u ? 0u : (p_degree + 1u) * (p_degree + 1u) - 4u;
	LocalVector<Vector3> sh;
	sh.resize(input.size() * high);
	for (uint32_t i = 0; i < input.size(); ++i) {
		Gaussian &g = input[i];
		g.position += Vector3(128, 16, -64); // Nonzero cell centres make double-offset mistakes observable.
		g.area = float(i + 1u) / 1024.0f;
		g.normal = Vector3(0, 1, 0);
		g.stroke_age = float(i + 1u) / 2048.0f;
		g.brush_axes = Vector2(float(i + 1u) / 512.0f, 0.25f);
		g.painterly_meta = gaussian_pack_painterly_meta(uint16_t(i), 300);
		// Mixed encodings are separate merge buckets: the producer's 2 -> 1
		// reduction cannot combine them. Keep each baked world homogeneous,
		// while exercising both DC encodings across the SH0-4 fixtures.
		g.render_meta = gaussian_set_dc_encoding(0x80u, (p_degree & 1u) ? GAUSSIAN_DC_ENCODING_LINEAR_RGB
		                                                                : GAUSSIAN_DC_ENCODING_LEGACY_BIAS);
		for (uint32_t k = 0; k < 3u; ++k) {
			const float value = p_degree == 0 ? 0.0f : float(3u * i + k + 1u) / 4096.0f;
			g.sh_1[k] = Vector3(value, -value, value * 0.5f);
		}
		for (uint32_t k = 0; k < high; ++k) {
			const float value = float(i * high + k + 1u) / 32768.0f;
			sh[i * high + k] = Vector3(value, -value, value * 0.25f);
		}
	}
	gs_hlod::BakeInput bake_input;
	bake_input.gaussians = input.ptr();
	bake_input.count = input.size();
	bake_input.sh_high_order = high ? sh.ptr() : nullptr;
	bake_input.sh_high_order_count = high;
	bake_input.sh_first_order_count = p_degree ? 3u : 0u;
	gs_hlod::BakeParams params;
	params.leaf_max_splats = 32u;
	params.interior.node_max_splats = 32u;
	gs_hlod::BakeResult baked;
	String error;
	if (!gs_hlod::bake_world(bake_input, params, baked, &error)) {
		print_line("HLODCut bake failed: " + error);
		return Ref<GaussianSplatWorld>();
	}
	Ref<GaussianData> data;
	data.instantiate();
	data->set_gaussian_payload(baked.leaf_gaussians, baked.leaf_sh_high_order, p_degree ? 3u : 0u, high,
	                           (p_degree & 1u) != 0, p_degree >= 2u);
	Ref<GaussianSplatWorld> world;
	world.instantiate();
	world->set_gaussian_data(data);
	world->set_hlod_tree(std::move(baked.tree));
	const auto &tree = world->get_hlod_tree();
	world->set_bounds(tree.node_world_aabb(tree.nodes[0]));
	return world;
}

inline gs_hlod::runtime_cut::Request hlod_cut_request(const Ref<GaussianSplatWorld> &p_world)
{
	gs_hlod::runtime_cut::Request request;
	request.source_revision = p_world->get_gaussian_data()->get_content_revision();
	gs_hlod::runtime_cut::View view;
	view.position = Vector3(128, 16, 1000);
	request.views.push_back(view);
	request.threshold_pixels = 1e6;
	return request;
}

template <class T>
inline bool hlod_cut_bits(const T &p_a, const T &p_b)
{
	return std::memcmp(&p_a, &p_b, sizeof(T)) == 0;
}

inline bool hlod_cut_semantics(const Gaussian &p_a, const Gaussian &p_b)
{
	// check_gaussian_layout_sync.py derives coverage from Gaussian's declaration;
	// only the exact _padding2 storage slot is excluded.
	return hlod_cut_bits(p_a.position, p_b.position) && hlod_cut_bits(p_a.opacity, p_b.opacity) &&
	       hlod_cut_bits(p_a.scale, p_b.scale) && hlod_cut_bits(p_a.area, p_b.area) &&
	       hlod_cut_bits(p_a.rotation, p_b.rotation) && hlod_cut_bits(p_a.sh_dc, p_b.sh_dc) &&
	       hlod_cut_bits(p_a.sh_1, p_b.sh_1) && hlod_cut_bits(p_a.normal, p_b.normal) &&
	       hlod_cut_bits(p_a.stroke_age, p_b.stroke_age) && hlod_cut_bits(p_a.brush_axes, p_b.brush_axes) &&
	       p_a.semantic == p_b.semantic && p_a.painterly_meta == p_b.painterly_meta && p_a.render_meta == p_b.render_meta;
}

inline bool hlod_cut_snapshot_equal(const GaussianData::SaveSnapshot &p_a, const GaussianData::SaveSnapshot &p_b)
{
	if (p_a.get_gaussians().size() != p_b.get_gaussians().size() ||
	    p_a.get_sh_high_order().size() != p_b.get_sh_high_order().size() ||
	    p_a.get_sh_degree() != p_b.get_sh_degree() ||
	    p_a.get_sh_first_order_count() != p_b.get_sh_first_order_count() ||
	    p_a.get_sh_high_order_count() != p_b.get_sh_high_order_count() ||
	    p_a.get_antialiased() != p_b.get_antialiased() || p_a.get_2d_mode() != p_b.get_2d_mode()) {
		return false;
	}
	for (int i = 0; i < p_a.get_gaussians().size(); ++i) {
		if (!hlod_cut_semantics(p_a.get_gaussians()[i], p_b.get_gaussians()[i])) {
			return false;
		}
	}
	for (int i = 0; i < p_a.get_sh_high_order().size(); ++i) {
		if (!hlod_cut_bits(p_a.get_sh_high_order()[i], p_b.get_sh_high_order()[i])) {
			return false;
		}
	}
	return true;
}

inline bool hlod_cut_bounds_enclose(const AABB &p_bounds, const double p_lo[3], const double p_hi[3])
{
	if (!hlod_aabb_encloses(p_bounds, p_lo, p_hi)) {
		return false;
	}
	const Vector3 runtime_end = p_bounds.get_end();
	for (int a = 0; a < 3; ++a) {
		if (double(runtime_end[a]) < p_hi[a]) {
			return false;
		}
	}
	return true;
}

inline bool hlod_cut_oracle(const Ref<GaussianSplatWorld> &p_source, const gs_hlod::runtime_cut::Result &p_result)
{
	using namespace gs_hlod::runtime_cut;
	if (p_result.status != Status::COMPLETE || p_result.world.is_null() || !p_result.coverage_complete ||
	    !p_result.budget_satisfied || p_result.selected_nodes.is_empty()) {
		return false;
	}
	const auto &tree = p_source->get_hlod_tree();
	Vector<uint8_t> selected;
	selected.resize(tree.nodes.size());
	selected.fill(0);
	uint64_t count = 0;
	for (uint32_t id : p_result.selected_nodes) {
		if (id >= tree.nodes.size() || selected[id]) {
			return false;
		}
		selected.write[id] = 1;
		count += tree.nodes[id].payload_count;
	}
	// Independent coverage: ascend EVERY leaf, rather than merely checking an antichain.
	for (uint32_t id = 0; id < tree.nodes.size(); ++id) {
		if (!tree.nodes[id].is_leaf()) {
			continue;
		}
		uint32_t hits = 0;
		for (uint32_t ancestor = id; ancestor != gs_hlod::kNoParent; ancestor = tree.nodes[ancestor].parent) {
			hits += selected[ancestor];
		}
		if (hits != 1u) {
			return false;
		}
	}
	GaussianData::SaveSnapshot original, out;
	if (p_source->get_gaussian_data()->capture_save_snapshot(original) != OK ||
	    p_result.world->get_gaussian_data()->capture_save_snapshot(out) != OK) {
		return false;
	}
	const uint32_t high = original.get_sh_high_order_count();
	if (count != p_result.selected_splats || count != uint64_t(out.get_gaussians().size()) ||
	    uint64_t(out.get_sh_high_order().size()) != count * high || out.get_sh_degree() != original.get_sh_degree() ||
	    out.get_sh_first_order_count() != original.get_sh_first_order_count() ||
	    out.get_sh_high_order_count() != high || out.get_2d_mode() != original.get_2d_mode() ||
	    out.get_antialiased() != original.get_antialiased()) {
		return false;
	}
	const auto &chunks = p_result.world->get_static_chunks();
	if (chunks.size() != p_result.selected_nodes.size()) {
		return false;
	}
	uint32_t cursor = 0;
	bool rounding = false;
	for (int k = 0; k < p_result.selected_nodes.size(); ++k) {
		const auto &node = tree.nodes[p_result.selected_nodes[k]];
		const uint64_t first = node.is_leaf() ? node.payload_first : node.payload_first - tree.leaf_splat_count;
		const int64_t indices[3] = {node.cell.ix, node.cell.iy, node.cell.iz};
		double center[3];
		// Independently evaluate the documented lattice; do not call the helper's conversion.
		for (int a = 0; a < 3; ++a) {
			center[a] = tree.origin[a] + ((node.flags & gs_hlod::kNodeFlagOriginCentredRoot)
			                                      ? 0.0
			                                      : (double(indices[a]) + 0.5) * std::ldexp(1.0, node.cell.e));
		}
		if (chunks[k].indices.size() != int(node.payload_count)) {
			return false;
		}
		for (uint32_t i = 0; i < node.payload_count; ++i, ++cursor) {
			Gaussian expected =
			        node.is_leaf() ? original.get_gaussians()[first + i] : tree.interior_gaussians[first + i];
			if (!node.is_leaf()) {
				for (int a = 0; a < 3; ++a) {
					const double absolute = center[a] + double(expected.position[a]);
					expected.position[a] = real_t(absolute);
					rounding |= double(expected.position[a]) != absolute;
				}
			}
			if (!hlod_cut_semantics(out.get_gaussians()[cursor], expected) || chunks[k].indices[i] != cursor) {
				return false;
			}
			for (uint32_t s = 0; s < high; ++s) {
				const Vector3 &expected_sh = node.is_leaf() ? original.get_sh_high_order()[(first + i) * high + s]
				                                            : tree.interior_sh_high_order[(first + i) * high + s];
				if (!hlod_cut_bits(out.get_sh_high_order()[uint64_t(cursor) * high + s], expected_sh)) {
					return false;
				}
			}
			// Use the bake's exact support semantics, with independently checked copied fields.
			double covariance[6];
			gs_hlod::splat_covariance(expected, covariance);
			const int diag[] = {0, 3, 5};
			double lo[3], hi[3];
			for (int a = 0; a < 3; ++a) {
				const double support = 3.0 * std::sqrt(MAX(covariance[diag[a]], 0.0));
				lo[a] = double(expected.position[a]) - support;
				hi[a] = double(expected.position[a]) + support;
			}
			if (!hlod_cut_bounds_enclose(chunks[k].bounds, lo, hi)) {
				return false;
			}
		}
		double lo[3], hi[3];
		for (int a = 0; a < 3; ++a) {
			lo[a] = center[a] + double(node.aabb_min[a]);
			hi[a] = center[a] + double(node.aabb_max[a]);
		}
		if (!hlod_cut_bounds_enclose(chunks[k].bounds, lo, hi)) {
			return false;
		}
		for (int a = 0; a < 3; ++a) {
			lo[a] = chunks[k].bounds.position[a];
			hi[a] = double(chunks[k].bounds.position[a]) + chunks[k].bounds.size[a];
		}
		if (!hlod_cut_bounds_enclose(p_result.world->get_bounds(), lo, hi)) {
			return false;
		}
		double radius2 = 0;
		for (int a = 0; a < 3; ++a) {
			const double extent = MAX(std::abs(lo[a] - chunks[k].center[a]), std::abs(hi[a] - chunks[k].center[a]));
			radius2 += extent * extent;
		}
		if (double(chunks[k].radius) < std::sqrt(radius2)) {
			return false;
		}
	}
	double root_lo[3], root_hi[3];
	hlod_root_extent(tree, root_lo, root_hi);
	if (!hlod_cut_bounds_enclose(p_result.world->get_bounds(), root_lo, root_hi)) {
		return false;
	}
	for (int a = 0; a < 3; ++a) {
		root_lo[a] = p_source->get_bounds().position[a];
		root_hi[a] = double(p_source->get_bounds().position[a]) + p_source->get_bounds().size[a];
	}
	return cursor == count && rounding == p_result.position_rounding_occurred &&
	       hlod_cut_bounds_enclose(p_result.world->get_bounds(), root_lo, root_hi);
}

} // namespace TestGaussianSplatHlod

TEST_CASE("[GaussianSplatting][WorldIO][HLODCut] Dense layers admit a merge-only cut but refuse unknown bake rules") {
	using namespace TestGaussianSplatHlod;
	using namespace gs_hlod::runtime_cut;
	LocalVector<Gaussian> input;
	for (int i = 0; i < 128; ++i) {
		Gaussian g;
		g.position = Vector3(80 + 64 * (i % 4), 16, -64);
		g.scale = Vector3(0.125f, 0.1f, 0.01f);
		g.opacity = 0.8f;
		input.push_back(g);
	}
	gs_hlod::BakeParams params;
	params.leaf_max_splats = 32;
	gs_hlod::BakeResult baked;
	String reason;
	if (!gs_hlod::bake_world({ input.ptr(), nullptr, input.size(), 0, 0 }, params, baked, &reason) || baked.tree.nodes.size() <= 1) {
		FAIL("Expected an interior merge from four dense groups");
		return;
	}
	CHECK(baked.tree.bake_rule_version == gs_hlod::kLayerBakeRuleVersion); // 6 since #1741, 4 before
	Ref<GaussianData> data;
	data.instantiate();
	data->set_gaussian_payload(baked.leaf_gaussians, baked.leaf_sh_high_order, 0, 0, false, false);
	Ref<GaussianSplatWorld> world;
	world.instantiate();
	world->set_gaussian_data(data);
	world->set_bounds(baked.tree.node_world_aabb(baked.tree.nodes[0]));
	world->set_hlod_tree(std::move(baked.tree));
	const Request request = hlod_cut_request(world);
	const Result result = build_cut(world, request);
	CHECK(result.status == Status::COMPLETE);
	CHECK(result.coverage_complete);
	CHECK(result.world.is_valid());
	// #1741: worlds baked before keep their numbers (plain 1, layer 4) and must still work; the quality numbers (3, 7)
	// stay refused as before, and so do the retired 2 and numbers never used.
	const GaussianSplatHlodTree baked_tree = world->get_hlod_tree();
	for (uint32_t rule : { gs_hlod::kLegacyBakeRuleVersion, gs_hlod::kLegacyLayerBakeRuleVersion, gs_hlod::kBakeRuleVersion,
				 gs_hlod::kLayerBakeRuleVersion }) {
		CAPTURE(rule);
		GaussianSplatHlodTree tree = baked_tree;
		tree.bake_rule_version = rule;
		world->set_hlod_tree(std::move(tree));
		const Result accepted = build_cut(world, request);
		CHECK(accepted.status == Status::COMPLETE);
		CHECK(accepted.world.is_valid());
		// And from a file: the number survives a save and a strict load, and the loaded world is cut the same way.
		ResourceFormatSaverGaussianSplatWorld saver;
		ResourceFormatLoaderGaussianSplatWorld loader;
		const String path = hlod_temp_path("bake_rule_reload");
		CHECK(saver.save_with_payload_mode(world, path, ResourceFormatSaverGaussianSplatWorld::SAVE_PAYLOAD_RESIDENT_UNCOMPRESSED) == OK);
		Error load_error = FAILED;
		const Ref<GaussianSplatWorld> loaded = loader.load_resident(path, &load_error);
		CHECK(load_error == OK);
		if (loaded.is_valid() && loaded->has_hlod_tree()) {
			CHECK(loaded->get_hlod_tree().bake_rule_version == rule);
			CHECK(build_cut(loaded, hlod_cut_request(loaded)).status == Status::COMPLETE);
		} else {
			FAIL_CHECK("reload of a world with bake rule ", rule);
		}
		DirAccess::remove_absolute(path);
	}
	for (uint32_t rule : { 2u, gs_hlod::kLegacyQualityBakeRuleVersion, gs_hlod::kQualityBakeRuleVersion, 8u, UINT32_MAX }) {
		CAPTURE(rule);
		GaussianSplatHlodTree invalid = baked_tree;
		invalid.bake_rule_version = rule;
		world->set_hlod_tree(std::move(invalid));
		CHECK(build_cut(world, request).status == Status::UNSUPPORTED);
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLODCut] actual bake SH0-4 materializes exact leaves and interior blocks")
{
	using namespace TestGaussianSplatHlod;
	using namespace gs_hlod::runtime_cut;
	for (uint32_t degree = 0; degree <= 4; ++degree) {
		CAPTURE(degree);
		Ref<GaussianSplatWorld> source = hlod_cut_fixture(degree);
		if (source.is_null()) {
			FAIL("actual bake fixture unavailable");
			return;
		}
		const auto &tree = source->get_hlod_tree();
		if (tree.nodes.size() <= 1u || tree.interior_splat_count == 0u) {
			FAIL("fixture must contain real interior payloads");
			return;
		}
		const GaussianSplatHlodTree before_tree = tree;
		const AABB before_bounds = source->get_bounds();
		const auto before_chunks = source->get_static_chunks();
		GaussianData::SaveSnapshot before, after;
		if (source->get_gaussian_data()->capture_save_snapshot(before) != OK) {
			FAIL("source snapshot");
			return;
		}
		Request request = hlod_cut_request(source);
		for (bool canonical : {true, false}) {
			CAPTURE(canonical);
			request.force_leaves = canonical;
			const Result result = build_cut(source, request);
			if (result.status != Status::COMPLETE) {
				print_line(result.reason);
				FAIL("cut must be complete");
				return;
			}
			if (result.world.is_null()) {
				FAIL("complete result must own a world");
				return;
			}
			const Ref<GaussianData> result_data = result.world->get_gaussian_data();
			if (result_data.is_null()) {
				FAIL("complete result must own GaussianData");
				return;
			}
			CHECK(hlod_cut_oracle(source, result));
			CHECK(result.canonical_leaves == canonical);
			CHECK(result.heuristic_available);
			CHECK(result.heuristic_satisfied);
			CHECK(result.source_revision == before.get_content_revision());
			CHECK(result.admitted_allocation_bytes > 0u);
			CHECK(result.admitted_allocation_bytes <= request.allocation_budget_bytes);
			if (canonical) {
				CHECK(result.selected_splats == tree.leaf_splat_count);
			} else {
				CHECK(result.selected_nodes.size() == 1);
				if (result.selected_nodes.size() == 1) {
					CHECK(result.selected_nodes[0] == 0u);
				} else {
					FAIL("interior cut must contain exactly the root");
					return;
				}
			}
			const Result repeated = build_cut(source, request);
			if (repeated.world.is_null()) {
				FAIL("repeated result must own a world");
				return;
			}
			const Ref<GaussianData> repeated_data = repeated.world->get_gaussian_data();
			if (repeated_data.is_null()) {
				FAIL("repeated result must own GaussianData");
				return;
			}
			CHECK(hlod_cut_oracle(source, repeated));
			CHECK(repeated.selected_nodes == result.selected_nodes);
			GaussianData::SaveSnapshot first_output, second_output;
			if (result_data->capture_save_snapshot(first_output) != OK ||
			    repeated_data->capture_save_snapshot(second_output) != OK) {
				FAIL("repeat snapshot");
				return;
			}
			CHECK(hlod_cut_snapshot_equal(first_output, second_output));
			// The prepared world owns its own payload, independently of source and another result.
			CHECK(result.world != source);
			CHECK(result.world->get_gaussian_data() != source->get_gaussian_data());
			result_data->set_antialiased(!before.get_antialiased());
			CHECK(source->get_gaussian_data()->get_antialiased() == before.get_antialiased());
			CHECK(repeated_data->get_antialiased() == before.get_antialiased());
			print_line(vformat("HLODCut degree=%d canonical=%d nodes=%d splats=%d admitted_bytes=%d cpu_usec=%d",
			                   degree, int(canonical), result.selected_nodes.size(), result.selected_splats,
			                   result.admitted_allocation_bytes, result.cpu_usec));
		}
		if (source->get_gaussian_data()->capture_save_snapshot(after) != OK) {
			FAIL("source after snapshot");
			return;
		}
		CHECK(hlod_cut_snapshot_equal(before, after));
		CHECK(before.get_content_revision() == after.get_content_revision());
		CHECK(source->get_bounds() == before_bounds);
		CHECK(source->get_static_chunks().size() == before_chunks.size());
		CHECK(tree.nodes.size() == before_tree.nodes.size());
		if (tree.nodes.size() != before_tree.nodes.size()) {
			FAIL("source node cardinality changed");
			return;
		}
		for (uint32_t i = 0; i < tree.nodes.size() && i < before_tree.nodes.size(); ++i) {
			CHECK(hlod_nodes_equal(tree.nodes[i], before_tree.nodes[i]));
		}
		if (tree.interior_gaussians.size() != before_tree.interior_gaussians.size()) {
			FAIL("source interior Gaussian cardinality changed");
			return;
		}
		for (uint32_t i = 0; i < tree.interior_gaussians.size() && i < before_tree.interior_gaussians.size(); ++i) {
			CHECK(hlod_cut_semantics(tree.interior_gaussians[i], before_tree.interior_gaussians[i]));
		}
		if (tree.interior_sh_high_order.size() != before_tree.interior_sh_high_order.size()) {
			FAIL("source interior SH cardinality changed");
			return;
		}
		for (uint32_t i = 0; i < tree.interior_sh_high_order.size() && i < before_tree.interior_sh_high_order.size();
		     ++i) {
			CHECK(hlod_cut_bits(tree.interior_sh_high_order[i], before_tree.interior_sh_high_order[i]));
		}
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLODCut] complete coverage survives budgets residency and static multiview")
{
	using namespace TestGaussianSplatHlod;
	using namespace gs_hlod::runtime_cut;
	Ref<GaussianSplatWorld> source = hlod_cut_fixture(3u);
	if (source.is_null()) {
		FAIL("actual bake fixture");
		return;
	}
	const auto &tree = source->get_hlod_tree();
	Request request = hlod_cut_request(source);
	{
		// Axis-aligned camera: independently derive nearest root depth from its
		// absolute upper Z bound. A binary-exact relative margin avoids an ULP-only oracle.
		double root_lo[3], root_hi[3];
		hlod_root_extent(tree, root_lo, root_hi);
		const View far = request.views[0];
		const double far_depth = double(far.position.z) - root_hi[2];
		const double far_pixels = double(tree.nodes[0].geometric_error) / far_depth * far.focal_pixels;
		if (!(far_depth > far.near_plane) || !std::isfinite(far_pixels) || !(far_pixels > 0)) {
			FAIL("finite root-error crossing admission");
			return;
		}
		Request finite = request;
		finite.threshold_pixels = far_pixels * (1.0 + 1.0 / 1024.0);
		Result threshold_result = build_cut(source, finite);
		CHECK(hlod_cut_oracle(source, threshold_result));
		CHECK(threshold_result.selected_nodes.size() == 1);
		if (threshold_result.selected_nodes.size() == 1) {
			CHECK(threshold_result.selected_nodes[0] == 0u);
		} else {
			FAIL("complete root cut");
			return;
		}
		CHECK(threshold_result.heuristic_available);
		CHECK(threshold_result.heuristic_satisfied);
		finite.threshold_pixels = far_pixels * (1.0 - 1.0 / 1024.0);
		threshold_result = build_cut(source, finite);
		CHECK(hlod_cut_oracle(source, threshold_result));
		for (uint32_t id : threshold_result.selected_nodes) {
			CHECK(id != 0u);
		}
		CHECK(threshold_result.heuristic_available);
		CHECK(threshold_result.heuristic_satisfied);

		View near = far;
		near.position.z = real_t(root_hi[2] + 64.0);
		const double near_depth = double(near.position.z) - root_hi[2];
		const double near_pixels = double(tree.nodes[0].geometric_error) / near_depth * near.focal_pixels;
		if (!(near_depth > near.near_plane) || !std::isfinite(near_pixels) || !(near_pixels > far_pixels)) {
			FAIL("two finite-view decisions admission");
			return;
		}
		finite.threshold_pixels = far_pixels + (near_pixels - far_pixels) * 0.5;
		threshold_result = build_cut(source, finite);
		CHECK(hlod_cut_oracle(source, threshold_result));
		CHECK(threshold_result.selected_nodes.size() == 1);
		if (threshold_result.selected_nodes.size() == 1) {
			CHECK(threshold_result.selected_nodes[0] == 0u);
		} else {
			FAIL("far-view root cut");
			return;
		}
		finite.views.push_back(near);
		threshold_result = build_cut(source, finite);
		CHECK(hlod_cut_oracle(source, threshold_result));
		for (uint32_t id : threshold_result.selected_nodes) {
			CHECK(id != 0u);
		}
		CHECK(threshold_result.heuristic_available);
		CHECK(threshold_result.heuristic_satisfied);
	}
	request.force_leaves = true;
	request.splat_budget = tree.nodes[0].payload_count;
	Result result = build_cut(source, request);
	CHECK(hlod_cut_oracle(source, result));
	CHECK_FALSE(result.heuristic_satisfied);
	CHECK_FALSE(result.canonical_leaves);
	CHECK(result.selected_splats <= request.splat_budget);
	request.splat_budget = 0;
	result = build_cut(source, request);
	CHECK(result.status == Status::BUDGET_INFEASIBLE);
	CHECK_FALSE(result.coverage_complete);
	CHECK(result.world.is_null());
	CHECK(result.selected_nodes.is_empty());

	request = hlod_cut_request(source);
	request.force_leaves = true;
	request.payload_available.resize(tree.nodes.size());
	request.payload_available.fill(0);
	request.payload_available.write[0] = 1;
	request.splat_budget = UINT64_MAX; // Unavailable descendants must not become a partial empty cut.
	result = build_cut(source, request);
	CHECK(hlod_cut_oracle(source, result));
	CHECK(result.selected_nodes.size() == 1);
	CHECK_FALSE(result.heuristic_satisfied);
	request.payload_available.write[0] = 0;
	result = build_cut(source, request);
	CHECK(result.status == Status::UNAVAILABLE);
	CHECK(result.world.is_null());
	CHECK(result.selected_nodes.is_empty());

	request = hlod_cut_request(source);
	request.payload_available.resize(tree.nodes.size());
	request.payload_available.fill(1);
	request.payload_available.write[0] = 0;
	result = build_cut(source, request);
	CHECK(hlod_cut_oracle(source, result));
	for (uint32_t id : result.selected_nodes) {
		CHECK(id != 0u);
	}

	request = hlod_cut_request(source);
	View opposite;
	opposite.position = Vector3(128, 16, -1000);
	opposite.forward = Vector3(0, 0, 1);
	request.views.push_back(opposite);
	result = build_cut(source, request);
	CHECK(hlod_cut_oracle(source, result));
	CHECK(result.heuristic_available);
	CHECK(result.heuristic_satisfied);
	request.views.write[1].position = tree.node_world_aabb(tree.nodes[0]).get_center();
	result = build_cut(source, request);
	CHECK(hlod_cut_oracle(source, result));
	CHECK_FALSE(result.heuristic_available);
	CHECK_FALSE(result.heuristic_satisfied);
	CHECK(result.selected_nodes.size() > 1);
	request.splat_budget = tree.nodes[0].payload_count;
	result = build_cut(source, request);
	CHECK(hlod_cut_oracle(source, result));
	CHECK_FALSE(result.heuristic_available);
	CHECK_FALSE(result.heuristic_satisfied);

	// Adversarial mutation of the genuine bake: duplicate root payload entries,
	// preserving their support and SH, so children fit although the root does not.
	// This is a budget-feasibility control, not a claim about the bake's reduction.
	const GaussianSplatHlodTree original = tree;
	GaussianSplatHlodTree expensive = tree;
	uint32_t child_cost = 0;
	for (uint32_t c = tree.nodes[0].first_child; c < tree.nodes[0].first_child + tree.nodes[0].child_count; ++c) {
		child_cost += tree.nodes[c].payload_count;
	}
	const uint32_t old_root_count = tree.nodes[0].payload_count;
	if (child_cost < old_root_count || child_cost + 1u > gs_hlod::kMaxNodeSplats ||
	    tree.nodes[0].payload_first != tree.leaf_splat_count) {
		FAIL("adversarial budget control admission");
		return;
	}
	const uint32_t added = child_cost + 1u - old_root_count;
	expensive.interior_gaussians.resize(tree.interior_splat_count + added);
	expensive.interior_sh_high_order.resize((tree.interior_splat_count + added) * tree.sh_high_order_count);
	for (uint32_t i = 0; i < expensive.interior_gaussians.size(); ++i) {
		const uint32_t from = i < child_cost + 1u ? i % old_root_count : i - added;
		expensive.interior_gaussians[i] = tree.interior_gaussians[from];
		for (uint32_t s = 0; s < tree.sh_high_order_count; ++s) {
			expensive.interior_sh_high_order[i * tree.sh_high_order_count + s] =
			        tree.interior_sh_high_order[from * tree.sh_high_order_count + s];
		}
	}
	expensive.nodes[0].payload_count += added;
	expensive.interior_splat_count += added;
	for (uint32_t id = 1; id < expensive.nodes.size(); ++id) {
		if (!expensive.nodes[id].is_leaf()) {
			expensive.nodes[id].payload_first += added;
		}
	}
	source->set_hlod_tree(std::move(expensive));
	request = hlod_cut_request(source);
	request.splat_budget = child_cost;
	result = build_cut(source, request);
	CHECK(hlod_cut_oracle(source, result));
	CHECK(result.selected_splats <= child_cost);
	for (uint32_t id : result.selected_nodes) {
		CHECK(id != 0u);
	}
	GaussianSplatHlodTree restored = original;
	source->set_hlod_tree(std::move(restored));

	// Valid topology with nonresident interiors is distinct from a missing child.
	GaussianSplatHlodTree nonresident = tree;
	nonresident.interior_resident = false;
	nonresident.interior_gaussians.clear();
	nonresident.interior_sh_high_order.clear();
	nonresident.interior_file_path = "unread://not-permitted-in-this-resident-prototype";
	source->set_hlod_tree(std::move(nonresident));
	request = hlod_cut_request(source);
	result = build_cut(source, request);
	CHECK(hlod_cut_oracle(source, result));
	CHECK(result.canonical_leaves);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLODCut] invalid stale unsupported and bounded inputs fail without partial "
          "output")
{
	using namespace TestGaussianSplatHlod;
	using namespace gs_hlod::runtime_cut;
	Ref<GaussianSplatWorld> source = hlod_cut_fixture(4u);
	if (source.is_null()) {
		FAIL("actual bake fixture");
		return;
	}
	const Request good = hlod_cut_request(source);
	auto rejected = [&](const Request &p_request, Status p_status) {
		const Result result = build_cut(source, p_request);
		CHECK(result.status == p_status);
		CHECK(result.world.is_null());
		CHECK(result.selected_nodes.is_empty());
		CHECK_FALSE(result.coverage_complete);
	};
	Request request = good;
	request.source_revision++;
	rejected(request, Status::STALE);
	request = good;
	request.deformation = true;
	rejected(request, Status::UNSUPPORTED);
	request = good;
	request.views.write[0].forward = Vector3();
	rejected(request, Status::INVALID_INPUT);
	request = good;
	request.views.write[0].focal_pixels = NAN;
	rejected(request, Status::INVALID_INPUT);
	request = good;
	request.views.write[0].position.x = INFINITY;
	rejected(request, Status::INVALID_INPUT);
	request = good;
	request.threshold_pixels = -1;
	rejected(request, Status::INVALID_INPUT);
	request = good;
	request.allocation_budget_bytes = 0;
	rejected(request, Status::ALLOCATION_FAILED);
	request = good;
	request.payload_available.push_back(1);
	rejected(request, Status::INVALID_INPUT);
	request = good;
	request.payload_available.resize(source->get_hlod_tree().nodes.size());
	request.payload_available.fill(2);
	rejected(request, Status::INVALID_INPUT);

	const GaussianSplatHlodTree original = source->get_hlod_tree();
	auto bad_tree = [&](GaussianSplatHlodTree p_tree, Status p_status) {
		source->set_hlod_tree(std::move(p_tree));
		rejected(good, p_status);
		GaussianSplatHlodTree restore = original;
		source->set_hlod_tree(std::move(restore));
	};
	GaussianSplatHlodTree bad = original;
	// A number never used (#1741 made 5 and 6 the merge-only rules, so original + 1 may be one of them).
	bad.bake_rule_version = 8u;
	bad_tree(std::move(bad), Status::UNSUPPORTED);
	bad = original;
	bad.instances.push_back(GaussianSplatHlodInstance());
	bad_tree(std::move(bad), Status::UNSUPPORTED);
	bad = original;
	bad.interior_splat_count = UINT32_MAX;
	bad_tree(std::move(bad), Status::INVALID_INPUT);
	bad = original;
	bad.nodes[0].first_child = bad.nodes.size();
	bad_tree(std::move(bad), Status::INVALID_INPUT);
	bad = original;
	bad.nodes[0].payload_first = UINT64_MAX;
	bad_tree(std::move(bad), Status::INVALID_INPUT);
	bad = original;
	bad.interior_sh_high_order.resize(1u);
	bad_tree(std::move(bad), Status::INVALID_INPUT);
	bad = original;
	bad.interior_gaussians[0].opacity = NAN;
	bad_tree(std::move(bad), Status::INVALID_INPUT);
	bad = original;
	bad.interior_gaussians[0].position.x = FLT_MAX;
	bad_tree(std::move(bad), Status::INVALID_INPUT);
	CHECK(hlod_cut_oracle(source, build_cut(source, good)));

	// Actual view state can change without changing the baked base revision.
	// The caller's default deformation=false must not bypass its admission.
	const Ref<GaussianData> data = source->get_gaussian_data();
	CHECK_FALSE(good.deformation);
	Ref<GaussianSplatting::GaussianAnimationStateMachine> animation;
	animation.instantiate();
	data->set_animation_state_machine(animation);
	CHECK(data->has_animation());
	CHECK(data->get_content_revision() == good.source_revision);
	CHECK(source->is_hlod_payload_current());
	rejected(good, Status::UNSUPPORTED);
	data->set_animation_state_machine(Ref<GaussianSplatting::GaussianAnimationStateMachine>());
	CHECK_FALSE(data->has_animation());
	CHECK(hlod_cut_oracle(source, build_cut(source, good)));
	for (int overlay = 0; overlay < 3; ++overlay) {
		CAPTURE(overlay);
		if (overlay == 0) {
			data->set_runtime_position(0, data->get_gaussians()[0].position + Vector3(1, 0, 0));
		}
		if (overlay == 1) {
			data->set_runtime_color(0, Color(0.1f, 0.2f, 0.3f, 1));
		}
		if (overlay == 2) {
			data->set_runtime_opacity(0, 0.125f);
		}
		CHECK(data->has_modifications());
		CHECK(data->get_content_revision() == good.source_revision);
		CHECK(source->is_hlod_payload_current());
		rejected(good, Status::UNSUPPORTED);
		data->revert_runtime_changes();
		CHECK_FALSE(data->has_modifications());
		CHECK(hlod_cut_oracle(source, build_cut(source, good)));
	}

	source->get_gaussian_data()->set_antialiased(!source->get_antialiased());
	request = hlod_cut_request(source);
	rejected(request, Status::STALE); // Tree stale even with current requested data revision.
	Ref<GaussianSplatWorld> empty;
	empty.instantiate();
	Ref<GaussianData> empty_data;
	empty_data.instantiate();
	empty->set_gaussian_data(empty_data);
	CHECK(build_cut(empty, good).status == Status::EMPTY_INPUT);
	CHECK(build_cut(Ref<GaussianSplatWorld>(), good).status == Status::INVALID_INPUT);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLODCut] allocation failures retain the source and no partial world")
{
	using namespace TestGaussianSplatHlod;
	using namespace gs_hlod::runtime_cut;
	Ref<GaussianSplatWorld> source = hlod_cut_fixture(4u);
	if (source.is_null()) {
		FAIL("actual bake fixture");
		return;
	}
	const Request request = hlod_cut_request(source);
	GaussianData::SaveSnapshot before;
	if (source->get_gaussian_data()->capture_save_snapshot(before) != OK) {
		FAIL("snapshot");
		return;
	}
	for (const char *site :
	     {"HLODCut topology", "GaussianData::capture_save_snapshot geometry", "GaussianData::capture_save_snapshot SH",
	      "HLODCut minimum", "HLODCut selected", "HLODCut payload", "HLODCut SH", "HLODCut chunks", "HLODCut indices",
	      "HLODCut world payload", "HLODCut world SH"}) {
		INFO(site);
		gs_vector_alloc_force_failure_at(site);
		ERR_PRINT_OFF;
		const Result result = build_cut(source, request);
		ERR_PRINT_ON;
		const bool fired = !gs_vector_alloc_forced_failure_is_armed();
		gs_vector_alloc_clear_forced_failure();
		CHECK(fired);
		CHECK(result.status == Status::ALLOCATION_FAILED);
		CHECK(result.world.is_null());
		CHECK(result.selected_nodes.is_empty());
		GaussianData::SaveSnapshot after;
		if (source->get_gaussian_data()->capture_save_snapshot(after) != OK) {
			FAIL("after snapshot");
			return;
		}
		CHECK(hlod_cut_snapshot_equal(before, after));
		CHECK(before.get_content_revision() == after.get_content_revision());
		CHECK(source->is_hlod_payload_current());
	}
	CHECK(hlod_cut_oracle(source, build_cut(source, request)));
}

namespace TestGaussianSplatHlod {
// Independent associated-Legendre recurrence; never calls the production polynomial table.
inline double hlod_quality_sh(int l, int m, const Vector3 &ray)
{
	const int order = std::abs(m);
	double p = 1.0;
	for (int k = 1; k <= order; ++k) {
		p *= -(2 * k - 1) * std::sqrt(MAX(0.0, 1.0 - double(ray.z) * ray.z));
	}
	if (l > order) {
		double previous = p;
		p *= (2 * order + 1) * ray.z;
		for (int k = order + 2; k <= l; ++k) {
			const double next = ((2 * k - 1) * ray.z * p - (k + order - 1) * previous) / (k - order);
			previous = p;
			p = next;
		}
	}
	double ratio = 1.0;
	for (int k = l - order + 1; k <= l + order; ++k) {
		ratio /= k;
	}
	p *= std::sqrt((2 * l + 1) * ratio / (4.0 * std::acos(-1.0)));
	if (m != 0) {
		const double phi = std::atan2(double(ray.y), double(ray.x));
		p *= std::sqrt(2.0) * (m < 0 ? std::sin(order * phi) : std::cos(order * phi));
	}
	return p;
}
inline Gaussian hlod_quality_gaussian()
{
	Gaussian g;
	g.position = Vector3(0.5f, 0.5f, 0.5f);
	g.scale = Vector3(0.25f, 0.125f, 0.0625f);
	g.rotation = Quaternion();
	g.opacity = 0.5f;
	g.sh_dc = Color(0.0f, -0.25f, 0.25f, 1.0f);
	g.render_meta = gaussian_set_dc_encoding(0u, GAUSSIAN_DC_ENCODING_LINEAR_RGB);
	return g;
}
} // namespace TestGaussianSplatHlod

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][HLODQuality] fixed views and full compact SH use camera-to-splat rays")
{
	using namespace TestGaussianSplatHlod;
	using namespace gs_hlod;
	CHECK(kQualityViewCount == 22u);
	for (uint32_t v = 0; v < 22u; ++v) {
		const QualityView view = quality_view(v);
		double eye2 = 0, right2 = 0, up2 = 0, dot = 0;
		for (int a = 0; a < 3; ++a) {
			eye2 += view.eye[a] * view.eye[a];
			right2 += view.right[a] * view.right[a];
			up2 += view.up[a] * view.up[a];
			dot += view.eye[a] * view.right[a];
		}
		CHECK(hlod_close(eye2, 1.0, 1e-12));
		CHECK(hlod_close(right2, 1.0, 1e-12));
		CHECK(hlod_close(up2, 1.0, 1e-12));
		CHECK(std::abs(dot) < 1e-12);
		CHECK(view.pitch_multiplier == (v < 6u ? 1u : 2u));
		if (v >= 14u) {
			CHECK(hlod_close(view.eye[1], std::sin(std::acos(-1.0) / 18.0), 1e-12));
		}
		const Vector3 direction(real_t(-view.eye[0]), real_t(-view.eye[1]), real_t(-view.eye[2]));
		const double ray[3] = {direction.x, direction.y, direction.z};
		// Every prefix, not just full bands: first=0/high=0 is distinct from SH1/high=0.
		for (uint32_t first = 0; first <= 3u; ++first) {
			for (uint32_t high = 0; high <= 21u; ++high) {
				for (GaussianDCEncoding encoding :
				     {GAUSSIAN_DC_ENCODING_LINEAR_RGB, GAUSSIAN_DC_ENCODING_LEGACY_BIAS}) {
					Gaussian g = hlod_quality_gaussian();
					g.render_meta = gaussian_set_dc_encoding(0u, encoding);
					Vector3 coefficients[21];
					for (int j = 0; j < 3; ++j) {
						g.sh_1[j] = Vector3(0.03125f, -0.015625f, 0.0078125f) * real_t(j + 1);
					}
					for (int j = 0; j < 21; ++j) {
						coefficients[j] = Vector3(0.001953125f, -0.0009765625f, 0.00048828125f) * real_t(j + 1);
					}
					double rgb[3];
					if (quality_color(g, coefficients, first, high, ray, rgb) != OK) {
						FAIL("full compact SH colour evaluation");
						return;
					}
					for (int c = 0; c < 3; ++c) {
						const double dc = g.sh_dc[c];
						double expected = encoding == GAUSSIAN_DC_ENCODING_LINEAR_RGB
						                          ? dc + 0.5
						                          : 1.5 / (1.0 + std::exp(-dc)) - 0.25;
						for (int l = 1; l <= 4; ++l) {
							for (int m = -l; m <= l; ++m) {
								const uint32_t index = uint32_t(l * l + l + m);
								if (index <= first) {
									expected += g.sh_1[index - 1u][c] * hlod_quality_sh(l, m, direction);
								}
								if (index >= 4u && index < 4u + high) {
									expected += coefficients[index - 4u][c] * hlod_quality_sh(l, m, direction);
								}
							}
						}
						CHECK(std::abs(rgb[c] - std::clamp(expected, 0.0, 1.0)) < 2e-7);
					}
				}
			}
		}
	}
	Gaussian odd = hlod_quality_gaussian();
	odd.sh_1[2] = Vector3(0.25f, 0, 0);
	const double camera_to_splat[3] = {-1, 0, 0};
	double rgb[3];
	CHECK(quality_color(odd, nullptr, 3u, 0u, camera_to_splat, rgb) == OK);
	CHECK(rgb[0] > 0.5); // Signed odd band; an eye-vector substitution reverses this.
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][HLODQuality] analytic alpha covariance depth ties and equal-view "
          "candidate choice")
{
	using namespace TestGaussianSplatHlod;
	using namespace gs_hlod;
	Gaussian g = hlod_quality_gaussian();
	const SplatSpan one = {&g, nullptr, 1u, 0u};
	QualityScratch scratch;
	QualityViewResult view;
	// +X view: right=-Z, up=Y, centre=(-.5,.5) is exactly a pixel centre.
	if (quality_compare_view(one, one, one, 0u, 1.0, 0u, scratch, view) != OK) {
		FAIL("analytic raster");
		return;
	}
	const int64_t px = -1 - view.x0, py = -view.y0;
	if (px < 0 || py < 0 || uint64_t(px) >= view.width || uint64_t(py) >= view.height ||
	    scratch.reference_image.size() != int64_t(view.width * view.height)) {
		FAIL("analytic centre is in complete image");
		return;
	}
	const QualityPixel &centre = scratch.reference_image[uint64_t(py) * view.width + uint64_t(px)];
	CHECK(centre.rgba[3] == 0.5);
	CHECK(centre.rgba[0] == 0.25);
	CHECK(centre.rgba[1] == 0.125);
	CHECK(view.merged_mse == 0.0);
	CHECK(view.selected_mse == 0.0);
	if (scratch.projected[0].size() != 1) {
		FAIL("one projected splat");
		return;
	}
	CHECK(hlod_close(scratch.projected[0][0].conditional_inverse, 1.0 / (0.0625 * 0.0625 + 0.3), 1e-12));
	CHECK(hlod_close(scratch.projected[0][0].yy_inverse, 1.0 / (0.125 * 0.125 + 0.3), 1e-12));
	// Independent ray-sign oracle through project -> colour -> raster, not a manual ray.
	g.sh_1[2] = Vector3(0.25f, 0, 0);
	if (quality_compare_view(one, one, one, 3u, 1.0, 0u, scratch, view) != OK) {
		FAIL("odd-SH projected pixel");
		return;
	}
	const uint64_t odd_pixel = uint64_t(-view.y0) * view.width + uint64_t(-1 - view.x0);
	if (odd_pixel >= uint64_t(scratch.reference_image.size())) {
		FAIL("odd-SH centre");
		return;
	}
	const double expected_red = 0.5 * (0.5 + 0.25 * std::sqrt(3.0 / (4.0 * std::acos(-1.0))));
	CHECK(std::abs(scratch.reference_image[odd_pixel].rgba[0] - expected_red) < 1e-7);
	CHECK(scratch.reference_image[odd_pixel].rgba[3] == 0.5);
	g.sh_1[2] = Vector3();
	g.rotation = Quaternion(Vector3(1, 0, 0), real_t(std::acos(-1.0) / 4.0));
	if (quality_compare_view(one, one, one, 0u, 1.0, 0u, scratch, view) != OK || scratch.projected[0].size() != 1) {
		FAIL("rotated covariance");
		return;
	}
	double covariance[6];
	hlod_covariance(g, covariance);
	CHECK(hlod_close(scratch.projected[0][0].xy_over_yy, -covariance[4] / (covariance[3] + 0.3), 1e-6));

	Gaussian layers[2] = {hlod_quality_gaussian(), hlod_quality_gaussian()};
	layers[0].sh_dc = Color(0.5f, -0.5f, -0.5f); // red
	layers[1].sh_dc = Color(-0.5f, -0.5f, 0.5f); // blue
	const SplatSpan two = {layers, nullptr, 2u, 0u};
	for (bool reverse_depth : {false, true}) {
		layers[1].position.x = reverse_depth ? 1.5f : 0.5f;
		if (quality_compare_view(two, two, two, 0u, 1.0, 0u, scratch, view) != OK) {
			FAIL("layer raster");
			return;
		}
		const uint64_t pixel = uint64_t(-view.y0) * view.width + uint64_t(-1 - view.x0);
		if (pixel >= uint64_t(scratch.reference_image.size())) {
			FAIL("layer centre");
			return;
		}
		CHECK(scratch.reference_image[pixel].rgba[3] == 0.75);
		CHECK(scratch.reference_image[pixel].rgba[0] == (reverse_depth ? 0.25 : 0.5));
		CHECK(scratch.reference_image[pixel].rgba[2] == (reverse_depth ? 0.5 : 0.25));
	}
	Gaussian transparent = hlod_quality_gaussian();
	transparent.opacity = 0.0f;
	const SplatSpan zero = {&transparent, nullptr, 1u, 0u};
	QualityResult result;
	if (quality_compare(zero, zero, zero, 0u, 0.5, scratch, result) != OK) {
		FAIL("transparent view");
		return;
	}
	CHECK(result.use_merged);
	for (const auto &domain : result.views) {
		CHECK(domain.width == 1u);
		CHECK(domain.height == 1u);
	}
	CHECK(quality_prefer_merged(0.0, 0.0));
	CHECK(quality_prefer_merged(1.01, 1.0));
	CHECK_FALSE(quality_prefer_merged(1.0101, 1.0));
	Gaussian other = hlod_quality_gaussian();
	other.position += Vector3(1.0f, 0.5f, 0);
	const SplatSpan changed = {&other, nullptr, 1u, 0u};
	for (bool merged_wins : {false, true}) {
		const SplatSpan reference = merged_wins ? one : changed;
		if (quality_compare(reference, one, changed, 0u, 0.25, scratch, result) != OK) {
			FAIL("candidate metric");
			return;
		}
		CHECK(result.use_merged == merged_wins);
		double m = 0, s = 0;
		bool different_domain = false;
		for (uint32_t v = 0; v < 22u; ++v) {
			m += result.views[v].merged_mse;
			s += result.views[v].selected_mse;
			different_domain |=
			        result.views[v].width * result.views[v].height != result.views[0].width * result.views[0].height;
		}
		CHECK(different_domain);
		CHECK(result.merged_error == float(m / 22.0));
		CHECK(result.selected_error == float(s / 22.0));
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][HLODQuality] full-detail leaf shares preserve prefix identity all fields "
          "and SH")
{
	using namespace TestGaussianSplatHlod;
	using namespace gs_hlod;
	GaussianSplatHlodTree tree;
	tree.nodes.resize(4); // fixed synthetic selection input, not a serialized producer fixture
	Vector<uint32_t> leaves;
	leaves.resize(3);
	const uint32_t ids[3] = {3u, 1u, 2u}, counts[3] = {2u, 3u, 5u};
	Gaussian gaussians[10];
	Vector3 sh[210];
	uint32_t offset = 0;
	for (uint32_t j = 0; j < 3u; ++j) {
		leaves.write[j] = ids[j];
		tree.nodes[ids[j]].payload_first = offset;
		tree.nodes[ids[j]].payload_count = counts[j];
		for (uint32_t i = 0; i < counts[j]; ++i) {
			Gaussian &g = gaussians[offset + i];
			g = hlod_quality_gaussian();
			g.position = Vector3(real_t(offset + i), 2, 3);
			g.painterly_meta = offset + i;
			g.normal = Vector3(0, 1, 0);
			g.stroke_age = float(i);
			g.brush_axes = Vector2(2, 3);
			g.render_meta = gaussian_set_dc_encoding(0u, (i & 1u) ? GAUSSIAN_DC_ENCODING_LEGACY_BIAS
			                                                      : GAUSSIAN_DC_ENCODING_LINEAR_RGB);
			for (int c = 0; c < 3; ++c) {
				g.sh_1[c] = Vector3(real_t(offset + i), real_t(c), 1);
			}
			for (uint32_t c = 0; c < 21u; ++c) {
				sh[(offset + i) * 21u + c] = Vector3(real_t(offset + i), real_t(c), -1);
			}
		}
		offset += counts[j];
	}
	const SplatSpan source = {gaussians, sh, 10u, 21u};
	const double centre[3] = {0.5, 1.0, 2.0};
	for (uint32_t wanted = 1; wanted <= 10u; ++wanted) {
		QualityScratch scratch;
		QualityPayload out;
		if (quality_select(tree, leaves, 0u, 3u, source, wanted, centre, scratch, out) != OK || out.size() != wanted ||
		    out.sh.size() != int64_t(wanted * 21u) || scratch.shares.size() != 3) {
			FAIL("complete selected candidate");
			return;
		}
		uint32_t expected[3], remainder[3], allocated = 0;
		for (uint32_t j = 0; j < 3u; ++j) {
			expected[j] = wanted * counts[j] / 10u;
			remainder[j] = wanted * counts[j] % 10u;
			allocated += expected[j];
		}
		while (allocated < wanted) {
			uint32_t best = 0;
			for (uint32_t j = 1; j < 3u; ++j) {
				if (remainder[j] > remainder[best] || (remainder[j] == remainder[best] && ids[j] < ids[best])) {
					best = j;
				}
			}
			++expected[best];
			remainder[best] = 0;
			++allocated;
		}
		uint32_t cursor = 0;
		// All importance keys are equal: final order must be leaf id, then prefix ordinal.
		for (uint32_t id = 1; id <= 3u; ++id) {
			uint32_t j = 0;
			while (ids[j] != id) {
				++j;
			}
			CHECK(scratch.shares[id - 1u].share == expected[j]);
			for (uint32_t i = 0; i < expected[j]; ++i) {
				if (cursor >= out.size()) {
					FAIL("share sum");
					return;
				}
				const uint32_t src = uint32_t(tree.nodes[id].payload_first) + i;
				Gaussian expected_g = gaussians[src];
				expected_g.position -= Vector3(0.5f, 1, 2);
				CHECK(memcmp(&out.gaussians[cursor], &expected_g, sizeof(Gaussian)) == 0);
				CHECK(memcmp(out.sh.ptr() + cursor * 21u, sh + src * 21u, 21u * sizeof(Vector3)) == 0);
				++cursor;
			}
		}
		CHECK(cursor == wanted);
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][HLODQuality] actual bake publishes measured candidates before parent "
          "construction")
{
	using namespace TestGaussianSplatHlod;
	using namespace gs_hlod;
	uint32_t all_merged = 0, all_selected = 0, all_selected_children = 0;
	for (bool alpha_control : {false, true}) {
		LocalVector<Gaussian> g;
		if (alpha_control) {
			// Sixteen four-splat leaves require intermediate nodes. One visible source
			// plus transparent sources makes SELECTED exact while SAT changes its alpha.
			// Transparent sibling groups exercise the specified MERGED 0/0 tie.
			g.resize(64u);
			for (uint32_t i = 0; i < g.size(); ++i) {
				g[i] = hlod_quality_gaussian();
				g[i].position = Vector3(1, 1, 1);
				g[i].opacity = i == 0u ? 0.5f : 0.0f;
				g[i].painterly_meta = i;
			}
		} else {
			hlod_make_fixture(24u, 8u, g);
		}
		const uint32_t input_count = g.size();
		LocalVector<Vector3> sh;
		sh.resize(input_count * 21u);
		for (uint32_t i = 0; i < g.size(); ++i) {
			for (int c = 0; c < 3; ++c) {
				g[i].sh_1[c] = Vector3(0.03125f, -0.015625f, 0.0078125f) * real_t((i + c) % 5u);
			}
			for (uint32_t c = 0; c < 21u; ++c) {
				sh[i * 21u + c] = Vector3(0.00390625f, 0.001953125f, -0.0009765625f) * real_t((i + c) % 7u);
			}
		}
		BakeInput input;
		input.gaussians = g.ptr();
		input.count = g.size();
		input.sh_high_order = sh.ptr();
		input.sh_first_order_count = 3u;
		input.sh_high_order_count = 21u;
		BakeParams params;
		params.mode = BakeParams::QUALITY_SELECTION;
		params.leaf_max_splats = 4u;
		BakeResult result, again;
		String reason;
		if (!bake_world(input, params, result, &reason) || !bake_world(input, params, again, &reason)) {
			FAIL(reason.utf8().get_data());
			return;
		}
		const GaussianSplatHlodTree &tree = result.tree;
		if (tree.nodes.size() != again.tree.nodes.size() || result.leaf_gaussians.size() != input_count ||
		    result.leaf_source_index.size() != input_count || result.leaf_sh_high_order.size() != input_count * 21u) {
			FAIL("complete deterministic bake");
			return;
		}
		CHECK(tree.bake_rule_version == kQualityBakeRuleVersion);
		LocalVector<double> centers; // #1582: leaves are the input up to the leaf centre snap (hlod_leaf_snap_oracle.h)
		if (!gs_test_leaf_snap::leaf_centers(tree, centers)) {
			FAIL("the leaves do not tile the leaf section");
			return;
		}
		for (uint32_t i = 0; i < input_count; ++i) {
			const uint32_t src = result.leaf_source_index[i];
			if (src >= input_count) {
				FAIL("leaf permutation");
				return;
			}
			CHECK(gs_test_leaf_snap::leaf_matches_input(result.leaf_gaussians[i], g[src], centers.ptr() + uint64_t(i) * 3u));
			CHECK(memcmp(result.leaf_sh_high_order.ptr() + i * 21u, sh.ptr() + src * 21u, 21u * sizeof(Vector3)) == 0);
		}
		uint32_t interiors = 0, merged_winners = 0, selected_winners = 0, selected_children_consumed = 0;
		for (uint32_t ni = 0; ni < tree.nodes.size(); ++ni) {
			const auto &node = tree.nodes[ni];
			CHECK(hlod_nodes_equal(node, again.tree.nodes[ni]));
			if (!node.child_count) {
				continue;
			}
			++interiors;
			merged_winners += (node.flags & kNodeFlagKindMask) == NODE_KIND_MERGED ? 1u : 0u;
			selected_winners += (node.flags & kNodeFlagKindMask) == NODE_KIND_SELECTED ? 1u : 0u;
			double center[3];
			tree.node_cell_center(node, center);
			SplatList reference;
			reference.sh_high_order_count = 21u;
			SplatSpan children[kMaxChildren];
			uint32_t starts[kMaxChildren], sizes[kMaxChildren];
			double child_error = 0;
			for (uint32_t c = 0; c < node.child_count; ++c) {
				const auto &child = tree.nodes[node.first_child + c];
				SplatSpan span;
				span.count = child.payload_count;
				span.sh_high_order_count = 21u;
				double child_center[3] = {};
				if (child.child_count) {
					selected_children_consumed += (child.flags & kNodeFlagKindMask) == NODE_KIND_SELECTED ? 1u : 0u;
					const uint64_t offset = child.payload_first - tree.leaf_splat_count;
					span.gaussians = tree.interior_gaussians.ptr() + offset;
					span.sh_high_order = tree.interior_sh_high_order.ptr() + offset * 21u;
					tree.node_cell_center(child, child_center);
				} else {
					span.gaussians = result.leaf_gaussians.ptr() + child.payload_first;
					span.sh_high_order = result.leaf_sh_high_order.ptr() + child.payload_first * 21u;
				}
				starts[c] = reference.size();
				sizes[c] = span.count;
				if (reference.append(span, 0, span.count) != OK) {
					FAIL("reference assembly");
					return;
				}
				for (uint32_t j = starts[c]; j < reference.size(); ++j) {
					for (int a = 0; a < 3; ++a) {
						reference.gaussians[j].position[a] =
						        real_t(double(reference.gaussians[j].position[a]) + child_center[a] - center[a]);
					}
				}
				child_error = MAX(child_error, double(child.geometric_error));
			}
			for (uint32_t c = 0; c < node.child_count; ++c) {
				children[c] = {reference.gaussians.ptr() + starts[c], reference.sh_high_order.ptr() + starts[c] * 21u,
				               sizes[c], 21u};
			}
			InteriorBakeScratch merge_scratch;
			InteriorBakeResult merged;
			const double edge = tree.node_cell_edge(node);
			if (!bake_interior_node(children, node.child_count,
			                        Vector3(real_t(-edge / 2), real_t(-edge / 2), real_t(-edge / 2)), edge, child_error,
			                        params.interior, merge_scratch, merged, &reason)) {
				FAIL("independent stage replay merge");
				return;
			}
			Vector<uint32_t> leaves;
			for (uint32_t li = 0; li < tree.nodes.size(); ++li) {
				if (tree.nodes[li].child_count) {
					continue;
				}
				uint32_t ancestor = li;
				while (ancestor != kNoParent && ancestor != ni) {
					ancestor = tree.nodes[ancestor].parent;
				}
				if (ancestor == ni) {
					leaves.push_back(li);
				}
			}
			QualityScratch scratch;
			QualityPayload selected;
			QualityBandResult metric;
			const SplatSpan all_leaves = {result.leaf_gaussians.ptr(), result.leaf_sh_high_order.ptr(), input_count,
			                              21u};
			if (quality_select(tree, leaves, 0u, uint32_t(leaves.size()), all_leaves, merged.payload.size(), center,
			                   scratch, selected) != OK ||
			    quality_compare_band(reference.span(), merged.payload.span(), selected.span(), 3u, merged.geometric_error,
			                    scratch, metric) != OK) {
				FAIL("candidate stage replay");
				return;
			}
			CHECK((node.flags & kNodeFlagKindMask) ==
			      uint32_t(metric.use_merged ? NODE_KIND_MERGED : NODE_KIND_SELECTED));
			CHECK(node.error_chosen == (metric.use_merged ? metric.merged_error : metric.selected_error));
			CHECK(node.error_rejected == (metric.use_merged ? metric.selected_error : metric.merged_error));
			CHECK(std::isfinite(node.error_chosen));
			CHECK(std::isfinite(node.error_rejected));
			const SplatSpan chosen = metric.use_merged ? merged.payload.span() : selected.span();
			if (node.payload_count != chosen.count || node.payload_first < input_count ||
			    node.payload_first - input_count + chosen.count > tree.interior_gaussians.size()) {
				FAIL("chosen payload range");
				return;
			}
			CHECK(memcmp(tree.interior_gaussians.ptr() + node.payload_first - input_count, chosen.gaussians,
			             sizeof(Gaussian) * chosen.count) == 0);
			CHECK(memcmp(tree.interior_sh_high_order.ptr() + (node.payload_first - input_count) * 21u,
			             chosen.sh_high_order, sizeof(Vector3) * chosen.count * 21u) == 0);
		}
		print_line(vformat("HLOD_QUALITY_WINNERS alpha_control=%d merged=%d selected=%d selected_children_consumed=%d "
		                   "interiors=%d",
		                   int(alpha_control), merged_winners, selected_winners, selected_children_consumed,
		                   interiors));
		CHECK(interiors > 0u);
		all_merged += merged_winners;
		all_selected += selected_winners;
		all_selected_children += selected_children_consumed;
	}
	CHECK(all_merged > 0u);
	CHECK(all_selected > 0u);
	CHECK(all_selected_children > 0u);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][HLODQuality] explicit quality bake carries SH0-4 and measured rule through "
          "resident roundtrip")
{
	using namespace TestGaussianSplatHlod;
	using namespace gs_hlod;
	for (uint32_t degree = 0; degree <= 4u; ++degree) {
		const uint32_t first = degree ? 3u : 0u, high = degree >= 2u ? (degree + 1u) * (degree + 1u) - 4u : 0u;
		LocalVector<Gaussian> g;
		g.resize(kMaxNodeSplats + 1u);
		LocalVector<Vector3> sh;
		sh.resize(g.size() * high);
		for (uint32_t i = 0; i < g.size(); ++i) {
			g[i] = hlod_quality_gaussian();
			g[i].position = Vector3(1, 1, 1);
			for (uint32_t c = 0; c < first; ++c) {
				g[i].sh_1[c] = Vector3(0.03125f, -0.015625f, 0.0078125f) * real_t(c + 1u);
			}
			for (uint32_t c = 0; c < high; ++c) {
				sh[i * high + c] = Vector3(0.00390625f, -0.001953125f, 0.0009765625f) * real_t(c + 1u);
			}
		}
		Ref<GaussianData> data;
		data.instantiate();
		data->set_gaussian_payload(g, sh, first, high, false, false);
		Ref<GaussianSplatWorld> world;
		world.instantiate();
		world->set_gaussian_data(data);
		if (world->test_bake_hlod_quality() != OK || !world->has_hlod_tree()) {
			FAIL("public full-SH bake");
			return;
		}
		CHECK(world->get_hlod_tree().bake_rule_version == kQualityBakeRuleVersion);
		CHECK(world->get_hlod_tree().interior_splat_count > 0u);
		const String path = hlod_temp_path("quality_sh_roundtrip");
		ResourceFormatSaverGaussianSplatWorld saver;
		if (saver.save_resident_uncompressed(world, path) != OK) {
			FAIL("save measured tree");
			return;
		}
		ResourceFormatLoaderGaussianSplatWorld loader;
		Error err = ERR_BUG;
		Ref<GaussianSplatWorld> loaded = loader.load_resident(path, &err);
		if (err != OK || loaded.is_null() || loaded->get_gaussian_data().is_null() || !loaded->has_hlod_tree()) {
			FAIL("reload measured tree");
			return;
		}
		const auto &a = world->get_hlod_tree();
		const auto &b = loaded->get_hlod_tree();
		if (a.nodes.size() != b.nodes.size()) {
			FAIL("roundtrip node count");
			return;
		}
		for (uint32_t i = 0; i < a.nodes.size(); ++i) {
			CHECK(hlod_nodes_equal(a.nodes[i], b.nodes[i]));
		}
		LocalVector<Gaussian> read_g;
		LocalVector<Vector3> read_sh;
		uint32_t read_first = 0, read_high = 0;
		if (!loaded->get_gaussian_data()->capture_chunk_snapshot(0, g.size(), read_g, read_sh, read_first, read_high) ||
		    read_g.size() != g.size() || read_sh.size() != sh.size()) {
			FAIL("roundtrip full leaf payload");
			return;
		}
		CHECK(read_first == first);
		CHECK(read_high == high);
		CHECK(memcmp(read_g.ptr(), g.ptr(), sizeof(Gaussian) * g.size()) == 0);
		if (high) {
			CHECK(memcmp(read_sh.ptr(), sh.ptr(), sizeof(Vector3) * sh.size()) == 0);
		}
		loaded.unref();
		DirAccess::remove_absolute(path);
	}
}

#ifdef TOOLS_ENABLED
TEST_CASE("[GaussianSplatting][WorldIO][HLOD][HLODQuality] canonical import preserves all baked rules without "
          "automatic quality selection")
{
	using namespace TestGaussianSplatHlod;
	using namespace gs_hlod;
	ResourceFormatSaverGaussianSplatWorld saver;
	ResourceFormatLoaderGaussianSplatWorld loader;
	Ref<ResourceImporterGSplatWorld> importer;
	importer.instantiate();
	HashMap<StringName, Variant> options;
	options[StringName(ResourceImporterGSplatWorld::OPTION_WORLD_FORMAT)] = int(ResourceImporterGSplatWorld::OUTPUT_FORMAT_STREAMABLE); // the case is about the old output
	// Constructed rule/envelope controls exercise byte preservation. This is not
	// historical producer or offline-conversion evidence.
	for (int mode = 0; mode < 3; ++mode) {
		for (int control = 0; control < 6; ++control) {
			LocalVector<Gaussian> g;
			g.push_back(hlod_quality_gaussian());
			Ref<GaussianSplatWorld> world = hlod_make_world(g);
			if (world->test_bake_hlod_quality() != OK || !world->has_hlod_tree()) {
				FAIL("policy control bake");
				return;
			}
			GaussianSplatHlodTree tree = world->get_hlod_tree();
			if (tree.nodes.size() != 1u) {
				FAIL("one-leaf policy control");
				return;
			}
			const uint32_t rule = control == 0 ? 2u : control == 1 ? 3u : 1u;
			tree.bake_rule_version = rule;
			if (control == 2) {
				// Same physical cell and splat support, expressed on a nonzero-origin lattice.
				tree.origin[0] = tree.node_cell_edge(tree.nodes[0]);
				--tree.nodes[0].cell.ix;
			}
			if (control == 3) {
				GaussianSplatHlodNode top;
				top.cell = tree.nodes[0].cell;
				tree.top_level_nodes.push_back(top);
				GaussianSplatHlodInstance instance;
				instance.instance_key = 42u;
				instance.asset_uid = 7;
				tree.instances.push_back(instance);
			}
			String reason;
			if (!gs_hlod_validate_tree(tree, &reason)) {
				FAIL(reason.utf8().get_data());
				return;
			}
			world->set_hlod_tree(std::move(tree));
			const String source = hlod_temp_path("quality_rule_source");
			const auto payload_mode =
			        mode == 0   ? ResourceFormatSaverGaussianSplatWorld::SAVE_PAYLOAD_STREAMABLE_UNCOMPRESSED
			        : mode == 1 ? ResourceFormatSaverGaussianSplatWorld::SAVE_PAYLOAD_RESIDENT_UNCOMPRESSED
			                    : ResourceFormatSaverGaussianSplatWorld::SAVE_PAYLOAD_RESIDENT_COMPRESSED;
			if (saver.save_with_payload_mode(world, source, payload_mode) != OK) {
				FAIL("save policy control");
				return;
			}
			const PackedByteArray before = hlod_read_file(source);
			Variant in_place_metadata;
			ERR_PRINT_OFF;
			const Error in_place_error = importer->import(ResourceUID::INVALID_ID, source, source.get_basename(),
			        options, nullptr, nullptr, &in_place_metadata);
			ERR_PRINT_ON;
#ifdef WINDOWS_ENABLED
			// The unchanged canonical importer copies through an open source handle.
			// Windows refuses atomic replacement of that same file. The optional
			// offline job must reject source aliases before entering this path.
			CHECK(in_place_error == FAILED);
#else
			CHECK(in_place_error == OK);
			CHECK(String(Dictionary(in_place_metadata)["hlod_skip_reason"]) == "source_already_hlod");
#endif
			CHECK(hlod_read_file(source) == before);
#ifdef WINDOWS_ENABLED
			if (control == 4) {
				const String alias_base = source.get_base_dir().path_join(source.get_file().get_basename().to_upper());
				const String alias_path = alias_base + ".gsplatworld";
				if (alias_path == source || !FileAccess::exists(alias_path)) {
					FAIL("existing Windows case alias");
					return;
				}
				Variant alias_metadata;
				ERR_PRINT_OFF;
				const Error alias_import_error = importer->import(ResourceUID::INVALID_ID, source, alias_base,
				        options, nullptr, nullptr, &alias_metadata);
				ERR_PRINT_ON;
				CHECK(alias_import_error == FAILED);
				CHECK(hlod_read_file(source) == before);
				CHECK(hlod_read_file(alias_path) == before);
				Error alias_error = ERR_BUG;
				Ref<GaussianSplatWorld> aliased = loader.load_resident(alias_path, &alias_error);
				if (alias_error != OK || aliased.is_null() || !aliased->has_hlod_tree()) {
					FAIL("reload old case alias");
					return;
				}
				CHECK(aliased->get_hlod_tree().bake_rule_version == 1u);
			}
#endif
			const String base = source.get_basename() + "_imported";
			Variant metadata;
			if (control == 5) {
				gs_vector_alloc_force_failure_at("GaussianSplatWorld::bake_hlod snapshot_gaussians");
			}
			ERR_PRINT_OFF;
			const Error imported_error =
			        importer->import(ResourceUID::INVALID_ID, source, base, options, nullptr, nullptr, &metadata);
			ERR_PRINT_ON;
			const bool fired = !gs_vector_alloc_forced_failure_is_armed();
			gs_vector_alloc_clear_forced_failure();
			if (imported_error != OK || metadata.get_type() != Variant::DICTIONARY) {
				FAIL("rule import");
				return;
			}
			if (control == 5) {
				CHECK_FALSE(fired); // Canonical import must not invoke any bake for this existing tree.
			}
			CHECK(hlod_read_file(source) == before);
			const Dictionary md = metadata;
			CHECK(String(md["hlod_skip_reason"]) == "source_already_hlod");
			CHECK(hlod_read_file(base + ".gsplatworld") == before);
			Error err = ERR_BUG;
			Ref<GaussianSplatWorld> loaded = loader.load_resident(base + ".gsplatworld", &err);
			if (err != OK || loaded.is_null() || !loaded->has_hlod_tree() || loaded->get_gaussian_data().is_null()) {
				FAIL("reload imported policy control");
				return;
			}
			CHECK(loaded->get_hlod_tree().bake_rule_version == rule);
			CHECK(loaded->get_gaussian_data()->get_count() == 1);
			if (loaded->get_gaussian_data()->get_count() != 1) {
				FAIL("one preserved leaf");
				return;
			}
			const Gaussian leaf = loaded->get_gaussian_data()->get_gaussian(0);
			CHECK(memcmp(&leaf, g.ptr(), sizeof(Gaussian)) == 0);
			loaded.unref();
			DirAccess::remove_absolute(base + ".gsplatworld");
			DirAccess::remove_absolute(source);
		}
	}
}
#endif

namespace TestGaussianSplatHlod {
struct HlodQualityAllocationLimit {
	uint64_t previous;
	explicit HlodQualityAllocationLimit(uint64_t p_limit)
	        : previous(gs_hlod::quality_set_test_allocation_size_max(p_limit))
	{
	}
	~HlodQualityAllocationLimit() { gs_hlod::quality_set_test_allocation_size_max(previous); }
};
struct HlodQualityResourceLimit {
	gs_hlod::QualityResourceLimits previous;
	explicit HlodQualityResourceLimit(const gs_hlod::QualityResourceLimits &p_limits)
	        : previous(gs_hlod::quality_set_test_resource_limits(p_limits))
	{
	}
	~HlodQualityResourceLimit() { gs_hlod::quality_set_test_resource_limits(previous); }
};
} // namespace TestGaussianSplatHlod

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][HLODQuality] rounded size admission rejects before allocation and "
          "publication")
{
	using namespace TestGaussianSplatHlod;
	using namespace gs_hlod;
	// No large allocation: exercise rounded capacity and header addition for a simulated
	// 32-bit size_t, including the review's actual 9002x9002 QualityPixel domain.
	for (uint64_t header : {16u, 32u}) {
		CHECK(quality_allocation_fits(0u, 32u, 0u, header));
		CHECK(quality_allocation_fits(uint64_t(1) << 31u, 1u, UINT32_MAX, header));
		CHECK_FALSE(quality_allocation_fits((uint64_t(1) << 31u) + 1u, 1u, UINT32_MAX, header));
		CHECK_FALSE(quality_allocation_fits(uint64_t(1) << 31u, 1u, (uint64_t(1) << 31u) + header - 1u, header));
		CHECK(quality_allocation_fits(uint64_t(1) << 31u, 1u, (uint64_t(1) << 31u) + header, header));
		CHECK_FALSE(quality_allocation_fits(9002u * 9002u, sizeof(QualityPixel), UINT32_MAX, header));
		for (uint64_t bytes : {uint64_t(sizeof(uint32_t)), uint64_t(sizeof(Gaussian)), uint64_t(sizeof(Vector3)),
		                       uint64_t(sizeof(QualityProjected)), uint64_t(sizeof(QualityPixel)),
		                       uint64_t(sizeof(QualityLeafShare)), uint64_t(sizeof(QualityOrder))}) {
			const uint64_t last = (uint64_t(1) << 31u) / bytes;
			CHECK(quality_allocation_fits(last, bytes, UINT32_MAX, header));
			CHECK_FALSE(quality_allocation_fits(last + 1u, bytes, UINT32_MAX, header));
		}
	}
	CHECK_FALSE(quality_allocation_fits(UINT64_MAX, 2u, UINT64_MAX, 16u));
	CHECK_FALSE(quality_allocation_fits(uint64_t(INT64_MAX) + 1u, 1u, UINT64_MAX, 16u));
	CHECK_FALSE(quality_allocation_fits(uint64_t(INT64_MAX), 3u, UINT64_MAX, 16u));
	CHECK_FALSE(quality_allocation_fits(1u, 0u, UINT64_MAX, 16u));
	CHECK(quality_allocation_header_bytes() >= 2u * sizeof(uint64_t));

	Gaussian g = hlod_quality_gaussian();
	g.scale = Vector3(1, 1, 1);
	g.opacity = 0.99f;
	const Gaussian before = g;
	const SplatSpan one = {&g, nullptr, 1u, 0u};
	QualityScratch scratch;
	QualityViewResult domain;
	Error image_error;
	{
		// This real 9x9 image is only 2592 raw bytes, but its rounded allocation plus
		// header exceeds 4095. A broken guard allocates only 4 KiB plus header in this control.
		HlodQualityAllocationLimit limit(4095u);
		ERR_PRINT_OFF;
		image_error = quality_compare_view(one, one, one, 0u, 1.0, 0u, scratch, domain);
		ERR_PRINT_ON;
	}
	CHECK(image_error == ERR_OUT_OF_MEMORY);
	CHECK(scratch.reference_image.is_empty());
	CHECK(domain.width == 0u);
	CHECK(memcmp(&g, &before, sizeof(Gaussian)) == 0);
	// Same actual geometry succeeds without the simulated admission limit.
	if (quality_compare_view(one, one, one, 0u, 1.0, 0u, scratch, domain) != OK) {
		FAIL("small native image control");
		return;
	}
	CHECK(domain.width == 9u);
	CHECK(domain.height == 9u);

	LocalVector<Gaussian> original;
	original.push_back(hlod_quality_gaussian());
	Ref<GaussianSplatWorld> world = hlod_make_world(original);
	if (world->test_bake_hlod_quality() != OK || !world->has_hlod_tree() || world->get_gaussian_data().is_null()) {
		FAIL("existing tree control");
		return;
	}
	const Ref<GaussianData> old_data = world->get_gaussian_data();
	const uint64_t revision = old_data->get_content_revision();
	const AABB old_bounds = world->get_bounds();
	const GaussianSplatHlodTree old_tree = world->get_hlod_tree();
	const int old_chunks = world->get_chunk_count();
	Error error;
	{
		HlodQualityAllocationLimit limit(1u); // first new node-range vector, no huge fixture
		ERR_PRINT_OFF;
		error = world->test_bake_hlod_quality();
		ERR_PRINT_ON;
	}
	CHECK(error == ERR_OUT_OF_MEMORY);
	CHECK(world->get_gaussian_data() == old_data);
	CHECK(old_data->get_content_revision() == revision);
	CHECK(world->get_bounds() == old_bounds);
	CHECK(world->get_chunk_count() == old_chunks);
	if (!world->has_hlod_tree() || world->get_hlod_tree().nodes.size() != old_tree.nodes.size()) {
		FAIL("tree retained after allocation admission failure");
		return;
	}
	CHECK(world->get_hlod_tree().bake_rule_version == old_tree.bake_rule_version);
	for (uint32_t i = 0; i < old_tree.nodes.size(); ++i) {
		CHECK(hlod_nodes_equal(world->get_hlod_tree().nodes[i], old_tree.nodes[i]));
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][HLODQuality] bounded metric memory and whole-view work admission")
{
	using namespace TestGaussianSplatHlod;
	using namespace gs_hlod;
	const QualityResourceLimits fixed;
	CHECK(fixed.image_payload_bytes == (uint64_t(1) << 26u));
	CHECK(fixed.scratch_peak_bytes == (uint64_t(1) << 28u));
	CHECK(fixed.node_work == (uint64_t(1) << 28u));
	CHECK(fixed.bake_work == (uint64_t(1) << 34u));
	const uint64_t empty[5] = {};
	uint64_t next[5] = {};
	next[3] = next[4] = (uint64_t(1) << 26u) / sizeof(QualityPixel);
	CHECK(quality_metric_memory_fits(empty, next, fixed));      // two 64 MiB images, no allocation
	CHECK_FALSE(quality_metric_memory_fits(next, next, fixed)); // four payloads plus headers > 256 MiB
	++next[3];
	CHECK_FALSE(quality_metric_memory_fits(empty, next, fixed)); // rounds to 128 MiB per image
	next[3] = next[4] = 0u;
	next[0] = next[1] = next[2] = (uint64_t(1) << 26u) / sizeof(QualityProjected) + 1u;
	CHECK_FALSE(quality_metric_memory_fits(empty, next, fixed)); // all three projections count
	uint64_t remaining = 17u;
	CHECK_FALSE(quality_charge_product(remaining, UINT64_MAX, 2u));
	CHECK(remaining == 17u);
	CHECK(quality_charge_product(remaining, 0u, UINT64_MAX));
	CHECK(quality_charge_product(remaining, 17u, 1u));
	CHECK(remaining == 0u);
	CHECK_FALSE(quality_charge_product(remaining, 1u, 1u));
	{
		QualityResourceLimits oversized{UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX};
		HlodQualityResourceLimit scoped(oversized);
		const QualityResourceLimits actual = quality_resource_limits();
		CHECK(actual.image_payload_bytes == fixed.image_payload_bytes);
		CHECK(actual.scratch_peak_bytes == fixed.scratch_peak_bytes);
		CHECK(actual.node_work == fixed.node_work);
		CHECK(actual.bake_work == fixed.bake_work);
	}

	Gaussian g = hlod_quality_gaussian();
	g.opacity = 0.0f; // one transparent pixel, but all three real projection arrays still exist
	const SplatSpan one = {&g, nullptr, 1u, 0u};
	QualityScratch scratch;
	QualityViewResult view;
	QualityResourceLimits limits;
	uint64_t rounded_projection = 1u;
	while (rounded_projection < sizeof(QualityProjected)) {
		rounded_projection *= 2u;
	}
	const uint64_t one_owner =
	        3u * rounded_projection + 2u * sizeof(QualityPixel) + 5u * quality_allocation_header_bytes();
	for (bool admitted : {false, true}) {
		limits.scratch_peak_bytes = one_owner - (admitted ? 0u : 1u);
		HlodQualityResourceLimit scoped(limits);
		ERR_PRINT_OFF;
		const Error error = quality_compare_view(one, one, one, 0u, 1.0, 0u, scratch, view);
		ERR_PRINT_ON;
		CHECK(error == (admitted ? OK : ERR_OUT_OF_MEMORY));
		if (!admitted) {
			CHECK(scratch.reference_image.is_empty());
			CHECK(scratch.candidate_image.is_empty());
			CHECK(view.width == 0u);
			// A failed projection/image admission may retain projections. Start the
			// independent exact-fit control empty, not with an uncharged retained owner.
			scratch = QualityScratch();
		}
	}
	if (view.width != 1u || view.height != 1u || scratch.reference_image.size() != 1) {
		FAIL("actual exact-fit memory control");
		return;
	}
	CHECK(view.work_units == 15u);
	QualityScratch alias = scratch; // force real same-size COW writes in the next admitted call
	for (bool admitted : {false, true}) {
		limits.scratch_peak_bytes = 2u * one_owner - (admitted ? 0u : 1u);
		HlodQualityResourceLimit scoped(limits);
		ERR_PRINT_OFF;
		const Error error = quality_compare_view(one, one, one, 0u, 1.0, 0u, scratch, view);
		ERR_PRINT_ON;
		CHECK(error == (admitted ? OK : ERR_OUT_OF_MEMORY));
	}
	if (alias.reference_image.size() != 1 || scratch.reference_image.size() != 1) {
		FAIL("COW owners retained");
		return;
	}
	CHECK(alias.reference_image.ptr() != scratch.reference_image.ptr());
	CHECK(alias.reference_image[0].rgba[3] == 0.0);
	for (bool admitted : {false, true}) {
		QualityScratch fresh;
		QualityResourceLimits image_limits;
		image_limits.image_payload_bytes = sizeof(QualityPixel) - (admitted ? 0u : 1u);
		HlodQualityResourceLimit scoped(image_limits);
		ERR_PRINT_OFF;
		const Error error = quality_compare_view(one, one, one, 0u, 1.0, 0u, fresh, view);
		ERR_PRINT_ON;
		CHECK(error == (admitted ? OK : ERR_OUT_OF_MEMORY));
		if (!admitted) {
			CHECK(fresh.reference_image.is_empty());
			CHECK(fresh.candidate_image.is_empty());
		}
	}

	// No raster/image mutation is allowed until the entire view, not just 15P,
	// is reserved. Independent rectangle area for this centred isotropic splat.
	g.opacity = 0.5f;
	g.position = Vector3();
	g.scale = Vector3(0.25f, 0.25f, 0.25f);
	const double radius = std::sqrt(2.0 * std::log(255.0 * double(g.opacity)) * (double(g.scale.x) * g.scale.x + 0.3));
	const uint64_t edge = uint64_t(2.0 * std::ceil(radius));
	const uint64_t work = 18u * edge * edge; // 15P + one full rectangle in each of three spans
	for (bool admitted : {false, true}) {
		QualityScratch fresh;
		QualityResourceLimits work_limits;
		work_limits.node_work = work - (admitted ? 0u : 1u);
		HlodQualityResourceLimit scoped(work_limits);
		ERR_PRINT_OFF;
		const Error error = quality_compare_view(one, one, one, 0u, 1.0, 0u, fresh, view);
		ERR_PRINT_ON;
		CHECK(error == (admitted ? OK : ERR_PARAMETER_RANGE_ERROR));
		if (admitted) {
			CHECK(view.work_units == work);
		} else {
			CHECK(fresh.reference_image.is_empty());
			CHECK(fresh.candidate_image.is_empty());
			CHECK(view.width == 0u);
		}
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][HLODQuality] rule 3 scores every tau band and decides on the geometric mean")
{
	using namespace TestGaussianSplatHlod;
	using namespace gs_hlod;
	CHECK(kQualityTauCount == 3u);
	CHECK(kQualityTau[0] == 1.0);
	CHECK(kQualityTau[1] == 2.0);
	CHECK(kQualityTau[2] == 4.0);
	CHECK(kQualityBakeRuleVersion == 7u); // #1741: 7 (3 before; numbers are never reused)
	Gaussian a = hlod_quality_gaussian();
	Gaussian b = hlod_quality_gaussian();
	b.position += Vector3(1.0f, 0.5f, 0);
	const SplatSpan one = {&a, nullptr, 1u, 0u};
	const SplatSpan changed = {&b, nullptr, 1u, 0u};
	QualityScratch scratch;
	QualityBandResult band;
	// Both candidates equal the reference: only the floor remains, and merged wins the tie.
	if (quality_compare_band(one, one, one, 0u, 0.25, scratch, band) != OK) {
		FAIL("zero-error band");
		return;
	}
	CHECK(band.use_merged);
	CHECK(band.merged_error == float(kQualityErrorFloor));
	CHECK(band.selected_error == float(kQualityErrorFloor));
	for (bool merged_wins : {false, true}) {
		const SplatSpan reference = merged_wins ? one : changed;
		if (quality_compare_band(reference, one, changed, 0u, 0.25, scratch, band) != OK) {
			FAIL("band metric");
			return;
		}
		double merged_log = 0, selected_log = 0;
		for (uint32_t t = 0; t < kQualityTauCount; ++t) {
			// Each tau is exactly the single-pitch metric at eps / tau, not a rescaled copy.
			QualityResult single;
			if (quality_compare(reference, one, changed, 0u, 0.25 / kQualityTau[t], scratch, single) != OK) {
				FAIL("single tau metric");
				return;
			}
			CHECK(band.taus[t].merged_error == single.merged_error);
			CHECK(band.taus[t].selected_error == single.selected_error);
			for (uint32_t v = 0; v < kQualityViewCount; ++v) {
				CHECK(band.taus[t].views[v].merged_mse == single.views[v].merged_mse);
				CHECK(band.taus[t].views[v].selected_mse == single.views[v].selected_mse);
			}
			merged_log += std::log(std::max(double(single.merged_error), kQualityErrorFloor));
			selected_log += std::log(std::max(double(single.selected_error), kQualityErrorFloor));
		}
		CHECK(band.merged_error == float(std::exp(merged_log / 3.0)));
		CHECK(band.selected_error == float(std::exp(selected_log / 3.0)));
		CHECK(band.use_merged == merged_wins);
		CHECK(band.use_merged == quality_prefer_merged(band.merged_error, band.selected_error));
	}
	// One node raster budget covers all taus; the bake budget is debited per complete view.
	Gaussian transparent = hlod_quality_gaussian();
	transparent.opacity = 0.0f;
	const SplatSpan zero = {&transparent, nullptr, 1u, 0u};
	const uint64_t band_work = uint64_t(kQualityTauCount) * kQualityViewCount * 15u;
	for (bool admitted : {false, true}) {
		QualityResourceLimits limits;
		limits.node_work = band_work - (admitted ? 0u : 1u);
		HlodQualityResourceLimit scoped(limits);
		uint64_t bake_remaining = 2u * band_work;
		ERR_PRINT_OFF;
		const Error error = quality_compare_band(zero, zero, zero, 0u, 1.0, scratch, band, &bake_remaining);
		ERR_PRINT_ON;
		CHECK(error == (admitted ? OK : ERR_PARAMETER_RANGE_ERROR));
		if (admitted) {
			CHECK(bake_remaining == band_work);
		}
	}
	CHECK(quality_compare_band(zero, zero, zero, 0u, 0.0, scratch, band) == ERR_INVALID_DATA);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][HLODQuality] raster budgets persist across views and baked nodes")
{
	using namespace TestGaussianSplatHlod;
	using namespace gs_hlod;
	Gaussian g = hlod_quality_gaussian();
	g.opacity = 0.0f;
	const SplatSpan one = {&g, nullptr, 1u, 0u};
	QualityScratch scratch;
	QualityResult result;
	const uint64_t node_work = 22u * 15u;
	for (bool admitted : {false, true}) {
		QualityResourceLimits limits;
		limits.node_work = node_work - (admitted ? 0u : 1u);
		HlodQualityResourceLimit scoped(limits);
		ERR_PRINT_OFF;
		const Error error = quality_compare(one, one, one, 0u, 1.0, scratch, result);
		ERR_PRINT_ON;
		CHECK(error == (admitted ? OK : ERR_PARAMETER_RANGE_ERROR));
	}
	uint64_t bake_remaining = 2u * node_work - 1u;
	CHECK(quality_compare(one, one, one, 0u, 1.0, scratch, result, &bake_remaining) == OK);
	CHECK(bake_remaining == node_work - 1u);
	ERR_PRINT_OFF;
	const Error second = quality_compare(one, one, one, 0u, 1.0, scratch, result, &bake_remaining);
	ERR_PRINT_ON;
	CHECK(second == ERR_PARAMETER_RANGE_ERROR);
	CHECK(bake_remaining == 14u); // 21 further complete views, never a partial-view debit

	// Exercise the actual bake loop, rather than only the direct comparison seam.
	LocalVector<Gaussian> source;
	source.resize(64u);
	for (Gaussian &entry : source) {
		entry = g;
		entry.position = Vector3(1, 1, 1);
	}
	BakeInput input;
	input.gaussians = source.ptr();
	input.count = source.size();
	BakeParams params;
	params.mode = BakeParams::QUALITY_SELECTION;
	params.leaf_max_splats = 4u;
	BakeResult baseline;
	String reason;
	Error code = ERR_BUG;
	if (!bake_world(input, params, baseline, &reason, &code)) {
		FAIL(reason.utf8().get_data());
		return;
	}
	uint64_t interiors = 0;
	for (const auto &node : baseline.tree.nodes) {
		interiors += node.child_count != 0u;
	}
	if (interiors < 2u) {
		FAIL("multiple real interior nodes required");
		return;
	}
	for (bool admitted : {false, true}) {
		QualityResourceLimits limits;
		// The baker scores every tau of the rule-3 band under one node budget.
		limits.node_work = uint64_t(kQualityTauCount) * node_work;
		limits.bake_work = interiors * uint64_t(kQualityTauCount) * node_work - (admitted ? 0u : 1u);
		HlodQualityResourceLimit scoped(limits);
		BakeResult trial;
		code = OK; // bake_world reports an error only on failure.
		ERR_PRINT_OFF;
		const bool built = bake_world(input, params, trial, &reason, &code);
		ERR_PRINT_ON;
		CHECK(built == admitted);
		CHECK(code == (admitted ? OK : ERR_PARAMETER_RANGE_ERROR));
		if (admitted) {
			if (trial.tree.nodes.size() != baseline.tree.nodes.size()) {
				FAIL("budget-admitted bake preserves exact nodes");
				return;
			}
			for (uint32_t i = 0; i < baseline.tree.nodes.size(); ++i) {
				CHECK(hlod_nodes_equal(trial.tree.nodes[i], baseline.tree.nodes[i]));
			}
		}
	}
	// Public default bake: over one 16,384-splat leaf, with a previously published
	// tree. A work failure must preserve that complete world, not publish partial nodes.
	source.resize(16385u);
	for (Gaussian &entry : source) {
		entry = g;
		entry.position = Vector3(1, 1, 1);
	}
	Ref<GaussianSplatWorld> world = hlod_make_world(source);
	if (world->test_bake_hlod_quality() != OK || !world->has_hlod_tree()) {
		FAIL("public work-budget control bake");
		return;
	}
	const Ref<GaussianData> before = world->get_gaussian_data();
	if (before.is_null()) {
		FAIL("public work-budget payload");
		return;
	}
	const uint64_t revision = before->get_content_revision();
	const GaussianSplatHlodTree tree_before = world->get_hlod_tree();
	const AABB bounds_before = world->get_bounds();
	const int chunks_before = world->get_chunk_count();
	QualityResourceLimits public_limits;
	public_limits.bake_work = node_work - 1u;
	Error public_error;
	{
		HlodQualityResourceLimit scoped(public_limits);
		ERR_PRINT_OFF;
		public_error = world->test_bake_hlod_quality();
		ERR_PRINT_ON;
	}
	CHECK(public_error == ERR_PARAMETER_RANGE_ERROR);
	CHECK(world->get_gaussian_data() == before);
	CHECK(before->get_content_revision() == revision);
	CHECK(world->get_bounds() == bounds_before);
	CHECK(world->get_chunk_count() == chunks_before);
	if (!world->has_hlod_tree() || world->get_hlod_tree().nodes.size() != tree_before.nodes.size()) {
		FAIL("work-budget rejection retains complete tree");
		return;
	}
	for (uint32_t i = 0; i < tree_before.nodes.size(); ++i) {
		CHECK(hlod_nodes_equal(world->get_hlod_tree().nodes[i], tree_before.nodes[i]));
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][HLODQuality] mixed outlier actual merge epsilon rejects before images")
{
	using namespace TestGaussianSplatHlod;
	using namespace gs_hlod;
	LocalVector<Gaussian> source;
	source.resize(16385u);
	for (Gaussian &g : source) {
		g = hlod_quality_gaussian();
		g.position = Vector3();
		g.opacity = 0.5f;
		g.scale = Vector3(1, 1, 1) * real_t(std::ldexp(7.0, -26));
	}
	source[0].scale = Vector3(0.25f, 0.125f, 0.0625f);
	const SplatSpan span = hlod_span(source);
	const double eps = std::ldexp(1.0, -22);
	MergeScratch count_scratch;
	Error code = ERR_BUG;
	CHECK(merged_count_at_eps(span, Vector3(), eps, count_scratch, &code) == 2u);
	CHECK(code == OK);
	InteriorBakeScratch merge_scratch;
	InteriorBakeResult merged;
	String reason;
	if (!bake_interior_node(&span, 1u, Vector3(), std::ldexp(1.0, -16), 0.0, InteriorBakeParams(), merge_scratch,
	                        merged, &reason, &code)) {
		FAIL(reason.utf8().get_data());
		return;
	}
	CHECK(merged.geometric_error == eps);
	CHECK(merged.payload.size() == 2u);
	QualityScratch scratch;
	QualityResult result;
	const SplatSpan selected = {source.ptr(), nullptr, 2u, 0u};
	ERR_PRINT_OFF;
	const Error metric_error =
	        quality_compare(span, merged.payload.span(), selected, 0u, merged.geometric_error, scratch, result);
	ERR_PRINT_ON;
	CHECK(metric_error == ERR_OUT_OF_MEMORY);
	CHECK(scratch.reference_image.is_empty());
	CHECK(scratch.candidate_image.is_empty());

	Ref<GaussianSplatWorld> world = hlod_make_world(source);
	const Ref<GaussianData> before_data = world->get_gaussian_data();
	const uint64_t before_revision = before_data->get_content_revision();
	const AABB before_bounds = world->get_bounds();
	const int before_chunks = world->get_chunk_count();
	ERR_PRINT_OFF;
	const Error public_error = world->test_bake_hlod_quality();
	ERR_PRINT_ON;
	CHECK(public_error == ERR_OUT_OF_MEMORY);
	CHECK(world->get_gaussian_data() == before_data);
	CHECK(before_data->get_content_revision() == before_revision);
	CHECK_FALSE(world->has_hlod_tree());
	CHECK(world->get_bounds() == before_bounds);
	CHECK(world->get_chunk_count() == before_chunks);
	if (before_data->get_count() != int(source.size())) {
		FAIL("complete source retained");
		return;
	}
	for (uint32_t i = 0; i < source.size(); ++i) {
		const Gaussian actual = before_data->get_gaussian(i);
		CHECK(memcmp(&actual, &source[i], sizeof(Gaussian)) == 0);
	}
#ifdef TOOLS_ENABLED
	// This geometry exceeds the quality image budget, not the canonical merge
	// domain. Normal import must still bake rule 1, preserving the source bytes.
	ResourceFormatSaverGaussianSplatWorld saver;
	ResourceFormatLoaderGaussianSplatWorld loader;
	Ref<ResourceImporterGSplatWorld> importer;
	importer.instantiate();
	HashMap<StringName, Variant> options;
	options[StringName(ResourceImporterGSplatWorld::OPTION_WORLD_FORMAT)] = int(ResourceImporterGSplatWorld::OUTPUT_FORMAT_STREAMABLE); // the case is about the old output
	const String path = hlod_temp_path("quality_outlier_source");
	const String output = hlod_temp_path("quality_outlier_destination");
	if (saver.save(world, path, 0u) != OK || saver.save(world, output, 0u) != OK) {
		FAIL("save immutable outlier import inputs");
		return;
	}
	const PackedByteArray bytes = hlod_read_file(path);
	Variant metadata;
	ERR_PRINT_OFF;
	const Error imported = importer->import(ResourceUID::INVALID_ID, path, output.get_basename(), options, nullptr,
	                                        nullptr, &metadata);
	ERR_PRINT_ON;
	CHECK(imported == OK);
	CHECK(hlod_read_file(path) == bytes);
	if (metadata.get_type() != Variant::DICTIONARY) {
		FAIL("canonical import metadata");
		return;
	}
	CHECK(String(Dictionary(metadata)["hlod_skip_reason"]).is_empty());
	Error loaded_error = ERR_BUG;
	Ref<GaussianSplatWorld> loaded = loader.load_resident(output, &loaded_error);
	if (loaded_error != OK || loaded.is_null() || !loaded->has_hlod_tree() || loaded->get_gaussian_data().is_null()) {
		FAIL("canonical import retains a complete baked world despite quality-only rejection");
		return;
	}
	CHECK(loaded->get_hlod_tree().bake_rule_version == gs_hlod::kBakeRuleVersion);
	if (loaded->get_gaussian_data()->get_count() != int(source.size())) {
		FAIL("canonical import retains every source leaf");
		return;
	}
	for (uint32_t i = 0; i < source.size(); ++i) {
		const Gaussian actual = loaded->get_gaussian_data()->get_gaussian(i);
		CHECK(memcmp(&actual, &source[i], sizeof(Gaussian)) == 0);
	}
	loaded.unref();
	DirAccess::remove_absolute(output);
	DirAccess::remove_absolute(path);
#endif
}

namespace TestGaussianSplatHlod {
struct HlodQualityWritableFailure {
	explicit HlodQualityWritableFailure(const char *p_site) { gs_hlod::quality_force_writable_failure_at(p_site); }
	~HlodQualityWritableFailure() { gs_hlod::quality_force_writable_failure_at(nullptr); }
};
template <typename T>
void hlod_quality_check_small_alias()
{
	Vector<T> owner;
	if (!gs_hlod::quality_resize_or_fail(owner, 1u, "quality alias control")) {
		FAIL("tiny alias control allocation");
		return;
	}
	Vector<T> alias = owner;
	const T *original = alias.ptr();
	if (!gs_hlod::quality_resize_or_fail(owner, 1u, "quality alias control")) {
		FAIL("actual same-size COW acquisition");
		return;
	}
	CHECK(owner.ptr() != original);
	CHECK(alias.ptr() == original);
	CHECK(alias.size() == 1);
	alias = owner;
	original = alias.ptr();
	HlodQualityWritableFailure forced("quality alias control");
	ERR_PRINT_OFF;
	const bool acquired = gs_hlod::quality_resize_or_fail(owner, 1u, "quality alias control");
	ERR_PRINT_ON;
	CHECK_FALSE(gs_hlod::quality_writable_failure_is_armed());
	CHECK_FALSE(acquired);
	CHECK(owner.is_empty());
	CHECK(alias.size() == 1);
	CHECK(alias.ptr() == original);
}
} // namespace TestGaussianSplatHlod

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][HLODCanonicalBake] quality admission cannot affect canonical SH0-4 bakes")
{
	using namespace TestGaussianSplatHlod;
	using namespace gs_hlod;
	for (uint32_t degree = 0; degree <= 4; ++degree) {
		for (GaussianDCEncoding encoding : {GAUSSIAN_DC_ENCODING_LEGACY_BIAS, GAUSSIAN_DC_ENCODING_LINEAR_RGB}) {
			LocalVector<Gaussian> splats;
			hlod_make_fixture(24, 8, splats);
			const uint32_t high = degree < 2 ? 0 : (degree + 1) * (degree + 1) - 4;
			LocalVector<Vector3> sh;
			sh.resize(splats.size() * high);
			for (Gaussian &g : splats) {
				g.render_meta = gaussian_set_dc_encoding(g.render_meta, encoding);
			}
			for (Vector3 &coefficient : sh) {
				coefficient = Vector3(0.015625f, -0.0078125f, 0.00390625f);
			}
			BakeInput input;
			input.gaussians = splats.ptr();
			input.count = splats.size();
			input.sh_high_order = sh.ptr();
			input.sh_high_order_count = high;
			input.sh_first_order_count = degree ? 3 : 0;
			BakeParams params;
			params.leaf_max_splats = 4;
			CHECK(params.mode == BakeParams::MERGE_ONLY);
			BakeResult result;
			String reason;
			Error error = OK;
			HlodQualityAllocationLimit limit(1); // No quality vector, image or descendant allocation is admissible.
			if (!bake_world(input, params, result, &reason, &error)) {
				FAIL(reason.utf8().get_data());
				return;
			}
			CHECK(result.tree.bake_rule_version == gs_hlod::kBakeRuleVersion);
			CHECK(result.tree.interior_splat_count > 0);
			for (const auto &node : result.tree.nodes) {
				CHECK((node.flags & kNodeFlagKindMask) == (node.child_count ? NODE_KIND_MERGED : NODE_KIND_LEAF));
				CHECK(node.error_chosen == 0.0f); // Rule 1 stores the original unmeasured sentinel.
				CHECK(node.error_rejected == 0.0f);
			}
			Ref<GaussianSplatWorld> world = hlod_make_world(splats);
			world->get_gaussian_data()->set_gaussian_payload(splats, sh, input.sh_first_order_count, high, false, false);
			if (world->bake_hlod() != OK || !world->has_hlod_tree()) {
				FAIL("public canonical bake entered quality admission");
				return;
			}
			CHECK(world->get_hlod_tree().bake_rule_version == gs_hlod::kBakeRuleVersion);
			const Ref<GaussianData> canonical = world->get_gaussian_data();
			ERR_PRINT_OFF;
			CHECK(world->test_bake_hlod_quality() == ERR_OUT_OF_MEMORY);
			ERR_PRINT_ON;
			CHECK(world->get_gaussian_data() == canonical);
			CHECK(world->get_hlod_tree().bake_rule_version == gs_hlod::kBakeRuleVersion);
		}
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][HLODQuality] checked writable COW acquisition fails closed")
{
	using namespace TestGaussianSplatHlod;
	using namespace gs_hlod;
	// The wrapper covers every quality-owned Vector element type. These are real
	// successful tiny COW forks; failures below inject only the acquisition result,
	// taking its real null-check branch without exhausting the process allocator.
	hlod_quality_check_small_alias<uint32_t>();
	hlod_quality_check_small_alias<Gaussian>();
	hlod_quality_check_small_alias<Vector3>();
	hlod_quality_check_small_alias<QualityProjected>();
	hlod_quality_check_small_alias<QualityPixel>();
	hlod_quality_check_small_alias<QualityLeafShare>();
	hlod_quality_check_small_alias<QualityOrder>();

	Gaussian g = hlod_quality_gaussian();
	const SplatSpan one = {&g, nullptr, 1u, 0u};
	QualityScratch seed;
	QualityViewResult view;
	if (quality_compare_view(one, one, one, 0u, 1.0, 0u, seed, view) != OK) {
		FAIL("seed real projection/image aliases");
		return;
	}
	const char *sites[] = {"gs_hlod::quality projected_reference", "gs_hlod::quality projected_merged",
	                       "gs_hlod::quality projected_selected", "gs_hlod::quality reference_image",
	                       "gs_hlod::quality candidate_image"};
	const Vector<QualityPixel> saved_image = seed.reference_image;
	for (uint32_t i = 0; i < 5u; ++i) {
		INFO(sites[i]);
		QualityScratch scratch = seed;
		HlodQualityWritableFailure forced(sites[i]);
		ERR_PRINT_OFF;
		const Error error = quality_compare_view(one, one, one, 0u, 1.0, 0u, scratch, view);
		ERR_PRINT_ON;
		CHECK_FALSE(quality_writable_failure_is_armed());
		CHECK(error == ERR_OUT_OF_MEMORY);
		CHECK(view.width == 0u); // no completed result published
		if (i < 3u) {
			CHECK(scratch.projected[i].is_empty());
		} else if (i == 3u) {
			CHECK(scratch.reference_image.is_empty());
		} else {
			CHECK(scratch.candidate_image.is_empty());
		}
		CHECK(seed.reference_image.ptr() == saved_image.ptr());
		CHECK(seed.reference_image.size() == saved_image.size());
		for (const auto &projected : seed.projected) {
			CHECK(projected.size() == 1);
		}
	}

	// Exercise the selection callers too: shares and order are copyable retained
	// scratch, whereas newly created payload buffers are still covered by the wrapper.
	GaussianSplatHlodTree tree;
	tree.nodes.resize(2u);
	Vector<uint32_t> leaves;
	if (leaves.resize(2) != OK) {
		FAIL("tiny selection leaf ids");
		return;
	}
	for (uint32_t i = 0; i < 2u; ++i) {
		leaves.write[i] = i;
		tree.nodes[i].payload_first = i;
		tree.nodes[i].payload_count = 1u;
	}
	Gaussian source[2] = {g, g};
	const SplatSpan two = {source, nullptr, 2u, 0u};
	const double center[3] = {};
	QualityPayload payload;
	QualityScratch selected_seed;
	if (quality_select(tree, leaves, 0u, 2u, two, 1u, center, selected_seed, payload) != OK) {
		FAIL("seed real selection aliases");
		return;
	}
	for (const char *site : {"gs_hlod::quality leaf_shares", "gs_hlod::quality selected_order"}) {
		INFO(site);
		QualityScratch scratch = selected_seed;
		HlodQualityWritableFailure forced(site);
		ERR_PRINT_OFF;
		const Error error = quality_select(tree, leaves, 0u, 2u, two, 1u, center, scratch, payload);
		ERR_PRINT_ON;
		CHECK_FALSE(quality_writable_failure_is_armed());
		CHECK(error == ERR_OUT_OF_MEMORY);
		CHECK(payload.gaussians.is_empty());
		CHECK(payload.sh.is_empty());
		CHECK(selected_seed.shares.size() == 2);
		CHECK(selected_seed.order.size() == 1);
	}
}

namespace TestGaussianSplatHlod {
inline Dictionary hlod_offline_limits(const String &p_cancel)
{
	Dictionary d;
	d["job_wall_seconds"] = 30;
	d["batch_wall_seconds"] = 60;
	d["cancel_and_drain_seconds"] = 5;
	d["process_private_bytes"] = int64_t(2) << 30;
	d["minimum_free_host_physical_and_commit_bytes"] = 1;
	d["minimum_free_output_volume_bytes"] = 1;
	d["max_source_bytes"] = int64_t(1) << 27;
	d["max_input_splats"] = 32768;
	d["max_prepared_splats"] = 65536;
	d["max_nodes"] = 256;
	d["max_output_bytes"] = int64_t(1) << 27;
	d["max_scratch_bytes"] = int64_t(1) << 30;
	d["concurrent_jobs"] = 1;
	d["pending_jobs"] = 0;
	d["bake_workers"] = 1;
	d["image_payload_bytes"] = int64_t(1) << 26;
	d["metric_scratch_peak_bytes"] = int64_t(1) << 28;
	d["node_work"] = int64_t(1) << 28;
	d["bake_work"] = int64_t(1) << 34;
	d["cancel_path"] = p_cancel;
	return d;
}
} // namespace TestGaussianSplatHlod

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][HLODOffline] admission refuses absent limits and preserves the source")
{
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> g;
	hlod_make_fixture(8u, 0u, g);
	Ref<GaussianSplatWorld> world = hlod_make_world(g);
	const Ref<GaussianData> original = world->get_gaussian_data();
	const String candidate = hlod_temp_path("offline_refused");
	const Dictionary valid = hlod_offline_limits(candidate + ".cancel");
	const Array keys = valid.keys();
	for (int i = 0; i < keys.size(); ++i) {
		Dictionary incomplete = valid.duplicate();
		incomplete.erase(keys[i]);
		const Dictionary report = world->bake_hlod_offline(incomplete, candidate);
		CHECK(int(report["error"]) == ERR_INVALID_PARAMETER);
		CHECK_FALSE(FileAccess::exists(candidate));
		CHECK(world->get_gaussian_data() == original);
		CHECK_FALSE(world->has_hlod_tree());
	}
	for (double invalid :
	     {0.0, -1.0, 0.5, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()}) {
		Dictionary limits = valid.duplicate();
		limits["job_wall_seconds"] = invalid;
		CHECK(int(world->bake_hlod_offline(limits, candidate)["error"]) == ERR_INVALID_PARAMETER);
	}
	Dictionary limits = valid.duplicate();
	limits["max_scratch_bytes"] = 1;
	CHECK(int(world->bake_hlod_offline(limits, candidate)["error"]) == ERR_OUT_OF_MEMORY);
	limits = valid.duplicate();
	limits["max_input_splats"] = 7;
	CHECK(int(world->bake_hlod_offline(limits, candidate)["error"]) == ERR_OUT_OF_MEMORY);
	limits = valid.duplicate();
	limits["max_output_bytes"] = 1;
	ERR_PRINT_OFF;
	CHECK(int(world->bake_hlod_offline(limits, candidate)["error"]) == ERR_OUT_OF_MEMORY);
	ERR_PRINT_ON;
	CHECK_FALSE(FileAccess::exists(candidate));
	CHECK(world->get_gaussian_data() == original);
	CHECK_FALSE(world->has_hlod_tree());
	Ref<FileAccess> cancel = FileAccess::open(candidate + ".cancel", FileAccess::WRITE);
	if (cancel.is_null()) {
		FAIL("create owned cancellation sentinel");
		return;
	}
	cancel.unref();
	CHECK(int(world->bake_hlod_offline(valid, candidate)["error"]) == ERR_SKIP);
	DirAccess::remove_absolute(candidate + ".cancel");
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][HLODOffline] explicit candidate preserves source and full SH0-4")
{
	using namespace TestGaussianSplatHlod;
	for (uint32_t degree = 0; degree <= 4; ++degree) {
		LocalVector<Gaussian> g;
		hlod_make_fixture(8u, 0u, g);
		const uint32_t high_count = degree > 1 ? (degree + 1) * (degree + 1) - 4 : 0;
		LocalVector<Vector3> high;
		high.resize(g.size() * high_count);
		for (uint32_t i = 0; i < high.size(); ++i) {
			high[i] = Vector3(float(i) / 1024.0f, -0.125f, 0.25f);
		}
		Ref<GaussianData> data;
		data.instantiate();
		data->set_gaussian_payload(g, high, degree ? 3 : 0, high_count, false, false);
		Ref<GaussianSplatWorld> world;
		world.instantiate();
		world->set_gaussian_data(data);
		const String candidate = hlod_temp_path("offline_sh");
		const Dictionary limits = hlod_offline_limits(candidate + ".cancel");
		const Dictionary report = world->bake_hlod_offline(limits, candidate);
		if (int(report["error"]) != OK) {
			FAIL("explicit offline candidate should complete");
			return;
		}
		CHECK(world->get_gaussian_data() == data);
		CHECK_FALSE(world->has_hlod_tree());
		ResourceFormatLoaderGaussianSplatWorld loader;
		Error error = OK;
		Ref<GaussianSplatWorld> loaded = loader.load_resident(candidate, &error);
		if (error != OK || loaded.is_null()) {
			FAIL("strict reload of offline output");
			return;
		}
		CHECK(loaded->get_hlod_tree().bake_rule_version == gs_hlod::kQualityBakeRuleVersion);
		CHECK(loaded->get_splat_count() == g.size());
		CHECK(loaded->get_sh_degree() == degree);
		CHECK(loaded->get_sh_first_order_count() == (degree ? 3u : 0u));
		CHECK(loaded->get_sh_high_order_count() == high_count);
		const PackedByteArray bytes = hlod_read_file(candidate);
		CHECK(int(world->bake_hlod_offline(limits, candidate)["error"]) == ERR_INVALID_PARAMETER);
		CHECK(hlod_read_file(candidate) == bytes);
		loaded.unref();
		DirAccess::remove_absolute(candidate);
	}
}

TEST_CASE(
        "[GaussianSplatting][HLOD][HLODOffline] node cap stops before tree growth and expired jobs stop quality raster")
{
	using namespace TestGaussianSplatHlod;
	using namespace gs_hlod;
	LocalVector<Gaussian> g;
	hlod_make_fixture(kMaxNodeSplats + 1u, 0u, g);
	Ref<GaussianSplatWorld> world = hlod_make_world(g);
	const Ref<GaussianData> original = world->get_gaussian_data();
	const String candidate = hlod_temp_path("offline_node_cap");
	Dictionary limits = hlod_offline_limits(candidate + ".cancel");
	limits["max_nodes"] = 1;
	ERR_PRINT_OFF;
	CHECK(int(world->bake_hlod_offline(limits, candidate)["error"]) == ERR_OUT_OF_MEMORY);
	ERR_PRINT_ON;
	CHECK_FALSE(world->has_hlod_tree());
	CHECK(world->get_gaussian_data() == original);
	CHECK_FALSE(FileAccess::exists(candidate));
	OfflineJob job;
	if (!job.configure(hlod_offline_limits(candidate + ".cancel")) || !job.reserve(1, 0, 0)) {
		FAIL("tiny reservation control");
		return;
	}
	job.deadline = 0;
	OfflineJobScope scope(job);
	if (!scope.acquired) {
		FAIL("single offline scope");
		return;
	}
	const Gaussian single = hlod_quality_gaussian();
	const SplatSpan span = {&single, nullptr, 1, 0};
	QualityScratch scratch;
	QualityViewResult result;
	CHECK(quality_compare_view(span, span, span, 0, 1.0, 0, scratch, result) == ERR_TIMEOUT);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][HLODOffline] cancellation during staged writes preserves source and "
          "restart")
{
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> g;
	hlod_make_fixture(8, 0, g);
	Ref<GaussianSplatWorld> world = hlod_make_world(g);
	const Ref<GaussianData> original = world->get_gaussian_data();
	const String candidate = hlod_temp_path("offline_cancel_write");
	const String last_good = hlod_temp_path("offline_last_good");
	if (world->save_to_file(last_good) != OK) {
		FAIL("save independent last-good package before cancellation");
		return;
	}
	const PackedByteArray last_good_bytes = hlod_read_file(last_good);
	String cancel_path = candidate + ".cancel";
	struct HookScope {
		HookScope(String *p_cancel)
		{
			ResourceFormatSaverGaussianSplatWorld::offline_write_test_userdata = p_cancel;
			ResourceFormatSaverGaussianSplatWorld::offline_write_test_hook = [](void *p_data) {
				// The writer calls this only after actual payload bytes reached its temp file.
				const String &path = *static_cast<String *>(p_data);
				Ref<FileAccess> cancel = FileAccess::open(path, FileAccess::WRITE);
				CHECK(cancel.is_valid());
			};
		}
		~HookScope()
		{
			ResourceFormatSaverGaussianSplatWorld::offline_write_test_hook = nullptr;
			ResourceFormatSaverGaussianSplatWorld::offline_write_test_userdata = nullptr;
		}
	};
	{
		HookScope hook(&cancel_path);
		CHECK(int(world->bake_hlod_offline(hlod_offline_limits(cancel_path), candidate)["error"]) == ERR_SKIP);
	}
	CHECK(FileAccess::exists(cancel_path));
	CHECK_FALSE(FileAccess::exists(candidate));
	CHECK(world->get_gaussian_data() == original);
	CHECK_FALSE(world->has_hlod_tree());
	CHECK(hlod_read_file(last_good) == last_good_bytes);
	DirAccess::remove_absolute(cancel_path);
	const String fresh = hlod_temp_path("offline_fresh_restart");
	CHECK(int(world->bake_hlod_offline(hlod_offline_limits(fresh + ".cancel"), fresh)["error"]) == OK);
	CHECK(FileAccess::exists(fresh));
	CHECK(hlod_read_file(last_good) == last_good_bytes);
	DirAccess::remove_absolute(fresh);
	DirAccess::remove_absolute(last_good);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] a streamable file loads with file-backed interiors and materialization makes the tree runtime-capturable (#1131)") {
	using namespace TestGaussianSplatHlod;
	LocalVector<Gaussian> g;
	hlod_make_fixture(24000u, 16000u, g);
	Ref<GaussianSplatWorld> world = hlod_make_world(g);
	if (world->bake_hlod() != OK || !world->has_hlod_tree() || world->get_hlod_tree().interior_splat_count == 0u) {
		FAIL("fixture must bake a tree with interior splats");
		return;
	}
	const uint32_t interior_count = world->get_hlod_tree().interior_splat_count;
	const String path = hlod_temp_path("engage_streamable");
	ResourceFormatSaverGaussianSplatWorld saver;
	if (saver.save(world, path) != OK) {
		FAIL("streamable save failed");
		return;
	}
	ResourceFormatLoaderGaussianSplatWorld loader;
	Error load_err = ERR_BUG;
	Ref<GaussianSplatWorld> loaded = loader.load(path, "", &load_err);
	if (load_err != OK || loaded.is_null() || !loaded->has_hlod_tree()) {
		FAIL("streamable load failed");
		DirAccess::remove_absolute(path);
		return;
	}
	// The streamable layout keeps the interiors on disk: the resident runtime cannot take it as loaded.
	CHECK_FALSE(loaded->get_hlod_tree().interior_resident);
	Ref<GaussianSplatHlodRuntimeData> snapshot;
	String reason;
	CHECK(loaded->capture_hlod_runtime_snapshot(snapshot, reason) != OK);
	CHECK(reason == "hlod_requires_resident_complete_uninstanced_tree");
	// materialize_resident_gaussian_data() is the supported way to make the world resident.
	if (loaded->materialize_resident_gaussian_data() != OK) {
		FAIL("materialize failed");
		DirAccess::remove_absolute(path);
		return;
	}
	const GaussianSplatHlodTree &tree = loaded->get_hlod_tree();
	CHECK(tree.interior_resident);
	const GaussianSplatHlodTree &baked = world->get_hlod_tree();
	if (tree.interior_gaussians.size() != interior_count || baked.interior_gaussians.size() != interior_count) {
		FAIL("materialized interior size ", tree.interior_gaussians.size(), " != ", interior_count);
		DirAccess::remove_absolute(path);
		return;
	}
	// Interior payload equals the baked source bit-for-bit.
	bool same = true;
	for (uint32_t i = 0; same && i < interior_count; ++i) {
		same = memcmp(&tree.interior_gaussians[i], &baked.interior_gaussians[i], sizeof(Gaussian)) == 0;
	}
	CHECK(same);
	reason = String();
	const Error captured = loaded->capture_hlod_runtime_snapshot(snapshot, reason);
	CHECK_MESSAGE(captured == OK, reason.utf8().get_data());
	if (captured == OK && snapshot.is_valid()) {
		CHECK(snapshot->leaf_count == g.size());
		CHECK(snapshot->parent_count == interior_count);
		CHECK(snapshot->is_current());
	}
	DirAccess::remove_absolute(path);
}
