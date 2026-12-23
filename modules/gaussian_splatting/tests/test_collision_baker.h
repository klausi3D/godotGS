#pragma once

// GaussianSplatCollisionBaker: splats to physics shapes. [SceneTree] because a Shape3D needs a PhysicsServer3D.
// Bodies that touch the shapes are in tests/runtime/test_splat_collision.gd.

#include "test_macros.h"

#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_asset.h"
#include "../core/gaussian_splat_collision_baker.h"
#include "core/math/geometry_3d.h"
#include "core/math/random_pcg.h"
#include "scene/resources/3d/concave_polygon_shape_3d.h"
#include "scene/resources/3d/convex_polygon_shape_3d.h"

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
	if (p_kind == GaussianSplatCollisionBaker::TRIMESH) {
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
	const Vector<Vector3> faces = bake_points(splats, GaussianSplatCollisionBaker::TRIMESH, p_simplify_error);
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
	const Vector<Vector3> faces = bake_points(splats, GaussianSplatCollisionBaker::TRIMESH);
	const Vector<Vector3> hull = bake_points(splats, GaussianSplatCollisionBaker::CONVEX);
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
	for (const GaussianSplatCollisionBaker::Kind kind : { GaussianSplatCollisionBaker::TRIMESH, GaussianSplatCollisionBaker::CONVEX }) {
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
	const Vector<Vector3> clean = bake_points(splats, GaussianSplatCollisionBaker::TRIMESH);
	Gaussian floater = make_flat_splat(Vector3(0.05, 2.05, 0.05), Vector3(0, 1, 0));
	floater.scale = Vector3(0.105, 0.105, 0.105); // Seven voxels.
	splats.push_back(floater);
	const bool floater_left_out = bake_points(splats, GaussianSplatCollisionBaker::TRIMESH) == clean; // A bool: a failed CHECK would print both arrays.
	CHECK(floater_left_out);

	const Ref<GaussianSplatCollisionSettings> settings = make_settings();
	settings->set_min_component_size(1);
	const Ref<GaussianSplatCollisionResult> result = GaussianSplatCollisionBaker::bake_asset(make_asset(splats), settings, GaussianSplatCollisionBaker::TRIMESH);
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
	const Vector<Vector3> hull = bake_points(splats, GaussianSplatCollisionBaker::CONVEX);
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
		const Vector<Vector3> hull = bake_points(splats, GaussianSplatCollisionBaker::CONVEX);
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

TEST_CASE("[GaussianSplatting][Collision][SceneTree] A bake that finds nothing solid is an error, never an empty shape") {
	Vector<Gaussian> sheet;
	add_sheet(sheet, Vector3(), Vector3(0, 1, 0), 1.0);
	const auto check_error = [](const Ref<GaussianSplatAsset> &p_asset, const Ref<GaussianSplatCollisionSettings> &p_settings, Error p_error) {
		for (const GaussianSplatCollisionBaker::Kind kind : { GaussianSplatCollisionBaker::TRIMESH, GaussianSplatCollisionBaker::CONVEX }) {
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
	const Ref<GaussianSplatCollisionResult> result = GaussianSplatCollisionBaker::bake_asset(asset, make_settings(), GaussianSplatCollisionBaker::CONVEX);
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
