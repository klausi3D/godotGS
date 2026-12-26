#ifndef GAUSSIAN_SPLAT_COLLISION_BAKER_H
#define GAUSSIAN_SPLAT_COLLISION_BAKER_H

#include "core/io/resource.h"
#include "core/object/ref_counted.h"
#include "gaussian_splat_asset.h"
#include "gaussian_splat_collision_world.h"
#include "gaussian_splat_world.h"
#include "scene/resources/3d/shape_3d.h"

// Input of GaussianSplatCollisionBaker. A Resource, so a project can save one and reuse it.
class GaussianSplatCollisionSettings : public Resource {
	GDCLASS(GaussianSplatCollisionSettings, Resource);

	real_t voxel_size = 0.1;
	real_t alpha_threshold = 0.5;
	int min_component_size = 8;
	real_t max_simplify_error = 0.1; // In voxels.

protected:
	static void _bind_methods();

public:
	static constexpr real_t MIN_VOXEL_SIZE = 0.001;
	static constexpr real_t MIN_ALPHA_THRESHOLD = 0.01;
	static constexpr real_t MAX_ALPHA_THRESHOLD = 0.99;
	static constexpr real_t MAX_SIMPLIFY_ERROR = 0.5;

	void set_voxel_size(real_t p_size);
	real_t get_voxel_size() const { return voxel_size; }
	void set_alpha_threshold(real_t p_threshold);
	real_t get_alpha_threshold() const { return alpha_threshold; }
	void set_min_component_size(int p_voxels);
	int get_min_component_size() const { return min_component_size; }
	void set_max_simplify_error(real_t p_voxels);
	real_t get_max_simplify_error() const { return max_simplify_error; }
};

// Output of GaussianSplatCollisionBaker. An object bake fills `shape`, a world bake `collision_world`; both are null when the
// error is not OK.
class GaussianSplatCollisionResult : public RefCounted {
	GDCLASS(GaussianSplatCollisionResult, RefCounted);
	friend class GaussianSplatCollisionBaker;

	Error error = ERR_UNCONFIGURED;
	String error_message;
	Ref<Shape3D> shape;
	Ref<GaussianSplatCollisionWorld> collision_world;

protected:
	static void _bind_methods();

public:
	Error get_error() const { return error; }
	String get_error_message() const { return error_message; }
	Ref<Shape3D> get_shape() const { return shape; }
	Ref<GaussianSplatCollisionWorld> get_collision_world() const { return collision_world; }
};

// Turns the splats of an asset into a physics shape, in the asset's own space. CPU only, no RenderingDevice.
class GaussianSplatCollisionBaker : public RefCounted {
	GDCLASS(GaussianSplatCollisionBaker, RefCounted);

protected:
	static void _bind_methods();

public:
	enum Kind {
		KIND_TRIMESH, // ConcavePolygonShape3D, for static bodies.
		KIND_CONVEX, // ConvexPolygonShape3D, one hull, for moving bodies.
	};

	// A hull with more points than this costs every contact and gains nothing at voxel accuracy.
	static constexpr int MAX_CONVEX_POINTS = 128;
#ifdef TESTS_ENABLED
	static uint64_t test_max_surface_faces; // Replaces gs_collision::MAX_SURFACE_FACES when it is not 0.
	// Another program holds a file: moving one of this name works `free` times, then fails `locked` times, for ever if negative.
	struct TestLock {
		int free = 0;
		int locked = 0;
	};
	static HashMap<String, TestLock> test_locks;
	static int64_t test_bake_patience; // Replaces the seconds after which the mark of another bake counts as left over, if not 0.
#endif

	static Ref<GaussianSplatCollisionResult> bake_asset(const Ref<GaussianSplatAsset> &p_asset,
			const Ref<GaussianSplatCollisionSettings> &p_settings, Kind p_kind);
	// Writes one file per tile and a GaussianSplatCollisionWorld into p_directory. In gaussian_splat_collision_world.cpp.
	static Ref<GaussianSplatCollisionResult> bake_world(const Ref<GaussianSplatWorld> &p_world, const String &p_directory,
			const Ref<GaussianSplatCollisionSettings> &p_settings, const Callable &p_progress = Callable());
};

VARIANT_ENUM_CAST(GaussianSplatCollisionBaker::Kind);

#endif // GAUSSIAN_SPLAT_COLLISION_BAKER_H
