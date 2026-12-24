#include "gaussian_splat_collision_world.h"

#include "gaussian_splat_collision_baker.h"
#include "gaussian_splat_collision_voxels.h"

#include "core/io/dir_access.h"
#include "core/io/resource_saver.h"
#include "core/object/class_db.h"
#include "core/object/worker_thread_pool.h"

#include <cmath>

using namespace gs_collision;

namespace {

constexpr double TILE_METERS = 8.0;
constexpr int MIN_TILE_VOXELS = 8;
constexpr int MAX_TILE_VOXELS = 512; // 8 m at 1.6 cm. A tile's voxels are all in memory at once.
constexpr int MAX_COMPONENT_VOXELS = 64; // The margin of a tile grows with it.
constexpr int64_t MAX_TILES = 1 << 18;
constexpr int64_t MAX_TILE_LEAVES = 1 << 22; // Pairs of a tile and a leaf that touches it.
constexpr uint32_t TILES_PER_BATCH = 16; // Baked in parallel.
constexpr uint32_t MAX_CACHED_LEAVES = 64; // At most 2.4 MB each. A batch may need more; they go after it.
constexpr real_t MIN_FACE_AREA = 1e-7; // Twice the area in square meters. Physics cannot use a triangle without one.
constexpr int MANY_TILE_TRIANGLES = 20000; // About 300 per square meter. Above it, a physics tick can miss 60 per second.
constexpr uint32_t BAKE_VERSION = 1; // Part of the bake key: raise it when the same input gives different tiles.

struct Leaf {
	uint32_t node = 0;
	Vector3 low; // In voxels, 3 sigma included.
	Vector3 high;
};

struct LoadedLeaf {
	Vector<Gaussian> gaussians;
	uint64_t last_used = 0;
};

struct TileJob {
	Vector3i coordinates;
	const LocalVector<uint32_t> *leaves = nullptr; // Ascending, so that both sides of a border add up in the same order.
	SurfaceMesh mesh;
	bool kept_all_triangles = false;
	Error error = OK;
};

struct LeafJob {
	uint32_t node = 0;
	Vector<Gaussian> gaussians;
	Error error = OK;
	String reason;
};

struct WorldBake {
	Ref<GaussianSplatHlodPagedSource> source;
	real_t voxel_size = 0.0;
	double alpha_threshold = 0.0;
	uint32_t min_component_size = 0;
	float max_simplify_error = 0.0f;
	int tile_voxels = 0;
	int margin = 0;
	LocalVector<Leaf> leaves;
	HashMap<uint32_t, LoadedLeaf> loaded;
	LocalVector<TileJob> jobs; // Of the current batch.
	LocalVector<LeafJob> leaf_jobs;

	void load_leaf_task(uint32_t p_index, void *) {
		LeafJob &job = leaf_jobs[p_index];
		Vector<Vector3> sh;
		job.error = source->read_node_payload(job.node, job.gaussians, sh, job.reason);
	}

	void bake_tile_task(uint32_t p_index, void *) {
		TileJob &job = jobs[p_index];
		VoxelBox tile;
		tile.begin = job.coordinates * tile_voxels;
		tile.end = tile.begin + Vector3i(tile_voxels, tile_voxels, tile_voxels);
		const Vector3i border(margin, margin, margin);
		const VoxelBox region = { tile.begin - border, tile.end + border };
		VoxelGrid grid;
		Footprint footprint;
		for (const uint32_t leaf : *job.leaves) {
			const Vector<Gaussian> &gaussians = loaded.getptr(leaves[leaf].node)->gaussians;
			for (const Gaussian &gaussian : gaussians) {
				if (footprint.setup({ gaussian.position, gaussian.scale, gaussian.rotation, gaussian.opacity }, voxel_size) && footprint.in_range() && !footprint.add_to(grid, &region)) {
					job.error = ERR_OUT_OF_MEMORY;
					return;
				}
			}
		}
		LocalVector<Vector3i> solid;
		find_solid_voxels(grid, alpha_threshold, solid);
		remove_small_components(grid, min_component_size, solid);
		if (count_surface_faces(grid, solid, &tile) > MAX_SURFACE_FACES) {
			job.error = ERR_OUT_OF_MEMORY;
			return;
		}
		job.mesh.origin = tile.begin;
		make_surface(grid, solid, &tile, max_simplify_error, job.mesh);
		job.kept_all_triangles = !simplify_surface(job.mesh, max_simplify_error);
	}
};

// Keeps only the vertices in use, in meters from the tile's corner.
void fill_tile(const SurfaceMesh &p_mesh, real_t p_voxel_size, const Ref<GaussianSplatCollisionTile> &r_tile) {
	LocalVector<int> remap;
	remap.resize(p_mesh.vertices.size());
	for (int &index : remap) {
		index = -1;
	}
	LocalVector<Vector3> vertices;
	LocalVector<int32_t> indices;
	for (const uint32_t vertex : p_mesh.indices) {
		if (remap[vertex] < 0) {
			remap[vertex] = vertices.size();
			vertices.push_back(p_mesh.vertices[vertex] * p_voxel_size);
		}
		indices.push_back(remap[vertex]);
	}
	r_tile->set_vertices(Vector<Vector3>(vertices));
	r_tile->set_indices(Vector<int32_t>(indices));
}

int64_t make_bake_key(uint64_t p_generation, const WorldBake &p_bake) {
	uint64_t key = hash_murmur3_one_64(p_generation, BAKE_VERSION);
	key = (key << 32) | hash_murmur3_one_64(p_generation, BAKE_VERSION ^ 0x9e3779b9u);
	for (const double value : { double(p_bake.voxel_size), p_bake.alpha_threshold, double(p_bake.min_component_size), double(p_bake.max_simplify_error) }) {
		key = (key ^ hash_murmur3_one_double(value)) * 0x100000001b3ull;
	}
	return int64_t(key);
}

// Removes the files of an earlier bake, the table of contents first: a folder with one is always complete.
Error remove_old_files(const Ref<DirAccess> &p_dir) {
	const String file = GaussianSplatCollisionWorld::FILE_NAME;
	if (p_dir->file_exists(file)) {
		const Error error = p_dir->remove(file);
		if (error != OK) {
			return error;
		}
	}
	for (const String &name : p_dir->get_files()) {
		if (name.begins_with("tile_") && name.ends_with(".res")) {
			const Error error = p_dir->remove(name);
			if (error != OK) {
				return error;
			}
		}
	}
	return OK;
}

} // namespace

// ---------------------------------------------------------------------------------------------------------------------

bool GaussianSplatCollisionTile::make_faces(Vector<Vector3> &r_faces) const {
	if (indices.is_empty() || indices.size() % 3 != 0) {
		return false;
	}
	for (const Vector3 &vertex : vertices) {
		if (!vertex.is_finite()) {
			return false;
		}
	}
	LocalVector<Vector3> faces;
	faces.reserve(indices.size());
	for (int i = 0; i < indices.size(); i += 3) {
		for (int corner = 0; corner < 3; corner++) {
			const int index = indices[i + corner];
			if (index < 0 || index >= vertices.size()) {
				return false;
			}
			faces.push_back(vertices[index]);
		}
		const Vector3 *corners = faces.ptr() + faces.size() - 3;
		if ((corners[1] - corners[0]).cross(corners[2] - corners[0]).length_squared() < MIN_FACE_AREA * MIN_FACE_AREA) {
			faces.resize(faces.size() - 3);
		}
	}
	r_faces = Vector<Vector3>(faces);
	return true;
}

void GaussianSplatCollisionTile::_bind_methods() {
	ClassDB::bind_method(D_METHOD("set_bake_key", "key"), &GaussianSplatCollisionTile::set_bake_key);
	ClassDB::bind_method(D_METHOD("get_bake_key"), &GaussianSplatCollisionTile::get_bake_key);
	ClassDB::bind_method(D_METHOD("set_coordinates", "coordinates"), &GaussianSplatCollisionTile::set_coordinates);
	ClassDB::bind_method(D_METHOD("get_coordinates"), &GaussianSplatCollisionTile::get_coordinates);
	ClassDB::bind_method(D_METHOD("set_vertices", "vertices"), &GaussianSplatCollisionTile::set_vertices);
	ClassDB::bind_method(D_METHOD("get_vertices"), &GaussianSplatCollisionTile::get_vertices);
	ClassDB::bind_method(D_METHOD("set_indices", "indices"), &GaussianSplatCollisionTile::set_indices);
	ClassDB::bind_method(D_METHOD("get_indices"), &GaussianSplatCollisionTile::get_indices);

	const uint32_t usage = PROPERTY_USAGE_DEFAULT | PROPERTY_USAGE_READ_ONLY;
	ADD_PROPERTY(PropertyInfo(Variant::INT, "bake_key", PROPERTY_HINT_NONE, "", usage), "set_bake_key", "get_bake_key");
	ADD_PROPERTY(PropertyInfo(Variant::VECTOR3I, "coordinates", PROPERTY_HINT_NONE, "", usage), "set_coordinates", "get_coordinates");
	ADD_PROPERTY(PropertyInfo(Variant::PACKED_VECTOR3_ARRAY, "vertices", PROPERTY_HINT_NONE, "", usage), "set_vertices", "get_vertices");
	ADD_PROPERTY(PropertyInfo(Variant::PACKED_INT32_ARRAY, "indices", PROPERTY_HINT_NONE, "", usage), "set_indices", "get_indices");
}

String GaussianSplatCollisionWorld::tile_file_name(const Vector3i &p_coordinates) {
	return vformat("tile_%d_%d_%d.res", p_coordinates.x, p_coordinates.y, p_coordinates.z);
}

String GaussianSplatCollisionWorld::get_tile_path(const Vector3i &p_coordinates) const {
	return get_path().get_base_dir().path_join(tile_file_name(p_coordinates));
}

void GaussianSplatCollisionWorld::set_tiles(const PackedInt32Array &p_tiles) {
	ERR_FAIL_COND_MSG(p_tiles.size() % 4 != 0, "The list of collision tiles is damaged. Bake the world's collision again.");
	tiles = p_tiles;
	triangle_counts.clear();
	for (int i = 0; i < tiles.size(); i += 4) {
		triangle_counts.insert(Vector3i(tiles[i], tiles[i + 1], tiles[i + 2]), tiles[i + 3]);
	}
}

int64_t GaussianSplatCollisionWorld::get_triangle_count() const {
	int64_t sum = 0;
	for (const KeyValue<Vector3i, int> &tile : triangle_counts) {
		sum += tile.value;
	}
	return sum;
}

bool GaussianSplatCollisionWorld::matches(const Ref<GaussianSplatWorld> &p_world) const {
	const Ref<GaussianSplatHlodPagedSource> source = p_world.is_valid() ? p_world->get_hlod_paged_source() : Ref<GaussianSplatHlodPagedSource>();
	return source.is_valid() && int64_t(source->get_info().content_generation) == content_generation;
}

void GaussianSplatCollisionWorld::_bind_methods() {
	ClassDB::bind_method(D_METHOD("set_content_generation", "generation"), &GaussianSplatCollisionWorld::set_content_generation);
	ClassDB::bind_method(D_METHOD("get_content_generation"), &GaussianSplatCollisionWorld::get_content_generation);
	ClassDB::bind_method(D_METHOD("set_bake_key", "key"), &GaussianSplatCollisionWorld::set_bake_key);
	ClassDB::bind_method(D_METHOD("get_bake_key"), &GaussianSplatCollisionWorld::get_bake_key);
	ClassDB::bind_method(D_METHOD("set_voxel_size", "size"), &GaussianSplatCollisionWorld::set_voxel_size);
	ClassDB::bind_method(D_METHOD("get_voxel_size"), &GaussianSplatCollisionWorld::get_voxel_size);
	ClassDB::bind_method(D_METHOD("set_tile_size", "size"), &GaussianSplatCollisionWorld::set_tile_size);
	ClassDB::bind_method(D_METHOD("get_tile_size"), &GaussianSplatCollisionWorld::get_tile_size);
	ClassDB::bind_method(D_METHOD("set_tiles", "tiles"), &GaussianSplatCollisionWorld::set_tiles);
	ClassDB::bind_method(D_METHOD("get_tiles"), &GaussianSplatCollisionWorld::get_tiles);
	ClassDB::bind_method(D_METHOD("get_tile_count"), &GaussianSplatCollisionWorld::get_tile_count);
	ClassDB::bind_method(D_METHOD("get_triangle_count"), &GaussianSplatCollisionWorld::get_triangle_count);
	ClassDB::bind_method(D_METHOD("matches", "world"), &GaussianSplatCollisionWorld::matches);

	const uint32_t usage = PROPERTY_USAGE_DEFAULT | PROPERTY_USAGE_READ_ONLY;
	ADD_PROPERTY(PropertyInfo(Variant::INT, "content_generation", PROPERTY_HINT_NONE, "", usage), "set_content_generation", "get_content_generation");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "bake_key", PROPERTY_HINT_NONE, "", usage), "set_bake_key", "get_bake_key");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "voxel_size", PROPERTY_HINT_NONE, "suffix:m", usage), "set_voxel_size", "get_voxel_size");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "tile_size", PROPERTY_HINT_NONE, "suffix:m", usage), "set_tile_size", "get_tile_size");
	ADD_PROPERTY(PropertyInfo(Variant::PACKED_INT32_ARRAY, "tiles", PROPERTY_HINT_NONE, "", usage), "set_tiles", "get_tiles");
}

// ---------------------------------------------------------------------------------------------------------------------

Ref<GaussianSplatCollisionResult> GaussianSplatCollisionBaker::bake_world(const Ref<GaussianSplatWorld> &p_world, const String &p_directory,
		const Ref<GaussianSplatCollisionSettings> &p_settings, const Callable &p_progress) {
	Ref<GaussianSplatCollisionResult> result;
	result.instantiate();
	const auto fail = [&result](Error p_error, const String &p_message) {
		result->error = p_error;
		result->error_message = p_message;
		return result;
	};
	if (p_world.is_null()) {
		return fail(ERR_INVALID_PARAMETER, "The world is null.");
	}
	if (p_settings.is_null()) {
		return fail(ERR_INVALID_PARAMETER, "The settings are null.");
	}
	if (p_directory.is_empty()) {
		return fail(ERR_INVALID_PARAMETER, "The directory is empty.");
	}

	WorldBake bake;
	bake.source = p_world->get_hlod_paged_source();
	if (bake.source.is_null()) {
		return fail(ERR_UNAVAILABLE, "Only a paged world can be baked. The importer writes one unless World Format is Streamable Copy or the source does not allow it; the import log then says why. A script can write one with GaussianSplatWorld.save_hlod_paged().");
	}
	bake.voxel_size = p_settings->get_voxel_size();
	bake.alpha_threshold = p_settings->get_alpha_threshold();
	bake.min_component_size = p_settings->get_min_component_size();
	bake.max_simplify_error = p_settings->get_max_simplify_error();
	bake.tile_voxels = MAX(int(Math::round(TILE_METERS / bake.voxel_size)), MIN_TILE_VOXELS);
	if (bake.tile_voxels > MAX_TILE_VOXELS) {
		return fail(ERR_PARAMETER_RANGE_ERROR, vformat("voxel_size must be at least %s m for a world.", String::num(TILE_METERS / MAX_TILE_VOXELS, 4)));
	}
	if (bake.min_component_size > uint32_t(MAX_COMPONENT_VOXELS)) {
		return fail(ERR_PARAMETER_RANGE_ERROR, vformat("min_component_size must be at most %d for a world.", MAX_COMPONENT_VOXELS));
	}
	// The corners of a tile read one voxel beyond it, and whether that voxel's part is too small shows within
	// min_component_size voxels of it.
	bake.margin = 1 + int(bake.min_component_size);

	const Vector<GaussianSplatHlodPagedSource::NodeRecord> &nodes = bake.source->get_nodes();
	const real_t reach = 3.0 * KERNEL + 0.1; // What the blur adds to a splat, and a little for rounding.
	for (int i = 0; i < nodes.size(); i++) {
		const GaussianSplatHlodPagedSource::NodeRecord &record = nodes[i];
		if (!record.is_leaf || record.topology.payload_count == 0) {
			continue;
		}
		Leaf leaf;
		leaf.node = i;
		for (int axis = 0; axis < 3; axis++) {
			leaf.low[axis] = (record.cell_center[axis] + record.topology.aabb_min[axis]) / bake.voxel_size - reach;
			leaf.high[axis] = (record.cell_center[axis] + record.topology.aabb_max[axis]) / bake.voxel_size + reach;
			if (!(leaf.low[axis] > -MAX_COORDINATE && leaf.high[axis] < MAX_COORDINATE)) {
				return fail(ERR_PARAMETER_RANGE_ERROR, "The world reaches too many voxels away from its origin. Increase voxel_size.");
			}
		}
		bake.leaves.push_back(leaf);
	}

	// Which tiles can hold a surface, and which leaves each of them has to read.
	const auto tile_range = [&bake](const Leaf &p_leaf, int p_margin, Vector3i &r_first, Vector3i &r_last) {
		const Vector3 margin(p_margin, p_margin, p_margin);
		r_first = Vector3i(((p_leaf.low - margin) / bake.tile_voxels).floor());
		r_last = Vector3i(((p_leaf.high + margin) / bake.tile_voxels).floor());
		return int64_t(r_last.x - r_first.x + 1) * (r_last.y - r_first.y + 1) * (r_last.z - r_first.z + 1);
	};
	HashMap<Vector3i, LocalVector<uint32_t>> tile_leaves;
	const String too_large = "The splats of the world cover too many tiles. Remove very large splats, such as a sky, or increase voxel_size.";
	int64_t pairs = 0;
	for (const bool counting : { true, false }) {
		for (uint32_t i = 0; i < bake.leaves.size(); i++) {
			Vector3i first;
			Vector3i last;
			pairs += tile_range(bake.leaves[i], counting ? 0 : bake.margin, first, last);
			if (pairs > MAX_TILE_LEAVES) {
				return fail(ERR_OUT_OF_MEMORY, too_large);
			}
			for (int z = first.z; z <= last.z; z++) {
				for (int y = first.y; y <= last.y; y++) {
					for (int x = first.x; x <= last.x; x++) {
						if (counting) {
							tile_leaves[Vector3i(x, y, z)];
						} else if (LocalVector<uint32_t> *leaves = tile_leaves.getptr(Vector3i(x, y, z))) {
							leaves->push_back(i);
						}
					}
				}
			}
		}
	}
	if (int64_t(tile_leaves.size()) > MAX_TILES) {
		return fail(ERR_OUT_OF_MEMORY, too_large);
	}
	LocalVector<Vector3i> order;
	for (const KeyValue<Vector3i, LocalVector<uint32_t>> &tile : tile_leaves) {
		order.push_back(tile.key);
	}
	order.sort();

	Error error = OK;
	Ref<DirAccess> dir = DirAccess::create_for_path(p_directory);
	if (dir.is_null() || (!dir->dir_exists(p_directory) && dir->make_dir_recursive(p_directory) != OK) || dir->change_dir(p_directory) != OK) {
		return fail(ERR_CANT_CREATE, vformat("The folder %s could not be created.", p_directory));
	}
	error = remove_old_files(dir);
	if (error != OK) {
		return fail(error, vformat("The earlier bake in %s could not be removed.", p_directory));
	}
	const auto give_up = [&](Error p_error, const String &p_message) {
		remove_old_files(dir);
		return fail(p_error, p_message);
	};

	const int64_t bake_key = make_bake_key(bake.source->get_info().content_generation, bake);
	PackedInt32Array written;
	uint64_t batch_number = 0;
	int unsimplified_tiles = 0;
	int heavy_tiles = 0;
	int most_triangles = 0;
	WorkerThreadPool *pool = WorkerThreadPool::get_singleton();
	for (uint32_t begin = 0; begin < order.size(); begin += TILES_PER_BATCH) {
		if (p_progress.is_valid()) {
			const Variant answer = p_progress.call(int(begin), int(order.size()));
			if (answer.get_type() == Variant::BOOL && !bool(answer)) {
				return give_up(ERR_SKIP, "The bake was cancelled.");
			}
		}
		batch_number++;
		bake.jobs.clear();
		bake.leaf_jobs.clear();
		const uint32_t end = MIN(begin + TILES_PER_BATCH, order.size());
		for (uint32_t i = begin; i < end; i++) {
			TileJob job;
			job.coordinates = order[i];
			job.leaves = tile_leaves.getptr(order[i]);
			for (const uint32_t leaf : *job.leaves) {
				const uint32_t node = bake.leaves[leaf].node;
				LoadedLeaf *loaded = bake.loaded.getptr(node);
				if (!loaded) {
					LeafJob leaf_job;
					leaf_job.node = node;
					bake.leaf_jobs.push_back(leaf_job);
					loaded = &bake.loaded.insert(node, LoadedLeaf())->value;
				}
				loaded->last_used = batch_number;
			}
			bake.jobs.push_back(job);
		}
		if (!bake.leaf_jobs.is_empty()) {
			pool->wait_for_group_task_completion(pool->add_template_group_task(&bake, &WorldBake::load_leaf_task, nullptr, bake.leaf_jobs.size(), -1, true, "GaussianSplatCollisionRead"));
		}
		for (LeafJob &job : bake.leaf_jobs) {
			if (job.error != OK) {
				return give_up(ERR_FILE_CANT_READ, vformat("Part %d of the world could not be read (%s).", job.node, job.reason));
			}
			bake.loaded.getptr(job.node)->gaussians = job.gaussians;
			job.gaussians = Vector<Gaussian>();
		}
		pool->wait_for_group_task_completion(pool->add_template_group_task(&bake, &WorldBake::bake_tile_task, nullptr, bake.jobs.size(), -1, true, "GaussianSplatCollisionBake"));
		for (const TileJob &job : bake.jobs) {
			if (job.error != OK) {
				return give_up(job.error, vformat("Tile %s needs too much memory. Increase voxel_size.", job.coordinates));
			}
			if (job.mesh.indices.is_empty()) {
				continue;
			}
			unsimplified_tiles += job.kept_all_triangles ? 1 : 0;
			const int triangles = job.mesh.indices.size() / 3;
			heavy_tiles += triangles > MANY_TILE_TRIANGLES ? 1 : 0;
			most_triangles = MAX(most_triangles, triangles);
			Ref<GaussianSplatCollisionTile> tile;
			tile.instantiate();
			tile->set_bake_key(bake_key);
			tile->set_coordinates(job.coordinates);
			fill_tile(job.mesh, bake.voxel_size, tile);
			const String path = p_directory.path_join(GaussianSplatCollisionWorld::tile_file_name(job.coordinates));
			error = ResourceSaver::save(tile, path, ResourceSaver::FLAG_COMPRESS);
			if (error != OK) {
				return give_up(error, vformat("%s could not be written.", path));
			}
			written.push_back(job.coordinates.x);
			written.push_back(job.coordinates.y);
			written.push_back(job.coordinates.z);
			written.push_back(triangles);
		}
		if (bake.loaded.size() > MAX_CACHED_LEAVES) {
			LocalVector<uint32_t> old;
			for (const KeyValue<uint32_t, LoadedLeaf> &leaf : bake.loaded) {
				if (leaf.value.last_used != batch_number) {
					old.push_back(leaf.key);
				}
			}
			for (const uint32_t node : old) {
				bake.loaded.erase(node);
			}
		}
	}
	if (written.is_empty()) {
		return give_up(ERR_INVALID_DATA, vformat("Nothing in the world is solid at alpha_threshold %s and voxel_size %s m. Lower the first or increase the second.",
				String::num(bake.alpha_threshold), String::num(bake.voxel_size)));
	}

	if (unsimplified_tiles > 0) {
		WARN_PRINT(vformat("%d collision tiles could not be simplified within max_simplify_error, so they keep all their triangles.", unsimplified_tiles));
	}
	if (heavy_tiles > 0) {
		WARN_PRINT(vformat("%d of %d collision tiles have more than %d triangles, the largest %d. A character near them can make a physics tick longer than 16.7 ms, above all on Godot Physics. Increase voxel_size or max_simplify_error.",
				heavy_tiles, written.size() / 4, MANY_TILE_TRIANGLES, most_triangles));
	}

	Ref<GaussianSplatCollisionWorld> collision_world;
	collision_world.instantiate();
	collision_world->set_content_generation(int64_t(bake.source->get_info().content_generation));
	collision_world->set_bake_key(bake_key);
	collision_world->set_voxel_size(bake.voxel_size);
	collision_world->set_tile_size(bake.voxel_size * bake.tile_voxels);
	collision_world->set_tiles(written);
	// Last, so that a folder with a table of contents is complete.
	const String path = p_directory.path_join(GaussianSplatCollisionWorld::FILE_NAME);
	error = ResourceSaver::save(collision_world, path);
	if (error != OK) {
		return give_up(error, vformat("%s could not be written.", path));
	}
	collision_world->set_path(path, true); // The tiles are found next to it.
	if (p_progress.is_valid()) {
		p_progress.call(int(order.size()), int(order.size()));
	}
	result->collision_world = collision_world;
	result->error = OK;
	return result;
}
