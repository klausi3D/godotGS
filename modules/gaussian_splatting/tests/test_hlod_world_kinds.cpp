extern "C" int test_hlod_world_kinds_cpp_force_link() { return 0; }
#include "test_macros.h"

#include <thread>
#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_asset.h"
#include "../core/gaussian_splat_hlod_runtime_data.h"
#include "../core/gaussian_splat_hlod_tree.h"
#include "../core/gaussian_splat_manager.h"
#include "../core/gaussian_splat_scene_director.h"
#include "../core/gaussian_splat_world.h"
#include "../core/gs_project_settings.h"
#include "../core/gs_world_transform_bake.h"
#include "../io/gaussian_splat_world_format.h"
#include "../io/gaussian_splat_world_io.h"
#include "../io/gs_world_rewrite.h"
#include "../lod/hlod_edit.h"
#include "../lod/hlod_resident_auto_tree.h"
#include "../lod/lod_config.h"
#include "../nodes/gaussian_splat_node_3d.h"
#include "../nodes/gaussian_splat_world_3d.h"
#include "../renderer/gaussian_splat_renderer.h"
#include "../renderer/hlod_node_pack.h"
#include "../renderer/hlod_world_placement.h"
#include "../renderer/quantization_config.h"
#ifdef TOOLS_ENABLED
#include "../editor/gaussian_world_transform_plugin.h"
#endif
#include "gs_test_present_target.h"
#include "gs_test_pump.h"
#include "gs_test_real_frame.h"
#include "core/config/project_settings.h"
#include "core/error/error_macros.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/resource_saver.h"
#include "core/math/random_pcg.h"
#include "core/os/os.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"
#include "servers/rendering/renderer_rd/storage_rd/render_data_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/render_scene_data_rd.h"

#include <algorithm>
#include <cmath>

// The two kinds of world only the chunk route took (deletion plan v2 steps 2.4 and 2.7): a world whose node has a
// non-uniform scale, a shear or a reflection (its transform is baked into the splats, core/gs_world_transform_bake.h), and
// a quantized world that mixes DC encodings (renderer/hlod_node_pack.h).
namespace TestHlodWorldKinds {

// The production SH basis, compiled from the shader include.
namespace ShaderSH {
using uint = uint32_t;
using std::min;
#define vec3 Vector3
#define GS_SH_OUT
#include "../shaders/includes/gs_sh_basis.glsl"
#undef GS_SH_OUT
#undef vec3
} // namespace ShaderSH

#define KIND_NEED(cond) \
	do { \
		if (!(cond)) { \
			FAIL("requirement failed: ", #cond); \
			return; \
		} \
	} while (0)

struct Mat {
	double m[3][3] = {};
};

static Mat mat_of(const Basis &p_basis) {
	Mat out;
	for (int r = 0; r < 3; ++r) {
		for (int c = 0; c < 3; ++c) { out.m[r][c] = p_basis[r][c]; }
	}
	return out;
}

static Mat operator*(const Mat &p_a, const Mat &p_b) {
	Mat out;
	for (int r = 0; r < 3; ++r) {
		for (int c = 0; c < 3; ++c) {
			for (int k = 0; k < 3; ++k) { out.m[r][c] += p_a.m[r][k] * p_b.m[k][c]; }
		}
	}
	return out;
}

static Mat transposed(const Mat &p_a) {
	Mat out;
	for (int r = 0; r < 3; ++r) {
		for (int c = 0; c < 3; ++c) { out.m[r][c] = p_a.m[c][r]; }
	}
	return out;
}

static double det(const Mat &p_a) {
	const double(&m)[3][3] = p_a.m;
	return m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
}

static Mat inverse(const Mat &p_a) {
	const double(&m)[3][3] = p_a.m;
	const double d = det(p_a);
	Mat out;
	for (int r = 0; r < 3; ++r) {
		for (int c = 0; c < 3; ++c) {
			const int a = (c + 1) % 3, b = (c + 2) % 3, e = (r + 1) % 3, f = (r + 2) % 3;
			out.m[r][c] = (m[a][e] * m[b][f] - m[a][f] * m[b][e]) / d;
		}
	}
	return out;
}

// The orthogonal matrix nearest to M, by Newton's iteration (the product uses an SVD).
static Mat nearest_orthogonal(const Mat &p_a) {
	Mat q = p_a;
	for (int i = 0; i < 60; ++i) {
		const Mat other = transposed(inverse(q));
		for (int r = 0; r < 3; ++r) {
			for (int c = 0; c < 3; ++c) { q.m[r][c] = 0.5 * (q.m[r][c] + other.m[r][c]); }
		}
	}
	return q;
}

static Mat covariance(const Gaussian &p_g) {
	double x = p_g.rotation.x, y = p_g.rotation.y, z = p_g.rotation.z, w = p_g.rotation.w;
	const double n = std::sqrt(x * x + y * y + z * z + w * w);
	x /= n;
	y /= n;
	z /= n;
	w /= n;
	Mat r;
	r.m[0][0] = 1 - 2 * (y * y + z * z);
	r.m[0][1] = 2 * (x * y - w * z);
	r.m[0][2] = 2 * (x * z + w * y);
	r.m[1][0] = 2 * (x * y + w * z);
	r.m[1][1] = 1 - 2 * (x * x + z * z);
	r.m[1][2] = 2 * (y * z - w * x);
	r.m[2][0] = 2 * (x * z - w * y);
	r.m[2][1] = 2 * (y * z + w * x);
	r.m[2][2] = 1 - 2 * (x * x + y * y);
	Mat scaled;
	for (int i = 0; i < 3; ++i) {
		for (int c = 0; c < 3; ++c) { scaled.m[i][c] = r.m[i][c] * double(p_g.scale[c]) * double(p_g.scale[c]); }
	}
	return scaled * transposed(r);
}

static double difference(const Mat &p_a, const Mat &p_expected) { // relative, Frobenius
	double sum = 0.0, norm = 0.0;
	for (int r = 0; r < 3; ++r) {
		for (int c = 0; c < 3; ++c) {
			const double d = p_a.m[r][c] - p_expected.m[r][c];
			sum += d * d;
			norm += p_expected.m[r][c] * p_expected.m[r][c];
		}
	}
	return std::sqrt(sum / norm);
}

// Eigenvectors (columns) and values of a symmetric matrix by classical two-sided Jacobi: the expected splat is formed from
// its covariance, where the product never forms one.
static void eigen(Mat p_a, Mat &r_vectors, double r_values[3]) {
	r_vectors = mat_of(Basis());
	for (int step = 0; step < 100; ++step) {
		int p = 0, q = 1;
		if (std::abs(p_a.m[0][2]) > std::abs(p_a.m[p][q])) { q = 2; }
		if (std::abs(p_a.m[1][2]) > std::abs(p_a.m[p][q])) {
			p = 1;
			q = 2;
		}
		if (std::abs(p_a.m[p][q]) < 1.0e-300) { break; }
		const double angle = 0.5 * std::atan2(2.0 * p_a.m[p][q], p_a.m[p][p] - p_a.m[q][q]);
		Mat rotation = mat_of(Basis());
		rotation.m[p][p] = rotation.m[q][q] = std::cos(angle);
		rotation.m[p][q] = -std::sin(angle);
		rotation.m[q][p] = std::sin(angle);
		p_a = transposed(rotation) * p_a * rotation;
		r_vectors = r_vectors * rotation;
	}
	for (int i = 0; i < 3; ++i) { r_values[i] = p_a.m[i][i]; }
}

static const uint32_t FIRST = 3, HIGH_3 = 12, HIGH_4 = 21;

struct Splat {
	Gaussian g;
	Vector3 high[HIGH_4];
};

static double shade(const Splat &p_s, uint32_t p_high, int p_channel, const double p_dir[3]) {
	float basis[25];
	ShaderSH::gs_compute_real_sh_basis(Vector3(p_dir[0], p_dir[1], p_dir[2]), 4u, basis);
	double sum = 0.0;
	for (uint32_t k = 0; k < FIRST; ++k) { sum += double(p_s.g.sh_1[k][p_channel]) * basis[1 + k]; }
	for (uint32_t k = 0; k < p_high; ++k) { sum += double(p_s.high[k][p_channel]) * basis[4 + k]; }
	return sum;
}

static void mul(const Mat &p_m, const double p_v[3], double r_out[3]) {
	for (int r = 0; r < 3; ++r) { r_out[r] = p_m.m[r][0] * p_v[0] + p_m.m[r][1] * p_v[1] + p_m.m[r][2] * p_v[2]; }
}

// The transformed splat, formed another way than the product: geometry from the eigenvectors of M S M^T, SH by projecting
// the turned colour onto the shader's basis (5 Gauss-Legendre nodes by 16 azimuths, exact for the products of band <= 4).
static Splat expected_splat(const Splat &p_s, const Transform3D &p_t, uint32_t p_high) {
	const Mat m = mat_of(p_t.basis);
	Splat out = p_s;
	const double position[3] = { p_s.g.position.x, p_s.g.position.y, p_s.g.position.z };
	double moved[3];
	mul(m, position, moved);
	for (int a = 0; a < 3; ++a) { out.g.position[a] = real_t(moved[a] + double(p_t.origin[a])); }
	Mat axes;
	double values[3];
	eigen(m * covariance(p_s.g) * transposed(m), axes, values);
	if (det(axes) < 0.0) {
		for (int r = 0; r < 3; ++r) { axes.m[r][2] = -axes.m[r][2]; }
	}
	Basis basis;
	for (int r = 0; r < 3; ++r) {
		for (int c = 0; c < 3; ++c) { basis[r][c] = real_t(axes.m[r][c]); }
		out.g.scale[r] = real_t(std::sqrt(MAX(0.0, values[r])));
	}
	out.g.rotation = basis.get_rotation_quaternion();
	const Mat back = transposed(nearest_orthogonal(m));
	const double nodes[5] = { 0.0, 0.5384693101056831, -0.5384693101056831, 0.9061798459386640, -0.9061798459386640 };
	const double weights[5] = { 0.5688888888888889, 0.4786286704993665, 0.4786286704993665, 0.2369268850561891, 0.2369268850561891 };
	double sums[1 + FIRST + HIGH_4][3] = {};
	for (int n = 0; n < 5; ++n) {
		for (int k = 0; k < 16; ++k) {
			const double phi = Math::TAU * (k + 0.5) / 16.0, radius = std::sqrt(1.0 - nodes[n] * nodes[n]);
			const double dir[3] = { radius * std::cos(phi), radius * std::sin(phi), nodes[n] };
			double source[3];
			mul(back, dir, source);
			float basis_values[25];
			ShaderSH::gs_compute_real_sh_basis(Vector3(dir[0], dir[1], dir[2]), 4u, basis_values);
			for (int c = 0; c < 3; ++c) {
				const double value = shade(p_s, p_high, c, source) * weights[n] * Math::TAU / 16.0;
				for (uint32_t i = 1; i < 1 + FIRST + p_high; ++i) { sums[i][c] += value * basis_values[i]; }
			}
		}
	}
	for (int c = 0; c < 3; ++c) {
		for (uint32_t k = 0; k < FIRST; ++k) { out.g.sh_1[k][c] = real_t(sums[1 + k][c]); }
		for (uint32_t k = 0; k < p_high; ++k) { out.high[k][c] = real_t(sums[4 + k][c]); }
	}
	return out;
}

static Splat random_splat(RandomPCG &r_rng, float p_sh, float p_thin = 0.03f, float p_wide = 0.2f) {
	Splat s;
	const auto signed_unit = [&]() { return r_rng.random(-1.0f, 1.0f); };
	const auto signed_vector = [&]() {
		const float x = signed_unit(), y = signed_unit(), z = signed_unit();
		return Vector3(x, y, z);
	};
	s.g.position = signed_vector() * 0.7f;
	for (int a = 0; a < 3; ++a) { s.g.scale[a] = r_rng.random(p_thin, a == 2 ? MAX(p_thin, p_wide * 0.3f) : p_wide); }
	const Vector3 axis = (signed_vector() + Vector3(0.0f, 0.0f, 1.5f)).normalized();
	s.g.rotation = Quaternion(axis, r_rng.random(0.0f, 6.28f));
	s.g.opacity = r_rng.random(0.5f, 0.95f);
	const Vector3 dc = signed_vector() * 0.4f;
	s.g.sh_dc = Color(dc.x, dc.y, dc.z, 1.0f);
	s.g.normal = (signed_vector() + Vector3(0.0f, 0.0f, 1.3f)).normalized();
	s.g.render_meta = gaussian_set_dc_encoding(0u, GAUSSIAN_DC_ENCODING_LINEAR_RGB);
	for (Vector3 &term : s.g.sh_1) { term = signed_vector() * p_sh; }
	for (Vector3 &term : s.high) { term = signed_vector() * p_sh; }
	return s;
}

struct Named {
	const char *name;
	Transform3D transform;
	bool turns; // changes directions, so SH that is left alone is wrong
	bool stretches; // not the same in every direction, so a scale multiplied axis by axis is wrong
};

static Vector<Named> transforms() {
	const Basis turn(Vector3(0.3f, 1.0f, -0.4f).normalized(), 0.8f);
	Basis shear;
	shear[0][1] = 0.6f;
	shear[2][0] = -0.3f;
	Vector<Named> list;
	list.push_back({ "rotation and uniform scale", Transform3D(turn.scaled(Vector3(1.3f, 1.3f, 1.3f)), Vector3(0.4f, -2.0f, 3.0f)), true, false });
	list.push_back({ "non-uniform scale", Transform3D(Basis::from_scale(Vector3(1.0f, 1.9f, 0.6f)), Vector3(1.0f, 0.0f, 0.0f)), false, true });
	list.push_back({ "rotated non-uniform scale", Transform3D(turn * Basis::from_scale(Vector3(0.7f, 1.8f, 1.1f)), Vector3(0.0f, 2.0f, 0.0f)), true, true });
	list.push_back({ "shear", Transform3D(shear, Vector3()), false, true });
	list.push_back({ "mirror in x", Transform3D(Basis::from_scale(Vector3(-1.0f, 1.0f, 1.0f)), Vector3()), true, false });
	list.push_back({ "mirrored, sheared and stretched", Transform3D(turn * shear * Basis::from_scale(Vector3(1.4f, -0.8f, 1.0f)), Vector3(-3.0f, 0.5f, 0.25f)), true, true });
	return list;
}

static Ref<GaussianData> data_of(const LocalVector<Splat> &p_splats, uint32_t p_high) {
	LocalVector<Gaussian> gaussians;
	LocalVector<Vector3> high;
	for (const Splat &s : p_splats) {
		gaussians.push_back(s.g);
		for (uint32_t k = 0; k < p_high; ++k) { high.push_back(s.high[k]); }
	}
	Ref<GaussianData> data;
	data.instantiate();
	data->set_gaussian_payload(gaussians, high, FIRST, p_high, false, false);
	return data;
}

enum class Kind { RESIDENT, TREE, PAGED, STREAMED };

static Ref<GaussianSplatWorld> world_of(const Ref<GaussianData> &p_data, Kind p_kind, const String &p_path, const Dictionary &p_metadata = Dictionary()) {
	Ref<GaussianSplatWorld> world;
	world.instantiate();
	world->set_gaussian_data(p_data);
	if (!p_metadata.is_empty()) { world->set_metadata(p_metadata); }
	if (p_kind == Kind::RESIDENT) { return world; }
	if (p_kind != Kind::STREAMED && world->bake_hlod() != OK) { return Ref<GaussianSplatWorld>(); }
	if (p_kind == Kind::TREE) { return world; }
	if ((p_kind == Kind::PAGED ? world->save_hlod_paged(p_path) : ResourceSaver::save(world, p_path)) != OK) { return Ref<GaussianSplatWorld>(); }
	ResourceFormatLoaderGaussianSplatWorld loader;
	Error error = ERR_BUG;
	Ref<GaussianSplatWorld> loaded = loader.load(p_path, "", &error);
	return error == OK && loaded.is_valid() && !loaded->has_resident_gaussian_data() ? loaded : Ref<GaussianSplatWorld>();
}

struct TempFile {
	String path;
	explicit TempFile(const char *p_tag) :
			path(OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_kinds_%s_%d.gsplatworld", p_tag, int64_t(OS::get_singleton()->get_ticks_usec())))) {}
	~TempFile() {
		if (FileAccess::exists(path)) { DirAccess::remove_absolute(path); }
	}
};

TEST_CASE("[GaussianSplatting][HLOD] transform bake: covariance, centre, normal and SH of rotated anisotropic splats against an independent calculation") {
	RandomPCG rng(0x24c0u);
	double worst_covariance = 0.0, worst_volume = 0.0, worst_colour = 0.0, worst_reference = 0.0, worst_centre = 0.0;
	for (const Named &named : transforms()) {
		const Mat m = mat_of(named.transform.basis);
		const Mat q = nearest_orthogonal(m);
		gs_world_transform_bake::Map map;
		String reason;
		KIND_NEED(gs_world_transform_bake::make_map(named.transform, map, reason));
		for (int i = 0; i < 40; ++i) {
			// The last ten are needles and discs, up to 1 : 1000.
			const Splat source = random_splat(rng, 1.0f, i < 30 ? 0.03f : 0.0002f, 0.2f);
			for (uint32_t high : { 0u, 5u, HIGH_3, HIGH_4 }) {
				Splat baked = source;
				KIND_NEED(gs_world_transform_bake::apply(map, baked.g, baked.high, FIRST, high));
				const Mat expected = m * covariance(source.g) * transposed(m);
				worst_covariance = MAX(worst_covariance, difference(covariance(baked.g), expected));
				// The product of the scales sees an error of the thinnest axis, which the covariance hides.
				const double volume = std::abs(det(m)) * source.g.scale.x * source.g.scale.y * source.g.scale.z;
				worst_volume = MAX(worst_volume, std::abs(double(baked.g.scale.x) * baked.g.scale.y * baked.g.scale.z / volume - 1.0));
				const Splat other = expected_splat(source, named.transform, high);
				worst_centre = MAX(worst_centre, double((baked.g.position - other.g.position).length()));
				for (int k = 0; k < 12; ++k) {
					const float x = rng.random(-1.0f, 1.0f), y = rng.random(-1.0f, 1.0f), z = rng.random(-1.0f, 1.0f);
					const double length = std::sqrt(double(x) * x + double(y) * y + double(z) * z) + 1.0e-9;
					const double dir[3] = { x / length, y / length, z / length };
					double turned[3];
					mul(q, dir, turned);
					for (int c = 0; c < 3; ++c) {
						const double seen = shade(source, high, c, dir);
						worst_colour = MAX(worst_colour, std::abs(shade(baked, high, c, turned) - seen));
						worst_reference = MAX(worst_reference, std::abs(shade(other, high, c, turned) - seen));
					}
				}
				// The normal stays perpendicular to the surface: tangents move by M.
				const Vector3 tangent = source.g.normal.cross(Vector3(0.2f, 1.0f, 0.1f)).normalized();
				CHECK_MESSAGE(Math::abs(baked.g.normal.dot(named.transform.basis.xform(tangent))) < 1.0e-5f, String(named.name));
				CHECK(Math::is_equal_approx(baked.g.normal.length(), real_t(1.0)));
				CHECK(baked.g.opacity == source.g.opacity);
				CHECK(baked.g.sh_dc == source.g.sh_dc);
			}
		}
	}
	MESSAGE("largest errors: covariance ", worst_covariance, ", volume ", worst_volume, ", colour ", worst_colour, " (the test's reference ", worst_reference, "), centre ", worst_centre);
	CHECK(worst_covariance < 1.0e-6);
	CHECK(worst_volume < 1.0e-5);
	CHECK(worst_colour < 2.0e-5);
	CHECK(worst_reference < 2.0e-5);
	CHECK(worst_centre < 1.0e-6);
}

TEST_CASE("[GaussianSplatting][HLOD] transform bake: a mirror changes the sign of exactly the SH terms that are odd in its axis") {
	RandomPCG rng(7u);
	const Splat source = random_splat(rng, 1.0f);
	gs_world_transform_bake::Map map;
	String reason;
	KIND_NEED(gs_world_transform_bake::make_map(Transform3D(Basis::from_scale(Vector3(-1.0f, 1.0f, 1.0f)), Vector3()), map, reason));
	Splat baked = source;
	KIND_NEED(gs_world_transform_bake::apply(map, baked.g, baked.high, FIRST, HIGH_4));
	const int odd_in_x[] = { 3, 4, 7, 10, 13, 15, 16, 18, 21, 23 }; // read off gs_sh_basis.glsl
	for (int term = 1; term < 25; ++term) {
		const bool odd = std::find(std::begin(odd_in_x), std::end(odd_in_x), term) != std::end(odd_in_x);
		const Vector3 before = term < 4 ? source.g.sh_1[term - 1] : source.high[term - 4];
		const Vector3 after = term < 4 ? baked.g.sh_1[term - 1] : baked.high[term - 4];
		CHECK_MESSAGE((after - (odd ? -before : before)).length() < 1.0e-6f, "term ", term);
	}
	CHECK(baked.g.position.is_equal_approx(source.g.position * Vector3(-1, 1, 1)));
	CHECK(baked.g.normal.is_equal_approx(source.g.normal * Vector3(-1, 1, 1)));
}

TEST_CASE("[GaussianSplatting][HLOD] transform bake: every kind of world gives a world the HLOD route takes, with its bounds and metadata, and stays unchanged") {
	RandomPCG rng(0xb0dau);
	LocalVector<Splat> splats;
	for (int i = 0; i < 300; ++i) {
		splats.push_back(random_splat(rng, 0.5f));
		splats[i].g.opacity = 0.5f + 0.001f * float(i); // a splat's identity: the HLOD bake reorders the splats
	}
	// Islands are objects of their own: they move along with a transform an object can take, and are not there with another one.
	bool with_islands = false;
	SUBCASE("mirrored, sheared and stretched") {}
	SUBCASE("rotation and uniform scale, with islands") { with_islands = true; }
	const Transform3D transform = transforms()[with_islands ? 0 : 5].transform;
	Dictionary island, bounds, metadata;
	bounds["position"] = Vector3();
	bounds["size"] = Vector3(1, 1, 1);
	island["name"] = "rock";
	island["asset_path"] = "islands/rock.gsplatworld";
	island["bounds"] = bounds;
	Array rest;
	for (double v : { 1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0, 2.0, 3.0, 4.0 }) { rest.push_back(v); }
	island["rest_transform"] = rest;
	Array islands;
	islands.push_back(island);
	if (with_islands) { metadata["islands"] = islands; }
	metadata["note"] = "kept";
	for (Kind kind : { Kind::RESIDENT, Kind::TREE, Kind::PAGED, Kind::STREAMED }) {
		const int what = int(kind);
		const TempFile file("source");
		const Ref<GaussianSplatWorld> source = world_of(data_of(splats, HIGH_3), kind, file.path, metadata);
		KIND_NEED(source.is_valid());
		source->set_path_cache(file.path);
		String reason;
		const Ref<GaussianSplatWorld> baked = gs_world_transform_bake::bake(source, transform, uint64_t(1) << 31, reason);
		if (baked.is_null()) {
			FAIL("kind ", what, ": ", reason);
			continue;
		}
		CHECK(source->has_hlod_paged_source() == (kind == Kind::PAGED));
		CHECK(source->has_resident_gaussian_data() == (kind == Kind::RESIDENT || kind == Kind::TREE));
		const Array source_islands = source->get_metadata().get("islands", Array());
		KIND_NEED(source_islands.size() == (with_islands ? 1 : 0));
		if (with_islands) { CHECK(String(Dictionary(source_islands[0])["asset_path"]) == String("islands/rock.gsplatworld")); }
		Ref<GaussianSplatHlodRuntimeData> snapshot;
		CHECK_MESSAGE(baked->capture_hlod_runtime_snapshot(snapshot, reason) == OK, "kind ", what, ": ", reason);
		const Ref<GaussianData> data = baked->get_gaussian_data();
		KIND_NEED(data.is_valid());
		KIND_NEED(data->get_count() == int(splats.size()));
		const AABB box = baked->get_bounds().grow(1.0e-4f);
		double worst = 0.0;
		for (int i = 0; i < data->get_count(); ++i) {
			const Gaussian g = data->get_gaussian(i);
			const int id = int(Math::round((g.opacity - 0.5f) * 1000.0f));
			KIND_NEED(id >= 0 && id < int(splats.size()));
			const Splat expected = expected_splat(splats[id], transform, HIGH_3);
			const Mat c = covariance(expected.g);
			worst = MAX(worst, difference(covariance(g), c));
			CHECK_MESSAGE(g.position.distance_to(expected.g.position) < 2.0e-6f, "kind ", what, " splat ", id);
			for (int a = 0; a < 3; ++a) {
				const real_t reach = real_t(3.0 * std::sqrt(c.m[a][a]));
				CHECK_MESSAGE((expected.g.position[a] - reach >= box.position[a] && expected.g.position[a] + reach <= box.get_end()[a]), "kind ", what, " splat ", id, " leaves the bounds");
			}
		}
		CHECK_MESSAGE(worst < 1.0e-5, "kind ", what, ": covariance ", worst);
		const Dictionary kept = baked->get_metadata();
		CHECK(String(kept["note"]) == String("kept"));
		const Array kept_islands = kept.get("islands", Array());
		KIND_NEED(kept_islands.size() == (with_islands ? 1 : 0));
		if (!with_islands) { continue; }
		const Dictionary moved = kept_islands[0];
		CHECK(String(moved["asset_path"]) == file.path.get_base_dir().path_join("islands/rock.gsplatworld").simplify_path());
		const Array placed = moved["rest_transform"];
		KIND_NEED(placed.size() == 12);
		const Vector3 origin = transform.xform(Vector3(2, 3, 4));
		for (int a = 0; a < 3; ++a) {
			CHECK(Math::is_equal_approx(real_t(double(placed[9 + a])), origin[a]));
			CHECK(Math::is_equal_approx(real_t(double(placed[a])), transform.basis[0][a]));
		}
	}
}

TEST_CASE("[GaussianSplatting][HLOD] transform bake: what cannot be baked is refused with its reason, and no file is replaced") {
	RandomPCG rng(3u);
	LocalVector<Splat> splats;
	for (int i = 0; i < 20; ++i) { splats.push_back(random_splat(rng, 0.5f)); }
	const Ref<GaussianSplatWorld> world = world_of(data_of(splats, HIGH_3), Kind::RESIDENT, String());
	const Transform3D stretch(Basis::from_scale(Vector3(1, 2, 1)), Vector3());
	const uint64_t budget = uint64_t(1) << 30;
	const auto reason_of = [&](const Ref<GaussianSplatWorld> &p_world, const Transform3D &p_transform, uint64_t p_budget) {
		String reason;
		CHECK(gs_world_transform_bake::bake(p_world, p_transform, p_budget, reason).is_null());
		return reason;
	};
	CHECK(reason_of(world, Transform3D(Basis::from_scale(Vector3(1, 0, 1)), Vector3()), budget).contains("flatten"));
	CHECK(reason_of(world, Transform3D(Basis(), Vector3(Math::NaN, 0, 0)), budget).contains("not finite"));
	CHECK(reason_of(Ref<GaussianSplatWorld>(), stretch, budget).contains("no world"));
	CHECK(reason_of(world, stretch, 1024).contains("hlod_paged_materialize_ram_budget_mb"));
	const Basis turn(Vector3(0, 1, 0), 0.5f);
	const Ref<GaussianSplatWorld> partial = world_of(data_of(splats, 3), Kind::RESIDENT, String()); // three of the five terms of band 2
	CHECK(reason_of(partial, Transform3D(turn * stretch.basis, Vector3()), budget).contains("incomplete spherical harmonics band"));
	String reason;
	CHECK(gs_world_transform_bake::bake(world, stretch, budget, reason).is_valid());
	{
		// An island node takes one scale only, so a stretched island would be drawn wrong.
		Array islands;
		islands.push_back(Dictionary());
		Dictionary metadata;
		metadata["islands"] = islands;
		const Ref<GaussianSplatWorld> with_island = world_of(data_of(splats, HIGH_3), Kind::RESIDENT, String(), metadata);
		CHECK(reason_of(with_island, stretch, budget).contains("islands"));
		CHECK(reason_of(with_island, stretch, budget).contains("source data"));
		CHECK(reason_of(with_island, Transform3D(Basis::from_scale(Vector3(-1, 1, 1)), Vector3()), budget).contains("islands"));
		CHECK(gs_world_transform_bake::bake(with_island, transforms()[0].transform, budget, reason).is_valid());
	}

	const TempFile file("existing");
	KIND_NEED(world_of(data_of(splats, HIGH_3), Kind::PAGED, file.path).is_valid());
	const String before = FileAccess::get_sha256(file.path);
	ERR_PRINT_OFF;
	CHECK(GaussianSplatWorld3D::create_transformed_world(world, stretch, file.path).is_null());
	CHECK(GaussianSplatWorld3D::create_transformed_world(world, stretch, file.path + ".txt").is_null());
	ERR_PRINT_ON;
	CHECK(FileAccess::get_sha256(file.path) == before);
#ifdef TOOLS_ENABLED
	CHECK(GaussianWorldTransformInspectorPlugin::proposed_path("res://a/town.gsplatworld") == String("res://a/town_baked.gsplatworld"));
	CHECK(GaussianWorldTransformInspectorPlugin::proposed_path("res://level.tscn::GaussianSplatWorld_1") == String("res://world_baked.gsplatworld"));
	CHECK(GaussianWorldTransformInspectorPlugin::proposed_path(file.path) == String("res://world_baked.gsplatworld"));
#endif
}

// The baked world is one in memory, and the HLOD route takes such a world only up to a fixed size. A larger one must not be handed
// out: the node would give up its transform for a world that still disappears next to an object.
TEST_CASE("[GaussianSplatting][HLOD] transform bake: a world too large for the HLOD route's limit in memory is refused, and no budget is named for it") {
	const Transform3D stretch(Basis::from_scale(Vector3(1, 2, 1)), Vector3());
	const auto bake = [&](uint32_t p_count, uint32_t p_high, uint64_t p_budget, String &r_reason) {
		RandomPCG rng(11u);
		LocalVector<Gaussian> gaussians;
		gaussians.resize(p_count);
		for (uint32_t i = 0; i < p_count; ++i) {
			Gaussian g;
			g.position = Vector3(rng.randf() * 256.0f, rng.randf() * 3.0f, rng.randf() * 48.0f);
			g.scale = Vector3(0.02f, 0.02f, 0.01f);
			g.opacity = 0.9f;
			g.sh_dc = Color(rng.randf(), rng.randf(), rng.randf(), 1.0f);
			g.render_meta = gaussian_set_dc_encoding(0u, GAUSSIAN_DC_ENCODING_LINEAR_RGB);
			gaussians[i] = g;
		}
		Ref<GaussianData> data;
		data.instantiate();
		LocalVector<Vector3> sh;
		sh.resize(p_count * p_high);
		for (Vector3 &v : sh) { v = Vector3(0.01f, 0.0f, -0.01f); }
		data->set_gaussian_payload(gaussians, sh, p_high > 0 ? FIRST : 0, p_high, false, false);
		sh.reset();
		gaussians.reset();
		Ref<GaussianSplatWorld> world;
		world.instantiate();
		world->set_gaussian_data(data);
		data.unref();
		return gs_world_transform_bake::bake(world, stretch, p_budget, r_reason);
	};
	const uint64_t no_budget = uint64_t(1) << 40;
	String reason;
	{
		const Ref<GaussianSplatWorld> fits = bake(400000, 0, no_budget, reason);
		CHECK_MESSAGE(fits.is_valid(), reason);
		Ref<GaussianSplatHlodRuntimeData> snapshot;
		CHECK((fits.is_valid() && fits->capture_hlod_runtime_snapshot(snapshot, reason) == OK));
	}
	reason = String();
	CHECK(bake(700000, HIGH_3, no_budget, reason).is_null()); // only the finished tree shows that it is too large
	CHECK_MESSAGE((reason.contains("limit of 1024 MiB") && reason.contains("no setting raises") && reason.contains("file path")), reason);
	// Certain before the work: the budget of nothing at all is not reached.
	for (const uint32_t high : { 0u, uint32_t(HIGH_3) }) {
		reason = String();
		CHECK(bake(high ? 800000 : 950000, high, 0, reason).is_null());
		CHECK_MESSAGE((reason.contains("limit of 1024 MiB") && !reason.contains("Raise it")), "high-order SH ", high, ": ", reason);
	}
}

// Warnings printed while it lives.
struct CapturedWarnings : public ErrorHandlerList {
	String text, errors;
	static void capture(void *p_userdata, const char *, const char *, int, const char *p_error, const char *p_message, bool, ErrorHandlerType p_type) {
		if (p_type == ERR_HANDLER_WARNING) {
			static_cast<CapturedWarnings *>(p_userdata)->text += String::utf8(p_error ? p_error : "") + String::utf8(p_message ? p_message : "") + "\n";
		} else {
			static_cast<CapturedWarnings *>(p_userdata)->errors += String::utf8(p_error ? p_error : "") + String::utf8(p_message ? p_message : "") + "\n";
		}
	}
	CapturedWarnings() {
		errfunc = capture;
		userdata = this;
		add_error_handler(this);
	}
	~CapturedWarnings() { remove_error_handler(this); }
};

// Bakes every world on the disk that gets a file.
struct BakeOnDisk {
	explicit BakeOnDisk(bool p_on = true) { gs_world_transform_bake::set_in_memory_payload_bytes_for_test(p_on ? 0 : -1); }
	~BakeOnDisk() { gs_world_transform_bake::set_in_memory_payload_bytes_for_test(-1); }
};

// A world of any size is baked on the disk when it gets a file. The splats must come out as from the bake in memory.
TEST_CASE("[GaussianSplatting][HLOD] transform bake: on the disk every kind of world gives a package with the same splats as in memory, and leaves no temporary files") {
	const BakeOnDisk on_disk;
	RandomPCG rng(0xd15cu);
	LocalVector<Splat> splats;
	const int count = 20000; // more than one leaf
	for (int i = 0; i < count; ++i) {
		splats.push_back(random_splat(rng, 0.5f, 0.005f, 0.02f));
		splats[i].g.position *= 8.0f;
		splats[i].g.opacity = 0.2f + 0.00003f * float(i); // a splat's identity
		if (i % 3 == 0) { splats[i].g.render_meta = gaussian_set_dc_encoding(0u, GAUSSIAN_DC_ENCODING_LEGACY_BIAS); }
	}
	Dictionary metadata, region;
	Array regions;
	region["id"] = 1;
	region["name"] = "west";
	regions.push_back(region);
	metadata["regions"] = regions;
	const Transform3D transform = transforms()[5].transform;
	for (Kind kind : { Kind::RESIDENT, Kind::TREE, Kind::PAGED, Kind::STREAMED }) {
		const int what = int(kind);
		const TempFile file("disk_source"), output("disk_out");
		const Ref<GaussianSplatWorld> source = world_of(data_of(splats, HIGH_3), kind, file.path, metadata);
		KIND_NEED(source.is_valid());
		source->set_path_cache(file.path);
		CHECK_FALSE(gs_world_transform_bake::bakes_in_memory(source, uint64_t(1) << 40)); // or the case shows nothing about the disk
		const String before = kind == Kind::PAGED || kind == Kind::STREAMED ? FileAccess::get_sha256(file.path) : String();
		const Ref<GaussianSplatWorld> baked = GaussianSplatWorld3D::create_transformed_world(source, transform, output.path);
		if (baked.is_null()) {
			FAIL("kind ", what, ": nothing was baked");
			continue;
		}
		CHECK(baked->has_hlod_paged_source());
		CHECK(baked->get_path() == output.path);
		CHECK(source->has_hlod_paged_source() == (kind == Kind::PAGED)); // not loaded into memory
		CHECK(source->has_resident_gaussian_data() == (kind == Kind::RESIDENT || kind == Kind::TREE));
		if (!before.is_empty()) { CHECK(FileAccess::get_sha256(file.path) == before); }
		CHECK_FALSE(DirAccess::dir_exists_absolute(gs_world_rewrite::StagingDir::path_for(output.path)));
		int left = 0; // other programs write to this directory as well
		for (const String &name : DirAccess::get_files_at(output.path.get_base_dir())) { left += name.contains(output.path.get_file()) ? 1 : 0; }
		CHECK(left == 1);
		Ref<GaussianSplatHlodRuntimeData> snapshot;
		String reason;
		CHECK_MESSAGE(baked->capture_hlod_runtime_snapshot(snapshot, reason) == OK, "kind ", what, ": ", reason);
		snapshot.unref();
		Ref<GaussianSplatWorld> loaded;
		loaded.instantiate();
		KIND_NEED(loaded->copy_from(baked) == OK);
		KIND_NEED(loaded->materialize_paged_resident(UINT64_MAX, reason) == OK);
		const Ref<GaussianData> data = loaded->get_gaussian_data();
		KIND_NEED(data->get_count() == count);
		LocalVector<Gaussian> gaussians;
		LocalVector<Vector3> sh;
		uint32_t first = 0, high = 0;
		KIND_NEED(data->capture_chunk_snapshot(0, count, gaussians, sh, first, high));
		KIND_NEED(high == HIGH_3);
		const Array kept = baked->get_metadata().get("regions", Array());
		KIND_NEED(kept.size() == 1);
		CHECK((int(Dictionary(kept[0]).get("id", 0)) == 1 && String(Dictionary(kept[0]).get("name", "")) == "west"));
		const AABB box = baked->get_bounds().grow(1.0e-4f);
		double worst = 0.0, worst_sh = 0.0;
		float worst_position = 0.0f, worst_normal = 0.0f, worst_dc = 0.0f;
		int outside = 0, wrong_encoding = 0;
		for (int i = 0; i < count; ++i) {
			const Gaussian &g = gaussians[i];
			const int id = int(Math::round((g.opacity - 0.2f) / 0.00003f));
			KIND_NEED(id >= 0 && id < count);
			const Splat expected = expected_splat(splats[id], transform, HIGH_3);
			worst = MAX(worst, difference(covariance(g), covariance(expected.g)));
			worst_position = MAX(worst_position, g.position.distance_to(expected.g.position));
			// Across a surface: the inverse transpose, computed here with the engine's own matrices.
			worst_normal = MAX(worst_normal, g.normal.distance_to(transform.basis.inverse().transposed().xform(splats[id].g.normal).normalized()));
			worst_dc = MAX(worst_dc, Vector3(g.sh_dc.r, g.sh_dc.g, g.sh_dc.b).distance_to(Vector3(splats[id].g.sh_dc.r, splats[id].g.sh_dc.g, splats[id].g.sh_dc.b)));
			wrong_encoding += gaussian_get_dc_encoding(g.render_meta) != gaussian_get_dc_encoding(splats[id].g.render_meta) ? 1 : 0;
			outside += box.has_point(expected.g.position) ? 0 : 1;
			for (uint32_t k = 0; k < HIGH_3; ++k) { worst_sh = MAX(worst_sh, double(sh[uint32_t(i) * HIGH_3 + k].distance_to(expected.high[k]))); }
		}
		CHECK_MESSAGE(worst < 1.0e-5, "kind ", what, ": covariance ", worst);
		CHECK_MESSAGE(worst_sh < 1.0e-5, "kind ", what, ": spherical harmonics ", worst_sh);
		CHECK_MESSAGE(worst_position < 1.0e-5f, "kind ", what, ": position ", worst_position);
		CHECK_MESSAGE(worst_normal < 1.0e-5f, "kind ", what, ": normal ", worst_normal);
		CHECK_MESSAGE(worst_dc == 0.0f, "kind ", what, ": colour ", worst_dc);
		CHECK_MESSAGE(wrong_encoding == 0, "kind ", what, ": colour encoding of ", wrong_encoding);
		CHECK_MESSAGE(outside == 0, "kind ", what, ": outside the bounds ", outside);
	}
}

// A world that was streamed and then loaded into memory keeps its file source beside the splats, which may be edited. A paged one
// drops its source when it is loaded, so its half of this case holds that and would not see the bake prefer a file.
TEST_CASE("[GaussianSplatting][HLOD] transform bake: on the disk it takes the edited splats of a loaded world, not those of its file") {
	const BakeOnDisk on_disk;
	RandomPCG rng(7u);
	LocalVector<Splat> splats;
	for (int i = 0; i < 2000; ++i) { splats.push_back(random_splat(rng, 0.5f)); }
	const Transform3D stretch(Basis::from_scale(Vector3(1, 2, 1)), Vector3());
	for (Kind kind : { Kind::STREAMED, Kind::PAGED }) {
		const int what = int(kind);
		const TempFile file("edited_source"), output("edited_out");
		const Ref<GaussianSplatWorld> source = world_of(data_of(splats, HIGH_3), kind, file.path);
		KIND_NEED(source.is_valid());
		String reason;
		KIND_NEED((kind == Kind::PAGED ? source->materialize_paged_resident(UINT64_MAX, reason) : source->materialize_resident_gaussian_data()) == OK);
		KIND_NEED(source->get_gaussian_data().is_valid());
		if (kind == Kind::STREAMED) { CHECK(source->has_chunk_payload_source()); } // or the case shows nothing
		PackedFloat32Array opacities;
		opacities.resize(2000);
		opacities.fill(0.25f); // no source splat has less than 0.5
		source->get_gaussian_data()->set_opacities(opacities);
		CHECK_FALSE(source->get_gaussian_data()->has_modifications()); // nothing else tells
		const Ref<GaussianSplatWorld> baked = gs_world_transform_bake::bake_to_file(source, stretch, output.path, reason);
		KIND_NEED(baked.is_valid());
		KIND_NEED(baked->materialize_paged_resident(UINT64_MAX, reason) == OK);
		const Ref<GaussianData> stored = baked->get_gaussian_data();
		KIND_NEED(stored->get_count() == 2000);
		int old = 0;
		for (int i = 0; i < 2000; ++i) { old += stored->get_gaussian(i).opacity != 0.25f ? 1 : 0; }
		CHECK_MESSAGE(old == 0, "kind ", what, ": splats without the edit: ", old);
	}
}

struct AppearsMeanwhile {
	static inline String path;
	static void change_splat() {
		const Ref<FileAccess> file = FileAccess::open(path, FileAccess::READ_WRITE);
		if (file.is_valid()) {
			file->seek(gs_world_format::kPrefixBytes + 4096 + 12);
			file->store_float(0.123f);
		}
	}
	static void write() {
		const Ref<FileAccess> file = FileAccess::open(path, FileAccess::WRITE);
		if (file.is_valid()) { file->store_string("someone else's"); }
	}
	explicit AppearsMeanwhile(const String &p_path, void (*p_hook)() = &AppearsMeanwhile::write) {
		path = p_path;
		gs_world_rewrite::set_scan_done_hook_for_test(p_hook);
	}
	~AppearsMeanwhile() { gs_world_rewrite::set_scan_done_hook_for_test(nullptr); }
};

TEST_CASE("[GaussianSplatting][HLOD] transform bake: a world that gets a file is baked in memory or on the disk, whichever works, and never over a new file") {
	RandomPCG rng(9u);
	LocalVector<Splat> splats;
	for (int i = 0; i < 500; ++i) { splats.push_back(random_splat(rng, 0.5f)); }
	const Transform3D stretch(Basis::from_scale(Vector3(1, 2, 1)), Vector3());
	const Ref<GaussianSplatWorld> world = world_of(data_of(splats, HIGH_3), Kind::RESIDENT, String());
	const int64_t payload = 500 * int64_t(sizeof(Gaussian) + HIGH_3 * sizeof(Vector3));
	{
		const BakeOnDisk restores;
		gs_world_transform_bake::set_in_memory_payload_bytes_for_test(payload);
		CHECK(gs_world_transform_bake::bakes_in_memory(world, uint64_t(1) << 31));
		gs_world_transform_bake::set_in_memory_payload_bytes_for_test(payload - 1);
		CHECK_FALSE(gs_world_transform_bake::bakes_in_memory(world, uint64_t(1) << 31));
	}
	SUBCASE("too large for the disk, small enough for memory") {
		const BakeOnDisk on_disk;
		const TempFile output("disk_full");
		gs_world_rewrite::set_free_disk_bytes_for_test(1 << 20);
		const Ref<GaussianSplatWorld> baked = GaussianSplatWorld3D::create_transformed_world(world, stretch, output.path);
		gs_world_rewrite::set_free_disk_bytes_for_test(-1);
		CHECK((baked.is_valid() && baked->has_hlod_paged_source() && baked->get_splat_count() == 500));
	}
	SUBCASE("a small world with a splat that is not finite") {
		splats[7].g.scale.x = Math::NaN;
		const TempFile output("small_broken");
		ERR_PRINT_OFF; // the bake in memory names the splat
		const Ref<GaussianSplatWorld> baked = GaussianSplatWorld3D::create_transformed_world(world_of(data_of(splats, HIGH_3), Kind::RESIDENT, String()), stretch, output.path);
		ERR_PRINT_ON;
		CHECK((baked.is_valid() && baked->get_splat_count() == 499));
	}
	SUBCASE("the file appears while it bakes") {
		const BakeOnDisk on_disk;
		const TempFile output("appears");
		const AppearsMeanwhile other(output.path);
		ERR_PRINT_OFF;
		CHECK(GaussianSplatWorld3D::create_transformed_world(world, stretch, output.path).is_null());
		ERR_PRINT_ON;
		CHECK(FileAccess::get_file_as_string(output.path) == "someone else's");
		CHECK_FALSE(DirAccess::dir_exists_absolute(gs_world_rewrite::StagingDir::path_for(output.path)));
	}
	SUBCASE("the file appears before the world from memory is written there") {
		const TempFile output("appears_memory");
		AppearsMeanwhile::path = output.path;
		AppearsMeanwhile::write();
		String reason;
		const Ref<GaussianSplatWorld> baked = gs_world_transform_bake::bake(world, stretch, uint64_t(1) << 31, reason);
		KIND_NEED(baked.is_valid());
		CHECK_FALSE(gs_world_transform_bake::save_new_file(baked, output.path, reason));
		CHECK_MESSAGE(reason.contains("someone else"), reason);
		CHECK(FileAccess::get_file_as_string(output.path) == "someone else's");
		CHECK_FALSE(DirAccess::dir_exists_absolute(gs_world_rewrite::StagingDir::path_for(output.path)));
	}
	// In memory the file would be read once, and nobody would notice that it holds two states.
	SUBCASE("a source that changes while it is baked on the disk is not baked in memory instead") {
		const BakeOnDisk on_disk;
		const TempFile file("changes"), output("changes_out");
		const Ref<GaussianSplatWorld> streamed = world_of(data_of(splats, HIGH_3), Kind::STREAMED, file.path);
		KIND_NEED(streamed.is_valid());
		const AppearsMeanwhile change(file.path, &AppearsMeanwhile::change_splat);
		const CapturedWarnings heard;
		CHECK(GaussianSplatWorld3D::create_transformed_world(streamed, stretch, output.path).is_null());
		CHECK_MESSAGE((heard.errors.contains("paged_v4_source_changed") && !heard.errors.contains("in memory:")), heard.errors);
		CHECK_FALSE(FileAccess::exists(output.path));
	}
	SUBCASE("both ways fail, and the error has both reasons") {
		splats[7].g.scale.x = Math::NaN;
		Dictionary metadata;
		metadata["note"] = "kept";
		const TempFile output("both");
		const CapturedWarnings heard;
		CHECK(GaussianSplatWorld3D::create_transformed_world(world_of(data_of(splats, HIGH_3), Kind::RESIDENT, String(), metadata), stretch, output.path).is_null());
		CHECK_MESSAGE((heard.errors.contains("in memory: its HLOD tree could not be built") && heard.errors.contains("on the disk: the build on the disk would drop its metadata (note)")), heard.errors);
		CHECK_FALSE(FileAccess::exists(output.path));
	}
	SUBCASE("the refusal in memory names the metadata that the disk would lose") {
		Dictionary metadata;
		metadata["note"] = "kept";
		String reason;
		CHECK(gs_world_transform_bake::bake(world_of(data_of(splats, HIGH_3), Kind::RESIDENT, String(), metadata), stretch, 1024, reason).is_null());
		CHECK_MESSAGE((reason.contains("keys note out with GaussianSplatWorld.set_metadata()")), reason);
		CHECK(gs_world_transform_bake::bake(world, stretch, 1024, reason).is_null());
		CHECK_MESSAGE((reason.contains("give a file path") && !reason.contains("set_metadata")), reason);
	}
}

TEST_CASE("[GaussianSplatting][HLOD] transform bake: on the disk it refuses what it would lose, checks the space, and leaves nothing behind") {
	const BakeOnDisk on_disk;
	RandomPCG rng(5u);
	LocalVector<Splat> splats;
	for (int i = 0; i < 2000; ++i) { splats.push_back(random_splat(rng, 0.5f)); }
	const Transform3D stretch(Basis::from_scale(Vector3(1, 2, 1)), Vector3());
	const TempFile output("disk_refused");
	const auto reason_of = [&](const Ref<GaussianSplatWorld> &p_world, const Transform3D &p_transform) {
		String reason;
		CHECK(gs_world_transform_bake::bake_to_file(p_world, p_transform, output.path, reason).is_null());
		CHECK_FALSE(FileAccess::exists(output.path));
		CHECK_FALSE(DirAccess::dir_exists_absolute(gs_world_rewrite::StagingDir::path_for(output.path)));
		return reason;
	};
	const Ref<GaussianSplatWorld> world = world_of(data_of(splats, HIGH_3), Kind::RESIDENT, String());
	CHECK(reason_of(world, Transform3D(Basis::from_scale(Vector3(1, 0, 1)), Vector3())).contains("flatten"));
	const Basis turn(Vector3(0, 1, 0), 0.5f);
	CHECK(reason_of(world_of(data_of(splats, 3), Kind::RESIDENT, String()), Transform3D(turn * stretch.basis, Vector3())).contains("incomplete spherical harmonics band"));
	{
		Dictionary metadata;
		metadata["note"] = "kept";
		const Ref<GaussianSplatWorld> noted = world_of(data_of(splats, HIGH_3), Kind::RESIDENT, String(), metadata);
		CHECK(reason_of(noted, stretch).contains("(note)"));
		CHECK(gs_world_transform_bake::bakes_in_memory(noted, uint64_t(1) << 31)); // so with a file it is baked in memory, and the note stays
		CHECK_FALSE(gs_world_transform_bake::bakes_in_memory(noted, 0));
	}
	gs_world_rewrite::set_free_disk_bytes_for_test(1 << 20);
	CHECK(reason_of(world, stretch).contains("paged_v4_rewrite_disk"));
	gs_world_rewrite::set_free_disk_bytes_for_test(-1);
	{
		splats[7].g.scale.x = Math::NaN;
		CapturedWarnings warnings;
		String reason;
		const Ref<GaussianSplatWorld> baked = gs_world_transform_bake::bake_to_file(world_of(data_of(splats, HIGH_3), Kind::RESIDENT, String()), stretch, output.path, reason);
		CHECK_MESSAGE((baked.is_valid() && baked->get_splat_count() == 1999), reason);
		CHECK_MESSAGE(warnings.text.contains("1 of the 2000 splats are not finite numbers (index 7)"), warnings.text);
	}
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] a world with a transform the route cannot place says what to do, once, and takes the route after bake_transform()") {
	bool on_disk = false;
	SUBCASE("baked in memory") {}
	SUBCASE("baked on the disk") { on_disk = true; }
	const BakeOnDisk ways(on_disk);
	SceneTree *tree = SceneTree::get_singleton();
	KIND_NEED(tree && tree->get_root());
	GaussianSplatSceneDirector *owned = GaussianSplatSceneDirector::get_singleton() ? nullptr : memnew(GaussianSplatSceneDirector);
	GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
	RandomPCG rng(5u);
	LocalVector<Splat> splats;
	for (int i = 0; i < 30; ++i) { splats.push_back(random_splat(rng, 0.5f)); }
	for (Kind kind : { Kind::RESIDENT, Kind::TREE, Kind::PAGED }) {
		const int what = int(kind);
		const TempFile file("node"), output("node_baked");
		Ref<GaussianSplatWorld> world = world_of(data_of(splats, HIGH_3), kind, file.path);
		if (world.is_null()) {
			FAIL("kind ", what, ": fixture");
			continue;
		}
		Node3D *parent = memnew(Node3D); // the stretch may come from any ancestor
		parent->set_scale(Vector3(1.0f, 2.0f, 1.0f));
		GaussianSplatWorld3D *node = memnew(GaussianSplatWorld3D);
		node->set_auto_apply_on_ready(false);
		node->set_world(world);
		node->set_transform(Transform3D(Basis(Vector3(0, 0, 1), 0.5f), Vector3(1, 0, 0)));
		Node3D *child = memnew(Node3D);
		child->set_position(Vector3(0.5f, 1.0f, -2.0f));
		node->add_child(child);
		parent->add_child(node);
		tree->get_root()->add_child(parent);
		const Transform3D child_place = child->get_global_transform();
		const uint64_t refusals = gs_hlod_world_placement::transform_refusals().load();
		GaussianSplatSceneDirector::WorldSubmission submission;
		{
			CapturedWarnings warnings;
			node->apply_world();
			node->apply_world();
			// An animation passes through such a transform again and again.
			parent->set_scale(Vector3(1.0f, 1.0f, 1.0f));
			node->apply_world();
			parent->set_scale(Vector3(1.0f, 2.0f, 1.0f));
			node->apply_world();
			CHECK_MESSAGE(warnings.errors.count("GaussianSplatWorld3D.bake_transform(") == 1, "kind ", what, ": ", warnings.errors);
		}
		CHECK(gs_hlod_world_placement::transform_refusals().load() > refusals);
		CHECK(director->get_world_submission(node->get_instance_id(), &submission));
		CHECK(submission.hlod_snapshot.is_null());
		CHECK_MESSAGE(submission.gaussian_data.is_null(), "kind ", what, ": the world would be drawn without its transform");
		CHECK_MESSAGE(world->has_hlod_paged_source() == (kind == Kind::PAGED), "kind ", what, ": loaded into memory");
		CHECK_MESSAGE(submission.hlod_reason == String("hlod_world_transform_unsupported"), "kind ", what, ": ", submission.hlod_reason);
		CHECK(String("\n").join(node->get_configuration_warnings()).contains("Bake Transform Into World"));

		CHECK(node->bake_transform(kind == Kind::PAGED || on_disk ? output.path : String()) == OK);
		CHECK(node->get_world() != world);
		CHECK(node->get_world()->has_hlod_paged_source() == (kind == Kind::PAGED || on_disk));
		if (kind != Kind::PAGED && !on_disk) { node->get_world()->set_path_cache("res://gs_world_kinds_baked.gsplatworld"); } // The node warns about a world without a file.
		CHECK(node->get_global_transform().is_equal_approx(Transform3D()));
		CHECK(child->get_global_transform().is_equal_approx(child_place));
		submission = GaussianSplatSceneDirector::WorldSubmission();
		CHECK(director->get_world_submission(node->get_instance_id(), &submission));
		CHECK_MESSAGE(submission.hlod_snapshot.is_valid(), "kind ", what, ": ", submission.hlod_reason);
		CHECK_MESSAGE(node->get_configuration_warnings().is_empty(), String("\n").join(node->get_configuration_warnings()));
		submission = GaussianSplatSceneDirector::WorldSubmission();
		tree->get_root()->remove_child(parent);
		memdelete(parent);
		tree->process(0.0);
		world.unref();
	}
	if (owned) { memdelete(owned); }
}

// A bake on another thread publishes new splats and their tree while a copy is made: exactly between the two halves of it.
TEST_CASE("[GaussianSplatting][HLOD] duplicate() of a splat world never pairs the splats of one bake with the tree of another") {
	struct Meanwhile {
		Ref<GaussianSplatWorld> world;
		int calls = 0;
		Error baked = FAILED;
		void bake() {
			const Ref<GaussianData> data = world->get_gaussian_data();
			PackedVector3Array positions;
			for (int i = 0; i < data->get_count(); ++i) { positions.push_back(data->get_gaussian(i).position * -1.0f + Vector3(8.0f, 0.0f, 0.0f)); }
			data->set_positions(positions);
			Dictionary metadata, level;
			level["name"] = "new";
			metadata["level"] = Array{ level };
			world->set_metadata(metadata);
			baked = world->bake_hlod();
		}
		static void run(void *p_self) {
			Meanwhile *self = static_cast<Meanwhile *>(p_self);
			++self->calls;
			std::thread([self]() { self->bake(); }).join();
		}
	};
	RandomPCG rng(0x1801u);
	LocalVector<Splat> splats;
	for (int i = 0; i < 300; ++i) { splats.push_back(random_splat(rng, 0.5f)); }
	const TempFile file("duplicate_race");
	for (bool deep : { false, true }) {
		Meanwhile meanwhile;
		meanwhile.world = world_of(data_of(splats, HIGH_3), Kind::TREE, file.path, Dictionary());
		KIND_NEED(meanwhile.world.is_valid());
		GaussianSplatWorld::duplicate_hook_userdata_for_test = &meanwhile;
		GaussianSplatWorld::duplicate_hook_for_test = &Meanwhile::run;
		const Ref<GaussianSplatWorld> copy = meanwhile.world->duplicate(deep);
		GaussianSplatWorld::duplicate_hook_for_test = nullptr;
		CHECK((meanwhile.calls == 1 && meanwhile.baked == OK));
		KIND_NEED(copy.is_valid());
		KIND_NEED((copy->get_splat_count() == 300 && meanwhile.world->get_splat_count() == 300));
		uint32_t other = 0;
		for (int i = 0; i < 300; ++i) {
			other += copy->get_gaussian_data()->get_gaussian(i).position != meanwhile.world->get_gaussian_data()->get_gaussian(i).position ? 1u : 0u;
		}
		CHECK_MESSAGE(other == 0, other, " splats are not those of the tree, deep ", deep);
		String reason;
		Ref<GaussianSplatHlodRuntimeData> snapshot;
		CHECK_MESSAGE(copy->capture_hlod_runtime_snapshot(snapshot, reason) == OK, reason);
		CHECK((copy->get_gaussian_data() == meanwhile.world->get_gaussian_data()) != deep);
		Dictionary level = Array(copy->get_metadata().get("level", Array{ Dictionary() }))[0];
		CHECK(String(level.get("name", "")) == "new");
		level["name"] = "mine";
		const Dictionary original = Array(meanwhile.world->get_metadata()["level"])[0];
		CHECK(String(original["name"]) == "new");
	}
}

// #1801. The payload source, the tree and the leaf chunks of a world are no properties, so the engine's copy had none of them.
TEST_CASE("[GaussianSplatting][HLOD] duplicate() of a splat world has the splats and the tree of the original, and a life of its own") {
	RandomPCG rng(0x1801u);
	LocalVector<Splat> splats;
	for (int i = 0; i < 300; ++i) { splats.push_back(random_splat(rng, 0.5f)); }
	Dictionary metadata, nested;
	nested["name"] = "old";
	metadata["level"] = nested;
	for (Kind kind : { Kind::RESIDENT, Kind::TREE, Kind::PAGED, Kind::STREAMED }) {
		for (bool deep : { false, true }) {
			const int what = int(kind) * 10 + (deep ? 1 : 0);
			const TempFile file("duplicate");
			const Ref<GaussianSplatWorld> source = world_of(data_of(splats, HIGH_3), kind, file.path, metadata);
			KIND_NEED(source.is_valid());
			const Ref<GaussianSplatWorld> copy = source->duplicate(deep);
			KIND_NEED(copy.is_valid());
			CHECK_MESSAGE(copy->get_splat_count() == 300, "world ", what);
			CHECK_MESSAGE(copy->get_sh_degree() == source->get_sh_degree(), "world ", what);
			CHECK(copy->get_sh_high_order_count() == HIGH_3);
			CHECK(copy->has_hlod_tree() == source->has_hlod_tree());
			CHECK(copy->get_hlod_tree().nodes.size() == source->get_hlod_tree().nodes.size());
			CHECK(copy->has_hlod_paged_source() == (kind == Kind::PAGED));
			CHECK(copy->has_chunk_payload_source() == (kind == Kind::STREAMED));
			CHECK(copy->get_chunk_count() == source->get_chunk_count());
			CHECK(copy->get_bounds() == source->get_bounds());
			CHECK(copy->get_path().is_empty());
			String reason;
			Ref<GaussianSplatHlodRuntimeData> snapshot, copy_snapshot;
			const Error route = source->capture_hlod_runtime_snapshot(snapshot, reason);
			CHECK_MESSAGE(copy->capture_hlod_runtime_snapshot(copy_snapshot, reason) == route, "world ", what, ": ", reason);
			CHECK((route == OK) == (kind == Kind::TREE || kind == Kind::PAGED));
			KIND_NEED(snapshot.is_valid() == copy_snapshot.is_valid());
			if (route == OK) { CHECK(copy_snapshot->is_current()); }
			// What happens to a deep copy stays there. A shallow one shares its splats, as with every resource.
			if (kind == Kind::PAGED) {
				CHECK(copy->materialize_paged_resident(UINT64_MAX, reason) == OK);
			} else if (kind == Kind::STREAMED) {
				CHECK(copy->materialize_resident_gaussian_data() == OK);
			}
			const Ref<GaussianData> data = copy->get_gaussian_data();
			KIND_NEED(data.is_valid());
			KIND_NEED(data->get_count() == 300);
			if (kind == Kind::PAGED || kind == Kind::STREAMED) { CHECK_FALSE(source->has_resident_gaussian_data()); }
			if (deep && (kind == Kind::RESIDENT || kind == Kind::TREE)) {
				KIND_NEED(data != source->get_gaussian_data());
				CHECK(data->get_gaussian(7).position == source->get_gaussian_data()->get_gaussian(7).position);
				PackedFloat32Array opacities;
				opacities.resize(300);
				opacities.fill(0.25f);
				data->set_opacities(opacities);
				if (kind == Kind::TREE) { CHECK(source->is_hlod_payload_current()); }
				CHECK(source->get_gaussian_data()->get_gaussian(7).opacity != 0.25f);
				opacities.fill(0.75f);
				source->get_gaussian_data()->set_opacities(opacities);
				CHECK(data->get_gaussian(7).opacity == 0.25f);
				if (kind == Kind::TREE) {
					CHECK_FALSE(copy->is_hlod_payload_current()); // The tree of the copy knows that its splats changed.
					CHECK_FALSE(source->is_hlod_payload_current()); // Now the original's as well.
				}
			}
			if (deep) {
				Dictionary level = copy->get_metadata()["level"];
				level["name"] = "new";
				CHECK(String(Dictionary(source->get_metadata()["level"])["name"]) == String("old"));
			}
		}
	}
}

static float legacy_dc(float p_colour) { // 1.5 * sigmoid(x) - 0.25 = p_colour
	const double s = (double(p_colour) + 0.25) / 1.5;
	return float(std::log(s / (1.0 - s)));
}

static void set_colour(Splat &r_splat, const Color &p_colour, bool p_legacy) {
	r_splat.g.sh_dc = p_legacy ? Color(legacy_dc(p_colour.r), legacy_dc(p_colour.g), legacy_dc(p_colour.b), 1.0f)
							   : Color(p_colour.r - 0.5f, p_colour.g - 0.5f, p_colour.b - 0.5f, 1.0f);
	r_splat.g.render_meta = gaussian_set_dc_encoding(0u, p_legacy ? GAUSSIAN_DC_ENCODING_LEGACY_BIAS : GAUSSIAN_DC_ENCODING_LINEAR_RGB);
}

static Color random_colour(RandomPCG &r_rng) {
	const float r = r_rng.random(0.0f, 1.0f), g = r_rng.random(0.0f, 1.0f), b = r_rng.random(0.0f, 1.0f);
	return Color(r, g, b);
}

TEST_CASE("[GaussianSplatting][HLOD] mixed DC: a quantized node that mixes encodings packs every splat's colour, parents included") {
	RandomPCG rng(0xdcu);
	LocalVector<Splat> splats;
	for (uint32_t i = 0; i < gs_hlod::kMaxNodeSplats * 3; ++i) { // more than one leaf, so there is a parent
		splats.push_back(random_splat(rng, 0.0f, 0.01f, 0.03f));
		set_colour(splats[i], random_colour(rng), i % 2 == 1);
	}
	const Ref<GaussianSplatWorld> world = world_of(data_of(splats, 0), Kind::TREE, String());
	KIND_NEED(world.is_valid());
	Ref<GaussianSplatHlodRuntimeData> snapshot;
	String reason;
	KIND_NEED(world->capture_hlod_runtime_snapshot(snapshot, reason) == OK);
	double worst = 0.0;
	// Packs a node of p_snapshot quantized and compares the colours it shows with those of p_gaussians.
	const auto pack = [&](const Ref<GaussianSplatHlodRuntimeData> &p_snapshot, int p_node, const Gaussian *p_gaussians) {
		const uint32_t count = p_snapshot->nodes[p_node].topology.payload_count;
		LocalVector<PackedGaussianQuantized> records;
		records.resize(count);
		ChunkMetaGPU meta;
		ChunkQuantizationGPU quant;
		SHCompressionMetrics metrics;
		gs_hlod_pack::Params params;
		params.relative = params.quantized = true;
		params.position_bits = 16;
		params.scale_bits = 12;
		gs_hlod_pack::Output out;
		out.quantized = records.ptr();
		out.meta = &meta;
		out.quant = &quant;
		out.metrics = &metrics;
		if (!gs_hlod_pack::pack_node(*p_snapshot.ptr(), uint32_t(p_node), params, 0, out)) {
			return false;
		}
		const bool chunk_linear = (meta.flags & gs_pack_asset_gpu_flags(false, GAUSSIAN_DC_ENCODING_LINEAR_RGB)) != 0u;
		for (uint32_t i = 0; i < count; ++i) {
			const Gaussian &g = p_gaussians ? p_gaussians[i] : p_snapshot->gaussian(p_snapshot->nodes[p_node].topology.payload_first + i);
			for (int c = 0; c < 3; ++c) {
				const auto colour = [](double p_dc, bool p_linear) { return p_linear ? p_dc + 0.5 : 1.5 / (1.0 + std::exp(-p_dc)) - 0.25; }; // the shader's decode
				const double shown = colour(records[i].sh_dc[c], chunk_linear);
				const double meant = colour(g.sh_dc[c], gaussian_get_dc_encoding(g.render_meta) == GAUSSIAN_DC_ENCODING_LINEAR_RGB);
				worst = MAX(worst, std::abs(shown - meant));
			}
		}
		return true;
	};
	int mixed_leaves = 0, mixed_parents = 0;
	for (int n = 0; n < snapshot->nodes.size(); ++n) {
		const GaussianSplatHlodRuntimeData::Node &node = snapshot->nodes[n];
		if (!node.homogeneous_dc) { ++(node.topology.payload_first < snapshot->leaf_count ? mixed_leaves : mixed_parents); }
		KIND_NEED(pack(snapshot, n, nullptr));
	}
	MESSAGE("mixed leaves ", mixed_leaves, ", mixed parents ", mixed_parents, ", largest colour error ", worst);
	CHECK(mixed_leaves > 0);
	CHECK(mixed_parents > 0);
	CHECK(worst < 1.0e-6);

	// An edit can mix a leaf of a world that did not mix before.
	for (uint32_t i = 0; i < splats.size(); ++i) { set_colour(splats[i], random_colour(rng), false); }
	const Ref<GaussianSplatWorld> plain = world_of(data_of(splats, 0), Kind::TREE, String());
	KIND_NEED(plain.is_valid());
	KIND_NEED(plain->capture_hlod_runtime_snapshot(snapshot, reason) == OK);
	gs_hlod_runtime::LeafEdit edit;
	while (snapshot->nodes[edit.node].topology.child_count != 0u) { ++edit.node; }
	CHECK(snapshot->nodes[edit.node].homogeneous_dc);
	for (uint32_t i = 0; i < snapshot->nodes[edit.node].topology.payload_count; ++i) {
		Splat splat;
		splat.g = snapshot->gaussian(snapshot->nodes[edit.node].topology.payload_first + i);
		if (i % 2 == 1) { set_colour(splat, random_colour(rng), true); }
		edit.gaussians.push_back(splat.g);
	}
	Ref<GaussianSplatHlodRuntimeData> edited;
	KIND_NEED(gs_hlod_runtime::make_edited_snapshot(snapshot, 0, &edit, 1, edited, reason) == gs_hlod_runtime::EditStatus::OK);
	CHECK_FALSE(edited->nodes[edit.node].homogeneous_dc);
	worst = 0.0;
	KIND_NEED(pack(edited, int(edit.node), edit.gaussians.ptr()));
	CHECK(worst < 1.0e-6);
}

TEST_CASE("[GaussianSplatting][HLOD] world kinds: a world without a tree names its first invalid splat when it gets one") {
	RandomPCG rng(0x92u);
	LocalVector<Splat> splats;
	for (int i = 0; i < 30; ++i) { splats.push_back(random_splat(rng, 0.0f)); }
	const auto errors_of = [&]() {
		const Ref<GaussianSplatWorld> world = world_of(data_of(splats, 0), Kind::RESIDENT, String());
		const CapturedWarnings captured;
		gs_hlod_resident_auto_tree::build(world, gs_hlod_resident_auto_tree::Budget(), gs_hlod_resident_auto_tree::BuildOptions());
		return captured.errors;
	};
	CHECK_MESSAGE(!errors_of().contains("Gaussian["), "valid splats are reported");
	splats[17].g.scale.y = -0.1f;
	splats[21].g.opacity = 1.5f;
	const String errors = errors_of();
	CHECK_MESSAGE(errors.contains("Gaussian[17] has invalid scale"), "a negative scale is not named: ", errors);
	CHECK_MESSAGE(!errors.contains("Gaussian[21]"), "more than the first invalid splat is named: ", errors);
}

// ---------------------------------------------------------------------------------------------------------------------
// Real pixels.

static const Size2i VIEW(128, 128);
static const int SPLIT_ROW = 44; // the target's rows run bottom-up: the object is below it, the world above

struct Image {
	Vector<uint8_t> bytes;
	int64_t lit(bool p_world) const {
		int64_t count = 0;
		for (int y = p_world ? SPLIT_ROW : 0; y < (p_world ? VIEW.y : SPLIT_ROW); ++y) {
			for (int x = 0; x < VIEW.x; ++x) {
				const int64_t i = (int64_t(y) * VIEW.x + x) * 4;
				if (bytes[i] > 2 || bytes[i + 1] > 2 || bytes[i + 2] > 2) { ++count; }
			}
		}
		return count;
	}
};

struct Difference {
	int64_t pixels = 0; // with a channel more than 3/255 apart
	int largest = 0;
};

static Difference compare(const Image &p_a, const Image &p_b) {
	Difference out;
	for (int64_t i = 0; i < int64_t(VIEW.x) * VIEW.y; ++i) {
		int channel = 0;
		for (int c = 0; c < 3; ++c) { channel = MAX(channel, Math::abs(int(p_a.bytes[i * 4 + c]) - int(p_b.bytes[i * 4 + c]))); }
		if (channel > 3) { ++out.pixels; }
		out.largest = MAX(out.largest, channel);
	}
	return out;
}

// A world node and, on demand, a splat object beside it, on a present target.
struct Stage {
	TestGaussianSplatting::GsTestPresentTarget target{ VIEW };
	GaussianSplatManager *manager = GaussianSplatManager::get_singleton();
	bool owned_manager = false;
	RenderingDevice *previous_device = nullptr;
	GaussianSplatSceneDirector *owned_director = nullptr;
	SceneTree *tree = SceneTree::get_singleton();
	GaussianSplatWorld3D *world_node = nullptr;
	GaussianSplatNode3D *object = nullptr;
	RenderSceneDataRD scene;
	RenderDataRD render;

	Stage(const Ref<GaussianSplatWorld> &p_world, const Transform3D &p_transform) {
		if (!manager) {
			manager = memnew(GaussianSplatManager);
			owned_manager = true;
		}
		previous_device = manager->set_primary_rendering_device_for_testing(RenderingDevice::get_singleton());
		if (!GaussianSplatSceneDirector::get_singleton()) { owned_director = memnew(GaussianSplatSceneDirector); }
		scene.cam_projection.set_perspective(70.0f, 1.0f, 0.1f, 100.0f);
		render.scene_data = &scene;
		render.render_buffers = target.get_buffers();
		world_node = memnew(GaussianSplatWorld3D);
		world_node->set_auto_apply_on_ready(false);
		world_node->set_world(p_world);
		world_node->set_transform(p_transform);
		tree->get_root()->add_child(world_node);
		tree->process(0.0);
		world_node->apply_world();
	}
	~Stage() {
		show_object(false);
		tree->get_root()->remove_child(world_node);
		memdelete(world_node);
		tree->process(0.0);
		if (owned_director) { memdelete(owned_director); }
		manager->set_primary_rendering_device_for_testing(previous_device);
		if (owned_manager) { memdelete(manager); }
	}
	void show_object(bool p_show) {
		if (p_show && !object) {
			Ref<GaussianSplatAsset> asset;
			asset.instantiate();
			PackedFloat32Array positions, scales, rotations, dc, opacity;
			for (int i = 0; i < 4; ++i) {
				for (float v : { 0.1f * float(i) - 0.15f, 0.0f, 0.0f }) { positions.push_back(v); }
				for (int a = 0; a < 3; ++a) {
					scales.push_back(0.05f);
					dc.push_back(1.0f);
				}
				for (float v : { 0.0f, 0.0f, 0.0f, 1.0f }) { rotations.push_back(v); }
				opacity.push_back(6.0f);
			}
			asset->set_splat_count(4);
			asset->set_positions(positions);
			asset->set_scales(scales);
			asset->set_rotations(rotations);
			asset->set_sh_dc_coefficients(dc);
			asset->set_opacity_logits(opacity);
			object = memnew(GaussianSplatNode3D);
			object->set_splat_asset(asset);
			object->set_position(Vector3(0.0f, -1.9f, -4.0f));
			tree->get_root()->add_child(object);
		} else if (!p_show && object) {
			tree->get_root()->remove_child(object);
			memdelete(object);
			object = nullptr;
			tree->process(0.0);
		}
	}
	Ref<GaussianSplatRenderer> renderer() const { return world_node->get_renderer(); }
	Image frame() {
		tree->process(0.0);
		target.clear_to_black();
		renderer()->render_scene_instance(&render);
		TestGaussianSplatting::gs_end_real_frame(renderer()->get_device_state().rd);
		return Image{ target.read_pixels() };
	}
	bool route_draws_world() const {
		const auto &state = renderer()->get_resource_state();
		return state.hlod_frame_active && state.hlod_reason == String("active") && !state.hlod_objects_only && state.hlod_world_draw_records > 0 &&
				renderer()->get_instance_pipeline_buffers().hlod_relative;
	}
	// The world on the HLOD route, with or without the object; empty (and a FAIL) when it does not get there.
	Image drawn(bool p_with_object, const String &p_what) {
		show_object(p_with_object);
		Image image;
		const auto outcome = TestGaussianSplatting::gs_pump_until([&]() {
			image = frame();
			return !image.bytes.is_empty() && route_draws_world() && image.lit(true) > 0 && (image.lit(false) > 0) == p_with_object;
		});
		if (!outcome.ready()) {
			FAIL(p_what, String(p_with_object ? " next to an object" : " alone"), ": not drawn on the HLOD route (reason ", renderer()->get_resource_state().hlod_reason, ") ", outcome.describe());
			return Image();
		}
		return image;
	}
};

struct RouteDefaults {
	bool quantized = g_quantization_config.per_chunk_quantization;
	RouteDefaults() { g_quantization_config.per_chunk_quantization = false; }
	~RouteDefaults() { g_quantization_config.per_chunk_quantization = quantized; }
};

static bool gpu_ready() {
	return RenderingDevice::get_singleton() && SceneTree::get_singleton() && SceneTree::get_singleton()->get_root() && ProjectSettings::get_singleton();
}

// Two images of one scene may differ where float rounding moves a splat's edge or its place in the sort: a few pixels by a
// few steps. The wrong images of the controls differ in hundreds.
static const int64_t SAME_PIXELS = 40;
static const int64_t WRONG_PIXELS = 400;

TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] world kinds: a stretched, sheared or mirrored world draws after bake_transform(), alone and next to a splat object, as its transformed splats do") {
	if (!gpu_ready()) { FAIL("WorldSceneTree GPU harness required"); return; }
	const RouteDefaults settings;
	RandomPCG rng(0x91u);
	LocalVector<Splat> splats;
	for (int i = 0; i < 90; ++i) { splats.push_back(random_splat(rng, 0.25f)); }
	const Ref<GaussianData> data = data_of(splats, HIGH_3);
	for (const Named &named : transforms()) {
		// Authored around the camera: only its transform puts the world above the object, where the test looks for it.
		const Transform3D transform(named.transform.basis, Vector3(0.0f, 1.2f, -5.0f));
		const bool placeable = gs_hlod_world_placement::transform_supported(transform);
		LocalVector<Splat> expected, unturned, per_axis;
		for (const Splat &s : splats) {
			const Splat right = expected_splat(s, transform, HIGH_3);
			expected.push_back(right);
			Splat wrong = right;
			for (uint32_t k = 0; k < FIRST; ++k) { wrong.g.sh_1[k] = s.g.sh_1[k]; }
			for (uint32_t k = 0; k < HIGH_3; ++k) { wrong.high[k] = s.high[k]; }
			unturned.push_back(wrong);
			wrong = right;
			wrong.g.rotation = transform.basis.orthonormalized().get_rotation_quaternion() * s.g.rotation;
			wrong.g.scale = s.g.scale * transform.basis.get_scale_abs();
			per_axis.push_back(wrong);
		}
		const auto image_of = [&](const LocalVector<Splat> &p_splats, const char *p_what) {
			Stage stage(world_of(data_of(p_splats, HIGH_3), Kind::RESIDENT, String()), Transform3D());
			return stage.drawn(false, String(named.name) + ": " + p_what);
		};
		const Image reference = image_of(expected, "transformed source splats");
		if (reference.bytes.is_empty()) { continue; }
		for (Kind kind : { Kind::RESIDENT, Kind::PAGED }) {
			const String what = String(named.name) + (kind == Kind::PAGED ? ", paged" : ", resident");
			const TempFile file("gpu"), output("gpu_baked");
			const Ref<GaussianSplatWorld> world = world_of(data, kind, file.path);
			if (world.is_null()) {
				FAIL(what, ": fixture");
				continue;
			}
			Stage stage(world, transform);
			if (placeable) {
				// The route places this one itself and turns the view direction in the shader: the SH bake against the shader.
				const Image native = stage.drawn(false, what + ", placed by the route");
				if (native.bytes.is_empty()) { continue; }
				const Difference d = compare(native, reference);
				MESSAGE(what, ": route placement against transformed splats: ", d.pixels, " pixels, largest ", d.largest);
				CHECK_MESSAGE(d.pixels <= SAME_PIXELS, what);
			} else {
				// Nothing places this one, so it is not drawn, next to an object or alone, and never at its authored positions.
				stage.show_object(true);
				Image before;
				const auto object_only = TestGaussianSplatting::gs_pump_until([&]() {
					before = stage.frame();
					return !before.bytes.is_empty() && before.lit(false) > 0;
				});
				if (!object_only.ready()) {
					FAIL(what, ": the object never drew ", object_only.describe());
					continue;
				}
				CHECK_MESSAGE(before.lit(true) == 0, what, ": the unbaked world draws ", before.lit(true), " pixels");
				CHECK_FALSE(stage.route_draws_world());
				stage.show_object(false);
				int64_t most = 0; // The authored world surrounds the camera, so it would light either part.
				bool read = true;
				for (int i = 0; i < 12 && read; ++i) {
					before = stage.frame();
					read = !before.bytes.is_empty();
					if (read && i >= 4) { most = MAX(most, before.lit(true) + before.lit(false)); } // The object may need a frame to go.
				}
				CHECK_MESSAGE(read, what);
				CHECK_MESSAGE(most == 0, what, ": alone, the unbaked world draws ", most, " pixels");
			}
			CHECK_MESSAGE(stage.world_node->bake_transform(kind == Kind::PAGED ? output.path : String()) == OK, what);
			const Image both = stage.drawn(true, what);
			const Image alone = stage.drawn(false, what);
			if (both.bytes.is_empty() || alone.bytes.is_empty()) { continue; }
			const Difference d = compare(alone, reference);
			MESSAGE(what, ": baked against transformed splats: ", d.pixels, " pixels, largest ", d.largest, "; world lit ", alone.lit(true), " alone, ", both.lit(true), " with object");
			CHECK_MESSAGE(d.pixels <= SAME_PIXELS, what);
			CHECK_MESSAGE(Math::abs(alone.lit(true) - both.lit(true)) <= SAME_PIXELS, what);
		}
		// The controls: the comparison sees SH that was not turned and a scale multiplied axis by axis.
		if (named.turns) {
			const Image wrong = image_of(unturned, "SH left as it was");
			const int64_t pixels = wrong.bytes.is_empty() ? 0 : compare(wrong, reference).pixels;
			MESSAGE(String(named.name), ": control, SH not turned: ", pixels, " pixels");
			CHECK_MESSAGE(pixels >= WRONG_PIXELS, String(named.name));
		}
		if (named.stretches) {
			const Image wrong = image_of(per_axis, "scale multiplied per axis");
			const int64_t pixels = wrong.bytes.is_empty() ? 0 : compare(wrong, reference).pixels;
			MESSAGE(String(named.name), ": control, scale per axis: ", pixels, " pixels");
			CHECK_MESSAGE(pixels >= WRONG_PIXELS, String(named.name));
		}
	}
}

TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] world kinds: a quantized world that mixes DC encodings stays quantized and draws its colours on the HLOD route, alone and next to a splat object") {
	if (!gpu_ready()) { FAIL("WorldSceneTree GPU harness required"); return; }
	const RouteDefaults settings;
	RandomPCG rng(0x17u);
	LocalVector<Splat> mixed, uniform, misread;
	for (int i = 0; i < 90; ++i) {
		Splat s = random_splat(rng, 0.0f, 0.08f, 0.25f);
		s.g.position += Vector3(0.0f, 1.2f, -5.0f);
		const Color colour = random_colour(rng);
		set_colour(s, colour, false);
		uniform.push_back(s);
		set_colour(s, colour, i % 2 == 1);
		mixed.push_back(s);
		s.g.render_meta = gaussian_set_dc_encoding(0u, GAUSSIAN_DC_ENCODING_LINEAR_RGB);
		misread.push_back(s);
	}
	g_quantization_config.per_chunk_quantization = true;
	const auto image_of = [&](const LocalVector<Splat> &p_splats, const char *p_what) {
		Stage stage(world_of(data_of(p_splats, 0), Kind::RESIDENT, String()), Transform3D());
		return stage.drawn(false, p_what);
	};
	const Image reference = image_of(uniform, "the same colours in one encoding");
	const Image wrong = image_of(misread, "legacy splats read as linear");
	if (reference.bytes.is_empty() || wrong.bytes.is_empty()) { return; }
	MESSAGE("control, legacy read as linear: ", compare(wrong, reference).pixels, " pixels");
	CHECK(compare(wrong, reference).pixels >= WRONG_PIXELS);
	for (Kind kind : { Kind::RESIDENT, Kind::TREE, Kind::PAGED }) {
		for (bool switched_on_later : { false, true }) {
			const String what = vformat("mixed DC, kind %d%s", int(kind), switched_on_later ? ", quantized after it was submitted" : "");
			const TempFile file("gpu_dc");
			const Ref<GaussianSplatWorld> world = world_of(data_of(mixed, 0), kind, file.path);
			if (world.is_null()) {
				FAIL(what, ": fixture");
				continue;
			}
			g_quantization_config.per_chunk_quantization = !switched_on_later;
			Stage stage(world, Transform3D());
			if (switched_on_later) {
				const Image plain = stage.drawn(false, what + " (still unquantized)");
				CHECK_FALSE(stage.renderer()->get_instance_pipeline_buffers().quantization_required);
				if (!plain.bytes.is_empty()) { CHECK(compare(plain, reference).pixels <= SAME_PIXELS); }
				g_quantization_config.per_chunk_quantization = true;
				stage.frame();
			}
			for (bool with_object : { true, false }) {
				const Image image = stage.drawn(with_object, what);
				if (image.bytes.is_empty()) { continue; }
				const auto &buffers = stage.renderer()->get_instance_pipeline_buffers();
				CHECK_MESSAGE((buffers.quantization_required && buffers.quantization_buffer.is_valid()), what, ": not quantized");
				CHECK_MESSAGE(world->has_hlod_paged_source() == (kind == Kind::PAGED), what, ": the payload was loaded into memory");
				if (with_object) {
					CHECK_MESSAGE(Math::abs(image.lit(true) - reference.lit(true)) <= SAME_PIXELS, what);
				} else {
					const Difference d = compare(image, reference);
					MESSAGE(what, ": against one encoding: ", d.pixels, " pixels, largest ", d.largest);
					CHECK_MESSAGE(d.pixels <= SAME_PIXELS, what);
				}
			}
		}
	}
}

// The route uploads what it draws while it draws. Handing the splats over must not upload a copy of all of them.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] world kinds: a world that replaces another one does not upload all its splats when it is applied") {
	if (!gpu_ready()) { FAIL("WorldSceneTree GPU harness required"); return; }
	const RouteDefaults settings;
	RenderingDevice *rd = RenderingDevice::get_singleton();
	const auto buffers = [&]() { return int64_t(rd->get_memory_usage(RenderingDevice::MEMORY_BUFFERS)); };
	RandomPCG rng(0x93u);
	LocalVector<Splat> splats;
	for (int i = 0; i < 20000; ++i) { splats.push_back(random_splat(rng, 0.0f)); }
	const int64_t copy = int64_t(splats.size()) * int64_t(sizeof(PackedGaussian));
	{
		// The oracle sees such a copy.
		const Ref<GaussianData> data = data_of(splats, 0);
		const int64_t before = buffers();
		const RID buffer = data->create_gpu_buffer(rd);
		const int64_t grown = buffers() - before;
		if (buffer.is_valid()) { rd->free(buffer); }
		if (grown < copy) { FAIL("forcing premise: a copy of ", copy, " B changed the device memory by ", grown, " B"); return; }
	}
	for (const Kind kind : { Kind::RESIDENT, Kind::TREE }) {
		const String what = kind == Kind::TREE ? "a world with a tree" : "a world without a tree";
		const Transform3D place(Basis(), Vector3(0.0f, 1.2f, -5.0f));
		Stage stage(world_of(data_of(splats, 0), kind, String()), place);
		if (stage.drawn(false, what + ", the first").bytes.is_empty()) { return; }
		const Ref<GaussianSplatWorld> next = world_of(data_of(splats, 0), kind, String());
		const int64_t before = buffers();
		stage.world_node->set_world(next);
		stage.world_node->apply_world();
		const int64_t grown = buffers() - before;
		MESSAGE(what, ": ", grown, " B more in buffers after apply_world(), a copy of its splats has ", copy, " B");
		CHECK_MESSAGE(grown < copy / 2, what, " was uploaded when it was applied: ", grown, " B more, its splats have ", copy, " B");
		if (stage.drawn(false, what + ", the second").bytes.is_empty()) { return; }
		const Dictionary stats = stage.manager->get_global_stats();
		CHECK_MESSAGE((int(stats["buffer_count"]) == 0 && int64_t(stats["total_gaussians"]) == 0), what, ": the manager counts ", int(stats["buffer_count"]), " buffers without a dynamic asset");
	}
	{
		// Neither does a renderer that is handed a dynamic asset. Two of them share it, get the same data again and then more
		// splats: no copy may appear on the device, and none may stay behind when the data is taken away (#1550).
		Stage stage(world_of(data_of(splats, 0), Kind::RESIDENT, String()), Transform3D());
		const Ref<GaussianData> first = data_of(splats, 0);
		for (int i = 0; i < 10000; ++i) { splats.push_back(random_splat(rng, 0.0f)); }
		const Ref<GaussianData> second = data_of(splats, 0);
		Ref<GaussianSplatAsset> asset;
		asset.instantiate();
		asset->set_asset_type(GaussianSplatAsset::ASSET_TYPE_DYNAMIC);
		CHECK(asset->populate_from_gaussian_data(first) == OK);
		Ref<GaussianSplatRenderer> renderers[2];
		for (Ref<GaussianSplatRenderer> &renderer : renderers) {
			renderer = Ref<GaussianSplatRenderer>(memnew(GaussianSplatRenderer(rd)));
			renderer->set_gaussian_asset(asset);
		}
		const auto finish_frees = [&]() { for (int i = 0; i < 4; ++i) { rd->swap_buffers(false); } }; // The device frees a buffer a few frames later.
		finish_frees();
		const int64_t before = buffers();
		int64_t most = before;
		for (const Ref<GaussianData> &data : { first, first, second }) {
			for (const Ref<GaussianSplatRenderer> &renderer : renderers) {
				CHECK(renderer->apply_submission_payload(data) == OK);
				CHECK(renderer->get_gaussian_data() == data);
				most = MAX(most, buffers());
			}
		}
		for (const Ref<GaussianSplatRenderer> &renderer : renderers) { CHECK(renderer->apply_submission_payload(Ref<GaussianData>()) == OK); }
		finish_frees();
		const int64_t left = buffers() - before;
		MESSAGE("a dynamic asset: at most ", most - before, " B more in buffers, ", left, " B left after the data was taken away, a copy has ", copy, " B");
		CHECK_MESSAGE(most - before < copy / 2, "a dynamic asset was uploaded for a renderer: ", most - before, " B more");
		CHECK_MESSAGE(left < copy / 2, "a copy of a dynamic asset stayed on the device: ", left, " B");
	}
}

} // namespace TestHlodWorldKinds
