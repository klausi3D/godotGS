#include "gaussian_splat_collision_world.h"

#include "gaussian_splat_collision_baker.h"
#include "gaussian_splat_collision_voxels.h"
#include "gaussian_splat_hlod_runtime_data.h"
#include "gs_world_transform_bake.h"

#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_saver.h"
#include "core/object/class_db.h"
#include "core/object/worker_thread_pool.h"
#include "core/os/os.h"
#include "core/os/thread.h"
#include "core/templates/hash_set.h"

#include <cmath>

using namespace gs_collision;

#ifdef TESTS_ENABLED
HashMap<String, GaussianSplatCollisionBaker::TestLock> GaussianSplatCollisionBaker::test_locks;
int64_t GaussianSplatCollisionBaker::test_bake_patience = 0;
#endif

namespace {

constexpr double TILE_METERS = 8.0;
constexpr int MIN_TILE_VOXELS = 8;
constexpr int MAX_TILE_VOXELS = 512; // 8 m at 1.6 cm. A tile's voxels are all in memory at once.
constexpr int MAX_COMPONENT_VOXELS = 64; // The margin of a tile grows with it.
constexpr int64_t MAX_TILES = 1 << 18;
constexpr int64_t MAX_TILE_LEAVES = 1 << 22; // Pairs of a tile and a leaf that touches it.
constexpr uint32_t TILES_PER_BATCH = 16; // Baked in parallel.
constexpr uint32_t MAX_CACHED_LEAVES = 64; // At most 2.4 MB each. A batch may need more; they go after it.
constexpr double MIN_TILE_SIZE = 1.0; // Of a file that is read. The bake makes tiles of about 8 m, or of 8 voxels if those are larger.
constexpr double MAX_TILE_SIZE = 1e6;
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
		double visits = 0.0;
		for (const uint32_t leaf : *job.leaves) {
			const Vector<Gaussian> &gaussians = loaded.getptr(leaves[leaf].node)->gaussians;
			for (const Gaussian &gaussian : gaussians) {
				if (!footprint.setup({ gaussian.position, gaussian.scale, gaussian.rotation, gaussian.opacity }, voxel_size) || !footprint.in_range()) {
					continue;
				}
				visits += footprint.count_visits(&region);
				if (visits > MAX_VOXEL_VISITS || !footprint.add_to(grid, &region)) {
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

// Folders inside the target folder. The editor ignores folders that start with a dot.
const char *STAGING = ".bake"; // New files wait here. With a table of contents they are a finished bake.
const char *ASIDE = ".bake_old"; // The earlier bake, while the new one takes its place. With a number if there is one already.
const char *MARK = ".bake_running"; // Names the bake that works in the folder; see BakeMark.
constexpr int64_t MARK_SECONDS = 120; // A mark is renewed with every batch. An older one was left by a crash.
constexpr uint64_t MOVE_PATIENCE_USEC = 1000000; // A game may be reading a tile right now. On Windows it cannot be moved then.

// Whether the end of a compressed resource is missing, as after a power loss while it was written. Such a file must not be opened
// as a resource. The layout is that of FileAccessCompressed. An empty file counts as well.
bool is_cut_short(const String &p_path) {
	const Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::READ);
	if (file.is_null()) {
		return false;
	}
	const uint64_t length = file->get_length();
	uint8_t magic[4] = {};
	if (file->get_buffer(magic, 4) != 4 || memcmp(magic, "RSCC", 4) != 0) {
		return length == 0;
	}
	file->get_32(); // Compression mode.
	const uint64_t block_size = file->get_32();
	const uint64_t total = file->get_32();
	if (length < 16 || block_size == 0) {
		return true;
	}
	const uint64_t blocks = total / block_size + 1;
	uint64_t expected = 16 + blocks * 4 + 4;
	for (uint64_t i = 0; i < blocks && expected <= length; i++) {
		expected += file->get_32();
	}
	return expected != length;
}

// Against damage, not against forgery. Never 0.
int64_t hash_bytes(const void *p_bytes, int64_t p_size, int64_t p_seed) {
	const uint64_t low = hash_murmur3_buffer(p_bytes, p_size, uint32_t(p_seed));
	const uint64_t high = hash_murmur3_buffer(p_bytes, p_size, uint32_t(uint64_t(p_seed) >> 32) ^ 0x9e3779b9u);
	return int64_t((high << 32) | low | 1);
}

// Asks for the type first: loading a foreign resource could run its script.
Ref<GaussianSplatCollisionWorld> load_table(const String &p_path) {
	if (ResourceLoader::get_resource_type(p_path) != GaussianSplatCollisionWorld::get_class_static()) {
		return Ref<GaussianSplatCollisionWorld>();
	}
	return ResourceLoader::load(p_path, "", ResourceFormatLoader::CACHE_MODE_IGNORE);
}

// Two bakes into one folder, from two threads or two editors, would mix their files. So a bake owns the folder while it works.
// The mark is a folder that holds one file, whose unique name says who the owner is. Each step is one operation of the file
// system:
// - The folder gets its place by a rename, with the file already in it. Only one can win that. So a mark without a file has no
//   owner, and anybody may remove it: that fails as soon as there is a file in it.
// - The file of an old mark may be deleted by anybody: its name never comes back, so that cannot hit a new owner. Renaming the
//   file instead would not do. On Windows, two callers can both succeed in renaming one file.
class BakeMark {
	static constexpr const char *OWNER_PREFIX = "bake_";
	String path;
	String id;

	static String find_owner(const String &p_path) {
		const Ref<DirAccess> folder = DirAccess::open(p_path);
		for (const String &name : folder.is_valid() ? folder->get_files() : PackedStringArray()) {
			if (name.begins_with(OWNER_PREFIX)) {
				return name;
			}
		}
		return String();
	}
	// Makes the file new, but never creates it: the folder may belong to somebody else by now.
	static bool touch(const String &p_file) {
		const Ref<FileAccess> file = FileAccess::exists(p_file) ? FileAccess::open(p_file, FileAccess::READ_WRITE) : Ref<FileAccess>();
		return file.is_valid() && file->store_8('x');
	}

public:
	bool is_ours() const { return !id.is_empty() && FileAccess::exists(path.path_join(id)); }
	// ERR_BUSY while another bake is at work.
	Error take(const String &p_directory) {
		path = p_directory.path_join(MARK);
		int64_t patience = MARK_SECONDS;
#ifdef TESTS_ENABLED
		patience = GaussianSplatCollisionBaker::test_bake_patience != 0 ? GaussianSplatCollisionBaker::test_bake_patience : patience;
#endif
		uint8_t random[16] = {};
		if (OS::get_singleton()->get_entropy(random, sizeof(random)) != OK || FileAccess::exists(path)) {
			return ERR_CANT_CREATE;
		}
		id = OWNER_PREFIX + String::hex_encode_buffer(random, sizeof(random));
		const String prepared = path + "_" + id;
		if (DirAccess::make_dir_absolute(prepared) != OK) {
			return ERR_CANT_CREATE;
		}
		{
			const Ref<FileAccess> file = FileAccess::open(prepared.path_join(id), FileAccess::WRITE);
			if (file.is_valid()) {
				file->store_8('x');
			}
		}
		Error error = FileAccess::exists(prepared.path_join(id)) ? ERR_BUSY : ERR_CANT_CREATE;
		const uint64_t deadline = OS::get_singleton()->get_ticks_usec() + MOVE_PATIENCE_USEC;
		while (error == ERR_BUSY) {
			const String owner = find_owner(path);
			if (owner.is_empty()) {
				DirAccess::remove_absolute(path); // Empty, as after a crash. Godot cannot rename onto it on Windows.
				if (DirAccess::rename_absolute(prepared, path) == OK) {
					return is_ours() ? OK : ERR_BUSY;
				}
				if (OS::get_singleton()->get_ticks_usec() >= deadline) {
					error = ERR_CANT_CREATE; // Something else is in the way.
				}
				OS::get_singleton()->delay_usec(1000); // Somebody was faster, or a virus scanner reads the new file.
				continue;
			}
			const String owner_path = path.path_join(owner);
			const int64_t changed = FileAccess::get_modified_time(owner_path); // 0 if it has just gone.
			if (changed != 0 && int64_t(OS::get_singleton()->get_unix_time()) - changed <= patience) {
				break;
			}
			if (changed != 0) {
				DirAccess::remove_absolute(owner_path); // Now the mark is an empty one. A virus scanner may have the file open: then again.
			}
			if (OS::get_singleton()->get_ticks_usec() >= deadline) {
				break;
			}
			OS::get_singleton()->delay_usec(1000);
		}
		DirAccess::remove_absolute(prepared.path_join(id));
		DirAccess::remove_absolute(prepared);
		return error;
	}
	// False when another bake has taken the folder. Then nothing in it may be touched any more.
	bool renew() {
		const uint64_t deadline = OS::get_singleton()->get_ticks_usec() + MOVE_PATIENCE_USEC;
		while (is_ours() && !touch(path.path_join(id)) && OS::get_singleton()->get_ticks_usec() < deadline) {
			OS::get_singleton()->delay_usec(1000); // Somebody has it open for a moment.
		}
		return is_ours(); // The mark is only a little older if it could not be touched.
	}
	~BakeMark() {
		if (is_ours() && DirAccess::remove_absolute(path.path_join(id)) == OK) {
			DirAccess::remove_absolute(path); // Fails if the next bake is already in it.
		}
	}
};

// Sorts the files of an earlier bake out of the folder, the table of contents first. Refuses a folder with files of the user that
// have our names. Names count as equal without regard to case, on every platform: Windows would take such files for ours.
Error find_old_files(const Ref<DirAccess> &p_dir, const String &p_directory, LocalVector<String> &r_files, String &r_message) {
	const String table_path = p_directory.path_join(GaussianSplatCollisionWorld::FILE_NAME);
	HashSet<String> listed;
	if (p_dir->file_exists(GaussianSplatCollisionWorld::FILE_NAME)) {
		const Ref<GaussianSplatCollisionWorld> old = load_table(table_path);
		if (old.is_null()) {
			r_message = vformat("%s is damaged or not the table of an earlier bake. Remove it, or choose another folder.", table_path);
			return ERR_ALREADY_EXISTS;
		}
		for (const KeyValue<Vector3i, int> &tile : old->get_triangle_counts()) {
			listed.insert(GaussianSplatCollisionWorld::tile_file_name(tile.key));
		}
		r_files.push_back(GaussianSplatCollisionWorld::FILE_NAME);
	}
	LocalVector<String> foreign;
	for (const String &name : p_dir->get_files()) {
		const String lower = name.to_lower();
		if (lower == GaussianSplatCollisionWorld::FILE_NAME) {
			if (name != lower) {
				foreign.push_back(name);
			}
			continue;
		}
		if (!GaussianSplatCollisionWorld::is_tile_file_name(lower)) {
			continue;
		}
		bool is_ours = name == lower;
		if (is_ours && !listed.has(name)) {
			// No table names it, as after a crash during the replacement. What it holds says whether it is ours.
			const String path = p_directory.path_join(name);
			const bool is_debris = is_cut_short(path);
			is_ours = is_debris || ResourceLoader::get_resource_type(path) == GaussianSplatCollisionTile::get_class_static();
			if (is_ours && !is_debris) {
				const Ref<GaussianSplatCollisionTile> tile = ResourceLoader::load(path, "", ResourceFormatLoader::CACHE_MODE_IGNORE);
				is_ours = tile.is_valid() && tile->get_format_version() > 0;
			}
		}
		if (is_ours) {
			r_files.push_back(name);
		} else {
			foreign.push_back(name);
		}
	}
	if (!foreign.is_empty()) {
		r_message = vformat("%s has the name of a collision file, but no bake wrote it%s. Remove such files, or choose another folder.",
				p_directory.path_join(foreign[0]), foreign.size() > 1 ? vformat(" (and %d more)", foreign.size() - 1) : String());
		return ERR_ALREADY_EXISTS;
	}
	return OK;
}

void remove_folder(const Ref<DirAccess> &p_dir, const String &p_name) {
	const String path = p_dir->get_current_dir().path_join(p_name);
	if (!DirAccess::dir_exists_absolute(path)) {
		return;
	}
	const Ref<DirAccess> folder = DirAccess::open(path);
	if (folder.is_null()) {
		return;
	}
	for (const String &name : folder->get_files()) {
		const bool is_table = name == GaussianSplatCollisionWorld::FILE_NAME;
		if (!is_table && !GaussianSplatCollisionWorld::is_tile_file_name(name)) {
			continue;
		}
		// By name and type: the user may have a folder of this name. Half a file or an empty one is what a crash leaves.
		const String file = path.path_join(name);
		if (is_cut_short(file) || ResourceLoader::get_resource_type(file) == (is_table ? GaussianSplatCollisionWorld::get_class_static() : GaussianSplatCollisionTile::get_class_static())) {
			folder->remove(name);
		}
	}
	p_dir->remove(p_name); // Fails if something else is in it, which then stays.
}

// Tries until the deadline, and once in any case.
bool move_file(const Ref<DirAccess> &p_dir, const String &p_from, const String &p_to, uint64_t p_deadline_usec) {
	while (true) {
		bool is_locked = false;
#ifdef TESTS_ENABLED
		if (GaussianSplatCollisionBaker::TestLock *lock = GaussianSplatCollisionBaker::test_locks.getptr(p_from.get_file())) {
			is_locked = lock->free == 0 && lock->locked != 0;
			int &count = is_locked ? lock->locked : lock->free;
			count -= count != 0 ? 1 : 0;
		}
#endif
		if (!is_locked && p_dir->rename(p_from, p_to) == OK) {
			return true;
		}
		if (OS::get_singleton()->get_ticks_usec() >= p_deadline_usec) {
			return false;
		}
		OS::get_singleton()->delay_usec(20000);
	}
}

enum ReplaceResult {
	REPLACED,
	KEPT, // The folder is as it was, and the new bake waits in the staging folder.
	BROKEN, // Some files could not come back. The folder has no table, so nobody uses what is in it.
};

// Puts the finished bake from the staging folder in the place of the earlier one. The earlier files are moved, not removed,
// until the new table is written. r_problem names the file that was in the way, r_aside the folder with the earlier files.
ReplaceResult replace_bake(const Ref<DirAccess> &p_dir, const String &p_directory, const LocalVector<String> &p_old_files,
		const Ref<GaussianSplatCollisionWorld> &p_table, String &r_problem, String &r_aside) {
	const auto deadline = []() { return OS::get_singleton()->get_ticks_usec() + MOVE_PATIENCE_USEC; };
	const auto aside_name = [](int p_number) { return p_number == 1 ? String(ASIDE) : ASIDE + itos(p_number); };
	const String staging = STAGING;
	const String table = GaussianSplatCollisionWorld::FILE_NAME;
	// A folder that exists already may hold the last complete bake, if an earlier replacement was interrupted. It stays until
	// the new one is in place.
	int number = 1;
	while (p_dir->dir_exists(aside_name(number))) {
		number++;
	}
	const String aside = aside_name(number);
	const bool had_table = !p_old_files.is_empty() && p_old_files[0] == table;
	r_aside = p_directory.path_join(had_table ? aside : aside_name(1));
	if (p_dir->make_dir(aside) != OK) {
		r_problem = p_directory.path_join(aside);
		return KEPT;
	}
	LocalVector<String> removed;
	LocalVector<String> placed;
	bool all_back = true;
	for (const String &name : p_old_files) {
		if (!move_file(p_dir, name, aside.path_join(name), deadline())) {
			r_problem = p_directory.path_join(name);
			break;
		}
		removed.push_back(name);
	}
	if (r_problem.is_empty()) {
		for (const KeyValue<Vector3i, int> &tile : p_table->get_triangle_counts()) {
			const String name = GaussianSplatCollisionWorld::tile_file_name(tile.key);
			if (!move_file(p_dir, staging.path_join(name), name, deadline())) {
				r_problem = p_directory.path_join(name);
				break;
			}
			placed.push_back(name);
		}
	}
	if (r_problem.is_empty()) {
		// Saved here and not moved, so that the editor keeps the identifier by which scenes know this path.
		if (ResourceSaver::save(p_table, p_directory.path_join(table)) == OK) {
			for (int i = 1; i <= number; i++) {
				remove_folder(p_dir, aside_name(i));
			}
			remove_folder(p_dir, staging);
			return REPLACED;
		}
		r_problem = p_directory.path_join(table);
		all_back = !p_dir->file_exists(table) || p_dir->remove(table) == OK; // Begun just now. The earlier one is put aside.
	}
	// The way back, with one deadline for all files. First every new file has to leave. If one does not, the earlier files stay
	// together where they are. Their table comes last, and only if all others are back: it must not list what is not there.
	const uint64_t back_deadline = deadline();
	for (const String &name : placed) {
		all_back = move_file(p_dir, name, staging.path_join(name), back_deadline) && all_back;
	}
	for (uint32_t i = removed.size(); i-- > 0 && all_back;) {
		all_back = move_file(p_dir, aside.path_join(removed[i]), removed[i], back_deadline);
	}
	p_dir->remove(aside); // Only if it is empty.
	return all_back ? KEPT : BROKEN;
}

// The table of a finished bake that could not take its place, if it is the one that is asked for.
Ref<GaussianSplatCollisionWorld> find_finished_bake(const Ref<DirAccess> &p_dir, const String &p_directory, int64_t p_bake_key) {
	const String staging = STAGING;
	if (!p_dir->file_exists(staging.path_join(GaussianSplatCollisionWorld::FILE_NAME))) {
		return Ref<GaussianSplatCollisionWorld>();
	}
	const Ref<GaussianSplatCollisionWorld> table = load_table(p_directory.path_join(staging).path_join(GaussianSplatCollisionWorld::FILE_NAME));
	if (table.is_null() || table->get_format_version() != GaussianSplatCollisionTile::FORMAT_VERSION || table->get_bake_key() != p_bake_key || !table->is_usable()) {
		return Ref<GaussianSplatCollisionWorld>();
	}
	for (const KeyValue<Vector3i, int> &tile : table->get_triangle_counts()) {
		const String path = p_directory.path_join(staging).path_join(GaussianSplatCollisionWorld::tile_file_name(tile.key));
		if (!FileAccess::exists(path) || GaussianSplatCollisionWorld::make_file_checksum(path) != table->get_file_checksum(tile.key)) {
			return Ref<GaussianSplatCollisionWorld>();
		}
	}
	return table;
}

void update_in_place(const Ref<GaussianSplatCollisionWorld> &p_target, const Ref<GaussianSplatCollisionWorld> &p_source) {
	p_target->copy_from(p_source);
}

// The number that identifies the content of a world, or 0. A paged world has it at hand. A world that was loaded into memory,
// because the HLOD route could not draw it, has lost it; then the file it came from is asked, if it still holds the same tree.
int64_t find_content_generation(const Ref<GaussianSplatWorld> &p_world) {
	if (p_world.is_null()) {
		return 0;
	}
	const Ref<GaussianSplatHlodPagedSource> source = p_world->get_hlod_paged_source();
	if (source.is_valid()) {
		return int64_t(source->get_info().content_generation);
	}
	const GaussianSplatHlodTree &tree = p_world->get_hlod_tree();
	if (tree.is_empty() || p_world->get_path().is_empty() || p_world->get_path().contains("::")) {
		return 0;
	}
	const String path = ResourceLoader::import_remap(ResourceLoader::path_remap(p_world->get_path()));
	if (!FileAccess::exists(path)) {
		return 0;
	}
	Ref<GaussianSplatHlodPagedSource> file;
	file.instantiate();
	GaussianSplatHlodTree file_tree;
	Dictionary metadata;
	String reason;
	if (file->open(path, file_tree, metadata, reason) != OK) {
		return 0; // Not a paged package.
	}
	if (file_tree.nodes.size() != tree.nodes.size() || file_tree.leaf_splat_count != tree.leaf_splat_count || file_tree.interior_splat_count != tree.interior_splat_count) {
		return 0;
	}
	for (int axis = 0; axis < 3; axis++) {
		if (file_tree.origin[axis] != tree.origin[axis]) {
			return 0;
		}
	}
	for (uint32_t i = 0; i < tree.nodes.size(); i++) {
		const GaussianSplatHlodNode &a = tree.nodes[i];
		const GaussianSplatHlodNode &b = file_tree.nodes[i];
		if (a.aabb_min != b.aabb_min || a.aabb_max != b.aabb_max || a.radius != b.radius || a.geometric_error != b.geometric_error ||
				a.payload_first != b.payload_first || a.payload_count != b.payload_count || a.first_child != b.first_child) {
			return 0;
		}
	}
	return int64_t(file->get_info().content_generation);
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
	ClassDB::bind_method(D_METHOD("set_format_version", "version"), &GaussianSplatCollisionTile::set_format_version);
	ClassDB::bind_method(D_METHOD("get_format_version"), &GaussianSplatCollisionTile::get_format_version);
	ClassDB::bind_method(D_METHOD("set_bake_key", "key"), &GaussianSplatCollisionTile::set_bake_key);
	ClassDB::bind_method(D_METHOD("get_bake_key"), &GaussianSplatCollisionTile::get_bake_key);
	ClassDB::bind_method(D_METHOD("set_coordinates", "coordinates"), &GaussianSplatCollisionTile::set_coordinates);
	ClassDB::bind_method(D_METHOD("get_coordinates"), &GaussianSplatCollisionTile::get_coordinates);
	ClassDB::bind_method(D_METHOD("set_vertices", "vertices"), &GaussianSplatCollisionTile::set_vertices);
	ClassDB::bind_method(D_METHOD("get_vertices"), &GaussianSplatCollisionTile::get_vertices);
	ClassDB::bind_method(D_METHOD("set_indices", "indices"), &GaussianSplatCollisionTile::set_indices);
	ClassDB::bind_method(D_METHOD("get_indices"), &GaussianSplatCollisionTile::get_indices);

	const uint32_t usage = PROPERTY_USAGE_DEFAULT | PROPERTY_USAGE_READ_ONLY;
	ADD_PROPERTY(PropertyInfo(Variant::INT, "format_version", PROPERTY_HINT_NONE, "", usage), "set_format_version", "get_format_version");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "bake_key", PROPERTY_HINT_NONE, "", usage), "set_bake_key", "get_bake_key");
	ADD_PROPERTY(PropertyInfo(Variant::VECTOR3I, "coordinates", PROPERTY_HINT_NONE, "", usage), "set_coordinates", "get_coordinates");
	ADD_PROPERTY(PropertyInfo(Variant::PACKED_VECTOR3_ARRAY, "vertices", PROPERTY_HINT_NONE, "", usage), "set_vertices", "get_vertices");
	ADD_PROPERTY(PropertyInfo(Variant::PACKED_INT32_ARRAY, "indices", PROPERTY_HINT_NONE, "", usage), "set_indices", "get_indices");
}

String GaussianSplatCollisionWorld::tile_file_name(const Vector3i &p_coordinates) {
	return vformat("tile_%d_%d_%d.res", p_coordinates.x, p_coordinates.y, p_coordinates.z);
}

bool GaussianSplatCollisionWorld::is_tile_file_name(const String &p_name) {
	const Vector<String> numbers = p_name.trim_prefix("tile_").trim_suffix(".res").split("_");
	return numbers.size() == 3 && numbers[0].is_valid_int() && numbers[1].is_valid_int() && numbers[2].is_valid_int() &&
			tile_file_name(Vector3i(numbers[0].to_int(), numbers[1].to_int(), numbers[2].to_int())) == p_name;
}

int64_t GaussianSplatCollisionWorld::make_file_checksum(const String &p_path) {
	Error error = OK;
	const Vector<uint8_t> bytes = FileAccess::get_file_as_bytes(ResourceLoader::path_remap(p_path), &error);
	return error == OK && !bytes.is_empty() ? hash_bytes(bytes.ptr(), bytes.size(), 0) : 0;
}

int64_t GaussianSplatCollisionWorld::get_file_checksum(const Vector3i &p_coordinates) const {
	const int *place = places.getptr(p_coordinates);
	return place && *place < file_checksums.size() ? file_checksums[*place] : 0;
}

int64_t GaussianSplatCollisionWorld::_make_checksum() const {
	const double sizes[2] = { double(float(voxel_size)), double(float(tile_size)) }; // The same in single and double precision builds.
	const int64_t numbers[3] = { format_version, content_generation, bake_key };
	int64_t hash = hash_bytes(numbers, sizeof(numbers), 1);
	hash = hash_bytes(sizes, sizeof(sizes), hash);
	hash = hash_bytes(tiles.ptr(), tiles.size() * sizeof(int32_t), hash);
	return hash_bytes(file_checksums.ptr(), file_checksums.size() * sizeof(int64_t), hash);
}

bool GaussianSplatCollisionWorld::is_usable() const {
	return file_checksums.size() * 4 == tiles.size() && checksum == _make_checksum() && !triangle_counts.is_empty() && Math::is_finite(tile_size) && tile_size >= MIN_TILE_SIZE && tile_size <= MAX_TILE_SIZE;
}

String GaussianSplatCollisionWorld::get_tile_path(const Vector3i &p_coordinates) const {
	return get_path().get_base_dir().path_join(tile_file_name(p_coordinates));
}

void GaussianSplatCollisionWorld::set_tiles(const PackedInt32Array &p_tiles) {
	ERR_FAIL_COND_MSG(p_tiles.size() % 4 != 0, "The list of collision tiles is damaged. Bake the world's collision again.");
	tiles = p_tiles;
	triangle_counts.clear();
	places.clear();
	for (int i = 0; i < tiles.size(); i += 4) {
		triangle_counts.insert(Vector3i(tiles[i], tiles[i + 1], tiles[i + 2]), tiles[i + 3]);
		places.insert(Vector3i(tiles[i], tiles[i + 1], tiles[i + 2]), i / 4);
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
	const int64_t generation = find_content_generation(p_world);
	return generation != 0 && generation == content_generation;
}

void GaussianSplatCollisionWorld::_bind_methods() {
	ClassDB::bind_method(D_METHOD("set_format_version", "version"), &GaussianSplatCollisionWorld::set_format_version);
	ClassDB::bind_method(D_METHOD("get_format_version"), &GaussianSplatCollisionWorld::get_format_version);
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
	ClassDB::bind_method(D_METHOD("set_file_checksums", "checksums"), &GaussianSplatCollisionWorld::set_file_checksums);
	ClassDB::bind_method(D_METHOD("get_file_checksums"), &GaussianSplatCollisionWorld::get_file_checksums);
	ClassDB::bind_method(D_METHOD("set_checksum", "checksum"), &GaussianSplatCollisionWorld::set_checksum);
	ClassDB::bind_method(D_METHOD("get_checksum"), &GaussianSplatCollisionWorld::get_checksum);
	ClassDB::bind_method(D_METHOD("get_tile_count"), &GaussianSplatCollisionWorld::get_tile_count);
	ClassDB::bind_method(D_METHOD("get_triangle_count"), &GaussianSplatCollisionWorld::get_triangle_count);
	ClassDB::bind_method(D_METHOD("matches", "world"), &GaussianSplatCollisionWorld::matches);

	const uint32_t usage = PROPERTY_USAGE_DEFAULT | PROPERTY_USAGE_READ_ONLY;
	ADD_PROPERTY(PropertyInfo(Variant::INT, "format_version", PROPERTY_HINT_NONE, "", usage), "set_format_version", "get_format_version");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "content_generation", PROPERTY_HINT_NONE, "", usage), "set_content_generation", "get_content_generation");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "bake_key", PROPERTY_HINT_NONE, "", usage), "set_bake_key", "get_bake_key");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "voxel_size", PROPERTY_HINT_NONE, "suffix:m", usage), "set_voxel_size", "get_voxel_size");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "tile_size", PROPERTY_HINT_NONE, "suffix:m", usage), "set_tile_size", "get_tile_size");
	ADD_PROPERTY(PropertyInfo(Variant::PACKED_INT32_ARRAY, "tiles", PROPERTY_HINT_NONE, "", usage), "set_tiles", "get_tiles");
	ADD_PROPERTY(PropertyInfo(Variant::PACKED_INT64_ARRAY, "file_checksums", PROPERTY_HINT_NONE, "", usage), "set_file_checksums", "get_file_checksums");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "checksum", PROPERTY_HINT_NONE, "", usage), "set_checksum", "get_checksum");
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
	if (WorkerThreadPool::get_singleton()->get_thread_index() != -1) {
		// It would hold one thread of the pool while it waits for others, and with few threads wait for ever. Not
		// get_caller_task_id(): the tasks of a group have no id.
		return fail(ERR_UNAVAILABLE, "A world cannot be baked in a task of the WorkerThreadPool. Use a Thread, or the main thread.");
	}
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
		const int64_t limit = int64_t(GaussianSplatHlodRuntimeData::CPU_BYTE_LIMIT >> 30);
		const String by_script = gs_world_transform_bake::exceeds_snapshot_limit(p_world)
				? vformat("This world has %d splats. That is too many for GaussianSplatWorld.save_hlod_paged(), which works in memory and stops at %d GiB. From a script, save the world without an HLOD tree with save_to_file() and convert that file with GaussianSplatHlodAutoTree.build().",
						  int64_t(p_world->get_splat_count()), limit)
				: vformat("From a script, use GaussianSplatWorld.bake_hlod() and then save_hlod_paged(). If that is refused because the world needs more than %d GiB in memory, use GaussianSplatHlodAutoTree.build().", limit);
		return fail(ERR_UNAVAILABLE, "Only a paged world can be baked. The importer writes one unless the source does not allow it; the import log then says why. " + by_script);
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
	BakeMark mark;
	const String other_bake = vformat("Another bake is working in %s, or was interrupted there a moment ago. Try again in two minutes, or choose another folder.", p_directory);
	error = mark.take(p_directory);
	if (error != OK) {
		return error == ERR_BUSY ? fail(error, other_bake) : fail(error, vformat("%s could not be written.", p_directory.path_join(MARK)));
	}
	LocalVector<String> old_files;
	String problem;
	error = find_old_files(dir, p_directory, old_files, problem);
	if (error != OK) {
		return fail(error, problem);
	}
	const int64_t bake_key = make_bake_key(bake.source->get_info().content_generation, bake);
	const Ref<GaussianSplatCollisionWorld> finished = find_finished_bake(dir, p_directory, bake_key);
	if (finished.is_null()) {
		remove_folder(dir, STAGING); // Of other settings, or left over if the editor was closed during a bake.
		if (!dir->dir_exists(STAGING) && dir->make_dir(STAGING) != OK) {
			return fail(ERR_CANT_CREATE, vformat("The folder %s could not be created.", p_directory.path_join(STAGING)));
		}
		for (const String &name : DirAccess::get_files_at(p_directory.path_join(STAGING))) {
			if (name.to_lower() == GaussianSplatCollisionWorld::FILE_NAME || GaussianSplatCollisionWorld::is_tile_file_name(name.to_lower())) {
				return fail(ERR_ALREADY_EXISTS, vformat("%s is in the way, and no bake wrote it. Remove it, or choose another folder.", p_directory.path_join(STAGING).path_join(name)));
			}
		}
	}
	// Until the new bake is complete, the earlier one stays as it is.
	const auto give_up = [&](Error p_error, const String &p_message) {
		if (mark.is_ours()) { // Otherwise the staging folder is that of another bake.
			remove_folder(dir, STAGING);
		}
		return fail(p_error, p_message);
	};

	PackedInt32Array written = finished.is_valid() ? finished->get_tiles() : PackedInt32Array();
	PackedInt64Array file_checksums = finished.is_valid() ? finished->get_file_checksums() : PackedInt64Array();
	uint64_t batch_number = 0;
	int unsimplified_tiles = 0;
	int heavy_tiles = 0;
	int most_triangles = 0;
	WorkerThreadPool *pool = WorkerThreadPool::get_singleton();
	for (uint32_t begin = finished.is_valid() ? order.size() : 0; begin < order.size(); begin += TILES_PER_BATCH) {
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
		if (!mark.renew()) {
			return fail(ERR_BUSY, other_bake);
		}
		for (const TileJob &job : bake.jobs) {
			if (job.error != OK) {
				return give_up(job.error, vformat("The splats around tile %s cover too many voxels. Increase voxel_size, or remove very large splats.", job.coordinates));
			}
			if (job.mesh.indices.is_empty()) {
				continue;
			}
			Ref<GaussianSplatCollisionTile> tile;
			tile.instantiate();
			tile->set_format_version(GaussianSplatCollisionTile::FORMAT_VERSION);
			tile->set_bake_key(bake_key);
			tile->set_coordinates(job.coordinates);
			fill_tile(job.mesh, bake.voxel_size, tile);
			Vector<Vector3> faces;
			if (!tile->make_faces(faces) || faces.is_empty()) {
				continue; // Only slivers that physics cannot use. A listed tile has to hold a surface.
			}
			unsimplified_tiles += job.kept_all_triangles ? 1 : 0;
			const int triangles = job.mesh.indices.size() / 3;
			heavy_tiles += triangles > MANY_TILE_TRIANGLES ? 1 : 0;
			most_triangles = MAX(most_triangles, triangles);
			const String path = p_directory.path_join(STAGING).path_join(GaussianSplatCollisionWorld::tile_file_name(job.coordinates));
			error = ResourceSaver::save(tile, path, ResourceSaver::FLAG_COMPRESS);
			if (error != OK) {
				return give_up(error, vformat("%s could not be written.", path));
			}
			written.push_back(job.coordinates.x);
			written.push_back(job.coordinates.y);
			written.push_back(job.coordinates.z);
			written.push_back(triangles);
			file_checksums.push_back(GaussianSplatCollisionWorld::make_file_checksum(path));
			if (file_checksums[file_checksums.size() - 1] == 0) {
				return give_up(ERR_FILE_CANT_READ, vformat("%s could not be read back.", path));
			}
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
	collision_world->set_format_version(GaussianSplatCollisionTile::FORMAT_VERSION);
	collision_world->set_content_generation(int64_t(bake.source->get_info().content_generation));
	collision_world->set_bake_key(bake_key);
	collision_world->set_voxel_size(bake.voxel_size);
	collision_world->set_tile_size(bake.voxel_size * bake.tile_voxels);
	collision_world->set_tiles(written);
	collision_world->set_file_checksums(file_checksums);
	collision_world->seal();

	const String path = p_directory.path_join(GaussianSplatCollisionWorld::FILE_NAME);
	if (!mark.renew()) {
		return fail(ERR_BUSY, other_bake);
	}
	if (finished.is_null()) {
		// Never compressed: Godot refuses half of an uncompressed table, or finds no tiles in it.
		error = ResourceSaver::save(collision_world, p_directory.path_join(STAGING).path_join(GaussianSplatCollisionWorld::FILE_NAME));
		if (error != OK) {
			return give_up(error, vformat("%s could not be written.", path));
		}
	}
	// A large bake takes minutes, and somebody may have put a file into the folder meanwhile.
	if (!mark.renew()) {
		return fail(ERR_BUSY, other_bake);
	}
	old_files.clear();
	error = find_old_files(dir, p_directory, old_files, problem);
	if (error != OK) {
		return fail(error, vformat("%s The new collision is finished and waits in %s. Bake again with the same settings afterwards: that only puts the files in place.", problem, p_directory.path_join(STAGING)));
	}
	String aside;
	const ReplaceResult replaced = replace_bake(dir, p_directory, old_files, collision_world, problem, aside);
	if (replaced == KEPT) {
		return fail(ERR_FILE_CANT_WRITE, vformat("%s cannot be replaced, for example because a running game reads it. The new collision is finished and waits in %s. Close the game and bake again with the same settings: that only puts the files in place. Until then %s.",
				problem, p_directory.path_join(STAGING), dir->file_exists(GaussianSplatCollisionWorld::FILE_NAME) ? "the earlier files stay in use" : "there is no collision in the folder"));
	}
	if (replaced == BROKEN) {
		return fail(ERR_FILE_CANT_WRITE, vformat("%s cannot be replaced, and other files could not be put back, for example because a running game reads them. There is now no collision in %s. The earlier files are in %s, and some may be back in the folder itself. The new ones are in %s. Close the game and bake again.",
				problem, p_directory, aside, p_directory.path_join(STAGING)));
	}

	// Scenes and nodes may hold the earlier table. It must stay the resource of this path, or the next save would write a copy
	// of it into the scene. So it takes over the new content.
	const String local_path = ProjectSettings::get_singleton()->localize_path(path);
	const Ref<GaussianSplatCollisionWorld> cached = ResourceCache::get_ref(local_path);
	if (cached.is_null()) {
		collision_world->set_path(local_path, true);
	} else if (Thread::is_main_thread()) {
		update_in_place(cached, collision_world);
		collision_world = cached;
	} else {
		collision_world->set_path_cache(local_path); // The tiles are found next to it.
		callable_mp_static(&update_in_place).call_deferred(cached, collision_world);
	}
	if (p_progress.is_valid()) {
		p_progress.call(int(order.size()), int(order.size()));
	}
	result->collision_world = collision_world;
	result->error = OK;
	return result;
}
