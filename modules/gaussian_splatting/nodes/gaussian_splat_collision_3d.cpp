#include "gaussian_splat_collision_3d.h"

#include "gaussian_splat_world_3d.h"

#include "../renderer/hlod_world_placement.h"

#include "core/config/engine.h"
#include "core/io/resource_loader.h"
#include "core/object/class_db.h"
#include "core/os/os.h"
#include "core/templates/hash_set.h"
#include "core/templates/pair.h"
#include "scene/main/scene_tree.h"
#include "scene/resources/3d/concave_polygon_shape_3d.h"

// Cuts the triangles along the longest side, again and again, into as few parts of about equal size as MAX_PART_TRIANGLES allows.
void GaussianSplatCollision3D::_split(Vector<Vector3> p_faces, LocalVector<Vector<Vector3>> &r_parts) {
	const int count = p_faces.size() / 3;
	if (count <= MAX_PART_TRIANGLES) {
		r_parts.push_back(p_faces);
		return;
	}
	struct Triangle {
		real_t position;
		int index;
		bool operator<(const Triangle &p_other) const { return position != p_other.position ? position < p_other.position : index < p_other.index; }
	};
	AABB box(p_faces[0], Vector3());
	for (const Vector3 &point : p_faces) {
		box.expand_to(point);
	}
	const int pieces = Math::division_round_up(count, MAX_PART_TRIANGLES);
	const int first_count = int64_t(count) * (pieces / 2) / pieces;
	const int axis = box.get_longest_axis_index();
	LocalVector<Triangle> order;
	order.reserve(count);
	for (int i = 0; i < count; i++) {
		order.push_back({ p_faces[i * 3][axis] + p_faces[i * 3 + 1][axis] + p_faces[i * 3 + 2][axis], i });
	}
	order.sort();
	for (int half = 0; half < 2; half++) {
		LocalVector<Vector3> part;
		for (int i = half ? first_count : 0; i < (half ? count : first_count); i++) {
			for (int corner = 0; corner < 3; corner++) {
				part.push_back(p_faces[order[i].index * 3 + corner]);
			}
		}
		_split(Vector<Vector3>(part), r_parts);
	}
}

// Runs on a worker thread and touches nothing but the job.
void GaussianSplatCollision3D::_load_tile(void *p_job) {
	LoadJob *job = static_cast<LoadJob *>(p_job);
	Error error = OK;
	const bool exists = ResourceLoader::exists(job->path);
	const bool is_whole = exists && GaussianSplatCollisionWorld::make_file_checksum(job->path) == job->file_checksum;
	const Ref<GaussianSplatCollisionTile> tile = is_whole
			? ResourceLoader::load(job->path, "GaussianSplatCollisionTile", ResourceFormatLoader::CACHE_MODE_IGNORE, &error)
			: Ref<Resource>();
	if (exists && !is_whole) {
		job->message = vformat("The collision tile %s is damaged or comes from another bake. Bodies fall through the world there. Bake the world's collision again.", job->path);
	} else if (tile.is_null()) {
		job->message = vformat("The collision tile %s is missing or cannot be read. Bodies fall through the world there. Bake the world's collision again.", job->path);
	} else if (tile->get_format_version() != GaussianSplatCollisionTile::FORMAT_VERSION) {
		job->message = vformat("The collision tile %s has a format this version of the module does not know. Bake the world's collision again.", job->path);
	} else if (tile->get_bake_key() != job->bake_key || tile->get_coordinates() != job->coordinates) {
		job->message = vformat("The collision tile %s comes from another bake. Bake the world's collision again.", job->path);
	} else {
		Vector<Vector3> faces;
		if (tile->make_faces(faces) && !faces.is_empty()) {
			_split(faces, job->parts);
		} else {
			job->message = vformat("The collision tile %s is damaged. Bake the world's collision again.", job->path);
		}
	}
	job->done.set();
}

Ref<GaussianSplatWorld> GaussianSplatCollision3D::_find_splat_world() const {
	if (splat_world.is_valid()) {
		return splat_world;
	}
	const GaussianSplatWorld3D *parent = Object::cast_to<GaussianSplatWorld3D>(get_parent());
	return parent ? parent->get_world() : Ref<GaussianSplatWorld>();
}

// Whether this node takes its world from the parent but does not stand where the parent stands.
// GaussianSplatWorld3D.bake_transform() causes this: it resets the parent and leaves the children in place.
bool GaussianSplatCollision3D::_is_beside_world() const {
	return splat_world.is_null() && Object::cast_to<GaussianSplatWorld3D>(get_parent()) &&
			(is_set_as_top_level() || !get_transform().is_equal_approx(Transform3D()));
}

// Tiles are measured in the units of the world, whose node may be scaled. All limits are in meters.
real_t GaussianSplatCollision3D::_to_local_length(real_t p_meters) const {
	return p_meters / get_global_transform().basis.get_column(0).length(); // Uniform, see _check_source().
}

void GaussianSplatCollision3D::_report(Error p_error, const String &p_message) {
	ERR_PRINT(vformat("%s: %s", is_inside_tree() ? String(get_path()) : String(get_name()), p_message));
	emit_signal(SNAME("load_failed"), p_error, p_message);
}

// Whether the tiles belong to the splats on screen. Every kind of failure is reported once, when it appears.
bool GaussianSplatCollision3D::_check_source() {
	Error error = OK;
	String message;
	const Ref<GaussianSplatWorld> world = _find_splat_world();
	const Ref<GaussianSplatHlodPagedSource> source = world.is_valid() ? world->get_hlod_paged_source() : Ref<GaussianSplatHlodPagedSource>();
	Comparison current;
	current.world = world.is_valid() ? world->get_instance_id() : ObjectID();
	current.source = source.is_valid() ? source->get_instance_id() : ObjectID();
	current.collision_world = collision_world.is_valid() ? collision_world->get_instance_id() : ObjectID();
	current.bake_key = collision_world.is_valid() ? collision_world->get_bake_key() : 0;
	if (current.bake_key != tiles_key) {
		_clear(); // Baked again while the node was running.
		tiles_key = current.bake_key;
	}
	if (collision_world.is_null()) {
		error = ERR_UNCONFIGURED;
		message = "No collision_world is set, so bodies fall through the splat world.";
	} else if (collision_world->get_path().is_empty() || collision_world->get_path().contains("::")) {
		error = ERR_UNCONFIGURED;
		message = "The collision_world is a copy without a file, so its tiles cannot be found. Load the collision.res that the bake wrote.";
	} else if (collision_world->get_format_version() != GaussianSplatCollisionTile::FORMAT_VERSION) {
		error = ERR_FILE_CORRUPT;
		message = "The collision_world has a format this version of the module does not know. Bake the world's collision again.";
	} else if (!collision_world->is_usable()) {
		error = ERR_FILE_CORRUPT;
		message = "The collision_world lists no tiles, or its numbers make no sense. Bake the world's collision again.";
	} else if (!gs_hlod_world_placement::transform_supported(get_global_transform())) {
		error = ERR_INVALID_DATA;
		message = "The node is stretched, sheared or mirrored, so no collision is loaded. Only a uniform scale works, as for the splat world itself. Use GaussianSplatWorld3D.bake_transform(), save the new world and bake its collision again.";
	} else if (_is_beside_world()) {
		error = ERR_INVALID_DATA;
		message = "The node is moved against the GaussianSplatWorld3D it belongs to, so its collision would not be where the splats are. Reset its transform.";
	} else if (world.is_null()) {
		error = ERR_UNCONFIGURED;
		message = "There is no splat world to compare the collision with. Make this node a child of the GaussianSplatWorld3D, or set splat_world.";
	} else {
		if (!(current == compared)) {
			// A paged world that was found to match may since have been loaded into memory as a whole. Its content is the same.
			const bool loaded_into_memory = is_match && source.is_null() && compared.source.is_valid() && current.world == compared.world &&
					current.collision_world == compared.collision_world && current.bake_key == compared.bake_key;
			is_match = loaded_into_memory || collision_world->matches(world);
			compared = current;
		}
		if (!is_match) {
			error = ERR_INVALID_DATA;
			message = source.is_valid()
					? "The collision was baked from another version of the splat world. No collision is loaded, and bodies fall through. Bake the world's collision again."
					: "The splat world is in memory and does not belong to a paged file this collision was baked from, so none is loaded. Either it was imported in the old format, or its file has changed.";
		}
	}
	if (error != OK && (message != source_message || !(current == reported))) {
		reported = current;
		_clear();
		source_error = error;
		source_message = message;
		_report(error, message);
	}
	source_error = error;
	source_message = message;
	return error == OK;
}

void GaussianSplatCollision3D::_update_followers() {
	LocalVector<Node3D *> nodes;
	for (int i = 0; i < follower_paths.size(); i++) {
		if (Node3D *node = Object::cast_to<Node3D>(get_node_or_null(follower_paths[i]))) {
			nodes.push_back(node);
		}
	}
	for (const ObjectID &id : added_followers) {
		Node3D *node = ObjectDB::get_instance<Node3D>(id);
		if (node && !nodes.has(node)) {
			nodes.push_back(node);
		}
	}
	HashMap<ObjectID, Follower> current;
	const Transform3D to_local = get_global_transform().affine_inverse();
	const real_t teleport = _to_local_length(load_radius);
	for (Node3D *node : nodes) {
		if (!node->is_inside_tree()) {
			continue;
		}
		const ObjectID id = node->get_instance_id();
		const Follower *before = followers.getptr(id);
		Follower follower = before ? *before : Follower();
		const Vector3 position = to_local.xform(node->get_global_position());
		follower.motion = follower.is_new ? Vector3() : position - follower.position;
		if (follower.motion.length() > teleport) {
			follower.motion = Vector3(); // A teleport says nothing about the next tick.
		}
		follower.position = position;
		follower.is_new = false;
		current.insert(id, follower);
	}
	followers = current;
}

// The listed tiles that touch the box.
void GaussianSplatCollision3D::_collect_tiles(const AABB &p_box, LocalVector<Vector3i> &r_tiles) const {
	// In double and as numbers of cells: a body may be anywhere, and a cell far away has no int.
	constexpr double LIMIT = 1 << 30;
	const double tile_size = collision_world->get_tile_size();
	double low[3];
	double high[3];
	double cells = 1.0;
	for (int axis = 0; axis < 3; axis++) {
		low[axis] = Math::floor(double(p_box.position[axis]) / tile_size);
		high[axis] = Math::floor((double(p_box.position[axis]) + double(p_box.size[axis])) / tile_size);
		if (!(low[axis] <= LIMIT && high[axis] >= -LIMIT)) {
			return; // Nothing is that far away. Not a number ends here too.
		}
		low[axis] = MAX(low[axis], -LIMIT);
		high[axis] = MIN(high[axis], LIMIT);
		cells *= high[axis] - low[axis] + 1.0;
	}
	const Vector3i first = Vector3i(int(low[0]), int(low[1]), int(low[2]));
	const Vector3i last = Vector3i(int(high[0]), int(high[1]), int(high[2]));
	if (!(cells <= collision_world->get_tile_count())) {
		for (const KeyValue<Vector3i, int> &tile : collision_world->get_triangle_counts()) {
			const Vector3i &c = tile.key;
			if (c.x >= first.x && c.y >= first.y && c.z >= first.z && c.x <= last.x && c.y <= last.y && c.z <= last.z) {
				r_tiles.push_back(c);
			}
		}
		return;
	}
	for (int z = first.z; z <= last.z; z++) {
		for (int y = first.y; y <= last.y; y++) {
			for (int x = first.x; x <= last.x; x++) {
				if (collision_world->has_tile(Vector3i(x, y, z))) {
					r_tiles.push_back(Vector3i(x, y, z));
				}
			}
		}
	}
}

bool GaussianSplatCollision3D::_is_ready(const AABB &p_box, bool *r_failed) const {
	LocalVector<Vector3i> needed;
	_collect_tiles(p_box, needed);
	bool ready = true;
	for (const Vector3i &coordinates : needed) {
		const Tile *tile = tiles.getptr(coordinates);
		if (!tile || tile->state != TILE_ATTACHED) {
			ready = false;
			if (r_failed && tile && tile->state == TILE_FAILED) {
				*r_failed = true;
			}
		}
	}
	return ready;
}

void GaussianSplatCollision3D::_start_loading(const Vector3i &p_coordinates) {
	LoadJob *job = memnew(LoadJob);
	job->path = collision_world->get_tile_path(p_coordinates);
	job->bake_key = collision_world->get_bake_key();
	job->file_checksum = collision_world->get_file_checksum(p_coordinates);
	job->coordinates = p_coordinates;
	Tile tile;
	tile.job = job;
	tiles.insert(p_coordinates, tile);
	job->task = WorkerThreadPool::get_singleton()->add_native_task(&GaussianSplatCollision3D::_load_tile, job, false, "GaussianSplatCollisionTile");
}

void GaussianSplatCollision3D::_attach_part(const Vector3i &p_coordinates, Tile &r_tile) {
	if (r_tile.attached_parts == 0) {
		r_tile.shape_owner = create_shape_owner(this);
		shape_owner_set_transform(r_tile.shape_owner, Transform3D(Basis(), collision_world->tile_origin(p_coordinates)));
	}
	Ref<ConcavePolygonShape3D> shape;
	shape.instantiate();
	shape->set_faces(r_tile.job->parts[r_tile.attached_parts]);
	shape_owner_add_shape(r_tile.shape_owner, shape);
	r_tile.attached_parts++;
	if (r_tile.attached_parts == r_tile.job->parts.size()) {
		memdelete(r_tile.job);
		r_tile.job = nullptr;
		r_tile.state = TILE_ATTACHED;
	}
}

void GaussianSplatCollision3D::_drop(const Vector3i &p_coordinates) {
	Tile *tile = tiles.getptr(p_coordinates);
	if (tile->job) {
		if (tile->job->task != WorkerThreadPool::INVALID_TASK_ID) {
			WorkerThreadPool::get_singleton()->wait_for_task_completion(tile->job->task);
		}
		memdelete(tile->job);
	}
	if (tile->attached_parts > 0) {
		remove_shape_owner(tile->shape_owner);
	}
	tiles.erase(p_coordinates);
}

void GaussianSplatCollision3D::_clear() {
	LocalVector<Vector3i> all;
	for (const KeyValue<Vector3i, Tile> &tile : tiles) {
		all.push_back(tile.key);
	}
	for (const Vector3i &coordinates : all) {
		_drop(coordinates);
	}
}

void GaussianSplatCollision3D::_tick() {
	_update_followers();
	LocalVector<String> failures;
	const bool source_ok = _check_source();
	if (source_ok) {
		// What is needed, and how soon: the distance to the nearest follower.
		HashMap<Vector3i, real_t> wanted;
		HashSet<Vector3i> kept;
		const Vector3 half_tile = Vector3(1, 1, 1) * collision_world->get_tile_size() * 0.5;
		const auto want = [&](const AABB &p_box, const Vector3 &p_center) {
			LocalVector<Vector3i> found;
			_collect_tiles(p_box, found);
			for (const Vector3i &coordinates : found) {
				const real_t distance = (collision_world->tile_origin(coordinates) + half_tile).distance_to(p_center);
				real_t *nearest = wanted.getptr(coordinates);
				if (!nearest) {
					wanted.insert(coordinates, distance);
				} else if (distance < *nearest) {
					*nearest = distance;
				}
			}
			// A tile stays a little longer than it is needed, so that a body on the edge does not load it again and again.
			found.clear();
			_collect_tiles(p_box.grow(collision_world->get_tile_size() * 0.5), found);
			for (const Vector3i &coordinates : found) {
				kept.insert(coordinates);
			}
		};
		const real_t ticks_ahead = LOOK_AHEAD * Engine::get_singleton()->get_physics_ticks_per_second();
		for (const KeyValue<ObjectID, Follower> &item : followers) {
			AABB box(item.value.position, Vector3());
			box.expand_to(item.value.position + item.value.motion * ticks_ahead);
			want(box.grow(_to_local_length(load_radius)), item.value.position);
		}
		if (has_region) {
			want(region, region.get_center());
		}

		// Collect what the workers finished, and let go of what nobody needs.
		uint32_t loading = 0;
		LocalVector<Vector3i> unneeded[3]; // Those that have lost a part go first, before all if they are needed again.
		const int keep_ticks = int(KEEP_SECONDS * Engine::get_singleton()->get_physics_ticks_per_second());
		const uint64_t now = OS::get_singleton()->get_ticks_msec();
		for (KeyValue<Vector3i, Tile> &item : tiles) {
			Tile &tile = item.value;
			if (tile.state == TILE_LOADING) {
				if (!tile.job->done.is_set()) {
					loading++;
					continue;
				}
				WorkerThreadPool::get_singleton()->wait_for_task_completion(tile.job->task); // Already past its last line.
				tile.job->task = WorkerThreadPool::INVALID_TASK_ID;
				if (tile.job->message.is_empty()) {
					tile.state = TILE_LOADED;
				} else {
					failures.push_back(tile.job->message);
					memdelete(tile.job);
					tile.job = nullptr;
					tile.state = TILE_FAILED;
					tile.failed_msec = now;
				}
			}
			tile.idle_ticks = kept.has(item.key) ? 0 : tile.idle_ticks + 1;
			if (tile.state == TILE_REMOVING) {
				unneeded[wanted.has(item.key) ? 0 : 1].push_back(item.key);
			} else if (tile.idle_ticks > keep_ticks || (tile.state == TILE_FAILED && now - tile.failed_msec >= RETRY_MSEC)) {
				unneeded[2].push_back(item.key);
			}
		}
		struct Candidate {
			real_t distance;
			Vector3i coordinates;
			bool operator<(const Candidate &p_other) const {
				return distance != p_other.distance ? distance < p_other.distance : coordinates < p_other.coordinates;
			}
		};
		LocalVector<Candidate> by_distance;
		for (const KeyValue<Vector3i, real_t> &item : wanted) {
			by_distance.push_back({ item.value, item.key });
		}
		by_distance.sort();
		bool attached = false; // One part in each tick.
		for (const Candidate &candidate : by_distance) {
			Tile *tile = tiles.getptr(candidate.coordinates);
			if (!tile) {
				if (loading < MAX_LOADING) {
					_start_loading(candidate.coordinates);
					loading++;
				}
			} else if (tile->state == TILE_LOADED && !attached) {
				_attach_part(candidate.coordinates, *tile);
				attached = true;
			}
		}
		// One tile after the other loses its parts, so that the others stay whole and can come back at once. Something goes in
		// every tick, or tiles would pile up behind a body that moves as fast as they can be added.
		int removals = attached ? 1 : MAX_REMOVALS_PER_TICK;
		for (const LocalVector<Vector3i> &group : unneeded) {
			for (const Vector3i &coordinates : group) {
				Tile &tile = *tiles.getptr(coordinates);
				if (tile.attached_parts > 0) {
					if (removals == 0) {
						continue;
					}
					tile.state = TILE_REMOVING;
					if (tile.job) {
						memdelete(tile.job);
						tile.job = nullptr;
					}
					while (tile.attached_parts > 0 && removals > 0) {
						tile.attached_parts--;
						removals--;
						shape_owner_remove_shape(tile.shape_owner, tile.attached_parts);
					}
					if (tile.attached_parts > 0) {
						continue;
					}
					remove_shape_owner(tile.shape_owner);
				}
				_drop(coordinates);
			}
		}
	}

	// Signals last: a handler may change anything here, even free this node.
	LocalVector<Pair<ObjectID, bool>> changes;
	for (KeyValue<ObjectID, Follower> &item : followers) {
		AABB box(item.value.position, Vector3());
		box.expand_to(item.value.position + item.value.motion * 2.0);
		const bool supported = source_ok && _is_ready(box.grow(_to_local_length(SUPPORT_MARGIN)));
		if (supported != item.value.supported) {
			item.value.supported = supported;
			changes.push_back(Pair<ObjectID, bool>(item.key, supported));
		}
	}
	const ObjectID self = get_instance_id();
	for (const String &message : failures) {
		_report(ERR_FILE_CANT_READ, message);
		if (!ObjectDB::get_instance(self)) {
			return;
		}
	}
	for (const Pair<ObjectID, bool> &change : changes) {
		if (Node3D *node = ObjectDB::get_instance<Node3D>(change.first)) {
			emit_signal(change.second ? SNAME("follower_supported") : SNAME("follower_unsupported"), node);
			if (!ObjectDB::get_instance(self)) {
				return;
			}
		}
	}
}

void GaussianSplatCollision3D::_notification(int p_what) {
	switch (p_what) {
		case NOTIFICATION_ENTER_TREE: {
			set_physics_process_internal(!Engine::get_singleton()->is_editor_hint());
		} break;
		case NOTIFICATION_EXIT_TREE: {
			set_physics_process_internal(false);
			_clear();
			followers.clear();
			source_error = OK;
			source_message = String();
		} break;
		case NOTIFICATION_INTERNAL_PHYSICS_PROCESS: {
			_tick();
		} break;
	}
}

void GaussianSplatCollision3D::set_collision_world(const Ref<GaussianSplatCollisionWorld> &p_world) {
	if (collision_world == p_world) {
		return;
	}
	_clear();
	collision_world = p_world;
	update_configuration_warnings();
}

void GaussianSplatCollision3D::set_splat_world(const Ref<GaussianSplatWorld> &p_world) {
	splat_world = p_world;
	update_configuration_warnings();
}

void GaussianSplatCollision3D::set_load_radius(real_t p_radius) {
	ERR_FAIL_COND_MSG(!Math::is_finite(p_radius), "load_radius must be finite.");
	load_radius = MAX(p_radius, SUPPORT_MARGIN);
}

void GaussianSplatCollision3D::set_followers(const TypedArray<NodePath> &p_paths) {
	follower_paths = p_paths;
	update_configuration_warnings();
}

void GaussianSplatCollision3D::add_follower(Node3D *p_node) {
	ERR_FAIL_NULL(p_node);
	// Freed nodes leave here, so the list does not grow with every spawned body.
	for (uint32_t i = 0; i < added_followers.size();) {
		if (ObjectDB::get_instance(added_followers[i])) {
			i++;
		} else {
			added_followers.remove_at_unordered(i);
		}
	}
	if (!added_followers.has(p_node->get_instance_id())) {
		added_followers.push_back(p_node->get_instance_id());
	}
}

void GaussianSplatCollision3D::remove_follower(Node3D *p_node) {
	ERR_FAIL_NULL(p_node);
	added_followers.erase(p_node->get_instance_id());
}

bool GaussianSplatCollision3D::is_follower_supported(Node3D *p_node) const {
	ERR_FAIL_NULL_V(p_node, false);
	const Follower *follower = followers.getptr(p_node->get_instance_id());
	return follower && follower->supported;
}

Error GaussianSplatCollision3D::prepare_region(const AABB &p_region) {
	ERR_FAIL_COND_V_MSG(!is_inside_tree(), ERR_UNCONFIGURED, "prepare_region() needs the node to be inside the tree.");
	region = get_global_transform().affine_inverse().xform(p_region.abs());
	has_region = true;
	if (!_check_source()) {
		return source_error;
	}
	bool failed = false;
	if (_is_ready(region, &failed)) {
		return OK;
	}
	return failed ? ERR_FILE_CANT_READ : ERR_BUSY;
}

int GaussianSplatCollision3D::get_loaded_tile_count() const {
	int count = 0;
	for (const KeyValue<Vector3i, Tile> &tile : tiles) {
		count += tile.value.state == TILE_ATTACHED ? 1 : 0;
	}
	return count;
}

PackedStringArray GaussianSplatCollision3D::get_configuration_warnings() const {
	PackedStringArray warnings = PhysicsBody3D::get_configuration_warnings();
	// CollisionObject3D asks for a CollisionShape3D child. The shapes come from the tiles.
	for (int i = warnings.size() - 1; i >= 0; i--) {
		if (warnings[i] == RTR("This node has no shape, so it can't collide or interact with other objects.\nConsider adding a CollisionShape3D or CollisionPolygon3D as a child to define its shape.")) {
			warnings.remove_at(i);
		}
	}
	if (collision_world.is_null()) {
		warnings.push_back("Set collision_world to the collision.res that GaussianSplatCollisionBaker.bake_world() wrote.");
	}
	if (splat_world.is_null() && !Object::cast_to<GaussianSplatWorld3D>(get_parent())) {
		warnings.push_back("Make this node a child of the GaussianSplatWorld3D, or set splat_world. Without it, no collision is loaded.");
	}
	const Ref<GaussianSplatWorld> world = _find_splat_world();
	if (collision_world.is_valid() && world.is_valid() && !collision_world->matches(world)) {
		warnings.push_back("The collision was not baked from this version of the splat world, so none is loaded. Bake the world's collision again.");
	}
	if (_is_beside_world()) {
		warnings.push_back("This node is moved against its GaussianSplatWorld3D. Reset its transform, or no collision is loaded.");
	}
	return warnings;
}

void GaussianSplatCollision3D::_bind_methods() {
	ClassDB::bind_method(D_METHOD("set_collision_world", "collision_world"), &GaussianSplatCollision3D::set_collision_world);
	ClassDB::bind_method(D_METHOD("get_collision_world"), &GaussianSplatCollision3D::get_collision_world);
	ClassDB::bind_method(D_METHOD("set_splat_world", "world"), &GaussianSplatCollision3D::set_splat_world);
	ClassDB::bind_method(D_METHOD("get_splat_world"), &GaussianSplatCollision3D::get_splat_world);
	ClassDB::bind_method(D_METHOD("set_load_radius", "radius"), &GaussianSplatCollision3D::set_load_radius);
	ClassDB::bind_method(D_METHOD("get_load_radius"), &GaussianSplatCollision3D::get_load_radius);
	ClassDB::bind_method(D_METHOD("set_followers", "followers"), &GaussianSplatCollision3D::set_followers);
	ClassDB::bind_method(D_METHOD("get_followers"), &GaussianSplatCollision3D::get_followers);
	ClassDB::bind_method(D_METHOD("add_follower", "node"), &GaussianSplatCollision3D::add_follower);
	ClassDB::bind_method(D_METHOD("remove_follower", "node"), &GaussianSplatCollision3D::remove_follower);
	ClassDB::bind_method(D_METHOD("is_follower_supported", "node"), &GaussianSplatCollision3D::is_follower_supported);
	ClassDB::bind_method(D_METHOD("prepare_region", "region"), &GaussianSplatCollision3D::prepare_region);
	ClassDB::bind_method(D_METHOD("get_loaded_tile_count"), &GaussianSplatCollision3D::get_loaded_tile_count);

	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "collision_world", PROPERTY_HINT_RESOURCE_TYPE, "GaussianSplatCollisionWorld"), "set_collision_world", "get_collision_world");
	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "splat_world", PROPERTY_HINT_RESOURCE_TYPE, "GaussianSplatWorld"), "set_splat_world", "get_splat_world");
	ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "followers", PROPERTY_HINT_ARRAY_TYPE, "NodePath"), "set_followers", "get_followers");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "load_radius", PROPERTY_HINT_RANGE, "1,100,0.5,or_greater,suffix:m"), "set_load_radius", "get_load_radius");

	ADD_SIGNAL(MethodInfo("follower_unsupported", PropertyInfo(Variant::OBJECT, "node", PROPERTY_HINT_RESOURCE_TYPE, "Node3D")));
	ADD_SIGNAL(MethodInfo("follower_supported", PropertyInfo(Variant::OBJECT, "node", PROPERTY_HINT_RESOURCE_TYPE, "Node3D")));
	ADD_SIGNAL(MethodInfo("load_failed", PropertyInfo(Variant::INT, "error"), PropertyInfo(Variant::STRING, "message")));
}

GaussianSplatCollision3D::~GaussianSplatCollision3D() {
	_clear();
}
