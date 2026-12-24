extern "C" int test_hlod_shadow_face_cull_cpp_force_link() { return 0; }
#include "test_macros.h"
#include "../renderer/hlod_shadow_face_cull.h"
#include "../renderer/hlod_shadow_light_view.h"
#include "../renderer/gaussian_gpu_layout.h"

#include "core/math/random_pcg.h"

#include <cmath>
#include <cstring>

// Per light view caster lists (renderer/hlod_shadow_face_cull.h). CPU only. The central property: a record the list drops
// from a view has no splat whose quad gs_shadow_caster.glsl would keep, so the view's depth is unchanged. The shader's
// keep/reject decision is mirrored here in float32, line for line (gs_shadow_caster.glsl main, clip to depth tests).
namespace TestHlodShadowFaceCull {
using namespace gs_shadow_face_cull;

struct Splat {
	Vector3 position; // Frame-relative, as the shader's frame_position.
	float cov[6]; // xx, xy, xz, yy, yz, zz
	float opacity = 1.0f;
};

// gs_shadow_caster.glsl: clip -> support against the side planes -> footprint extent -> view-rect cull -> far/near depth
// tests. p_support_test false is the shader before it had the second step.
static bool shader_keeps(const Projection &p_m, const Splat &p_s, const Vector2 &p_size, uint32_t p_mode, bool p_support_test = true) {
	const float v[4] = { p_s.position.x, p_s.position.y, p_s.position.z, 1.0f };
	float clip[4];
	for (int r = 0; r < 4; ++r) {
		clip[r] = 0.0f;
		for (int c = 0; c < 4; ++c) { clip[r] += float(p_m.columns[c][r]) * v[c]; }
	}
	const bool perspective = p_mode == 2u;
	if (!(std::fabs(clip[3]) > 1e-6f) || (perspective && clip[3] <= 1e-6f)) { return false; }
	const float threshold = gs_shadow_caster::kAlphaThreshold;
	if (!(p_s.opacity >= threshold)) { return false; }
	const float sigma_extent = std::sqrt(std::fmax(2.0f * std::log(p_s.opacity / threshold), 0.0f));
	for (int axis = 0; axis < 2 && perspective && p_support_test; ++axis) {
		const float bound = 1.0f + 2.6f / p_size[axis];
		for (const float sign : { -1.0f, 1.0f }) {
			float plane[3];
			for (int c = 0; c < 3; ++c) { plane[c] = bound * float(p_m.columns[c][3]) + sign * float(p_m.columns[c][axis]); }
			if (gs_shadow_caster::support_beyond_side(bound * clip[3] + sign * clip[axis], plane, p_s.cov, sigma_extent)) { return false; }
		}
	}
	const float ndc[3] = { clip[0] / clip[3], clip[1] / clip[3], clip[2] / clip[3] };
	const float half_x = 0.5f * p_size.x, half_y = 0.5f * p_size.y;
	float jx[3], jy[3];
	for (int c = 0; c < 3; ++c) {
		jx[c] = float(p_m.columns[c][0]) * half_x;
		jy[c] = float(p_m.columns[c][1]) * half_y;
	}
	if (perspective) {
		for (int c = 0; c < 3; ++c) {
			const float jw = float(p_m.columns[c][3]);
			jx[c] = (jx[c] - ndc[0] * (half_x * jw)) / clip[3];
			jy[c] = (jy[c] - ndc[1] * (half_y * jw)) / clip[3];
		}
	}
	const float *k = p_s.cov;
	auto mul = [k](const float *p_v, float *r_out) {
		r_out[0] = k[0] * p_v[0] + k[1] * p_v[1] + k[2] * p_v[2];
		r_out[1] = k[1] * p_v[0] + k[3] * p_v[1] + k[4] * p_v[2];
		r_out[2] = k[2] * p_v[0] + k[4] * p_v[1] + k[5] * p_v[2];
	};
	float cjx[3], cjy[3];
	mul(jx, cjx);
	mul(jy, cjy);
	const float a_raw = jx[0] * cjx[0] + jx[1] * cjx[1] + jx[2] * cjx[2];
	const float b = jx[0] * cjy[0] + jx[1] * cjy[1] + jx[2] * cjy[2];
	const float c_raw = jy[0] * cjy[0] + jy[1] * cjy[1] + jy[2] * cjy[2];
	const float low_pass = gs_shadow_caster::kLowPassTexels2;
	const gs_shadow_caster::FootprintEigen e = gs_shadow_caster::footprint_eigenvalues(a_raw, b, c_raw, low_pass);
	if (!(e.major > 0.0f) || std::isinf(e.major)) { return false; }
	const float a = a_raw + low_pass, c = c_raw + low_pass;
	float ax = a >= c ? 1.0f : 0.0f, ay = a >= c ? 0.0f : 1.0f;
	if (std::fabs(b) > 1e-12f) {
		ax = a >= c ? e.major - c : b;
		ay = a >= c ? b : e.major - a;
		const float len = std::sqrt(ax * ax + ay * ay);
		ax /= len;
		ay /= len;
	}
	const float s0 = std::sqrt(e.major) * sigma_extent, s1 = std::sqrt(e.minor) * sigma_extent;
	const float extent_x = (std::fabs(ax * s0) + std::fabs(-ay * s1)) / half_x;
	const float extent_y = (std::fabs(ay * s0) + std::fabs(ax * s1)) / half_y;
	if (std::fabs(ndc[0]) > 1.0f + extent_x || std::fabs(ndc[1]) > 1.0f + extent_y || ndc[2] < 0.0f) { return false; }
	const bool pancaked = p_mode == 1u && ndc[2] >= 0.9999f;
	return pancaked || ndc[2] <= 1.0f;
}

static void covariance(const Basis &p_rotation, const Vector3 &p_scale, float r_cov[6]) {
	const Basis rs = p_rotation * Basis::from_scale(p_scale);
	const Basis cov = rs * rs.transposed();
	r_cov[0] = cov.rows[0][0];
	r_cov[1] = cov.rows[0][1];
	r_cov[2] = cov.rows[0][2];
	r_cov[3] = cov.rows[1][1];
	r_cov[4] = cov.rows[1][2];
	r_cov[5] = cov.rows[2][2];
}

struct ViewCase {
	Projection clip; // Frame-relative clip, exactly what the caster receives.
	Vector2i size;
	uint32_t mode = 0; // 1 = directional pancake, 2 = perspective.
	Vector3 light;
	const char *name = "";
};

static LocalVector<ViewCase> views(const Vector3 &p_camera) {
	LocalVector<ViewCase> out;
	const Vector3 light(3.0f, 6.0f, -4.0f);
	const float range = 32.0f;
	Transform3D base;
	base.basis = Basis::from_euler(Vector3(-0.3f, 0.4f, 0.1f));
	base.origin = light;
	const Vector3 normals[] = { Vector3(+1, 0, 0), Vector3(-1, 0, 0), Vector3(0, -1, 0), Vector3(0, +1, 0), Vector3(0, 0, +1), Vector3(0, 0, -1) };
	const Vector3 ups[] = { Vector3(0, -1, 0), Vector3(0, -1, 0), Vector3(0, 0, -1), Vector3(0, 0, +1), Vector3(0, -1, 0), Vector3(0, -1, 0) };
	Projection cube;
	cube.set_perspective(90.0f, 1.0f, 0.025f, range);
	for (int face = 0; face < 6; ++face) {
		ViewCase v;
		// Cube faces arrive with flip_y = false (_gaussian_shadow_setup_omni_cube).
		v.clip = gs_shadow_caster::frame_relative_shadow_clip(cube, base * Transform3D().looking_at(normals[face], ups[face]), false, p_camera);
		v.size = Vector2i(512, 512);
		v.mode = 2;
		v.light = light;
		v.name = "omni_face";
		out.push_back(v);
	}
	Projection spot;
	spot.set_perspective(2.0f * 35.0f, 1.0f, 0.025f, 40.0f);
	ViewCase s;
	s.clip = gs_shadow_caster::frame_relative_shadow_clip(spot, base, true, p_camera);
	s.size = Vector2i(1024, 1024);
	s.mode = 2;
	s.light = light;
	s.name = "spot";
	out.push_back(s);
	Projection ortho;
	ortho.set_orthogonal(-20.0f, 20.0f, -20.0f, 20.0f, 0.0f, 60.0f);
	ViewCase d;
	d.clip = gs_shadow_caster::frame_relative_shadow_clip(ortho, base, true, p_camera);
	d.size = Vector2i(2048, 2048);
	d.mode = 1;
	d.light = light;
	d.name = "directional";
	out.push_back(d);
	return out;
}

// Random boxes around the light (many outside every view), each filled with splats whose three-sigma support stays
// inside it. Returns how many dropped boxes still had a kept splat (must be 0) and how many boxes were dropped.
static void sweep(bool p_unsafe, uint32_t &r_violations, uint32_t &r_dropped, uint32_t &r_boxes) {
	r_violations = r_dropped = r_boxes = 0;
	RandomPCG rng(0x5eed1234u);
	for (const Vector3 &camera : { Vector3(), Vector3(-37.5f, 2.0f, 61.0f) }) {
		for (const ViewCase &v : views(camera)) {
			const View view(v.clip, camera, v.size, v.mode == 2, p_unsafe ? 0.0 : kGuardTexels);
			for (int box_index = 0; box_index < 900; ++box_index) {
				// Two thirds anywhere around the light, one third close to it (where the perspective footprint is largest).
				const float spread = box_index % 3 == 2 ? 12.0f : 70.0f;
				const Vector3 center = v.light + Vector3(rng.random(-spread, spread), rng.random(-spread, spread), rng.random(-spread, spread));
				const Vector3 half(rng.random(0.2f, 6.0f), rng.random(0.2f, 6.0f), rng.random(0.2f, 6.0f));
				const AABB box(center - half, half * 2.0f);
				const AABB tested = p_unsafe ? AABB(box.get_center(), Vector3()) : box;
				const bool dropped = view.box_outside(tested);
				++r_boxes;
				r_dropped += dropped ? 1u : 0u;
				if (!dropped) { continue; }
				bool kept = false;
				for (int i = 0; i < 48 && !kept; ++i) {
					const float max_sigma = std::fmin(half.x, std::fmin(half.y, half.z)) / 3.0f;
					// Every third splat is as large as the box allows: the worst case for the support bound.
					const float sigma_hi = (i % 3 == 0) ? max_sigma : rng.random(0.001f, max_sigma);
					const Vector3 scale(sigma_hi, rng.random(0.0005f, sigma_hi), rng.random(0.0005f, sigma_hi));
					const Basis rotation(Quaternion(Vector3(rng.randf() - 0.5f, rng.randf() - 0.5f, rng.randf() - 0.5f).normalized(),
							rng.random(0.0f, 6.2831853f)));
					const float reach = 3.0f * std::fmax(scale.x, std::fmax(scale.y, scale.z));
					Vector3 p;
					for (int a = 0; a < 3; ++a) {
						const float lo = box.position[a] + reach, hi = box.position[a] + box.size[a] - reach;
						// Hug the faces too: corners and edges are where an unsafe cull leaks.
						p[a] = (i % 2 == 0) ? (rng.randf() < 0.5f ? lo : hi) : rng.random(lo, std::fmax(lo, hi));
					}
					Splat s;
					s.position = p - camera;
					covariance(rotation, scale, s.cov);
					s.opacity = rng.random(0.5f, 1.0f);
					kept = shader_keeps(v.clip, s, Vector2(v.size), v.mode);
				}
				r_violations += kept ? 1u : 0u;
			}
		}
	}
}

TEST_CASE("[GaussianSplatting][HLOD][ShadowCasters][ViewLists] no dropped record has a splat the caster shader keeps") {
	uint32_t violations = 0, dropped = 0, boxes = 0;
	sweep(false, violations, dropped, boxes);
	MESSAGE("view-list sweep: dropped ", dropped, " of ", boxes, " boxes; violations ", violations);
	CHECK_MESSAGE(violations == 0, "dropped boxes with a kept splat: ", violations, " of ", dropped);
	// The lists must actually shrink views; a culler that drops nothing would pass the line above vacuously.
	CHECK_MESSAGE(dropped * 4 > boxes, "dropped ", dropped, " of ", boxes);
}

TEST_CASE("[GaussianSplatting][HLOD][ShadowCasters][ViewLists] the sweep detects an unsafe centre-only culler") {
	// Negative control for the case above: culling by the box centre with no guard band drops records that still reach
	// the view, and the same corpus and shader mirror must see it.
	uint32_t violations = 0, dropped = 0, boxes = 0;
	sweep(true, violations, dropped, boxes);
	CHECK_MESSAGE(violations > 0, "the corpus cannot detect an unsafe cull (", dropped, " dropped)");
}

TEST_CASE("[GaussianSplatting][HLOD][ShadowCasters][ViewLists] a splat casts into a perspective view exactly when its support reaches it") {
	// Around an omni lamp, many of them beside it, where the linearised footprint grows without bound. The truth is taken
	// from points on the support ellipsoid, not from the footprint.
	RandomPCG rng(0x0a11face);
	uint32_t reaching = 0, lost = 0, spurious = 0, spurious_before = 0;
	for (const ViewCase &v : views(Vector3())) {
		if (v.mode != 2u) { continue; }
		for (int i = 0; i < 4000; ++i) {
			const float away = rng.random(0.8f, 8.0f);
			const Vector3 direction = Vector3(rng.randf() - 0.5f, rng.randf() - 0.5f, rng.randf() - 0.5f).normalized();
			const Vector3 scale = Vector3(rng.random(0.005f, 0.06f), rng.random(0.005f, 0.06f), rng.random(0.005f, 0.06f)) * away;
			const Basis rotation(Quaternion(Vector3(rng.randf() - 0.5f, rng.randf() - 0.5f, rng.randf() - 0.5f).normalized(), rng.random(0.0f, 6.28f)));
			Splat s;
			s.position = v.light + direction * away;
			covariance(rotation, scale, s.cov);
			const float sigma_extent = std::sqrt(2.0f * std::log(s.opacity / gs_shadow_caster::kAlphaThreshold));
			// Inside: some point of the ellipsoid projects into the view, by a clear margin. Outside: none comes near it.
			bool inside = false, near_view = false;
			for (int k = 0; k < 300; ++k) {
				const float h = 1.0f - (2.0f * k + 1.0f) / 300.0f, a = float(k) * 2.3999632f, q = std::sqrt(1.0f - h * h);
				const Vector3 p = s.position + rotation.xform(Vector3(q * std::cos(a), h, q * std::sin(a)) * scale) * sigma_extent;
				float clip[4];
				for (int r = 0; r < 4; ++r) {
					clip[r] = float(v.clip.columns[0][r]) * p.x + float(v.clip.columns[1][r]) * p.y + float(v.clip.columns[2][r]) * p.z + float(v.clip.columns[3][r]);
				}
				const float side = std::fmax(std::fabs(clip[0]), std::fabs(clip[1]));
				inside = inside || (clip[3] > 0.05f && side < 0.98f * clip[3]);
				near_view = near_view || (clip[3] > 0.0f && side < 1.1f * clip[3]) || side < 0.02f;
			}
			const bool kept = shader_keeps(v.clip, s, Vector2(v.size), v.mode);
			const bool kept_before = shader_keeps(v.clip, s, Vector2(v.size), v.mode, false);
			reaching += inside;
			lost += inside && kept_before && !kept; // The new step must not take a real caster away.
			spurious += !near_view && kept;
			spurious_before += !near_view && kept_before;
		}
	}
	MESSAGE("reaching ", reaching, "; lost ", lost, "; cast without reaching the view: ", spurious, ", before ", spurious_before);
	CHECK(reaching > 2000);
	CHECK(lost == 0);
	CHECK(spurious == 0);
	CHECK(spurious_before > 100); // Without the step this corpus shows the defect.
}

TEST_CASE("[GaussianSplatting][HLOD][ShadowCasters][ViewLists] boxes behind, beyond far and through the light") {
	const Vector3 camera(10.0f, 0.0f, 0.0f);
	Projection cube;
	cube.set_perspective(90.0f, 1.0f, 0.025f, 32.0f);
	Transform3D light; // At the origin, face looking down -Z.
	const View view(gs_shadow_caster::frame_relative_shadow_clip(cube, light, false, camera), camera, Vector2i(512, 512), true);
	CHECK(view.box_outside(AABB(Vector3(-1, -1, 5), Vector3(2, 2, 2)))); // Behind the face.
	CHECK(view.box_outside(AABB(Vector3(-1, -1, -60), Vector3(2, 2, 2)))); // Beyond the far plane.
	CHECK(view.box_outside(AABB(Vector3(30, -1, -12), Vector3(2, 2, 2)))); // Off the side.
	CHECK_FALSE(view.box_outside(AABB(Vector3(-1, -1, -1), Vector3(2, 2, 2)))); // Contains the light.
	CHECK_FALSE(view.box_outside(AABB(Vector3(-1, -1, -12), Vector3(2, 2, 2)))); // In front.
	CHECK_FALSE(view.box_outside(AABB(Vector3(-1, -1, -33), Vector3(2, 2, 2)))); // Straddles far.
	CHECK_FALSE(View().box_outside(AABB(Vector3(-1, -1, 5), Vector3(2, 2, 2)))); // No view: never cull.
	AABB nan_box(Vector3(NAN, 0, 0), Vector3(1, 1, 1));
	CHECK_FALSE(view.box_outside(nan_box));
	// A directional cascade never culls in front of its near plane: those casters are pancaked.
	Projection ortho;
	ortho.set_orthogonal(-5.0f, 5.0f, -5.0f, 5.0f, 1.0f, 20.0f);
	const View cascade(gs_shadow_caster::frame_relative_shadow_clip(ortho, light, true, camera), camera, Vector2i(1024, 1024), false);
	CHECK_FALSE(cascade.box_outside(AABB(Vector3(-1, -1, 40), Vector3(2, 2, 2))));
	CHECK(cascade.box_outside(AABB(Vector3(-1, -1, -60), Vector3(2, 2, 2))));
}

static gs_shadow_caster::FrameRecord record_of(uint32_t p_draws) {
	gs_shadow_caster::FrameRecord r;
	r.valid = true;
	r.draw_count = p_draws;
	r.bundle_builds = 7;
	r.draw_list_upload = 11;
	r.max_chunk_splats = 64;
	return r;
}

static InstanceDataGPU identity_row() {
	InstanceDataGPU row = {};
	row.rotation[3] = 1.0f;
	row.translation_scale[3] = 1.0f;
	row.ids[1] = GS_INSTANCE_FLAG_ROTATION_IDENTITY | GS_INSTANCE_FLAG_SCALE_IDENTITY | GS_INSTANCE_FLAG_TRANSLATION_ZERO;
	return row;
}

TEST_CASE("[GaussianSplatting][HLOD][ShadowCasters][ViewLists] lists keep unbounded records and skip non-casting rows like the shader") {
	// Draws: 0 world (bounded, far behind), 1 world (bounded, in view), 2 object (unknown support), 3 object of a
	// non-casting row, 4 object of a row past the uploaded flags and rows (the shader decides).
	gs_shadow_refresh::PublishedContent content;
	content.gpu_draws.resize(5);
	content.geometry.resize(5);
	const uint32_t draw_rows[5] = { 0, 0, 1, 2, 9 };
	for (uint32_t i = 0; i < 5; ++i) {
		content.gpu_draws[i] = DrawnNodeGPU{};
		content.gpu_draws[i].instance_id = draw_rows[i];
	}
	content.geometry[0].bounds = AABB(Vector3(-1, -1, 50), Vector3(2, 2, 2));
	content.geometry[0].support_kind = SUPPORT_WORLD_NODE_AABB;
	content.geometry[1].bounds = AABB(Vector3(-1, -1, -10), Vector3(2, 2, 2));
	content.geometry[1].support_kind = SUPPORT_WORLD_NODE_AABB;
	content.geometry[2].bounds = AABB(Vector3(-1, -1, -1), Vector3(2, 2, 2)); // support_kind unknown
	content.geometry[3].bounds = AABB(Vector3(-1, -1, -1), Vector3(2, 2, 2));
	content.geometry[3].support_kind = SUPPORT_LOCAL_SPHERE;
	content.geometry[3].support_radius = 1.0f;
	content.geometry[4] = content.geometry[3];
	LocalVector<InstanceDataGPU> rows;
	LocalVector<real_t> margins;
	for (int r = 0; r < 3; ++r) {
		rows.push_back(identity_row());
		margins.push_back(0.0f);
	}
	rows[1].translation_scale[2] = 80.0f; // Object row 1 is far behind the face, but its support is unknown.
	rows[2].translation_scale[2] = -10.0f;
	LocalVector<uint32_t> casts;
	casts.push_back(1);
	casts.push_back(1);
	casts.push_back(0); // Row 2 does not cast.
	Snapshot snapshot;
	snapshot.build(record_of(5), content, rows, margins, 42);
	if (!snapshot.valid) {
		FAIL("snapshot refused a consistent list");
		return;
	}
	CHECK(snapshot.known[0] == 1);
	CHECK(snapshot.known[2] == 0);
	CHECK(snapshot.known[4] == 0); // Row 9 has no row data.
	Projection cube;
	cube.set_perspective(90.0f, 1.0f, 0.025f, 32.0f);
	const View view(gs_shadow_caster::frame_relative_shadow_clip(cube, Transform3D(), false, Vector3()), Vector3(), Vector2i(512, 512), true);
	LocalVector<uint32_t> list;
	ListStats stats;
	build_view_list(snapshot, casts, view, list, stats);
	if (list.size() != 3) {
		FAIL("expected draws 1, 2, 4; got ", list.size());
		return;
	}
	CHECK(list[0] == 1);
	CHECK(list[1] == 2);
	CHECK(list[2] == 4);
	CHECK(stats.culled_outside == 1);
	CHECK(stats.culled_noncasting == 1);
	CHECK(stats.unbounded == 2);
	CHECK_FALSE(stats.placeholder);
	// One-route PR-8: a world placed by its node maps its node boxes by the row. Half a turn about Y and 45 m along +Z
	// bring record 0 (z 50..52) in front of the face (z -7..-5) and record 1 (z -10..-8) behind it (z 53..55).
	gs_hlod_world_placement::fill_row(Transform3D(Basis(Vector3(0, 1, 0), Math::PI), Vector3(0, 0, 45)), rows[0]);
	snapshot.build(record_of(5), content, rows, margins, 42);
	build_view_list(snapshot, casts, view, list, stats);
	CHECK(snapshot.known[0] == 1);
	CHECK(snapshot.known[1] == 1);
	if (list.size() != 3) {
		FAIL("placed world: expected draws 0, 2, 4; got ", list.size());
		return;
	}
	CHECK(list[0] == 0);
	CHECK(list[1] == 2);
	CHECK(list[2] == 4);
	CHECK(stats.culled_outside == 1);
	// A world row the frame cannot represent keeps every world record.
	rows[0].ids[1] = 0;
	rows[0].translation_scale[3] = 0.0f;
	snapshot.build(record_of(5), content, rows, margins, 42);
	build_view_list(snapshot, casts, view, list, stats);
	CHECK(stats.culled_outside == 0);
	CHECK(list.size() == 4);
}

TEST_CASE("[GaussianSplatting][HLOD][ShadowCasters][ViewLists] a placed world's support encloses its mapped node box") {
	// One-route PR-8: record_support of a world record placed by rotation, translation and uniform scale contains every
	// corner of the node AABB mapped by the row exactly as the caster maps it (rotation by the row's quaternion, then the
	// scale), plus the margin.
	gs_shadow_refresh::Geometry geometry;
	geometry.bounds = AABB(Vector3(-3.0f, 0.5f, 10.0f), Vector3(4.0f, 1.5f, 2.5f));
	geometry.support_kind = SUPPORT_WORLD_NODE_AABB;
	InstanceDataGPU row = identity_row();
	const Transform3D placement(Basis(Vector3(1.0f, 2.0f, -0.5f).normalized(), 2.1f).scaled(Vector3(2.5f, 2.5f, 2.5f)), Vector3(300.0f, -20.0f, 75.0f));
	gs_hlod_world_placement::fill_row(placement, row);
	AABB box;
	if (!record_support(geometry, 0, row, 0.25f, box)) {
		FAIL("a placed world record was left unbounded");
		return;
	}
	const Quaternion q(row.rotation[0], row.rotation[1], row.rotation[2], row.rotation[3]);
	const Vector3 t(row.translation_scale[0], row.translation_scale[1], row.translation_scale[2]);
	for (int corner = 0; corner < 8; ++corner) {
		const Vector3 p = geometry.bounds.get_endpoint(corner);
		const Vector3 mapped = q.xform(p * row.translation_scale[3]) + t;
		CHECK(box.grow(-0.25f).has_point(mapped));
		CHECK(box.has_point(mapped + Vector3(0.24f, -0.24f, 0.24f))); // The margin is kept around the mapped box.
	}
	// Discriminating: the identity-placed box does not contain the mapped corners.
	CHECK_FALSE(geometry.bounds.grow(0.25f).has_point(q.xform(geometry.bounds.get_endpoint(0) * row.translation_scale[3]) + t));
	// The identity row keeps the node box exactly.
	if (!record_support(geometry, 0, identity_row(), 0.0f, box)) {
		FAIL("an identity world record was left unbounded");
		return;
	}
	CHECK(box == geometry.bounds);
}

TEST_CASE("[GaussianSplatting][HLOD][ShadowCasters][ViewLists] an empty view keeps one record proven to emit nothing") {
	gs_shadow_refresh::PublishedContent content;
	content.gpu_draws.resize(2);
	content.geometry.resize(2);
	for (uint32_t i = 0; i < 2; ++i) {
		content.gpu_draws[i] = DrawnNodeGPU{};
		content.geometry[i].bounds = AABB(Vector3(-1, -1, 40.0f + 5.0f * i), Vector3(2, 2, 2));
		content.geometry[i].support_kind = SUPPORT_WORLD_NODE_AABB;
	}
	LocalVector<InstanceDataGPU> rows;
	rows.push_back(identity_row());
	LocalVector<real_t> margins;
	margins.push_back(0.0f);
	LocalVector<uint32_t> casts;
	casts.push_back(1);
	Snapshot snapshot;
	snapshot.build(record_of(2), content, rows, margins, 1);
	Projection cube;
	cube.set_perspective(90.0f, 1.0f, 0.025f, 32.0f);
	const View view(gs_shadow_caster::frame_relative_shadow_clip(cube, Transform3D(), false, Vector3()), Vector3(), Vector2i(512, 512), true);
	LocalVector<uint32_t> list;
	ListStats stats;
	build_view_list(snapshot, casts, view, list, stats);
	if (list.size() != 1) {
		FAIL("expected one placeholder record, got ", list.size());
		return;
	}
	CHECK(list[0] == 0);
	CHECK(stats.placeholder);
	CHECK(stats.culled_outside == 2);
}

TEST_CASE("[GaussianSplatting][HLOD][ShadowCasters][ViewLists] a snapshot serves only its exact list and RS frame") {
	gs_shadow_refresh::PublishedContent content;
	content.gpu_draws.resize(1);
	content.geometry.resize(1);
	content.gpu_draws[0] = DrawnNodeGPU{};
	LocalVector<InstanceDataGPU> rows;
	rows.push_back(identity_row());
	LocalVector<real_t> margins;
	margins.push_back(0.0f);
	const gs_shadow_caster::FrameRecord record = record_of(1);
	Snapshot snapshot;
	snapshot.build(record, content, rows, margins, 5);
	CHECK(snapshot.matches(record, 5));
	CHECK_FALSE(snapshot.matches(record, 6)); // Next RS frame: rows may have moved.
	gs_shadow_caster::FrameRecord changed = record;
	changed.draw_list_upload++;
	CHECK_FALSE(snapshot.matches(changed, 5));
	changed = record;
	changed.bundle_builds++;
	CHECK_FALSE(snapshot.matches(changed, 5));
	changed = record;
	changed.draw_count = 2;
	CHECK_FALSE(snapshot.matches(changed, 5));
	// Inconsistent inputs never produce a snapshot.
	snapshot.build(record_of(2), content, rows, margins, 5);
	CHECK_FALSE(snapshot.valid);
	LocalVector<real_t> short_margins;
	snapshot.build(record, content, rows, short_margins, 5);
	CHECK_FALSE(snapshot.valid);
	snapshot.build(gs_shadow_caster::FrameRecord(), content, rows, margins, 5);
	CHECK_FALSE(snapshot.matches(record, 5));
}

TEST_CASE("[GaussianSplatting][HLOD][ShadowCasters][ViewLists] object support encloses every splat's three-sigma reach") {
	PackedGaussian splats[3] = {};
	splats[0].position[0] = 1.0f;
	splats[0].scale[0] = splats[0].scale[1] = splats[0].scale[2] = 0.1f;
	splats[1].position[1] = -2.0f;
	splats[1].scale[2] = 0.5f; // Long axis dominates.
	splats[2].position[2] = 0.5f;
	real_t radius = -1;
	if (!local_support_radius(splats, 3, Vector3(), radius)) {
		FAIL("finite payload refused");
		return;
	}
	CHECK(radius >= 2.0f + 1.5f);
	CHECK(radius < 3.6f);
	splats[2].scale[0] = INFINITY;
	CHECK_FALSE(local_support_radius(splats, 3, Vector3(), radius));
	CHECK_FALSE(local_support_radius<PackedGaussian>(nullptr, 0, Vector3(), radius));
	// Placement: both flag branches of the shader (scaled or not) stay inside the box; margins grow it.
	gs_shadow_refresh::Geometry geometry;
	geometry.bounds = AABB(Vector3(0.5f, 0.5f, 0.5f), Vector3(1, 1, 1)); // Centre (1, 1, 1).
	geometry.support_kind = SUPPORT_LOCAL_SPHERE;
	geometry.support_radius = 0.25f;
	InstanceDataGPU row = identity_row();
	row.ids[1] = 0;
	row.translation_scale[0] = 100.0f;
	row.translation_scale[3] = -3.0f; // The shader uses |w|.
	AABB box;
	if (!record_support(geometry, 1, row, 0.5f, box)) {
		FAIL("bounded object refused");
		return;
	}
	const Vector3 far_point = Vector3(100, 0, 0) + 3.0f * (Vector3(1, 1, 1) + Vector3(0.25f, 0.25f, 0.25f).normalized() * 0.25f);
	CHECK(box.has_point(far_point));
	CHECK(box.has_point(Vector3(100, 0, 0) - Vector3(1, 1, 1) * (3.0f * (std::sqrt(3.0f) + 0.25f) + 0.49f)));
	geometry.support_radius = -1;
	CHECK_FALSE(record_support(geometry, 1, row, 0.5f, box));
	geometry.support_radius = 0.25f;
	CHECK_FALSE(record_support(geometry, 1, row, NAN, box));
}

TEST_CASE("[GaussianSplatting][HLOD][ShadowCasters][ViewLists] frame stats count view-list and whole-list passes per frame") {
	gs_shadow_caster::FrameStats stats;
	gs_shadow_caster::PassPlan cast;
	cast.casters = 10;
	cast.instance_slots = 64;
	gs_shadow_caster::PassPlan refused;
	refused.refusal = gs_shadow_caster::Refusal::BUNDLE_CHANGED;
	stats.record(3, cast);
	stats.record_list(cast, true, 4, 10);
	stats.record(3, cast);
	stats.record_list(cast, false, 0, 0);
	stats.record(3, refused);
	stats.record_list(refused, true, 1, 10);
	CHECK(stats.view_list_passes == 1);
	CHECK(stats.whole_list_passes == 1);
	CHECK(stats.view_list_records == 4);
	CHECK(stats.view_list_available == 10);
	stats.record(4, cast);
	CHECK(stats.view_list_passes == 0);
	CHECK(stats.whole_list_passes == 0);
	CHECK(stats.view_list_records == 0);
}

// S1 per light face (one-route ADR 12.7, PR-3). A view-list pass reports the splats of its own listed records, never the
// whole list's casters; a placeholder-only view is proven empty: it still draws (the face gets exactly the whole list's
// depth, none) but reports 0 casters and its own outcome. Without this, an empty face claimed every caster of the list.
TEST_CASE("[GaussianSplatting][HLOD][ShadowCasters][ViewLists] a view list reports its own splats; an empty face is proven empty") {
	// Draws: 0 world (behind the face, 100 splats), 1 world (in view, 40), 2 object of a non-casting row (in view, 7),
	// 3 object with unknown support (row 1, 5).
	gs_shadow_refresh::PublishedContent content;
	content.gpu_draws.resize(4);
	content.geometry.resize(4);
	const uint32_t draw_rows[4] = { 0, 0, 2, 1 };
	const uint32_t draw_splats[4] = { 100, 40, 7, 5 };
	for (uint32_t i = 0; i < 4; ++i) {
		content.gpu_draws[i] = DrawnNodeGPU{};
		content.gpu_draws[i].instance_id = draw_rows[i];
		content.geometry[i].splats = draw_splats[i];
	}
	content.geometry[0].bounds = AABB(Vector3(-1, -1, 50), Vector3(2, 2, 2));
	content.geometry[0].support_kind = SUPPORT_WORLD_NODE_AABB;
	content.geometry[1].bounds = AABB(Vector3(-1, -1, -10), Vector3(2, 2, 2));
	content.geometry[1].support_kind = SUPPORT_WORLD_NODE_AABB;
	content.geometry[2].bounds = AABB(Vector3(-1, -1, -1), Vector3(2, 2, 2));
	content.geometry[2].support_kind = SUPPORT_LOCAL_SPHERE;
	content.geometry[2].support_radius = 1.0f;
	content.geometry[3].bounds = AABB(Vector3(-1, -1, -1), Vector3(2, 2, 2)); // support_kind unknown: never culled
	LocalVector<InstanceDataGPU> rows;
	LocalVector<real_t> margins;
	for (int r = 0; r < 3; ++r) {
		rows.push_back(identity_row());
		margins.push_back(0.0f);
	}
	rows[2].translation_scale[2] = -10.0f;
	LocalVector<uint32_t> casts;
	casts.push_back(1);
	casts.push_back(1);
	casts.push_back(0);
	Snapshot snapshot;
	snapshot.build(record_of(4), content, rows, margins, 5);
	if (!snapshot.valid || snapshot.splats.size() != 4) {
		FAIL("snapshot refused a consistent list or lost its per-record splats");
		return;
	}
	Projection cube;
	cube.set_perspective(90.0f, 1.0f, 0.025f, 32.0f);
	const View view(gs_shadow_caster::frame_relative_shadow_clip(cube, Transform3D(), false, Vector3()), Vector3(), Vector2i(512, 512), true);
	LocalVector<uint32_t> list;
	ListStats stats;
	build_view_list(snapshot, casts, view, list, stats);
	CHECK(list.size() == 2); // draws 1 and 3
	CHECK_FALSE(stats.placeholder);
	CHECK(stats.listed_splats == 45); // 40 + 5: not the culled world record, not the non-casting object
	gs_shadow_caster::PassPlan plan;
	plan.casters = 152; // The whole list's casters, as plan_pass forms them.
	plan.instance_slots = 4 * 64;
	apply_view_list(plan, stats);
	CHECK(plan.draws());
	CHECK(plan.casters == 45);
	CHECK_FALSE(plan.proven_empty);

	// Every casting record outside the face: only the placeholder is listed. 0 casters, proven empty, still drawn.
	rows[1].translation_scale[2] = 80.0f;
	content.geometry[3].support_kind = SUPPORT_LOCAL_SPHERE;
	content.geometry[3].support_radius = 1.0f;
	content.geometry[1].bounds = AABB(Vector3(-1, -1, 60), Vector3(2, 2, 2));
	snapshot.build(record_of(4), content, rows, margins, 5);
	build_view_list(snapshot, casts, view, list, stats);
	CHECK(stats.placeholder);
	CHECK(stats.listed_splats == 0);
	plan = gs_shadow_caster::PassPlan();
	plan.casters = 152;
	apply_view_list(plan, stats);
	CHECK(plan.draws());
	CHECK(plan.casters == 0);
	CHECK(plan.proven_empty);

	// A refused plan is never turned into a proven-empty face.
	gs_shadow_caster::PassPlan refused;
	refused.refusal = gs_shadow_caster::Refusal::BUNDLE_CHANGED;
	apply_view_list(refused, stats);
	CHECK_FALSE(refused.draws());
	CHECK_FALSE(refused.proven_empty);
	CHECK(refused.casters == 0);
}

// Light-level predicate unchanged (PR-3 never loosens S1): a light whose every face was proven empty still has 0 casters
// and still counts in no_caster_lights; the proof is a separate counter, and only a successful pass can carry it.
TEST_CASE("[GaussianSplatting][HLOD][ShadowCasters][ViewLists] proven-empty faces are counted per light and per frame, never as casters") {
	gs_shadow_caster::LightPassInfo cube;
	cube.kind = gs_shadow_caster::LightKind::OMNI_CUBE;
	gs_shadow_caster::LightFrameStats lights;
	// Light 1: six faces, five proven empty, one casting 30. Light 2: two faces proven empty, nothing else.
	// Light 3: one face refused (claims a proof it cannot have), one face cast 0 without proof.
	for (int face = 0; face < 6; ++face) {
		lights.record(9, 4, 1, true, face == 2 ? 30 : 0, cube, gs_shadow_caster::Refusal::NONE, face != 2);
	}
	lights.record(9, 4, 2, true, 0, cube, gs_shadow_caster::Refusal::NONE, true);
	lights.record(9, 4, 2, true, 0, cube, gs_shadow_caster::Refusal::NONE, true);
	lights.record(9, 4, 3, false, 0, cube, gs_shadow_caster::Refusal::BUNDLE_CHANGED, true);
	lights.record(9, 4, 3, true, 0, cube, gs_shadow_caster::Refusal::NONE, false);
	const gs_shadow_caster::LightFrameStats::Snapshot snap = lights.snapshot();
	if (snap.lights.size() != 3) {
		FAIL("expected three lights, got ", snap.lights.size());
		return;
	}
	CHECK(snap.lights[0].casters == 30);
	CHECK(snap.lights[0].no_caster_passes == 5);
	CHECK(snap.lights[0].proven_empty_passes == 5);
	CHECK(snap.lights[1].casters == 0);
	CHECK(snap.lights[1].no_caster_passes == 2);
	CHECK(snap.lights[1].proven_empty_passes == 2);
	CHECK(snap.lights[2].no_caster_passes == 2);
	CHECK(snap.lights[2].proven_empty_passes == 0);
	CHECK(snap.no_caster_count == 2); // Lights 2 and 3: a fully proven-empty light is still a no-caster light.

	gs_shadow_caster::FrameStats frame;
	gs_shadow_caster::PassPlan empty;
	empty.proven_empty = true;
	gs_shadow_caster::PassPlan cast;
	cast.casters = 30;
	gs_shadow_caster::PassPlan refused;
	refused.refusal = gs_shadow_caster::Refusal::BUNDLE_CHANGED;
	refused.proven_empty = true;
	frame.record(4, empty);
	frame.record(4, cast);
	frame.record(4, refused);
	CHECK(frame.casters == 30);
	CHECK(frame.passes_cast == 2);
	CHECK(frame.faces_proven_empty == 1);
	CHECK(frame.total_faces_proven_empty == 1);
	frame.record(5, cast);
	CHECK(frame.faces_proven_empty == 0);
	CHECK(frame.total_faces_proven_empty == 1);
}

// Light-view demand for objects (renderer/hlod_shadow_light_view.h, one-route ADR 12.7 PR-4). A light view's object
// casters are every casting row of the current bundle, never only the objects the main view drew, and the per-light caps
// admit them whole with a counted refusal.
namespace LightView {
// Region: asset 10 (2 chunks: 30 + 20 splats), asset 20 (1 chunk: 50 splats). Rows: 0 world, 1 = A (asset 10, drawn by
// the main view), 2 = B (asset 20, not drawn by the main view, nearest the camera), 3 = C (asset 10, cast_shadow off).
struct Scene {
	gs_hlod_bundle::InstanceRegion region;
	gs_hlod_bundle::Rows rows;
	LocalVector<gs_shadow_refresh::Geometry> instance_geometry;
	gs_shadow_refresh::PublishedContent main;
	gs_shadow_caster::FrameRecord record;
	LocalVector<real_t> margins;
};

static gs_shadow_refresh::Geometry chunk_geometry(uint32_t p_splats) {
	gs_shadow_refresh::Geometry g;
	g.bounds = AABB(Vector3(-1, -1, -1), Vector3(2, 2, 2));
	g.support_kind = SUPPORT_LOCAL_SPHERE;
	g.support_radius = 1.0f;
	g.splats = p_splats;
	return g;
}

static Scene scene() {
	Scene s;
	gs_hlod_bundle::InstanceAsset a;
	a.asset_id = 10;
	a.first_chunk = 0;
	a.chunk_count = 2;
	a.splat_count = 50;
	s.region.assets.push_back(a);
	gs_hlod_bundle::InstanceAsset b;
	b.asset_id = 20;
	b.first_chunk = 2;
	b.chunk_count = 1;
	b.splat_count = 50;
	s.region.assets.push_back(b);
	s.region.chunk_count = 3;
	s.instance_geometry.push_back(chunk_geometry(30));
	s.instance_geometry.push_back(chunk_geometry(20));
	s.instance_geometry.push_back(chunk_geometry(50));
	const uint64_t assets[4] = { 0, 10, 20, 10 };
	const Vector3 at[4] = { Vector3(), Vector3(3, 0, -20), Vector3(-3, 0, -14), Vector3(0, 0, -25) };
	for (uint32_t r = 0; r < 4; ++r) {
		InstanceDataGPU row = identity_row();
		if (r != 0) {
			row.ids[1] = 0;
			row.translation_scale[0] = at[r].x;
			row.translation_scale[1] = at[r].y;
			row.translation_scale[2] = at[r].z;
		}
		s.rows.instances.push_back(row);
		s.rows.asset_ids.push_back(assets[r]);
		s.margins.push_back(0.0f);
	}
	// The main view's list: one world record (100 splats, at the origin) and A's two chunks.
	s.record = record_of(3);
	s.record.camera = Vector3(0, 0, -10);
	s.record.object_chunk_base = 4;
	const uint32_t casts[4] = { 1, 1, 1, 0 };
	const uint32_t in_list[4] = { 1, 1, 0, 0 };
	for (uint32_t r = 0; r < 4; ++r) {
		s.record.row_casts.push_back(casts[r]);
		s.record.row_in_list.push_back(in_list[r]);
		s.record.row_keys.push_back(100 + r);
		s.record.row_asset_ids.push_back(assets[r]);
	}
	DrawnNodeGPU world = gs_hlod_gpu::make_drawn_node(0, 0, Vector3(0, 0, 10));
	gs_shadow_refresh::Geometry world_geometry;
	world_geometry.bounds = AABB(Vector3(-1, -1, -21), Vector3(2, 2, 2));
	world_geometry.support_kind = SUPPORT_WORLD_NODE_AABB;
	world_geometry.splats = 100;
	LocalVector<DrawnNodeGPU> draws;
	draws.push_back(world);
	draws.push_back(gs_hlod_gpu::make_drawn_node(1, 4, Vector3(3, 0, -10)));
	draws.push_back(gs_hlod_gpu::make_drawn_node(1, 5, Vector3(3, 0, -10)));
	LocalVector<gs_shadow_refresh::Geometry> geometry;
	geometry.push_back(world_geometry);
	geometry.push_back(s.instance_geometry[0]);
	geometry.push_back(s.instance_geometry[1]);
	s.main.publish(s.record, draws.ptr(), geometry);
	return s;
}

// A directional cascade at the origin looking down -Z, 20 m wide: A, B and the world record are inside it.
static View cascade(const Vector3 &p_camera) {
	Projection ortho;
	ortho.set_orthogonal(-10.0f, 10.0f, -10.0f, 10.0f, 0.1f, 60.0f);
	return View(gs_shadow_caster::frame_relative_shadow_clip(ortho, Transform3D(), true, p_camera), p_camera, Vector2i(512, 512), false);
}
} // namespace LightView

TEST_CASE("[GaussianSplatting][HLOD][ShadowCasters][LightView] a world moved since the main view gets its records re-formed for the current row") {
	// One-route PR-8: the caster takes a world record's offset as it is and the placement from the current row 0. The main
	// view formed the world record (offset (0, 0, 10) against camera (0, 0, -10): node centre at the origin) for the
	// identity row; the world has moved 5 m along +X and turned a quarter turn about Y since.
	LightView::Scene s = LightView::scene();
	gs_hlod_world_placement::fill_row(Transform3D(Basis(Vector3(0, 1, 0), Math::PI * 0.5f), Vector3(5, 0, 0)), s.rows.instances[0]);
	gs_shadow_light_view::Content content;
	if (!gs_shadow_light_view::build_content(s.record, s.main, s.region, s.rows, s.instance_geometry,
				gs_shadow_caster::CasterSource::LIGHT_VIEW_DEMAND, 9, content)) {
		FAIL("a consistent bundle was refused");
		return;
	}
	const DrawnNodeGPU &world = content.list.gpu_draws[0];
	CHECK(world.instance_id == 0);
	// R c + T - camera with c = 0: (5, 0, 10).
	CHECK(world.camera_offset[0] == doctest::Approx(5.0f));
	CHECK(world.camera_offset[1] == doctest::Approx(0.0f));
	CHECK(world.camera_offset[2] == doctest::Approx(10.0f));
	// The forcing control (renderer switch GODOTGS_TEST_WORLD_SHADOW_OFFSETS_NOT_REFORMED): the stale offset stays.
	gs_shadow_light_view::Content stale;
	if (!gs_shadow_light_view::build_content(s.record, s.main, s.region, s.rows, s.instance_geometry,
				gs_shadow_caster::CasterSource::LIGHT_VIEW_DEMAND, 9, stale, false)) {
		FAIL("the not-re-formed control refused a consistent bundle");
		return;
	}
	CHECK(stale.list.gpu_draws[0].camera_offset[0] == 0.0f);
	// An unmoved world's records are byte for byte the main view's.
	const LightView::Scene unmoved = LightView::scene();
	gs_shadow_light_view::Content same;
	if (!gs_shadow_light_view::build_content(unmoved.record, unmoved.main, unmoved.region, unmoved.rows, unmoved.instance_geometry,
				gs_shadow_caster::CasterSource::LIGHT_VIEW_DEMAND, 9, same)) {
		FAIL("an unmoved bundle was refused");
		return;
	}
	CHECK(std::memcmp(&same.list.gpu_draws[0], &unmoved.main.gpu_draws[0], sizeof(DrawnNodeGPU)) == 0);
	// A current row the frame cannot represent refuses the list instead of drawing the world misplaced.
	s.rows.instances[0].translation_scale[3] = 0.0f;
	s.rows.instances[0].ids[1] &= ~GS_INSTANCE_FLAG_SCALE_IDENTITY;
	gs_shadow_light_view::Content refused;
	CHECK_FALSE(gs_shadow_light_view::build_content(s.record, s.main, s.region, s.rows, s.instance_geometry,
			gs_shadow_caster::CasterSource::LIGHT_VIEW_DEMAND, 9, refused));
}

TEST_CASE("[GaussianSplatting][HLOD][ShadowCasters][LightView] every casting object row is listed, not only the main view's objects") {
	const LightView::Scene s = LightView::scene();
	gs_shadow_light_view::Content content;
	if (!gs_shadow_light_view::build_content(s.record, s.main, s.region, s.rows, s.instance_geometry,
				gs_shadow_caster::CasterSource::LIGHT_VIEW_DEMAND, 9, content)) {
		FAIL("a consistent bundle was refused");
		return;
	}
	CHECK(content.world_records == 1);
	CHECK(content.world_splats == 100);
	CHECK(content.object_records == 3); // A's two chunks and B's one; C does not cast.
	CHECK(content.object_splats == 100);
	if (content.casters.size() != 2 || content.size() != 4) {
		FAIL("expected 2 object casters in 4 records, got ", content.casters.size(), " in ", content.size());
		return;
	}
	// Nearest the frame camera first: B (5 m) before A (10.4 m). B is not in the main view's list.
	CHECK(content.casters[0].row == 2);
	CHECK_FALSE(content.casters[0].in_main_view);
	CHECK(content.casters[1].row == 1);
	CHECK(content.casters[1].in_main_view);
	// B's record names its chunk exactly as the main view would: base + first_chunk, with T - camera as the offset.
	const DrawnNodeGPU &b = content.list.gpu_draws[content.casters[0].first_record];
	CHECK(b.instance_id == 2);
	CHECK(b.chunk_id == 4 + 2);
	CHECK(b.camera_offset[2] == doctest::Approx(-4.0f));
	CHECK(content.list.draws[content.casters[0].first_record].camera_offset[2] == 0.0f);
	CHECK(content.list.geometry[content.casters[0].first_record].splats == 50);
	gs_shadow_caster::FrameRecord light;
	gs_shadow_light_view::light_record(s.record, content, light);
	CHECK(light.draw_count == 4);
	CHECK(light.casters() == 200);
	CHECK(light.row_keys.size() == 4);

	// The forcing control: the main view's object records only, as before PR-4. B is absent.
	gs_shadow_light_view::Content main_only;
	if (!gs_shadow_light_view::build_content(s.record, s.main, s.region, s.rows, s.instance_geometry,
				gs_shadow_caster::CasterSource::MAIN_VIEW_LIST, 9, main_only)) {
		FAIL("the main-view-only control refused a consistent bundle");
		return;
	}
	CHECK(main_only.source == gs_shadow_caster::CasterSource::MAIN_VIEW_LIST);
	CHECK(main_only.casters.size() == 1);
	CHECK(main_only.object_records == 2);
	CHECK(main_only.object_splats == 50);
	for (uint32_t i = 0; i < main_only.size(); ++i) { CHECK(main_only.list.gpu_draws[i].instance_id != 2); }

	// The light-view list feeds the per-view culling: B reaches the cascade although the main view never drew it.
	Snapshot snapshot;
	snapshot.build(light, content.list, s.rows.instances, s.margins, 9);
	if (!snapshot.valid) {
		FAIL("the light-view list did not form a culling snapshot");
		return;
	}
	LocalVector<uint32_t> list;
	ListStats stats;
	build_view_list(snapshot, light.row_casts, LightView::cascade(s.record.camera), list, stats);
	CHECK(list.size() == 4);
	CHECK(stats.listed_splats == 200);

	// Inconsistent inputs never form a list.
	gs_hlod_bundle::Rows missing_asset = s.rows;
	missing_asset.asset_ids[2] = 99;
	CHECK_FALSE(gs_shadow_light_view::build_content(s.record, s.main, s.region, missing_asset, s.instance_geometry,
			gs_shadow_caster::CasterSource::LIGHT_VIEW_DEMAND, 9, content));
	CHECK_FALSE(content.valid);
	LocalVector<gs_shadow_refresh::Geometry> short_geometry = s.instance_geometry;
	short_geometry.resize(2);
	CHECK_FALSE(gs_shadow_light_view::build_content(s.record, s.main, s.region, s.rows, short_geometry,
			gs_shadow_caster::CasterSource::LIGHT_VIEW_DEMAND, 9, content));
	gs_shadow_caster::FrameRecord short_casts = s.record;
	short_casts.row_casts.resize(3);
	CHECK_FALSE(gs_shadow_light_view::build_content(short_casts, s.main, s.region, s.rows, s.instance_geometry,
			gs_shadow_caster::CasterSource::LIGHT_VIEW_DEMAND, 9, content));
	CHECK_FALSE(gs_shadow_light_view::build_content(gs_shadow_caster::FrameRecord(), s.main, s.region, s.rows,
			s.instance_geometry, gs_shadow_caster::CasterSource::LIGHT_VIEW_DEMAND, 9, content));
	// A content serves one RS frame, bundle, list and source.
	CHECK(gs_shadow_light_view::build_content(s.record, s.main, s.region, s.rows, s.instance_geometry,
			gs_shadow_caster::CasterSource::LIGHT_VIEW_DEMAND, 9, content));
	CHECK(content.matches(9, s.record, gs_shadow_caster::CasterSource::LIGHT_VIEW_DEMAND));
	CHECK_FALSE(content.matches(10, s.record, gs_shadow_caster::CasterSource::LIGHT_VIEW_DEMAND));
	CHECK_FALSE(content.matches(9, s.record, gs_shadow_caster::CasterSource::MAIN_VIEW_LIST));
	gs_shadow_caster::FrameRecord uploaded = s.record;
	uploaded.draw_list_upload++;
	CHECK_FALSE(content.matches(9, uploaded, gs_shadow_caster::CasterSource::LIGHT_VIEW_DEMAND));
}

TEST_CASE("[GaussianSplatting][HLOD][ShadowCasters][LightView] per-light caps admit objects whole and count every refusal") {
	LightView::Scene s = LightView::scene();
	gs_shadow_light_view::Content content;
	if (!gs_shadow_light_view::build_content(s.record, s.main, s.region, s.rows, s.instance_geometry,
				gs_shadow_caster::CasterSource::LIGHT_VIEW_DEMAND, 9, content)) {
		FAIL("a consistent bundle was refused");
		return;
	}
	gs_shadow_caster::FrameRecord light;
	gs_shadow_light_view::light_record(s.record, content, light);
	Snapshot snapshot;
	snapshot.build(light, content.list, s.rows.instances, s.margins, 9);
	const View view = LightView::cascade(s.record.camera);
	auto run = [&](const gs_shadow_light_view::Caps &p_caps, LocalVector<uint32_t> &r_list, ListStats &r_stats,
					   gs_shadow_light_view::CapStats &r_caps) {
		build_view_list(snapshot, light.row_casts, view, r_list, r_stats);
		gs_shadow_light_view::apply_caps(content, p_caps, r_list, r_stats, r_caps);
		gs_shadow_caster::PassPlan plan = gs_shadow_caster::plan_pass(light, true, true);
		apply_view_list(plan, r_stats);
		gs_shadow_light_view::apply_cap_outcome(plan, r_caps);
		return plan;
	};
	LocalVector<uint32_t> list;
	ListStats stats;
	gs_shadow_light_view::CapStats caps;

	// No cap reached: both objects and the world record.
	gs_shadow_caster::PassPlan plan = run(gs_shadow_light_view::Caps(), list, stats, caps);
	CHECK(plan.draws());
	CHECK(plan.casters == 200);
	CHECK(caps.reached == 2);
	CHECK(plan.objects_admitted == 2);
	CHECK(plan.objects_refused == 0);
	CHECK(plan.objects_off_main == 1); // B.

	// Cap 1 with 2 casters: B (nearest) is admitted whole, A is refused whole and counted, never silently dropped.
	gs_shadow_light_view::Caps one;
	one.max_objects = 1;
	plan = run(one, list, stats, caps);
	CHECK(plan.draws());
	CHECK(plan.objects_admitted == 1);
	CHECK(plan.objects_refused == 1);
	CHECK(plan.splats_refused == 50); // Both of A's chunks.
	CHECK(plan.casters == 150); // The world's 100 and B's 50.
	CHECK(list.size() == 2);
	for (uint32_t index : list) { CHECK(content.list.gpu_draws[index].instance_id != 1); }
	gs_shadow_caster::FrameStats frame;
	frame.record(3, plan);
	frame.record(3, plan); // A second cascade refuses A again.
	CHECK(frame.light_view_objects == 2);
	CHECK(frame.light_view_objects_refused == 2);
	CHECK(frame.light_view_splats_refused == 100);
	CHECK(frame.light_view_objects_off_main == 2);
	frame.record(4, gs_shadow_caster::PassPlan());
	CHECK(frame.light_view_objects_refused == 0);
	CHECK(frame.total_light_view_objects_refused == 2);

	// Splat cap: 60 admits B (50); A's 50 more would exceed it.
	gs_shadow_light_view::Caps splats;
	splats.max_splats = 60;
	plan = run(splats, list, stats, caps);
	CHECK(plan.objects_admitted == 1);
	CHECK(plan.objects_refused == 1);
	CHECK(plan.casters == 150);

	// Cap 0: every object refused; the world record still casts (its cut is not capped here, PR-5).
	gs_shadow_light_view::Caps none;
	none.max_objects = 0;
	plan = run(none, list, stats, caps);
	CHECK(plan.draws());
	CHECK(plan.objects_refused == 2);
	CHECK(plan.casters == 100);
	// Without a casting world, cap 0 leaves nothing: the view refuses LIGHT_VIEW_CAP and still counts both refusals.
	light.row_casts[0] = 0;
	light.world_splats = 0;
	plan = run(none, list, stats, caps);
	CHECK_FALSE(plan.draws());
	CHECK(plan.refusal == gs_shadow_caster::Refusal::LIGHT_VIEW_CAP);
	CHECK(String(gs_shadow_caster::refusal_reason(plan.refusal)) == "shadow_caster_light_view_cap_exceeded");
	CHECK(plan.objects_refused == 2);
	CHECK(plan.splats_refused == 100);
	CHECK(plan.casters == 0);
	CHECK(caps.emptied);
	frame.record(5, plan);
	CHECK(frame.passes_refused == 1);
	CHECK(frame.light_view_objects_refused == 2);
	CHECK(frame.last_refusal == gs_shadow_caster::Refusal::LIGHT_VIEW_CAP);

	// A proven-empty face is not touched by the caps: nothing reached it, nothing is refused.
	Projection far_ortho;
	far_ortho.set_orthogonal(40.0f, 60.0f, -10.0f, 10.0f, 0.1f, 60.0f);
	const View elsewhere(gs_shadow_caster::frame_relative_shadow_clip(far_ortho, Transform3D(), true, s.record.camera), s.record.camera,
			Vector2i(512, 512), false);
	build_view_list(snapshot, light.row_casts, elsewhere, list, stats);
	CHECK(stats.placeholder);
	gs_shadow_light_view::apply_caps(content, none, list, stats, caps);
	CHECK(list.size() == 1);
	CHECK(caps.reached == 0);
	CHECK(caps.refused == 0);
	CHECK_FALSE(caps.emptied);
}

TEST_CASE("[GaussianSplatting][HLOD][ShadowCasters][LightView] an off-screen swaying caster keeps its reach through its row margin") {
	// B sits just beyond the cascade's +x edge: without wind it cannot reach the view; with its row's displacement bound
	// (the renderer's per-row margin, formed from the rows and never from the main view) it can, so it stays listed.
	LightView::Scene s = LightView::scene();
	s.rows.instances[2].translation_scale[0] = 11.5f;
	gs_shadow_light_view::Content content;
	if (!gs_shadow_light_view::build_content(s.record, s.main, s.region, s.rows, s.instance_geometry,
				gs_shadow_caster::CasterSource::LIGHT_VIEW_DEMAND, 9, content)) {
		FAIL("a consistent bundle was refused");
		return;
	}
	gs_shadow_caster::FrameRecord light;
	gs_shadow_light_view::light_record(s.record, content, light);
	const View view = LightView::cascade(s.record.camera);
	auto lists_b = [&](real_t p_margin) {
		LocalVector<real_t> margins = s.margins;
		margins[2] = p_margin;
		Snapshot snapshot;
		snapshot.build(light, content.list, s.rows.instances, margins, 9);
		LocalVector<uint32_t> list;
		ListStats stats;
		build_view_list(snapshot, light.row_casts, view, list, stats);
		bool listed = false;
		for (uint32_t index : list) { listed = listed || content.list.gpu_draws[index].instance_id == 2; }
		return listed;
	};
	CHECK_FALSE(lists_b(0.0f));
	CHECK(lists_b(1.0f));
}

// Codex P2 on #1575: the uncapped light list may exceed the 2^31 instance slots while one light view draws a few records.
// The limit binds the list a view finally draws, and still refuses that list when it is over.
TEST_CASE("[GaussianSplatting][HLOD][ShadowCasters][LightView] the instance-slot limit binds the final light-view list") {
	gs_shadow_caster::FrameRecord light = record_of(40000);
	light.max_chunk_splats = 65536; // 40000 x 65536 > 2^31.
	light.instance_records = 40000;
	light.instance_splats = 1000;
	gs_shadow_caster::LightPassInfo directional;
	directional.kind = gs_shadow_caster::LightKind::DIRECTIONAL;
	directional.orthographic = true;
	// The whole-list planner still refuses the uncapped list (unchanged).
	CHECK(gs_shadow_caster::plan_pass(light, directional, true).refusal == gs_shadow_caster::Refusal::INSTANCE_SLOT_OVERFLOW);
	gs_shadow_caster::PassPlan plan = gs_shadow_light_view::plan_light_pass(light, directional, true, gs_shadow_caster::Refusal::NONE);
	CHECK(plan.draws());
	gs_shadow_light_view::finish_slots(plan, 2, light.max_chunk_splats);
	CHECK(plan.draws());
	CHECK(plan.instance_slots == 2u * 65536u);
	// Exactly at the limit still draws; one record more refuses with the existing reason, never a truncated list.
	gs_shadow_caster::PassPlan at_limit = gs_shadow_light_view::plan_light_pass(light, directional, true, gs_shadow_caster::Refusal::NONE);
	gs_shadow_light_view::finish_slots(at_limit, 32768, light.max_chunk_splats);
	CHECK(at_limit.draws());
	CHECK(uint64_t(at_limit.instance_slots) == gs_shadow_caster::kMaxInstanceSlots);
	gs_shadow_caster::PassPlan over = gs_shadow_light_view::plan_light_pass(light, directional, true, gs_shadow_caster::Refusal::NONE);
	over.objects_refused = 3;
	gs_shadow_light_view::finish_slots(over, 32769, light.max_chunk_splats);
	CHECK_FALSE(over.draws());
	CHECK(over.refusal == gs_shadow_caster::Refusal::INSTANCE_SLOT_OVERFLOW);
	CHECK(String(gs_shadow_caster::refusal_reason(over.refusal)) == "shadow_caster_instance_slot_overflow");
	CHECK(over.objects_refused == 3); // The cap refusals of the view stay counted.
	// Every other refusal of the planner is unchanged.
	CHECK(gs_shadow_light_view::plan_light_pass(light, directional, false, gs_shadow_caster::Refusal::NONE).refusal ==
			gs_shadow_caster::Refusal::BUNDLE_CHANGED);
	CHECK(gs_shadow_light_view::plan_light_pass(light, directional, true, gs_shadow_caster::Refusal::ROWS_MISMATCH).refusal ==
			gs_shadow_caster::Refusal::ROWS_MISMATCH);
	gs_shadow_caster::FrameRecord empty = light;
	empty.instance_splats = 0;
	CHECK(gs_shadow_light_view::plan_light_pass(empty, directional, true, gs_shadow_caster::Refusal::NONE).refusal ==
			gs_shadow_caster::Refusal::EMPTY_DRAW_LIST);
}

// Codex P2 on #1575: a positional light whose reachable casters exceed the per-light caps casts the objects nearest the
// camera, so a camera move that changes which of them are admitted must refresh its cached shadow, although no content
// changed. Below the caps a camera move still never refreshes.
TEST_CASE("[GaussianSplatting][HLOD][ShadowCasters][LightView] a capped light refreshes when the camera changes its admitted casters") {
	LightView::Scene s = LightView::scene();
	LocalVector<uint32_t> animated;
	for (uint32_t r = 0; r < s.rows.count(); ++r) { animated.push_back(0); }
	gs_shadow_light_view::Content content;
	gs_shadow_caster::FrameRecord light;
	gs_shadow_refresh::ContentIndex index;
	auto rebuild = [&](const Vector3 &p_camera, uint32_t p_max_objects) {
		s.record.camera = p_camera;
		if (!gs_shadow_light_view::build_content(s.record, s.main, s.region, s.rows, s.instance_geometry,
					gs_shadow_caster::CasterSource::LIGHT_VIEW_DEMAND, 9, content)) {
			return false;
		}
		gs_shadow_light_view::light_record(s.record, content, light);
		index.rebuild(content.list, light, s.rows.instances, s.margins, animated);
		gs_shadow_light_view::Caps caps;
		caps.max_objects = p_max_objects;
		gs_shadow_light_view::set_index_selection(index, content, light, caps);
		return true;
	};
	gs_shadow_refresh::Owner owner;
	owner.owner = owner.renderer = 1;
	owner.bounds = AABB(Vector3(-50, -50, -50), Vector3(100, 100, 100));
	owner.content = &index;
	LocalVector<gs_shadow_refresh::Owner> owners;
	owners.push_back(owner);
	const Vector3 lamp(0, 0, -17);
	const real_t range = 20.0f; // Reaches A (row 1) and B (row 2).
	const Vector3 near_b(0, 0, -10); // B first.
	const Vector3 near_a(3, 0, -30); // A first.
	for (uint32_t cap : { 1u, 2u }) {
		if (!rebuild(near_b, cap)) {
			FAIL("a consistent bundle was refused");
			return;
		}
		CHECK(content.casters[0].row == 2);
		gs_shadow_refresh::LightState state;
		gs_shadow_refresh::LightUpdate update = gs_shadow_refresh::prepare_light(owners, lamp, range, state);
		CHECK(update.refresh); // First sight.
		state.commit(update);
		CHECK_FALSE(gs_shadow_refresh::prepare_light(owners, lamp, range, state).refresh); // Nothing moved.
		rebuild(near_a, cap);
		CHECK(content.casters[0].row == 1);
		update = gs_shadow_refresh::prepare_light(owners, lamp, range, state);
		// Cap 1 of 2 reachable casters: the admitted object changed (B -> A), so the map must refresh. Cap 2: both cast
		// either way, and a camera move alone keeps the cached map.
		CHECK_MESSAGE(update.refresh == (cap == 1u), "cap=", cap);
		state.commit(update);
		CHECK_FALSE(gs_shadow_refresh::prepare_light(owners, lamp, range, state).refresh);
	}
	// A light reaching one caster is never capped by a cap of 1: the camera order of casters it cannot reach is irrelevant.
	if (!rebuild(near_b, 1u)) {
		FAIL("a consistent bundle was refused");
		return;
	}
	const Vector3 only_a(3, 0, -20);
	gs_shadow_refresh::LightState state;
	state.commit(gs_shadow_refresh::prepare_light(owners, only_a, 2.5f, state));
	rebuild(near_a, 1u);
	CHECK_FALSE(gs_shadow_refresh::prepare_light(owners, only_a, 2.5f, state).refresh);
}

// #1576: the light-view caps are runtime state (the splat cap is the view's, set_max_splats), so a cap change that can
// change what a view admits must refresh a cached positional shadow although no content and no camera moved. A cap
// change no view can tell apart must not.
TEST_CASE("[GaussianSplatting][HLOD][ShadowCasters][LightView] a capped light refreshes when its caps change what a view can admit (#1576)") {
	// Three static casters of 100k splats each in priority order, all inside one lamp's sphere.
	gs_shadow_refresh::ContentIndex index;
	for (uint32_t c = 0; c < 3; ++c) {
		gs_shadow_refresh::SpatialRecord record;
		record.bounds = AABB(Vector3(real_t(c) * 3.0f - 4.0f, -1.0f, -1.0f), Vector3(2.0f, 2.0f, 2.0f));
		record.digest = UINT64_C(0x9e3779b97f4a7c15) * (c + 1);
		record.source = c;
		index.records.push_back(record);
	}
	index.build();
	auto caps = [&](uint32_t p_max_objects, uint64_t p_max_splats) {
		gs_shadow_refresh::ContentIndex::Selection &selection = index.selection;
		selection.clear();
		for (uint32_t c = 0; c < 3; ++c) {
			selection.record_caster.push_back(c);
			selection.caster_keys.push_back(100 + c);
			selection.caster_splats.push_back(100000);
			selection.total_splats += 100000;
		}
		selection.max_objects = p_max_objects;
		selection.max_splats = p_max_splats;
	};
	gs_shadow_refresh::Owner owner;
	owner.owner = owner.renderer = 1;
	owner.bounds = AABB(Vector3(-50, -50, -50), Vector3(100, 100, 100));
	owner.content = &index;
	LocalVector<gs_shadow_refresh::Owner> owners;
	owners.push_back(owner);
	const Vector3 lamp(0, 0, 0);
	const real_t range = 20.0f;
	gs_shadow_refresh::LightState state;
	// Returns whether the light refreshes under the given caps, and commits that pass.
	auto refreshes = [&](uint32_t p_max_objects, uint64_t p_max_splats) {
		caps(p_max_objects, p_max_splats);
		const gs_shadow_refresh::LightUpdate update = gs_shadow_refresh::prepare_light(owners, lamp, range, state);
		state.commit(update);
		return update.refresh;
	};
	CHECK(refreshes(UINT32_MAX, 150000)); // First sight: one caster admitted.
	CHECK_FALSE(refreshes(UINT32_MAX, 150000)); // Nothing changed.
	// The issue's case: 150k -> 250k admits a second caster. Both configurations are saturated and reach the same casters
	// in the same order, so only the caps tell them apart.
	CHECK(refreshes(UINT32_MAX, 250000));
	CHECK_FALSE(refreshes(UINT32_MAX, 250000));
	CHECK(refreshes(UINT32_MAX, 150000)); // And back.
	// Above everything the light reaches the caps cannot bind: one more raise to the full set refreshes (digest 0), a
	// further raise does not.
	CHECK(refreshes(UINT32_MAX, 300000));
	CHECK_FALSE(refreshes(UINT32_MAX, 1000000));
	// Cap changes no view can tell apart keep the cached map:
	// - an object cap of 1 admits at most one caster of at most 100k splats, so splat caps of 150k and 250k are the same;
	CHECK(refreshes(1, 150000));
	CHECK_FALSE(refreshes(1, 250000));
	CHECK_FALSE(refreshes(1, 100000)); // Exactly the largest caster still fits it.
	CHECK(refreshes(1, 99999)); // One splat less refuses it in a view that lists all of it.
	// - an object cap at or above the three reached casters binds nothing, whatever its value.
	CHECK(refreshes(3, 150000));
	CHECK_FALSE(refreshes(64, 150000));
	CHECK_FALSE(refreshes(UINT32_MAX, 150000));
	CHECK(refreshes(2, 150000)); // Below the reached count it binds.
}

// #1576, why the caps and not the whole-caster admitted set: each view admits from its own list (apply_caps), where a
// caster can hold only some of its records. Here a view lists B whole and one of A's two chunks: a splat cap change from
// 60 to 70 admits A's chunk in that view, while the whole-caster set (B 50 + A 50 > 70) stays {B}. The cached map must
// refresh.
TEST_CASE("[GaussianSplatting][HLOD][ShadowCasters][LightView] a cap change that alters only a partial view list still refreshes (#1576)") {
	LightView::Scene s = LightView::scene();
	gs_shadow_light_view::Content content;
	if (!gs_shadow_light_view::build_content(s.record, s.main, s.region, s.rows, s.instance_geometry,
				gs_shadow_caster::CasterSource::LIGHT_VIEW_DEMAND, 9, content)) {
		FAIL("a consistent bundle was refused");
		return;
	}
	if (content.casters.size() != 2 || content.casters[0].row != 2) {
		FAIL("expected B then A as the two casters, got ", content.casters.size());
		return;
	}
	gs_shadow_caster::FrameRecord light;
	gs_shadow_light_view::light_record(s.record, content, light);
	// The partial view list: B's record and A's 20-splat chunk.
	LocalVector<uint32_t> partial;
	for (uint32_t i = 0; i < content.size(); ++i) {
		const uint32_t row = content.list.gpu_draws[i].instance_id;
		if (row == 2 || (row == 1 && content.list.geometry[i].splats == 20)) { partial.push_back(i); }
	}
	if (partial.size() != 2) {
		FAIL("expected B's record and A's 20-splat chunk, got ", partial.size(), " records");
		return;
	}
	auto admitted = [&](uint64_t p_max_splats) {
		LocalVector<uint32_t> list = partial;
		ListStats stats;
		stats.listed = list.size();
		stats.listed_splats = 70;
		gs_shadow_light_view::Caps view_caps;
		view_caps.max_splats = p_max_splats;
		gs_shadow_light_view::CapStats cap_stats;
		gs_shadow_light_view::apply_caps(content, view_caps, list, stats, cap_stats);
		return cap_stats.admitted;
	};
	CHECK(admitted(60) == 1); // B only: A's 20 more would exceed 60.
	CHECK(admitted(70) == 2); // B and A's chunk.

	LocalVector<uint32_t> animated;
	for (uint32_t r = 0; r < s.rows.count(); ++r) { animated.push_back(0); }
	gs_shadow_refresh::ContentIndex index;
	index.rebuild(content.list, light, s.rows.instances, s.margins, animated);
	gs_shadow_refresh::Owner owner;
	owner.owner = owner.renderer = 1;
	owner.bounds = AABB(Vector3(-50, -50, -50), Vector3(100, 100, 100));
	owner.content = &index;
	LocalVector<gs_shadow_refresh::Owner> owners;
	owners.push_back(owner);
	const Vector3 lamp(0, 0, -17);
	const real_t range = 20.0f; // Reaches A and B.
	gs_shadow_refresh::LightState state;
	auto refreshes = [&](uint64_t p_max_splats) {
		gs_shadow_light_view::Caps caps;
		caps.max_splats = p_max_splats;
		gs_shadow_light_view::set_index_selection(index, content, light, caps);
		const gs_shadow_refresh::LightUpdate update = gs_shadow_refresh::prepare_light(owners, lamp, range, state);
		state.commit(update);
		return update.refresh;
	};
	CHECK(refreshes(60));
	CHECK_FALSE(refreshes(60));
	CHECK(refreshes(70));
}

// A7b (#1593): a quantized object chunk is bounded over its records as the caster decodes them, so it culls like the raw
// chunk. The decoded support must be within one quantization step of the raw support, and must follow the decode
// (a decode that ignored the quantized offset would collapse every splat onto the chunk minimum).
TEST_CASE("[GaussianSplatting][HLOD][ShadowCasters] a quantized chunk's caster support is its decoded payload's (A7b, #1593)") {
	RandomPCG rng(0x1593a7bu);
	LocalVector<Gaussian> gaussians;
	for (int i = 0; i < 48; ++i) {
		Gaussian g;
		g.position = Vector3(rng.random(-2.0f, 3.0f), rng.random(-1.0f, 1.0f), rng.random(0.5f, 4.0f));
		g.scale = Vector3(rng.random(0.02f, 0.3f), rng.random(0.02f, 0.3f), rng.random(0.02f, 0.3f));
		g.rotation = Quaternion();
		g.opacity = 0.9f;
		gaussians.push_back(g);
	}
	for (uint32_t bits : { 8u, 12u, 16u }) {
		CAPTURE(bits);
		ChunkQuantizationInfo info;
		info.compute_from_gaussians(gaussians, 0, gaussians.size(), bits, bits, true);
		ChunkQuantizationGPU quant = {};
		for (int a = 0; a < 3; ++a) {
			quant.position_min[a] = info.position_min[a];
			quant.position_range[a] = info.position_range[a];
			quant.scale_min[a] = info.scale_min[a];
			quant.scale_range[a] = info.scale_range[a];
		}
		quant.position_bits = quant.scale_bits = bits;
		LocalVector<PackedGaussian> raw;
		LocalVector<PackedGaussianQuantized> packed;
		raw.resize(gaussians.size());
		packed.resize(gaussians.size());
		SHCompressionMetrics metrics;
		for (uint32_t i = 0; i < gaussians.size(); ++i) {
			pack_gaussian(gaussians[i], raw[i], metrics, nullptr, 0, 0, 0);
			pack_gaussian_quantized(gaussians[i], info, 0, packed[i], metrics, nullptr, 0, 0, 0);
		}
		double step_p = 0.0, step_s = 0.0;
		for (int a = 0; a < 3; ++a) {
			step_p += std::pow(0.5 * double(quant.position_range[a]) / double((1u << bits) - 1u), 2.0);
			step_s = std::fmax(step_s, 0.5 * double(quant.scale_range[a]) / double((1u << bits) - 1u));
		}
		step_p = std::sqrt(step_p);
		for (uint32_t i = 0; i < gaussians.size(); ++i) {
			const gs_shadow_face_cull::DecodedSupport d = gs_shadow_face_cull::decode_quantized_support(packed[i], quant);
			for (int a = 0; a < 3; ++a) {
				CHECK(std::fabs(double(d.position[a]) - double(gaussians[i].position[a])) <= step_p + 1e-5);
				CHECK(std::fabs(double(d.scale[a]) - double(gaussians[i].scale[a])) <= step_s + 1e-5);
			}
		}
		const Vector3 center(0.5f, 0.0f, 2.0f);
		real_t raw_radius = 0, quantized_radius = 0;
		if (!gs_shadow_face_cull::local_support_radius(raw.ptr(), raw.size(), center, raw_radius) ||
				!gs_shadow_face_cull::quantized_local_support_radius(packed.ptr(), packed.size(), quant, center, quantized_radius)) {
			FAIL("support radius refused a finite fixture");
			return;
		}
		CHECK(std::fabs(double(quantized_radius) - double(raw_radius)) <= step_p + 3.0 * step_s + 1e-5);
		// Scales not quantized: the shared decode substitutes 1, so does the mirror.
		ChunkQuantizationGPU unscaled = quant;
		unscaled.scale_bits = 0;
		CHECK(gs_shadow_face_cull::decode_quantized_support(packed[0], unscaled).scale[1] == 1.0f);
	}
	real_t unused = 0;
	CHECK_FALSE(gs_shadow_face_cull::quantized_local_support_radius(nullptr, 1, ChunkQuantizationGPU{}, Vector3(), unused));
}

} // namespace TestHlodShadowFaceCull
