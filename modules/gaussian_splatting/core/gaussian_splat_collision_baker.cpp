#include "gaussian_splat_collision_baker.h"

#include "gaussian_splat_collision_voxels.h"

#include "core/object/class_db.h"
#include "core/templates/hash_set.h"
#include "scene/resources/3d/concave_polygon_shape_3d.h"
#include "scene/resources/3d/convex_polygon_shape_3d.h"

#include <cmath>

using namespace gs_collision;

namespace {

// The splats of an asset at one point in time. The arrays are shared with the asset, not copied, and nothing about colour is read.
class AssetSplats {
	const GaussianSplatAsset::PayloadSnapshot snapshot;

public:
	explicit AssetSplats(const Ref<GaussianSplatAsset> &p_asset) :
			snapshot(p_asset->capture_payload_snapshot()) {}

	int count() const { return snapshot.splat_count; }
	// The asset keeps its arrays at full length. A shorter one means that it ran out of memory.
	bool is_complete() const {
		const int64_t splats = snapshot.splat_count;
		return snapshot.positions.size() >= splats * 3 && snapshot.scales.size() >= splats * 3 && snapshot.rotations.size() >= splats * 4 &&
				snapshot.opacity_logits.size() >= splats;
	}

	Splat get(int p_index) const {
		const float *position = snapshot.positions.ptr() + int64_t(p_index) * 3;
		const float *scale = snapshot.scales.ptr() + int64_t(p_index) * 3;
		const float *rotation = snapshot.rotations.ptr() + int64_t(p_index) * 4; // w first.
		Splat splat;
		splat.position = Vector3(position[0], position[1], position[2]);
		splat.scale = Vector3(scale[0], scale[1], scale[2]);
		splat.rotation = Quaternion(rotation[1], rotation[2], rotation[3], rotation[0]);
		if (Math::is_zero_approx(splat.rotation.length_squared())) {
			splat.rotation = Quaternion(); // As the asset's own getter reads it.
		}
		splat.opacity = 1.0f / (1.0f + Math::exp(-snapshot.opacity_logits[p_index]));
		return splat;
	}
};

Vector<Vector3> make_convex(VoxelGrid &r_grid, const LocalVector<Vector3i> &p_solid, const AssetSplats &p_splats, real_t p_voxel_size) {
	LocalVector<Vector3> points;
	points.reserve(p_solid.size());
	for (const Vector3i &voxel : p_solid) {
		points.push_back(surface_point(r_grid, voxel));
	}
	Footprint footprint;
	for (int i = 0; i < p_splats.count(); i++) {
		if (!footprint.setup(p_splats.get(i), p_voxel_size)) {
			continue;
		}
		const Vector3 center(footprint.center[0], footprint.center[1], footprint.center[2]);
		const Vector3i voxel(center.floor());
		if (r_grid.is_solid(voxel)) {
			// A stray splat beside the surface must not stretch the hull.
			const Vector3 distance = (center - surface_point(r_grid, voxel)).abs();
			if (distance[distance.max_axis_index()] <= real_t(SURFACE_REACH)) {
				points.push_back(center);
			}
		}
	}
	double mean[3] = {};
	for (const Vector3 &point : points) {
		for (int axis = 0; axis < 3; axis++) {
			mean[axis] += point[axis];
		}
	}
	double covariance[3][3] = {};
	for (int axis = 0; axis < 3; axis++) {
		mean[axis] /= points.size();
	}
	for (const Vector3 &point : points) {
		for (int i = 0; i < 3; i++) {
			for (int j = 0; j < 3; j++) {
				covariance[i][j] += (point[i] - mean[i]) * (point[j] - mean[j]) / points.size();
			}
		}
	}
	// A flat or thin object (one wall, a pole) has no volume, and a hull without volume is no valid shape. Along each
	// principal axis the hull is therefore at least half a voxel thick.
	Basis principal(covariance[0][0], covariance[0][1], covariance[0][2],
			covariance[1][0], covariance[1][1], covariance[1][2],
			covariance[2][0], covariance[2][1], covariance[2][2]);
	const Basis axes = principal.diagonalize();
	for (int row = 0; row < 3; row++) {
		const Vector3 axis = axes.rows[row];
		real_t low = axis.dot(points[0]);
		real_t high = low;
		for (const Vector3 &point : points) {
			const real_t position = axis.dot(point);
			low = MIN(low, position);
			high = MAX(high, position);
		}
		if (high - low < 0.5f) {
			const uint32_t count = points.size();
			for (uint32_t i = 0; i < count; i++) {
				points.push_back(points[i] + axis * 0.25f);
				points[i] -= axis * 0.25f;
			}
		}
	}

	// The 26 directions to the neighbours of a voxel find the corners of upright boxes; a Fibonacci sphere fills the rest.
	Vector<Vector3> hull;
	HashSet<uint32_t> used;
	constexpr int NEIGHBOURS = 26;
	constexpr int SPHERE = GaussianSplatCollisionBaker::MAX_CONVEX_POINTS - NEIGHBOURS;
	for (int i = 0; i < NEIGHBOURS + SPHERE; i++) {
		Vector3 direction;
		if (i < NEIGHBOURS) {
			const int neighbour = i < 13 ? i : i + 1; // 13 is the voxel itself.
			direction = Vector3(neighbour % 3 - 1, neighbour / 3 % 3 - 1, neighbour / 9 - 1);
		} else {
			const double height = 1.0 - (2.0 * (i - NEIGHBOURS) + 1.0) / SPHERE;
			const double angle = (i - NEIGHBOURS) * Math::PI * (3.0 - std::sqrt(5.0));
			const double radius = std::sqrt(1.0 - height * height);
			direction = Vector3(radius * std::cos(angle), height, radius * std::sin(angle));
		}
		uint32_t farthest = 0;
		for (uint32_t j = 1; j < points.size(); j++) {
			if (direction.dot(points[j]) > direction.dot(points[farthest])) {
				farthest = j;
			}
		}
		if (!used.has(farthest)) {
			used.insert(farthest);
			hull.push_back(points[farthest] * p_voxel_size);
		}
	}
	return hull;
}

} // namespace

#ifdef TESTS_ENABLED
uint64_t GaussianSplatCollisionBaker::test_max_surface_faces = 0;
#endif

// ---------------------------------------------------------------------------------------------------------------------

void GaussianSplatCollisionSettings::set_voxel_size(real_t p_size) {
	ERR_FAIL_COND_MSG(!Math::is_finite(p_size), "voxel_size must be finite.");
	voxel_size = MAX(p_size, MIN_VOXEL_SIZE);
	emit_changed();
}

void GaussianSplatCollisionSettings::set_alpha_threshold(real_t p_threshold) {
	ERR_FAIL_COND_MSG(!Math::is_finite(p_threshold), "alpha_threshold must be finite.");
	alpha_threshold = CLAMP(p_threshold, MIN_ALPHA_THRESHOLD, MAX_ALPHA_THRESHOLD);
	emit_changed();
}

void GaussianSplatCollisionSettings::set_min_component_size(int p_voxels) {
	min_component_size = MAX(p_voxels, 1);
	emit_changed();
}

void GaussianSplatCollisionSettings::set_max_simplify_error(real_t p_voxels) {
	ERR_FAIL_COND_MSG(!Math::is_finite(p_voxels), "max_simplify_error must be finite.");
	max_simplify_error = CLAMP(p_voxels, 0.0, MAX_SIMPLIFY_ERROR);
	emit_changed();
}

void GaussianSplatCollisionSettings::_bind_methods() {
	ClassDB::bind_method(D_METHOD("set_voxel_size", "size"), &GaussianSplatCollisionSettings::set_voxel_size);
	ClassDB::bind_method(D_METHOD("get_voxel_size"), &GaussianSplatCollisionSettings::get_voxel_size);
	ClassDB::bind_method(D_METHOD("set_alpha_threshold", "threshold"), &GaussianSplatCollisionSettings::set_alpha_threshold);
	ClassDB::bind_method(D_METHOD("get_alpha_threshold"), &GaussianSplatCollisionSettings::get_alpha_threshold);
	ClassDB::bind_method(D_METHOD("set_min_component_size", "voxels"), &GaussianSplatCollisionSettings::set_min_component_size);
	ClassDB::bind_method(D_METHOD("get_min_component_size"), &GaussianSplatCollisionSettings::get_min_component_size);
	ClassDB::bind_method(D_METHOD("set_max_simplify_error", "voxels"), &GaussianSplatCollisionSettings::set_max_simplify_error);
	ClassDB::bind_method(D_METHOD("get_max_simplify_error"), &GaussianSplatCollisionSettings::get_max_simplify_error);

	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "voxel_size", PROPERTY_HINT_RANGE, "0.001,1,0.001,or_greater,suffix:m"), "set_voxel_size", "get_voxel_size");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "alpha_threshold", PROPERTY_HINT_RANGE, "0.01,0.99,0.01"), "set_alpha_threshold", "get_alpha_threshold");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "min_component_size", PROPERTY_HINT_RANGE, "1,1000,1,or_greater"), "set_min_component_size", "get_min_component_size");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "max_simplify_error", PROPERTY_HINT_RANGE, "0,0.5,0.01"), "set_max_simplify_error", "get_max_simplify_error");
}

void GaussianSplatCollisionResult::_bind_methods() {
	ClassDB::bind_method(D_METHOD("get_error"), &GaussianSplatCollisionResult::get_error);
	ClassDB::bind_method(D_METHOD("get_error_message"), &GaussianSplatCollisionResult::get_error_message);
	ClassDB::bind_method(D_METHOD("get_shape"), &GaussianSplatCollisionResult::get_shape);
	ClassDB::bind_method(D_METHOD("get_collision_world"), &GaussianSplatCollisionResult::get_collision_world);

	const uint32_t usage = PROPERTY_USAGE_READ_ONLY;
	ADD_PROPERTY(PropertyInfo(Variant::INT, "error", PROPERTY_HINT_NONE, "", usage), "", "get_error");
	ADD_PROPERTY(PropertyInfo(Variant::STRING, "error_message", PROPERTY_HINT_NONE, "", usage), "", "get_error_message");
	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "shape", PROPERTY_HINT_RESOURCE_TYPE, "Shape3D", usage), "", "get_shape");
	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "collision_world", PROPERTY_HINT_RESOURCE_TYPE, "GaussianSplatCollisionWorld", usage), "", "get_collision_world");
}

void GaussianSplatCollisionBaker::_bind_methods() {
	ClassDB::bind_static_method("GaussianSplatCollisionBaker", D_METHOD("bake_asset", "asset", "settings", "kind"), &GaussianSplatCollisionBaker::bake_asset);
	ClassDB::bind_static_method("GaussianSplatCollisionBaker", D_METHOD("bake_world", "world", "directory", "settings", "progress"), &GaussianSplatCollisionBaker::bake_world, DEFVAL(Callable()));

	BIND_ENUM_CONSTANT(KIND_TRIMESH);
	BIND_ENUM_CONSTANT(KIND_CONVEX);
}

Ref<GaussianSplatCollisionResult> GaussianSplatCollisionBaker::bake_asset(const Ref<GaussianSplatAsset> &p_asset,
		const Ref<GaussianSplatCollisionSettings> &p_settings, Kind p_kind) {
	Ref<GaussianSplatCollisionResult> result;
	result.instantiate();
	const auto fail = [&result](Error p_error, const String &p_message) {
		result->error = p_error;
		result->error_message = p_message;
		return result;
	};

	if (p_asset.is_null()) {
		return fail(ERR_INVALID_PARAMETER, "The asset is null.");
	}
	if (p_settings.is_null()) {
		return fail(ERR_INVALID_PARAMETER, "The settings are null.");
	}
	if (p_kind != KIND_TRIMESH && p_kind != KIND_CONVEX) {
		return fail(ERR_INVALID_PARAMETER, vformat("%d is not a GaussianSplatCollisionBaker.Kind.", int(p_kind)));
	}
	const AssetSplats splats(p_asset);
	if (splats.count() == 0) {
		return fail(ERR_INVALID_DATA, "The asset has no splats.");
	}
	if (!splats.is_complete()) {
		return fail(ERR_INVALID_DATA, "The asset's splats could not be read.");
	}

	// Once, at the start: another thread may change the settings during the bake.
	const real_t voxel_size = p_settings->get_voxel_size();
	const real_t alpha_threshold = p_settings->get_alpha_threshold();
	const int min_component_size = p_settings->get_min_component_size();
	const real_t max_simplify_error = p_settings->get_max_simplify_error();
	const String advice = vformat(" Increase voxel_size (%s m) or remove stray splats that are very large or far away.", String::num(voxel_size));
	const int count = splats.count();
	uint32_t drawn = 0;
	double visits = 0.0;
	Footprint footprint;
	for (int i = 0; i < count; i++) {
		if (footprint.setup(splats.get(i), voxel_size)) {
			if (!footprint.in_range()) {
				return fail(ERR_PARAMETER_RANGE_ERROR, vformat("Splat %d is too many voxels away from the origin.", i) + advice);
			}
			visits += footprint.count_visits();
			drawn++;
		}
	}
	if (drawn == 0) {
		return fail(ERR_INVALID_DATA, "The asset has no visible splats.");
	}
	if (visits > MAX_VOXEL_VISITS) {
		return fail(ERR_OUT_OF_MEMORY, "The splats cover too many voxels." + advice);
	}

	VoxelGrid grid;
	for (int i = 0; i < count; i++) {
		if (footprint.setup(splats.get(i), voxel_size) && !footprint.add_to(grid)) {
			return fail(ERR_OUT_OF_MEMORY, "The splats cover too many voxels." + advice);
		}
	}

	LocalVector<Vector3i> solid;
	find_solid_voxels(grid, alpha_threshold, solid);
	if (solid.is_empty()) {
		return fail(ERR_INVALID_DATA, vformat("No voxel reaches alpha_threshold (%s). Lower it, or increase voxel_size.",
				String::num(alpha_threshold)));
	}
	remove_small_components(grid, uint32_t(min_component_size), solid);
	if (solid.is_empty()) {
		return fail(ERR_INVALID_DATA, vformat("Every connected part has fewer voxels than min_component_size (%d). Lower it, or decrease voxel_size.",
				min_component_size));
	}

	if (p_kind == KIND_TRIMESH) {
		uint64_t max_faces = MAX_SURFACE_FACES;
#ifdef TESTS_ENABLED
		max_faces = test_max_surface_faces > 0 ? test_max_surface_faces : max_faces;
#endif
		if (count_surface_faces(grid, solid, nullptr) > max_faces) {
			return fail(ERR_OUT_OF_MEMORY, "The surface has too many triangles." + advice);
		}
		SurfaceMesh mesh;
		make_surface(grid, solid, nullptr, max_simplify_error, mesh);
		if (!simplify_surface(mesh, max_simplify_error)) {
			WARN_PRINT("The collision surface could not be simplified within max_simplify_error, so it keeps all its triangles.");
		}
		const Vector<Vector3> faces = surface_to_faces(mesh, voxel_size);
		if (faces.is_empty()) {
			return fail(ERR_INVALID_DATA, "The splats form no surface at this voxel_size. Decrease it, or bake a convex shape.");
		}
		Ref<ConcavePolygonShape3D> shape;
		shape.instantiate();
		shape->set_faces(faces);
		result->shape = shape;
	} else {
		Ref<ConvexPolygonShape3D> shape;
		shape.instantiate();
		shape->set_points(make_convex(grid, solid, splats, voxel_size));
		result->shape = shape;
	}
	result->error = OK;
	return result;
}
