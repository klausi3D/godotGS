#pragma once

// GaussianSplatCollisionBaker: splats to physics shapes. [SceneTree] because a Shape3D needs a PhysicsServer3D.
// Bodies that touch the shapes are in tests/runtime/test_splat_collision.gd.

#include "test_macros.h"

#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_asset.h"
#include "../core/gaussian_splat_collision_baker.h"
#include "../core/gaussian_splat_collision_voxels.h"
#include "core/math/face3.h"
#include "core/math/geometry_3d.h"
#include "core/math/random_pcg.h"
#include "core/templates/hash_set.h"
#include "scene/resources/3d/concave_polygon_shape_3d.h"
#include "scene/resources/3d/convex_polygon_shape_3d.h"

#include <cstring>

#if defined(TESTS_ENABLED) || defined(TOOLS_ENABLED)

namespace TestCollisionBaker {

constexpr real_t VOXEL = 0.1;

inline Gaussian make_flat_splat(const Vector3 &p_position, const Vector3 &p_normal, real_t p_size = 0.03) {
	Gaussian g = {};
	g.position = p_position;
	g.opacity = 0.95f;
	g.scale = Vector3(p_size, p_size, 0.0005);
	g.rotation = Quaternion(Vector3(0, 0, 1), p_normal);
	g.normal = p_normal;
	return g;
}

// A square of flat splats, 4 cm apart, with sides of 2 * p_half.
inline void add_sheet(Vector<Gaussian> &r_splats, const Vector3 &p_center, const Vector3 &p_normal, real_t p_half, real_t p_size = 0.03) {
	const Vector3 u = p_normal.cross(Math::abs(p_normal.y) < 0.9 ? Vector3(0, 1, 0) : Vector3(1, 0, 0)).normalized();
	const Vector3 v = p_normal.cross(u);
	const int steps = int(Math::round(p_half / 0.04));
	for (int i = -steps; i <= steps; i++) {
		for (int j = -steps; j <= steps; j++) {
			r_splats.push_back(make_flat_splat(p_center + (u * i + v * j) * 0.04, p_normal, p_size));
		}
	}
}

inline void add_sphere(Vector<Gaussian> &r_splats, const Vector3 &p_center, real_t p_radius) {
	const int count = int(4.0 * Math::PI * p_radius * p_radius / (0.04 * 0.04));
	for (int i = 0; i < count; i++) {
		const double height = 1.0 - (2.0 * i + 1.0) / count;
		const double angle = i * Math::PI * (3.0 - Math::sqrt(5.0));
		const double ring = Math::sqrt(1.0 - height * height);
		const Vector3 normal(ring * Math::cos(angle), height, ring * Math::sin(angle));
		r_splats.push_back(make_flat_splat(p_center + normal * p_radius, normal));
	}
}

inline Ref<GaussianSplatAsset> make_asset(const Vector<Gaussian> &p_splats) {
	Ref<GaussianData> data;
	data.instantiate();
	data->resize(p_splats.size());
	for (int i = 0; i < p_splats.size(); i++) {
		data->set_gaussian(i, p_splats[i]);
	}
	Ref<GaussianSplatAsset> asset;
	asset.instantiate();
	CHECK(asset->populate_from_gaussian_data(data) == OK);
	return asset;
}

inline Ref<GaussianSplatCollisionSettings> make_settings(real_t p_voxel_size = VOXEL) {
	Ref<GaussianSplatCollisionSettings> settings;
	settings.instantiate();
	settings->set_voxel_size(p_voxel_size);
	return settings;
}

// The points of the shape; empty after a failed bake, which is reported here.
inline Vector<Vector3> bake_points(const Vector<Gaussian> &p_splats, GaussianSplatCollisionBaker::Kind p_kind, real_t p_simplify_error = 0.1) {
	const Ref<GaussianSplatCollisionSettings> settings = make_settings();
	settings->set_max_simplify_error(p_simplify_error);
	const Ref<GaussianSplatCollisionResult> result = GaussianSplatCollisionBaker::bake_asset(make_asset(p_splats), settings, p_kind);
	CHECK_MESSAGE(result->get_error() == OK, result->get_error_message());
	CHECK(result->get_error_message().is_empty());
	if (p_kind == GaussianSplatCollisionBaker::KIND_TRIMESH) {
		const Ref<ConcavePolygonShape3D> concave = result->get_shape();
		if (concave.is_valid()) {
			return concave->get_faces();
		}
	} else {
		const Ref<ConvexPolygonShape3D> convex = result->get_shape();
		if (convex.is_valid()) {
			return convex->get_points();
		}
	}
	FAIL_CHECK("The bake returned no shape of the kind that was asked for.");
	return Vector<Vector3>();
}

// Distance to the first triangle whose front the ray meets, or -1. Fronts only, as physics bodies touch them.
inline real_t cast_ray(const Vector<Vector3> &p_faces, const Vector3 &p_from, const Vector3 &p_direction) {
	real_t nearest = -1.0;
	for (int i = 0; i + 2 < p_faces.size(); i += 3) {
		const Plane plane(p_faces[i], p_faces[i + 1], p_faces[i + 2]);
		Vector3 point;
		if (plane.normal.dot(p_direction) < 0.0 &&
				Geometry3D::ray_intersects_triangle(p_from, p_direction, p_faces[i], p_faces[i + 1], p_faces[i + 2], &point)) {
			const real_t distance = p_from.distance_to(point);
			nearest = nearest < 0.0 ? distance : MIN(nearest, distance);
		}
	}
	return nearest;
}

struct RayErrors {
	int missed = 0;
	real_t largest = 0.0;
};

// Rays from both sides of a sheet, at random points at least two voxels away from its rim.
inline RayErrors cast_at_sheet(const Vector3 &p_center, const Vector3 &p_normal, real_t p_size = 0.03, real_t p_simplify_error = 0.1) {
	constexpr real_t HALF = 1.0;
	Vector<Gaussian> splats;
	add_sheet(splats, p_center, p_normal, HALF, p_size);
	const Vector<Vector3> faces = bake_points(splats, GaussianSplatCollisionBaker::KIND_TRIMESH, p_simplify_error);
	const Vector3 u = p_normal.cross(Math::abs(p_normal.y) < 0.9 ? Vector3(0, 1, 0) : Vector3(1, 0, 0)).normalized();
	const Vector3 v = p_normal.cross(u);
	RandomPCG random(7);
	RayErrors errors;
	for (int i = 0; i < 200; i++) {
		const real_t reach = HALF - 2.0 * VOXEL;
		const Vector3 target = p_center + u * random.random(-reach, reach) + v * random.random(-reach, reach);
		const Vector3 side = i % 2 ? p_normal : -p_normal;
		const real_t distance = cast_ray(faces, target + side * 0.7, -side);
		if (distance < 0.0) {
			errors.missed++;
		} else {
			errors.largest = MAX(errors.largest, Math::abs(distance - real_t(0.7)));
		}
	}
	return errors;
}

// The bake promises half a voxel. On a flat surface it is better: the 0.1 voxels by which the surface stands outside the
// splats, and a little rounding. This limit notices when the corners are no longer pulled back onto the splats: they would
// then be up to 0.6 voxels off.
constexpr real_t SHEET_LIMIT = 0.12 * VOXEL;

TEST_CASE("[GaussianSplatting][Collision][SceneTree] Rays hit a baked plane where the splats are") {
	// Where the plane lies between two voxel centres must not matter.
	for (int step = 0; step < 8; step++) {
		for (int axis = 0; axis < 3; axis++) {
			Vector3 center(0.013, -0.021, 0.037);
			center[axis] = step * VOXEL / 8.0;
			Vector3 normal;
			normal[axis] = 1.0;
			const RayErrors errors = cast_at_sheet(center, normal);
			CAPTURE(axis);
			CAPTURE(step);
			CHECK(errors.missed == 0);
			CHECK(errors.largest < SHEET_LIMIT);
		}
	}
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] Rays hit a baked slanted plane without steps") {
	RandomPCG random(11);
	for (int i = 0; i < 24; i++) {
		const Vector3 normal = i == 0 ? Vector3(1, 1, 0).normalized()
				: i == 1			  ? Vector3(1, 1, 1).normalized()
				: i == 2			  ? Vector3(1, 2, 0).normalized()
									  : Vector3(random.random(-1.0, 1.0), random.random(-1.0, 1.0), random.random(0.1, 1.0)).normalized();
		const RayErrors errors = cast_at_sheet(Vector3(0.31, -0.17, 0.43), normal);
		CAPTURE(normal);
		CHECK(errors.missed == 0);
		CHECK(errors.largest < SHEET_LIMIT);
		// Within the plane of a thin sheet the simplifier may do as it likes, for all its own error tells. It must not eat
		// the edge or widen a pinhole, however much error is allowed.
		const RayErrors coarse = cast_at_sheet(Vector3(0.31, -0.17, 0.43), normal, 0.03, 0.4);
		CHECK(coarse.missed == 0);
	}
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] A visible sheet thinner than a micrometre still blocks a ray") {
	Vector<Gaussian> sheet;
	add_sheet(sheet, Vector3(), Vector3(0, 0, 1), 0.6);
	for (int i = 0; i < sheet.size(); i++) {
		sheet.write[i].scale.z = 1e-8f;
	}
	const Vector<Vector3> faces = bake_points(sheet, GaussianSplatCollisionBaker::KIND_TRIMESH);
	CHECK(Math::abs(cast_ray(faces, Vector3(0, 0, 1), Vector3(0, 0, -1)) - 1.0) < SHEET_LIMIT);

	gs_collision::Footprint footprint;
	for (float invalid : { 0.0f, -1e-8f, 101.0f, float(NAN), float(INFINITY) }) {
		CHECK_FALSE(footprint.setup({ Vector3(), Vector3(1, invalid, 1), Quaternion(), 1.0f }, VOXEL));
	}
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] Splats much larger than a voxel keep a thin surface") {
	for (const Vector3 &normal : { Vector3(0, 1, 0), Vector3(3, 1, 2).normalized() }) {
		for (const real_t size : { 1.0 * VOXEL, 3.0 * VOXEL }) {
			const RayErrors errors = cast_at_sheet(Vector3(0.31, -0.17, 0.43), normal, size);
			CAPTURE(size);
			CHECK(errors.missed == 0);
			CHECK(errors.largest < SHEET_LIMIT);
		}
	}
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] A baked sphere is round to half a voxel, as trimesh and as hull") {
	const Vector3 center(3.14, -2.71, 1.41);
	constexpr real_t RADIUS = 0.8;
	Vector<Gaussian> splats;
	add_sphere(splats, center, RADIUS);
	const Vector<Vector3> faces = bake_points(splats, GaussianSplatCollisionBaker::KIND_TRIMESH);
	const Vector<Vector3> hull = bake_points(splats, GaussianSplatCollisionBaker::KIND_CONVEX);
	CHECK(hull.size() <= GaussianSplatCollisionBaker::MAX_CONVEX_POINTS);
	if (hull.is_empty()) {
		FAIL("No hull to test.");
		return;
	}

	RandomPCG random(13);
	int missed = 0;
	real_t largest_outside = 0.0;
	real_t largest_inside = 0.0;
	real_t largest_hull = 0.0;
	for (int i = 0; i < 300; i++) {
		const Vector3 direction = Vector3(random.randfn(0.0, 1.0), random.randfn(0.0, 1.0), random.randfn(0.0, 1.0)).normalized();
		const real_t outside = cast_ray(faces, center + direction * 2.0, -direction);
		const real_t inside = cast_ray(faces, center, direction); // The splats are a shell, so there is a surface inside too.
		if (outside < 0.0 || inside < 0.0) {
			missed++;
			continue;
		}
		largest_outside = MAX(largest_outside, Math::abs(outside - (real_t(2.0) - RADIUS)));
		largest_inside = MAX(largest_inside, Math::abs(inside - RADIUS));
		real_t reach = direction.dot(hull[0] - center);
		for (const Vector3 &point : hull) {
			reach = MAX(reach, direction.dot(point - center));
		}
		largest_hull = MAX(largest_hull, Math::abs(reach - RADIUS));
	}
	CHECK(missed == 0);
	CHECK(largest_outside < 0.5 * VOXEL);
	CHECK(largest_inside < 0.5 * VOXEL);
	CHECK(largest_hull < 0.5 * VOXEL);
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] Two bakes of the same splats give the same bytes") {
	RandomPCG random(17);
	Vector<Gaussian> splats;
	add_sphere(splats, Vector3(0.2, 0.1, -0.3), 0.6);
	add_sheet(splats, Vector3(), Vector3(0.2, 1.0, 0.1).normalized(), 1.0);
	for (int i = 0; i < splats.size(); i++) {
		Gaussian &g = splats.write[i];
		g.position += Vector3(random.randfn(0.0, 0.02), random.randfn(0.0, 0.02), random.randfn(0.0, 0.02));
		g.opacity = random.random(0.2, 1.0);
	}
	for (const GaussianSplatCollisionBaker::Kind kind : { GaussianSplatCollisionBaker::KIND_TRIMESH, GaussianSplatCollisionBaker::KIND_CONVEX }) {
		const PackedByteArray first = bake_points(splats, kind).to_byte_array();
		const PackedByteArray second = bake_points(splats, kind).to_byte_array();
		CHECK(first.size() > 0);
		const bool same_bytes = first == second;
		CHECK(same_bytes);
	}
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] Small floating parts are left out, close ones are kept") {
	Vector<Gaussian> splats;
	add_sheet(splats, Vector3(), Vector3(0, 1, 0), 1.0);
	const Vector<Vector3> clean = bake_points(splats, GaussianSplatCollisionBaker::KIND_TRIMESH);
	Gaussian floater = make_flat_splat(Vector3(0.05, 2.05, 0.05), Vector3(0, 1, 0));
	floater.scale = Vector3(0.105, 0.105, 0.105); // Seven voxels.
	splats.push_back(floater);
	const bool floater_left_out = bake_points(splats, GaussianSplatCollisionBaker::KIND_TRIMESH) == clean; // A bool: a failed CHECK would print both arrays.
	CHECK(floater_left_out);

	const Ref<GaussianSplatCollisionSettings> settings = make_settings();
	settings->set_min_component_size(1);
	const Ref<GaussianSplatCollisionResult> result = GaussianSplatCollisionBaker::bake_asset(make_asset(splats), settings, GaussianSplatCollisionBaker::KIND_TRIMESH);
	const Ref<ConcavePolygonShape3D> shape = result->get_shape();
	if (shape.is_null()) {
		FAIL("The bake failed: ", result->get_error_message());
		return;
	}
	CHECK(shape->get_faces().size() > clean.size());
	CHECK(cast_ray(shape->get_faces(), Vector3(0.052, 3, 0.047), Vector3(0, -1, 0)) < 1.2);
	CHECK(cast_ray(clean, Vector3(0.052, 3, 0.047), Vector3(0, -1, 0)) == doctest::Approx(3.0).epsilon(0.01));
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] The hull of a box keeps its corners") {
	const Vector3 half(0.4, 0.3, 0.5);
	const Vector3 center(0.03, 0.02, 0.06);
	Vector<Gaussian> splats;
	for (int axis = 0; axis < 3; axis++) {
		const int u = (axis + 1) % 3;
		const int v = (axis + 2) % 3;
		for (const real_t side : { -1.0, 1.0 }) {
			for (int i = -10; i <= 10; i++) {
				for (int j = -10; j <= 10; j++) {
					Vector3 position;
					position[axis] = side * half[axis];
					position[u] = half[u] * i / 10.0;
					position[v] = half[v] * j / 10.0;
					Vector3 normal;
					normal[axis] = side;
					splats.push_back(make_flat_splat(center + position, normal));
				}
			}
		}
	}
	const Vector<Vector3> hull = bake_points(splats, GaussianSplatCollisionBaker::KIND_CONVEX);
	for (int i = 0; i < 8; i++) {
		const Vector3 corner = center + half * Vector3(i & 1 ? 1 : -1, i & 2 ? 1 : -1, i & 4 ? 1 : -1);
		real_t nearest = 1000.0;
		for (const Vector3 &point : hull) {
			nearest = MIN(nearest, point.distance_to(corner));
		}
		CAPTURE(corner);
		CHECK(nearest < 0.1 * VOXEL);
	}
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] The hull of a flat object has a volume") {
	for (const Vector3 &normal : { Vector3(0, 1, 0), Vector3(1, 2, 3).normalized() }) {
		Vector<Gaussian> splats;
		add_sheet(splats, Vector3(0.5, 0.5, 0.5), normal, 0.6);
		const Vector<Vector3> hull = bake_points(splats, GaussianSplatCollisionBaker::KIND_CONVEX);
		if (hull.is_empty()) {
			FAIL("No hull to test.");
			return;
		}
		real_t low = 0.0;
		real_t high = 0.0;
		for (const Vector3 &point : hull) {
			const real_t height = normal.dot(point - Vector3(0.5, 0.5, 0.5));
			low = MIN(low, height);
			high = MAX(high, height);
		}
		CHECK(high - low > 0.4 * VOXEL);
		CHECK(high < 0.5 * VOXEL);
		CHECK(low > -0.5 * VOXEL);
	}
}

// Splats all through a cube with sides of 80 cm around the origin.
inline Vector<Gaussian> make_solid_cube() {
	Vector<Gaussian> splats;
	for (int x = -8; x <= 8; x++) {
		for (int y = -8; y <= 8; y++) {
			for (int z = -8; z <= 8; z++) {
				Gaussian g = make_flat_splat(Vector3(x, y, z) * 0.05, Vector3(0, 0, 1));
				g.scale = Vector3(0.04, 0.04, 0.04);
				splats.push_back(g);
			}
		}
	}
	return splats;
}

struct FacingErrors {
	int from_outside = 0; // Rays that do not hit the near side of the cube.
	int from_inside = 0; // Rays from the middle that hit a front.
};

inline FacingErrors check_facing(const Vector<Vector3> &p_faces) {
	RandomPCG random(41);
	FacingErrors errors;
	for (int i = 0; i < 120; i++) {
		Vector3 direction;
		direction[i % 3] = i % 2 ? 1.0 : -1.0;
		Vector3 aim(random.random(-0.25, 0.25), random.random(-0.25, 0.25), random.random(-0.25, 0.25));
		aim[i % 3] = 0.0;
		const real_t outside = cast_ray(p_faces, aim - direction * 2.0, direction);
		errors.from_outside += Math::abs(outside - real_t(2.0 - 0.4)) > VOXEL ? 1 : 0;
		errors.from_inside += cast_ray(p_faces, aim, direction) >= 0.0 ? 1 : 0;
	}
	return errors;
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] The front of a solid body faces outward") {
	// A sheet or a hollow ball cannot show this: with two layers, one of them always faces the ray.
	const Vector<Vector3> faces = bake_points(make_solid_cube(), GaussianSplatCollisionBaker::KIND_TRIMESH);
	const FacingErrors errors = check_facing(faces);
	CHECK(errors.from_outside == 0);
	CHECK(errors.from_inside == 0);

	// The check itself has to notice a mesh that is inside out.
	Vector<Vector3> inverted = faces;
	for (int i = 0; i + 2 < inverted.size(); i += 3) {
		SWAP(inverted.write[i + 1], inverted.write[i + 2]);
	}
	const FacingErrors expected = check_facing(inverted);
	CHECK(expected.from_outside == 120);
	CHECK(expected.from_inside == 120);
}

// A round post that stands on p_base.
inline void add_post(Vector<Gaussian> &r_splats, const Vector3 &p_base, real_t p_radius, real_t p_height) {
	const int around = MAX(6, int(Math::round(Math::TAU * p_radius / 0.02)));
	for (int i = 0; i * 0.02 < p_height; i++) {
		for (int j = 0; j < around; j++) {
			const real_t angle = Math::TAU * j / around;
			const Vector3 normal(Math::cos(angle), 0.0, Math::sin(angle));
			r_splats.push_back(make_flat_splat(p_base + normal * p_radius + Vector3(0, i * 0.02, 0), normal, 0.012));
		}
	}
}

// Rays from eight sides at three heights that do not find the post within half a voxel of its surface.
inline int count_post_misses(const Vector<Vector3> &p_faces, const Vector3 &p_base, real_t p_radius, real_t p_height) {
	int misses = 0;
	for (int i = 0; i < 8; i++) {
		const real_t angle = Math::TAU * i / 8.0 + 0.1;
		const Vector3 direction(Math::cos(angle), 0.0, Math::sin(angle));
		for (const real_t height : { 0.33, 0.52, 0.71 }) {
			const real_t distance = cast_ray(p_faces, p_base + Vector3(0, height * p_height, 0) - direction * 0.2, direction);
			misses += Math::abs(distance - (real_t(0.2) - p_radius)) > 0.5 * VOXEL ? 1 : 0;
		}
	}
	return misses;
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] Posts and table legs thinner than a voxel are kept wherever they stand") {
	for (int offset = 0; offset < 16; offset++) {
		const Vector3 base(0.025 * (offset % 4), 0.0, 0.025 * (offset / 4));
		CAPTURE(base);
		for (const real_t radius : { 0.01, 0.02, 0.03 }) {
			Vector<Gaussian> post;
			add_post(post, base, radius, 1.0);
			for (const real_t simplify_error : { 0.0, 0.1, 0.5 }) {
				CAPTURE(radius);
				CAPTURE(simplify_error);
				CHECK(count_post_misses(bake_points(post, GaussianSplatCollisionBaker::KIND_TRIMESH, simplify_error), base, radius, 1.0) == 0);
			}
		}

		Vector<Gaussian> table;
		for (int x = -14; x <= 14; x++) {
			for (int z = -14; z <= 14; z++) {
				table.push_back(make_flat_splat(base + Vector3(x * 0.025, 0.7, z * 0.025), Vector3(0, 1, 0), 0.015));
			}
		}
		for (int leg = 0; leg < 4; leg++) {
			add_post(table, base + Vector3(leg & 1 ? 0.3 : -0.3, 0.0, leg & 2 ? 0.3 : -0.3), 0.02, 0.69);
		}
		const Vector<Vector3> faces = bake_points(table, GaussianSplatCollisionBaker::KIND_TRIMESH);
		for (int leg = 0; leg < 4; leg++) {
			CAPTURE(leg);
			CHECK(count_post_misses(faces, base + Vector3(leg & 1 ? 0.3 : -0.3, 0.0, leg & 2 ? 0.3 : -0.3), 0.02, 0.69) == 0);
		}
	}
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] A surface with too many triangles is refused, a hull of it is not") {
	Vector<Gaussian> splats;
	add_sheet(splats, Vector3(), Vector3(0, 1, 0), 1.0);
	const Ref<GaussianSplatAsset> asset = make_asset(splats);
	GaussianSplatCollisionBaker::test_max_surface_faces = 100;
	const Ref<GaussianSplatCollisionResult> trimesh = GaussianSplatCollisionBaker::bake_asset(asset, make_settings(), GaussianSplatCollisionBaker::KIND_TRIMESH);
	const Ref<GaussianSplatCollisionResult> convex = GaussianSplatCollisionBaker::bake_asset(asset, make_settings(), GaussianSplatCollisionBaker::KIND_CONVEX);
	GaussianSplatCollisionBaker::test_max_surface_faces = 0;
	CHECK(trimesh->get_error() == ERR_OUT_OF_MEMORY);
	CHECK(trimesh->get_error_message().contains("voxel_size"));
	CHECK(trimesh->get_shape().is_null());
	CHECK(convex->get_error() == OK);
}

// Hills with 5 mm of noise over 3 x 2 tiles, a sphere where four tiles meet, and a wall that stands on a border.
inline Vector<Gaussian> make_landscape() {
	RandomPCG random(23);
	Vector<Gaussian> splats;
	const auto snapped = [](const Vector3 &p_point) { return (p_point * 4096.0).round() / 4096.0; };
	for (int i = 0; i < 380; i++) {
		for (int j = 0; j < 250; j++) {
			const real_t x = -7.6 + i * 0.05;
			const real_t z = -6.2 + j * 0.05;
			const Vector3 normal = Vector3(-0.35 * Math::cos(0.7 * x), 1.0, 0.25 * Math::sin(0.5 * z)).normalized();
			const real_t height = 0.5 * Math::sin(0.7 * x) + 0.5 * Math::cos(0.5 * z) + random.randfn(0.0, 0.005);
			splats.push_back(make_flat_splat(snapped(Vector3(x, height, z)), normal, 0.045));
		}
	}
	add_sphere(splats, Vector3(8.0, 2.5, 0.0), 0.9);
	for (int i = 0; i < 60; i++) {
		for (int j = 0; j < 60; j++) {
			splats.push_back(make_flat_splat(snapped(Vector3(0.0, 1.0 + i * 0.05, -4.0 + j * 0.05)), Vector3(1, 0, 0), 0.045));
		}
	}
	for (Gaussian &g : splats) {
		g.position = snapped(g.position);
	}
	return splats;
}

// The full surface of the splats, ready for simplification.
inline void make_full_surface(const Vector<Gaussian> &p_splats, float p_max_error, gs_collision::SurfaceMesh &r_mesh) {
	gs_collision::VoxelGrid grid;
	gs_collision::Footprint footprint;
	for (const Gaussian &splat : p_splats) {
		if (footprint.setup({ splat.position, splat.scale, splat.rotation, splat.opacity }, VOXEL)) {
			footprint.add_to(grid);
		}
	}
	LocalVector<Vector3i> solid;
	gs_collision::find_solid_voxels(grid, 0.5, solid);
	gs_collision::make_surface(grid, solid, nullptr, p_max_error, r_mesh);
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] A bake reads the asset's splats as the renderer gets them") {
	const Ref<GaussianSplatAsset> asset = make_asset(make_landscape());
	const Ref<GaussianData> data = asset->get_gaussian_data();
	if (data.is_null()) {
		FAIL("The asset gave no splats.");
		return;
	}
	Vector<Gaussian> splats;
	for (int i = 0; i < data->get_count(); i++) {
		splats.push_back(data->get_gaussian(i));
	}
	gs_collision::SurfaceMesh mesh;
	make_full_surface(splats, 0.1f, mesh);
	gs_collision::simplify_surface(mesh, 0.1f);
	const Ref<GaussianSplatCollisionResult> result = GaussianSplatCollisionBaker::bake_asset(asset, make_settings(), GaussianSplatCollisionBaker::KIND_TRIMESH);
	const Ref<ConcavePolygonShape3D> shape = result->get_shape();
	if (shape.is_null()) {
		FAIL("The bake failed: ", result->get_error_message());
		return;
	}
	const bool same = shape->get_faces() == gs_collision::surface_to_faces(mesh, VOXEL);
	CHECK(same);
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] Simplification moves no point farther than allowed") {
	for (const float max_error : { 0.1f, 0.3f, 0.5f }) {
		gs_collision::SurfaceMesh mesh;
		make_full_surface(make_landscape(), max_error, mesh);
		const LocalVector<Vector3> full = mesh.vertices;
		const uint32_t full_count = mesh.indices.size();
		gs_collision::simplify_surface(mesh, max_error);
		LocalVector<Face3> faces;
		for (uint32_t i = 0; i < mesh.indices.size(); i += 3) {
			faces.push_back(Face3(mesh.vertices[mesh.indices[i]], mesh.vertices[mesh.indices[i + 1]], mesh.vertices[mesh.indices[i + 2]]));
		}
		real_t largest = 0.0;
		for (const Vector3 &point : full) {
			real_t nearest = 1000.0;
			for (const Face3 &face : faces) {
				const AABB box = face.get_aabb().grow(1.0);
				if (box.has_point(point)) {
					nearest = MIN(nearest, face.get_closest_point_to(point).distance_squared_to(point));
				}
			}
			largest = MAX(largest, nearest);
		}
		CAPTURE(max_error);
		MESSAGE("allowed ", max_error, ", largest ", Math::sqrt(largest), ", triangles ", full_count / 3, " -> ", faces.size());
		CHECK(faces.size() * 4 < full_count / 3);
		CHECK(Math::sqrt(largest) <= max_error * 1.001);
	}
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] A surface that cannot be simplified within the limit stays as it was") {
	gs_collision::SurfaceMesh mesh;
	make_full_surface(make_landscape(), 0.1f, mesh);
	const LocalVector<uint32_t> full = mesh.indices;
	// One attempt is not enough here: it leaves a corner 0.11 voxels away.
	const bool reached = gs_collision::simplify_surface(mesh, 0.1f, 1);
	CHECK(!reached);
	const bool unchanged = mesh.indices.size() == full.size() && memcmp(mesh.indices.ptr(), full.ptr(), full.size() * sizeof(uint32_t)) == 0;
	CHECK(unchanged);
	const bool reached_later = gs_collision::simplify_surface(mesh, 0.1f);
	CHECK(reached_later);
	CHECK(mesh.indices.size() < full.size());
}

// A wall of 2.4 x 2 m with a doorway in the middle, 80 cm wide. Its top is flat at 1.5 m, or round.
inline Vector<Gaussian> make_wall_with_doorway(const Transform3D &p_transform, bool p_round) {
	Vector<Gaussian> splats;
	const Vector3 normal = p_transform.basis.get_column(2).normalized();
	for (int i = -40; i <= 40; i++) {
		for (int j = 0; j <= 66; j++) {
			const real_t x = i * 0.03;
			const real_t y = j * 0.03;
			const bool in_door = p_round ? Math::abs(x) < 0.4 && (y < 1.1 || Vector2(x, y - 1.1).length() < 0.4) : Math::abs(x) < 0.4 && y < 1.5;
			if (!in_door) {
				splats.push_back(make_flat_splat(p_transform.xform(Vector3(x, y, 0)), normal, 0.022));
			}
		}
	}
	return splats;
}

// How far the doorway is free to each side of its middle, at p_height. A ray that meets any triangle, from either side, is blocked.
inline Vector2 measure_opening(const Vector<Vector3> &p_faces, const Transform3D &p_transform, real_t p_height) {
	const auto is_blocked = [&](real_t p_x) {
		const Vector3 from = p_transform.xform(Vector3(p_x, p_height, -0.5));
		const Vector3 to = p_transform.xform(Vector3(p_x, p_height, 0.5));
		return cast_ray(p_faces, from, (to - from).normalized()) >= 0.0 || cast_ray(p_faces, to, (from - to).normalized()) >= 0.0;
	};
	Vector2 reach;
	for (int side = 0; side < 2; side++) {
		const real_t sign = side ? 1.0 : -1.0;
		real_t free = 0.0;
		while (free < 1.0 && !is_blocked(sign * (free + 0.02))) {
			free += 0.02;
		}
		real_t blocked = free + 0.02;
		for (int i = 0; i < 5; i++) { // To less than a millimeter.
			const real_t middle = (free + blocked) * 0.5;
			(is_blocked(sign * middle) ? blocked : free) = middle;
		}
		reach[side] = free;
	}
	return reach;
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] Simplification keeps a doorway as wide as it was") {
	real_t largest = 0.0;
	for (const bool is_round : { false, true }) {
		for (int turn = 0; turn < 2; turn++) {
			const Transform3D transform(Basis(Vector3(0.2, 1.0, 0.1).normalized(), turn * 0.7) * Basis(Vector3(1, 0, 0), turn * 0.5), Vector3(0.02, 0.03, 0.04));
			const Vector<Gaussian> splats = make_wall_with_doorway(transform, is_round);
			for (const float max_error : { 0.1f, 0.3f, 0.5f }) {
				gs_collision::SurfaceMesh mesh;
				make_full_surface(splats, max_error, mesh);
				const Vector<Vector3> full = gs_collision::surface_to_faces(mesh, VOXEL);
				CHECK(gs_collision::simplify_surface(mesh, max_error));
				const Vector<Vector3> simple = gs_collision::surface_to_faces(mesh, VOXEL);
				CHECK(simple.size() < full.size());
				for (const real_t height : { 0.4, 0.9, 1.2, 1.3, 1.38 }) {
					const Vector2 before = measure_opening(full, transform, height);
					const Vector2 after = measure_opening(simple, transform, height);
					CAPTURE(is_round);
					CAPTURE(turn);
					CAPTURE(max_error);
					CAPTURE(height);
					CAPTURE(before);
					CAPTURE(after);
					CHECK(before.x + before.y > 0.3); // There is an opening to measure.
					const real_t shift = MAX(Math::abs(before.x - after.x), Math::abs(before.y - after.y));
					largest = MAX(largest, shift / (max_error * VOXEL));
					// Beside the round top, a shift up or down looks larger from the side.
					const real_t slope = is_round && height > 1.1 ? 2.0 : 1.0;
					CHECK(shift <= slope * max_error * VOXEL + 0.001);
				}
			}
		}
	}
	MESSAGE("largest shift of an edge, as a share of the limit: ", largest);
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] A slanted sheet has no tunnels from one side to the other") {
	RandomPCG random(29);
	for (int i = 0; i < 40; i++) {
		const Vector3 normal = Vector3(random.random(-1.0, 1.0), random.random(-1.0, 1.0), random.random(0.1, 1.0)).normalized();
		Vector<Gaussian> splats;
		add_sheet(splats, Vector3(0.31, -0.17, 0.43), normal, 1.0);
		gs_collision::SurfaceMesh mesh;
		make_full_surface(splats, 0.0f, mesh);
		HashSet<Vector2i> edges;
		HashSet<uint32_t> vertices;
		for (uint32_t j = 0; j < mesh.indices.size(); j++) {
			const int a = mesh.indices[j];
			const int b = mesh.indices[j % 3 == 2 ? j - 2 : j + 1];
			edges.insert(Vector2i(MIN(a, b), MAX(a, b)));
			vertices.insert(a);
		}
		// Euler: 2 for a closed surface like that of a ball, 2 less for every tunnel.
		CAPTURE(normal);
		CHECK(int(vertices.size()) - int(edges.size()) + int(mesh.indices.size() / 3) == 2);
	}
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] A bake that finds nothing solid is an error, never an empty shape") {
	Vector<Gaussian> sheet;
	add_sheet(sheet, Vector3(), Vector3(0, 1, 0), 1.0);
	const auto check_error = [](const Ref<GaussianSplatAsset> &p_asset, const Ref<GaussianSplatCollisionSettings> &p_settings, Error p_error) {
		for (const GaussianSplatCollisionBaker::Kind kind : { GaussianSplatCollisionBaker::KIND_TRIMESH, GaussianSplatCollisionBaker::KIND_CONVEX }) {
			const Ref<GaussianSplatCollisionResult> result = GaussianSplatCollisionBaker::bake_asset(p_asset, p_settings, kind);
			CHECK_MESSAGE(result->get_error() == p_error, result->get_error_message());
			CHECK(!result->get_error_message().is_empty());
			CHECK(result->get_shape().is_null());
		}
	};
	Ref<GaussianSplatAsset> empty;
	empty.instantiate();

	SUBCASE("missing arguments") {
		check_error(Ref<GaussianSplatAsset>(), make_settings(), ERR_INVALID_PARAMETER);
		check_error(make_asset(sheet), Ref<GaussianSplatCollisionSettings>(), ERR_INVALID_PARAMETER);
		const Ref<GaussianSplatCollisionResult> result = GaussianSplatCollisionBaker::bake_asset(make_asset(sheet), make_settings(), GaussianSplatCollisionBaker::Kind(2));
		CHECK(result->get_error() == ERR_INVALID_PARAMETER);
		CHECK(result->get_shape().is_null());
	}
	SUBCASE("no splats") {
		check_error(empty, make_settings(), ERR_INVALID_DATA);
	}
	SUBCASE("invisible splats") {
		for (Gaussian &g : sheet) {
			g.opacity = 0.0f;
		}
		check_error(make_asset(sheet), make_settings(), ERR_INVALID_DATA);
	}
	SUBCASE("splats below the threshold") {
		for (Gaussian &g : sheet) {
			g.opacity = 0.05f;
		}
		check_error(make_asset(sheet), make_settings(), ERR_INVALID_DATA);
	}
	SUBCASE("only small parts") {
		const Ref<GaussianSplatCollisionSettings> settings = make_settings();
		settings->set_min_component_size(1'000'000);
		check_error(make_asset(sheet), settings, ERR_INVALID_DATA);
	}
	SUBCASE("a splat too far away") {
		sheet.push_back(make_flat_splat(Vector3(1e8, 0, 0), Vector3(0, 1, 0)));
		check_error(make_asset(sheet), make_settings(), ERR_PARAMETER_RANGE_ERROR);
	}
	SUBCASE("too many voxels") {
		Gaussian sky = make_flat_splat(Vector3(), Vector3(0, 1, 0));
		sky.scale = Vector3(90, 90, 90);
		sheet.push_back(sky);
		check_error(make_asset(sheet), make_settings(), ERR_OUT_OF_MEMORY);
	}
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] A bake leaves the asset editable") {
	Vector<Gaussian> splats;
	add_sheet(splats, Vector3(), Vector3(0, 1, 0), 0.4);
	// Built through the setters: populate_from_gaussian_data() would seal it.
	const Ref<GaussianSplatAsset> source = make_asset(splats);
	Ref<GaussianSplatAsset> asset;
	asset.instantiate();
	asset->set_splat_count(source->get_splat_count());
	asset->set_positions(source->get_positions());
	asset->set_scales(source->get_scales());
	asset->set_rotations(source->get_rotations());
	asset->set_opacity_logits(source->get_opacity_logits());
	const Ref<GaussianSplatCollisionResult> result = GaussianSplatCollisionBaker::bake_asset(asset, make_settings(), GaussianSplatCollisionBaker::KIND_CONVEX);
	CHECK_MESSAGE(result->get_error() == OK, result->get_error_message());
	PackedFloat32Array moved = asset->get_positions();
	moved.set(0, 42.0f);
	asset->set_positions(moved);
	CHECK(asset->get_positions()[0] == 42.0f);
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] Settings keep their values in range") {
	const Ref<GaussianSplatCollisionSettings> settings = make_settings();
	settings->set_voxel_size(-1.0);
	CHECK(settings->get_voxel_size() == GaussianSplatCollisionSettings::MIN_VOXEL_SIZE);
	settings->set_alpha_threshold(2.0);
	CHECK(settings->get_alpha_threshold() == GaussianSplatCollisionSettings::MAX_ALPHA_THRESHOLD);
	settings->set_min_component_size(-5);
	CHECK(settings->get_min_component_size() == 1);
	settings->set_voxel_size(0.25);
	ERR_PRINT_OFF;
	settings->set_voxel_size(Math::NaN);
	settings->set_alpha_threshold(Math::NaN);
	ERR_PRINT_ON;
	CHECK(settings->get_voxel_size() == real_t(0.25));
	CHECK(settings->get_alpha_threshold() == GaussianSplatCollisionSettings::MAX_ALPHA_THRESHOLD);
}

} // namespace TestCollisionBaker

#endif // TESTS_ENABLED || TOOLS_ENABLED
