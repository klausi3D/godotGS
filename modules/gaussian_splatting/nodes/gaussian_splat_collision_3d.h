#ifndef GAUSSIAN_SPLAT_COLLISION_3D_H
#define GAUSSIAN_SPLAT_COLLISION_3D_H

#include "../core/gaussian_splat_collision_world.h"
#include "../core/gaussian_splat_world.h"

#include "core/object/worker_thread_pool.h"
#include "core/templates/safe_refcount.h"
#include "core/variant/typed_array.h"
#include "scene/3d/physics/static_body_3d.h"

// The floor and walls of a splat world, as a static body. Holds the collision tiles around the followers (players, enemies,
// balls), never those around the camera. Tiles are read on worker threads and cut into parts there; the main thread only hands
// the parts to the physics server, one per physics tick.
//
// All parts hang on this one body. With a body per tile, Jolt would make balls jump at the borders between tiles, and
// add_collision_exception_with() would not work. The price: Jolt goes through all parts of the body whenever one is added or
// removed. Hence few, large parts. See docs/architecture/adr-collision-proxies.md.
//
// Main thread only, except LoadJob, which one worker task owns until `done` is set.
class GaussianSplatCollision3D : public StaticBody3D {
	GDCLASS(GaussianSplatCollision3D, StaticBody3D);

	static constexpr uint32_t MAX_LOADING = 4;
	static constexpr int MAX_PART_TRIANGLES = 4096;
	static constexpr int MAX_REMOVALS_PER_TICK = 4; // In parts. Only one in a tick that also adds a part.
	static constexpr real_t KEEP_SECONDS = 0.5; // A tile out of range stays this long, so a body that comes back finds it.
	static constexpr real_t SUPPORT_MARGIN = 1.0; // How far around a follower the tiles must be there, in meters.
	static constexpr real_t LOOK_AHEAD = 0.5; // Seconds of a follower's motion for which tiles are loaded.
	static constexpr uint64_t RETRY_MSEC = 5000;

	struct LoadJob {
		String path;
		int64_t bake_key = 0;
		int64_t file_checksum = 0;
		Vector3i coordinates;
		LocalVector<Vector<Vector3>> parts; // Three points per triangle.
		String message; // Empty when it worked.
		WorkerThreadPool::TaskID task = WorkerThreadPool::INVALID_TASK_ID;
		SafeFlag done;
	};
	enum TileState {
		TILE_LOADING,
		TILE_LOADED, // Some parts are not attached yet.
		TILE_ATTACHED,
		TILE_REMOVING, // Has lost a part. If it is needed again meanwhile, it is loaded anew afterwards.
		TILE_FAILED,
	};
	struct Tile {
		TileState state = TILE_LOADING;
		LoadJob *job = nullptr; // While loading or loaded.
		uint32_t attached_parts = 0;
		uint32_t shape_owner = 0; // Once a part is attached.
		uint64_t failed_msec = 0;
		int idle_ticks = 0; // Since the last tick in which it was in range.
	};
	struct Follower {
		Vector3 position; // In this node's space.
		Vector3 motion; // Per physics tick.
		bool is_new = true;
		bool supported = true;
	};

	Ref<GaussianSplatCollisionWorld> collision_world;
	Ref<GaussianSplatWorld> splat_world;
	real_t load_radius = 16.0;
	TypedArray<NodePath> follower_paths;
	LocalVector<ObjectID> added_followers;

	HashMap<ObjectID, Follower> followers;
	HashMap<Vector3i, Tile> tiles;
	AABB region; // Of prepare_region(), in this node's space.
	bool has_region = false;
	// What _check_source() compared last, and the answer. A comparison may read a file, so it is made once per combination.
	struct Comparison {
		ObjectID world;
		ObjectID source; // Null for a world in memory.
		ObjectID collision_world;
		int64_t bake_key = 0;
		bool operator==(const Comparison &p_other) const {
			return world == p_other.world && source == p_other.source && collision_world == p_other.collision_world && bake_key == p_other.bake_key;
		}
	};
	Comparison compared;
	bool is_match = false;
	Comparison reported; // The combination that `source_message` was about.
	int64_t tiles_key = 0; // The bake the loaded tiles come from.
	Error source_error = OK;
	String source_message;

	static void _split(Vector<Vector3> p_faces, LocalVector<Vector<Vector3>> &r_parts);
	static void _load_tile(void *p_job);

	Ref<GaussianSplatWorld> _find_splat_world() const;
	bool _is_beside_world() const;
	real_t _to_local_length(real_t p_meters) const;
	bool _check_source();
	void _report(Error p_error, const String &p_message);
	void _update_followers();
	void _tick();
	void _collect_tiles(const AABB &p_box, LocalVector<Vector3i> &r_tiles) const;
	bool _is_ready(const AABB &p_box, bool *r_failed = nullptr) const;
	void _start_loading(const Vector3i &p_coordinates);
	void _attach_part(const Vector3i &p_coordinates, Tile &r_tile);
	void _drop(const Vector3i &p_coordinates);
	void _clear();

protected:
	static void _bind_methods();
	void _notification(int p_what);

public:
	void set_collision_world(const Ref<GaussianSplatCollisionWorld> &p_world);
	Ref<GaussianSplatCollisionWorld> get_collision_world() const { return collision_world; }
	void set_splat_world(const Ref<GaussianSplatWorld> &p_world);
	Ref<GaussianSplatWorld> get_splat_world() const { return splat_world; }
	void set_load_radius(real_t p_radius);
	real_t get_load_radius() const { return load_radius; }
	void set_followers(const TypedArray<NodePath> &p_paths);
	TypedArray<NodePath> get_followers() const { return follower_paths; }

	void add_follower(Node3D *p_node);
	void remove_follower(Node3D *p_node);
	bool is_follower_supported(Node3D *p_node) const;
	Error prepare_region(const AABB &p_region);
	int get_loaded_tile_count() const;

	PackedStringArray get_configuration_warnings() const override;

	~GaussianSplatCollision3D();
};

#endif // GAUSSIAN_SPLAT_COLLISION_3D_H
