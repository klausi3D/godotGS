#pragma once

// GaussianSplatCollisionBaker::bake_world() and GaussianSplatCollision3D. Bodies that walk on the tiles are in
// tests/runtime/test_splat_world_collision.gd.

#include "test_collision_baker.h"
#include "test_macros.h"

#include "../core/gaussian_splat_collision_world.h"
#include "../core/gaussian_splat_world.h"
#include "../io/gaussian_splat_world_io.h"
#include "../nodes/gaussian_splat_collision_3d.h"
#include "../nodes/gaussian_splat_world_3d.h"

#include "core/io/dir_access.h"
#include "core/math/face3.h"
#include "core/object/worker_thread_pool.h"
#include "core/os/os.h"
#include "core/os/thread.h"
#include "core/os/time.h"
#include "core/templates/hash_set.h"
#include "core/templates/safe_refcount.h"

#include <filesystem>

#if defined(TESTS_ENABLED) || defined(TOOLS_ENABLED)

namespace TestCollisionWorld {

using TestCollisionBaker::make_flat_splat;
using TestCollisionBaker::make_landscape;
using TestCollisionBaker::make_settings;
using TestCollisionBaker::VOXEL;

// A paged world and a folder for its collision, both in the temporary directory and removed at the end.
struct PagedWorld {
	Ref<GaussianSplatWorld> world;
	String path;
	String directory;
	String failure;

	explicit PagedWorld(const Vector<Gaussian> &p_splats, bool p_paged = true) {
		const String base = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_collision_%d_%d",
				int64_t(OS::get_singleton()->get_process_id()), int64_t(OS::get_singleton()->get_ticks_usec())));
		path = base + ".gsplatworld";
		directory = base + ".collision";
		Ref<GaussianData> data;
		data.instantiate();
		data->resize(p_splats.size());
		for (int i = 0; i < p_splats.size(); i++) {
			data->set_gaussian(i, p_splats[i]);
		}
		Ref<GaussianSplatWorld> source;
		source.instantiate();
		source->set_gaussian_data(data);
		if (!p_paged) {
			world = source;
			return;
		}
		if (source->bake_hlod() != OK || source->save_hlod_paged(path) != OK) {
			failure = "the paged world could not be made";
			return;
		}
		Error error = ERR_BUG;
		ResourceFormatLoaderGaussianSplatWorld loader;
		world = loader.load(path, "", &error, false, nullptr, ResourceFormatLoader::CACHE_MODE_IGNORE);
		if (world.is_null() || !world->has_hlod_paged_source()) {
			failure = "the paged world could not be loaded";
		}
	}
	void remove_directory() {
		const Ref<DirAccess> dir = DirAccess::dir_exists_absolute(directory) ? DirAccess::open(directory) : Ref<DirAccess>();
		if (dir.is_valid()) {
			for (const String &file : dir->get_files()) {
				dir->remove(file);
			}
			for (const char *folder : { ".bake", ".bake_old", ".bake_old2" }) {
				const String path = directory.path_join(folder);
				for (const String &file : DirAccess::dir_exists_absolute(path) ? DirAccess::get_files_at(path) : PackedStringArray()) {
					DirAccess::remove_absolute(path.path_join(file));
				}
				dir->remove(folder);
			}
			DirAccess::remove_absolute(directory);
		}
	}
	~PagedWorld() {
		world.unref();
		DirAccess::remove_absolute(path);
		remove_directory();
	}
	PagedWorld(const PagedWorld &) = delete;
	PagedWorld &operator=(const PagedWorld &) = delete;
};

struct Tiles {
	LocalVector<Vector3> vertices; // Welded across tiles.
	LocalVector<uint32_t> indices;
	HashMap<Vector3i, LocalVector<uint32_t>> cells;

	uint32_t weld(const Vector3 &p_point) {
		const Vector3i cell((p_point * 1000.0).floor());
		for (int i = 0; i < 27; i++) {
			if (const LocalVector<uint32_t> *found = cells.getptr(cell + Vector3i(i % 3 - 1, i / 3 % 3 - 1, i / 9 - 1))) {
				for (const uint32_t vertex : *found) {
					if (vertices[vertex].distance_to(p_point) < 1e-4) {
						return vertex;
					}
				}
			}
		}
		cells[cell].push_back(vertices.size());
		vertices.push_back(p_point);
		return vertices.size() - 1;
	}

	// How many directed edges have no partner that runs the other way. 0 for a surface without a gap.
	int open_edges() const {
		HashMap<Vector2i, int> balance;
		for (uint32_t i = 0; i < indices.size(); i += 3) {
			for (int corner = 0; corner < 3; corner++) {
				const int a = indices[i + corner];
				const int b = indices[i + (corner + 1) % 3];
				if (a != b) {
					balance[Vector2i(MIN(a, b), MAX(a, b))] += a < b ? 1 : -1;
				}
			}
		}
		int open = 0;
		for (const KeyValue<Vector2i, int> &edge : balance) {
			open += Math::abs(edge.value);
		}
		return open;
	}
};

inline bool load_tiles(const Ref<GaussianSplatCollisionWorld> &p_world, Tiles &r_tiles) {
	for (const KeyValue<Vector3i, int> &item : p_world->get_triangle_counts()) {
		const Ref<GaussianSplatCollisionTile> tile = ResourceLoader::load(p_world->get_tile_path(item.key), "", ResourceFormatLoader::CACHE_MODE_IGNORE);
		if (tile.is_null() || tile->get_indices().size() != item.value * 3) {
			return false;
		}
		LocalVector<uint32_t> welded;
		for (const Vector3 &vertex : tile->get_vertices()) {
			welded.push_back(r_tiles.weld(p_world->tile_origin(item.key) + vertex));
		}
		for (const int index : tile->get_indices()) {
			r_tiles.indices.push_back(welded[index]);
		}
	}
	return true;
}

inline Ref<GaussianSplatCollisionWorld> bake(PagedWorld &r_world, real_t p_simplify_error) {
	const Ref<GaussianSplatCollisionSettings> settings = make_settings();
	settings->set_max_simplify_error(p_simplify_error);
	const Ref<GaussianSplatCollisionResult> result = GaussianSplatCollisionBaker::bake_world(r_world.world, r_world.directory, settings);
	CHECK_MESSAGE(result->get_error() == OK, result->get_error_message());
	return result->get_collision_world();
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] World tiles fit together without a gap, simplified or not") {
	const Vector<Gaussian> splats = make_landscape();
	PagedWorld paged(splats);
	if (!paged.failure.is_empty()) {
		FAIL(paged.failure);
		return;
	}
	Tiles full;
	Tiles simple;
	int tile_count = 0;
	for (const bool simplified : { false, true }) {
		const Ref<GaussianSplatCollisionWorld> baked = bake(paged, simplified ? 0.1 : 0.0);
		if (baked.is_null() || !load_tiles(baked, simplified ? simple : full)) {
			FAIL("The tiles could not be baked and loaded.");
			return;
		}
		tile_count = baked->get_tile_count();
		CHECK(baked->matches(paged.world));
		CHECK(baked->get_tile_size() == doctest::Approx(8.0));
	}
	CHECK(tile_count >= 8);
	CHECK(full.open_edges() == 0);
	CHECK(simple.open_edges() == 0);
	MESSAGE("triangles: ", full.indices.size() / 3, " -> ", simple.indices.size() / 3);
	CHECK(simple.indices.size() * 4 < full.indices.size());

	// The tiles together are the surface that one bake of all splats gives.
	const Ref<GaussianSplatCollisionSettings> settings = make_settings();
	settings->set_max_simplify_error(0.0);
	const Ref<GaussianSplatCollisionResult> whole = GaussianSplatCollisionBaker::bake_asset(TestCollisionBaker::make_asset(splats), settings, GaussianSplatCollisionBaker::KIND_TRIMESH);
	const Ref<ConcavePolygonShape3D> whole_shape = whole->get_shape();
	if (whole_shape.is_null()) {
		FAIL("The object bake failed: ", whole->get_error_message());
		return;
	}
	const uint32_t vertex_count = full.vertices.size();
	for (const Vector3 &point : whole_shape->get_faces()) {
		full.weld(point);
	}
	const uint32_t extra_vertices = full.vertices.size() - vertex_count;
	CHECK(extra_vertices == 0);

	// How far simplification moved the surface: every corner of the full surface to the nearest simplified triangle.
	real_t largest = 0.0;
	for (uint32_t i = 0; i < vertex_count; i += 5) {
		const Vector3 &point = full.vertices[i];
		real_t nearest = 1000.0;
		for (uint32_t j = 0; j < simple.indices.size(); j += 3) {
			const Face3 face(simple.vertices[simple.indices[j]], simple.vertices[simple.indices[j + 1]], simple.vertices[simple.indices[j + 2]]);
			nearest = MIN(nearest, face.get_closest_point_to(point).distance_squared_to(point));
		}
		largest = MAX(largest, nearest);
	}
	largest = Math::sqrt(largest);
	MESSAGE("largest deviation in voxels: ", largest / VOXEL);
	CHECK(largest <= 0.201 * VOXEL);
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] A world bake is repeatable, keeps the old one when it fails, and reports every failure") {
	Vector<Gaussian> splats;
	for (int i = -100; i < 100; i++) {
		for (int j = -30; j < 30; j++) {
			splats.push_back(make_flat_splat(Vector3(i, 0, j) / 16.0, Vector3(0, 1, 0), 0.06));
		}
	}
	PagedWorld paged(splats);
	if (!paged.failure.is_empty()) {
		FAIL(paged.failure);
		return;
	}
	const String table = paged.directory.path_join(GaussianSplatCollisionWorld::FILE_NAME);
	const auto read_all = [&paged]() {
		HashMap<String, PackedByteArray> files;
		for (const String &file : DirAccess::get_files_at(paged.directory)) {
			files[file] = FileAccess::get_file_as_bytes(paged.directory.path_join(file));
		}
		return files;
	};
	const auto expect = [&](const Ref<GaussianSplatWorld> &p_world, const Ref<GaussianSplatCollisionSettings> &p_settings, Error p_error, const Callable &p_progress = Callable()) {
		const Ref<GaussianSplatCollisionResult> result = GaussianSplatCollisionBaker::bake_world(p_world, paged.directory, p_settings, p_progress);
		CHECK_MESSAGE(result->get_error() == p_error, result->get_error_message());
		CHECK(!result->get_error_message().is_empty());
		CHECK(result->get_collision_world().is_null());
	};

	if (bake(paged, 0.1).is_null()) {
		return;
	}
	const HashMap<String, PackedByteArray> first = read_all();
	CHECK(first.size() >= 5);
	bake(paged, 0.1);
	const HashMap<String, PackedByteArray> second = read_all();
	CHECK(second.size() == first.size());
	for (const KeyValue<String, PackedByteArray> &file : first) {
		// Not the table of contents: Godot gives a saved resource a random identifier.
		const PackedByteArray *again = second.getptr(file.key);
		const bool same = again && (file.key == GaussianSplatCollisionWorld::FILE_NAME || *again == file.value);
		CHECK_MESSAGE(same, file.key);
	}

	const Ref<GaussianSplatCollisionSettings> settings = make_settings();
	expect(Ref<GaussianSplatWorld>(), settings, ERR_INVALID_PARAMETER);
	expect(paged.world, Ref<GaussianSplatCollisionSettings>(), ERR_INVALID_PARAMETER);
	CHECK(FileAccess::exists(table)); // A refused call must not cost the last good bake.
	PagedWorld resident(splats, false);
	expect(resident.world, settings, ERR_UNAVAILABLE);
	{
		// The message names a way that works for a world of this size: save_hlod_paged() refuses 2,000,000 splats.
		String message = GaussianSplatCollisionBaker::bake_world(resident.world, paged.directory, settings)->get_error_message();
		CHECK_MESSAGE((message.contains("bake_hlod()") && message.contains("save_hlod_paged()") && message.contains("GaussianSplatHlodAutoTree.build()")), message);
		CHECK_MESSAGE((message.contains("1 GiB") && !message.contains("too many")), message);
		Ref<GaussianData> many;
		many.instantiate();
		many->resize(2000000);
		Ref<GaussianSplatWorld> large;
		large.instantiate();
		large->set_gaussian_data(many);
		message = GaussianSplatCollisionBaker::bake_world(large, paged.directory, settings)->get_error_message();
		CHECK_MESSAGE((message.contains("2000000 splats") && message.contains("too many") && message.contains("1 GiB")), message);
		CHECK_MESSAGE((message.contains("save_to_file()") && message.contains("GaussianSplatHlodAutoTree.build()") && !message.contains("bake_hlod()")), message);
	}
	// In a task of the pool the bake could wait for itself. It has to say so, for single tasks and for groups.
	struct PoolCall {
		PagedWorld *paged = nullptr;
		Ref<GaussianSplatCollisionSettings> settings;
		Ref<GaussianSplatCollisionResult> result;
		static void run(void *p_self) {
			PoolCall *self = static_cast<PoolCall *>(p_self);
			self->result = GaussianSplatCollisionBaker::bake_world(self->paged->world, self->paged->directory, self->settings);
		}
		static void run_in_group(void *p_self, uint32_t) { run(p_self); }
	};
	for (const bool in_group : { false, true }) {
		PoolCall call;
		call.paged = &paged;
		call.settings = settings;
		WorkerThreadPool *pool = WorkerThreadPool::get_singleton();
		if (in_group) {
			pool->wait_for_group_task_completion(pool->add_native_group_task(&PoolCall::run_in_group, &call, 1, 1));
		} else {
			pool->wait_for_task_completion(pool->add_native_task(&PoolCall::run, &call));
		}
		CHECK(call.result.is_valid());
		if (call.result.is_valid()) {
			CHECK(call.result->get_error() == ERR_UNAVAILABLE);
			CHECK(call.result->get_error_message().contains("WorkerThreadPool"));
		}
	}
	settings->set_voxel_size(0.01);
	expect(paged.world, settings, ERR_PARAMETER_RANGE_ERROR);
	settings->set_voxel_size(VOXEL);
	settings->set_min_component_size(1000);
	expect(paged.world, settings, ERR_PARAMETER_RANGE_ERROR);
	CHECK(FileAccess::exists(table));

	settings->set_min_component_size(1);
	expect(paged.world, settings, ERR_SKIP, callable_mp_static(+[](int p_done, int p_total) -> bool { return false; }));
	const auto unchanged = [&]() {
		const HashMap<String, PackedByteArray> now = read_all();
		bool same = now.size() == second.size() && !DirAccess::dir_exists_absolute(paged.directory.path_join(".bake"));
		for (const KeyValue<String, PackedByteArray> &file : second) {
			const PackedByteArray *found = now.getptr(file.key);
			same = same && found && *found == file.value;
		}
		return same;
	};
	CHECK(unchanged());

	settings->set_min_component_size(64);
	settings->set_alpha_threshold(0.99);
	for (Gaussian &g : splats) {
		g.opacity = 0.05f;
	}
	PagedWorld haze(splats);
	expect(haze.world, settings, ERR_INVALID_DATA);
	CHECK(unchanged());
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] A world bake leaves the files of others alone") {
	Vector<Gaussian> splats;
	for (int i = 0; i < 40; i++) {
		for (int j = 0; j < 40; j++) {
			splats.push_back(make_flat_splat(Vector3(1 + i * 0.06, 3, 1 + j * 0.06), Vector3(0, 1, 0), 0.06));
		}
	}
	PagedWorld paged(splats);
	if (!paged.failure.is_empty()) {
		FAIL(paged.failure);
		return;
	}
	const auto write = [&paged](const String &p_name) {
		FileAccess::open(paged.directory.path_join(p_name), FileAccess::WRITE)->store_string("mine");
	};
	const auto is_mine = [&paged](const String &p_name) {
		return FileAccess::get_file_as_string(paged.directory.path_join(p_name)) == "mine";
	};
	const auto try_bake = [&paged](real_t p_voxel_size) {
		const Ref<GaussianSplatCollisionSettings> settings = make_settings();
		settings->set_voxel_size(p_voxel_size);
		return GaussianSplatCollisionBaker::bake_world(paged.world, paged.directory, settings);
	};
	CHECK(GaussianSplatCollisionWorld::is_tile_file_name("tile_-1_0_12.res"));
	for (const char *name : { "tile_set.res", "tile_1_2.res", "tile_1_2_3_4.res", "tile_01_2_3.res", "tile_1_2_3.tres", "Tile_1_2_3.res", "1_2_3.res" }) {
		CHECK_MESSAGE(!GaussianSplatCollisionWorld::is_tile_file_name(name), name);
	}

	// Files with names that only look similar: they stay, whatever the bake does.
	DirAccess::make_dir_recursive_absolute(paged.directory);
	const char *similar[] = { "tile_set.res", "tile_grass_1_2.res", "notes.txt" };
	for (const char *name : similar) {
		write(name);
	}
	CHECK(try_bake(0.1)->get_error() == OK);
	CHECK(try_bake(0.05)->get_error() == OK);
	const Ref<GaussianSplatCollisionSettings> settings = make_settings();
	CHECK(GaussianSplatCollisionBaker::bake_world(paged.world, paged.directory, settings, callable_mp_static(+[](int, int) -> bool { return false; }))->get_error() == ERR_SKIP);
	for (const char *name : similar) {
		CHECK_MESSAGE(is_mine(name), name);
	}

	// A foreign file with the name of a tile, or of the table: refused before anything is written.
	write("tile_99_0_0.res");
	Ref<GaussianSplatCollisionResult> result = try_bake(0.1);
	CHECK(result->get_error() == ERR_ALREADY_EXISTS);
	CHECK(result->get_error_message().contains("tile_99_0_0.res"));
	CHECK(is_mine("tile_99_0_0.res"));
	paged.remove_directory();
	DirAccess::make_dir_recursive_absolute(paged.directory);
	write(GaussianSplatCollisionWorld::FILE_NAME);
	ERR_PRINT_OFF;
	result = try_bake(0.1);
	ERR_PRINT_ON;
	CHECK(result->get_error() == ERR_ALREADY_EXISTS);
	CHECK(is_mine(GaussianSplatCollisionWorld::FILE_NAME));
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] A world bake that cannot replace a file keeps the old one and is finished later") {
	Vector<Gaussian> splats;
	for (int i = -100; i < 100; i++) {
		for (int j = -30; j < 30; j++) {
			splats.push_back(make_flat_splat(Vector3(i, 0, j) / 16.0, Vector3(0, 1, 0), 0.06));
		}
	}
	PagedWorld paged(splats);
	if (!paged.failure.is_empty()) {
		FAIL(paged.failure);
		return;
	}
	struct Lock { // For the length of a scope: another program holds the file.
		Lock(const String &p_name, int p_moves, int p_free_moves = 0) { GaussianSplatCollisionBaker::test_locks[p_name] = { p_free_moves, p_moves }; }
		~Lock() { GaussianSplatCollisionBaker::test_locks.clear(); }
	};
	static int progress_calls;
	const auto bake_with = [&paged](real_t p_voxel_size) {
		const Ref<GaussianSplatCollisionSettings> settings = make_settings();
		settings->set_voxel_size(p_voxel_size);
		progress_calls = 0;
		return GaussianSplatCollisionBaker::bake_world(paged.world, paged.directory, settings, callable_mp_static(+[](int, int) -> bool {
			progress_calls++;
			return true;
		}));
	};
	const auto read_all = [&paged]() {
		HashMap<String, PackedByteArray> files;
		for (const String &file : DirAccess::get_files_at(paged.directory)) {
			files[file] = FileAccess::get_file_as_bytes(paged.directory.path_join(file));
		}
		return files;
	};
	const auto is_same = [](const HashMap<String, PackedByteArray> &p_a, const HashMap<String, PackedByteArray> &p_b) {
		bool same = p_a.size() == p_b.size();
		for (const KeyValue<String, PackedByteArray> &file : p_a) {
			const PackedByteArray *other = p_b.getptr(file.key);
			same = same && other && *other == file.value;
		}
		return same;
	};
	// Every tile on disk belongs to the table beside it.
	const auto is_complete = [&paged](real_t p_voxel_size) {
		const Ref<GaussianSplatCollisionWorld> table = ResourceLoader::load(paged.directory.path_join(GaussianSplatCollisionWorld::FILE_NAME), "", ResourceFormatLoader::CACHE_MODE_IGNORE);
		if (table.is_null() || !Math::is_equal_approx(table->get_voxel_size(), p_voxel_size) || DirAccess::get_files_at(paged.directory).size() != table->get_tile_count() + 1) {
			return false;
		}
		for (const KeyValue<Vector3i, int> &item : table->get_triangle_counts()) {
			const Ref<GaussianSplatCollisionTile> tile = ResourceLoader::load(table->get_tile_path(item.key), "", ResourceFormatLoader::CACHE_MODE_IGNORE);
			if (tile.is_null() || tile->get_bake_key() != table->get_bake_key()) {
				return false;
			}
		}
		return true;
	};
	const String staging = paged.directory.path_join(".bake");
	const String aside = paged.directory.path_join(".bake_old");

	CHECK(bake_with(0.1)->get_error() == OK);
	const HashMap<String, PackedByteArray> first = read_all();
	CHECK(first.size() >= 5);
	// Whichever file it is, the table included: everything stays as it was, and the new bake waits.
	for (const KeyValue<String, PackedByteArray> &file : first) {
		Lock lock(file.key, -1);
		const Ref<GaussianSplatCollisionResult> result = bake_with(0.08);
		CHECK_MESSAGE(result->get_error() == ERR_FILE_CANT_WRITE, file.key);
		CHECK(result->get_error_message().contains(file.key));
		CHECK(result->get_error_message().contains(".bake"));
		CHECK(result->get_collision_world().is_null());
		CHECK_MESSAGE(is_same(first, read_all()), file.key);
		CHECK(FileAccess::exists(staging.path_join(GaussianSplatCollisionWorld::FILE_NAME)));
		CHECK(!DirAccess::dir_exists_absolute(aside));
	}
	// The file is free again: the waiting bake is put in place, not made again.
	CHECK(bake_with(0.08)->get_error() == OK);
	CHECK(progress_calls == 1);
	CHECK(is_complete(0.08));
	CHECK(!DirAccess::dir_exists_absolute(staging));
	CHECK(!DirAccess::dir_exists_absolute(aside));

	// Other settings than those of the waiting bake: it is of no use.
	{
		Lock lock(GaussianSplatCollisionWorld::FILE_NAME, -1);
		CHECK(bake_with(0.1)->get_error() == ERR_FILE_CANT_WRITE);
	}
	CHECK(is_complete(0.08));
	CHECK(bake_with(0.12)->get_error() == OK);
	CHECK(progress_calls > 1);
	CHECK(is_complete(0.12));

	// A file that is held for a moment does not matter.
	{
		Lock lock(GaussianSplatCollisionWorld::FILE_NAME, 3);
		CHECK(bake_with(0.1)->get_error() == OK);
		CHECK(GaussianSplatCollisionBaker::test_locks[GaussianSplatCollisionWorld::FILE_NAME].locked == 0);
	}
	CHECK(is_complete(0.1));

	// The worst case: one new tile cannot be placed, and another one is locked right after it was placed, so its old one cannot
	// come back. The folder must not show a table then: it would list a tile of the other bake.
	const Ref<GaussianSplatCollisionWorld> before = ResourceLoader::load(paged.directory.path_join(GaussianSplatCollisionWorld::FILE_NAME), "", ResourceFormatLoader::CACHE_MODE_IGNORE);
	CHECK(before.is_valid());
	if (before.is_null()) {
		return;
	}
	LocalVector<Vector3i> coordinates;
	for (const KeyValue<Vector3i, int> &item : before->get_triangle_counts()) {
		coordinates.push_back(item.key);
	}
	coordinates.sort();
	const HashMap<String, PackedByteArray> earlier = read_all();
	const auto read_folder = [](const String &p_path) {
		HashMap<String, PackedByteArray> files;
		for (const String &file : DirAccess::dir_exists_absolute(p_path) ? DirAccess::get_files_at(p_path) : PackedStringArray()) {
			files[file] = FileAccess::get_file_as_bytes(p_path.path_join(file));
		}
		return files;
	};
	{
		// Put aside, placed, then locked.
		Lock stuck(GaussianSplatCollisionWorld::tile_file_name(coordinates[0]), -1, 2);
		Lock refused(GaussianSplatCollisionWorld::tile_file_name(coordinates[coordinates.size() - 1]), -1, 1);
		const uint64_t begin = OS::get_singleton()->get_ticks_msec();
		const Ref<GaussianSplatCollisionResult> result = bake_with(0.08);
		CHECK(OS::get_singleton()->get_ticks_msec() - begin < 6000); // One deadline for the way back, not one for each file.
		CHECK(result->get_error() == ERR_FILE_CANT_WRITE);
		CHECK_MESSAGE(result->get_error_message().contains("no collision"), result->get_error_message());
		CHECK(result->get_error_message().contains(".bake_old"));
		CHECK(!FileAccess::exists(paged.directory.path_join(GaussianSplatCollisionWorld::FILE_NAME)));
		CHECK(is_same(earlier, read_folder(aside))); // The earlier bake is whole there.
	}
	// The next bake fails as well. The earlier one is still not lost.
	{
		Lock stuck(GaussianSplatCollisionWorld::tile_file_name(coordinates[0]), -1);
		CHECK(bake_with(0.08)->get_error() == ERR_FILE_CANT_WRITE);
		CHECK(is_same(earlier, read_folder(aside)));
	}
	CHECK(bake_with(0.08)->get_error() == OK);
	CHECK(is_complete(0.08));
	CHECK(!DirAccess::dir_exists_absolute(aside));
	CHECK(!DirAccess::dir_exists_absolute(aside + "2"));
	CHECK(!DirAccess::dir_exists_absolute(staging));

	// Folders of the user that happen to have the names of ours: what is in them stays.
	DirAccess::make_dir_absolute(aside);
	const String kept = aside.path_join("tile_1_2_3.res");
	FileAccess::open(kept, FileAccess::WRITE)->store_string("mine");
	CHECK(bake_with(0.1)->get_error() == OK);
	CHECK(is_complete(0.1));
	CHECK(FileAccess::get_file_as_string(kept) == "mine");
	DirAccess::remove_absolute(kept);
	DirAccess::make_dir_absolute(staging);
	const String waiting = staging.path_join(GaussianSplatCollisionWorld::tile_file_name(coordinates[0]));
	FileAccess::open(waiting, FileAccess::WRITE)->store_string("mine");
	CHECK(bake_with(0.08)->get_error() == ERR_ALREADY_EXISTS);
	CHECK(FileAccess::get_file_as_string(waiting) == "mine");
	DirAccess::remove_absolute(waiting);

	// The process ended while the files were replaced: tiles without a table. They are ours.
	CHECK(DirAccess::remove_absolute(paged.directory.path_join(GaussianSplatCollisionWorld::FILE_NAME)) == OK);
	CHECK(bake_with(0.08)->get_error() == OK);
	CHECK(is_complete(0.08));

	// Names that differ from ours only in case are foreign, on every platform. All of them are counted.
	const String mine[] = { "TILE_70_0_0.res", "Tile_71_0_0.RES" };
	for (const String &name : mine) {
		FileAccess::open(paged.directory.path_join(name), FileAccess::WRITE)->store_string("mine");
	}
	const Ref<GaussianSplatCollisionResult> refused = bake_with(0.1);
	CHECK(refused->get_error() == ERR_ALREADY_EXISTS);
	CHECK(refused->get_error_message().contains("and 1 more"));
	for (const String &name : mine) {
		CHECK(FileAccess::get_file_as_string(paged.directory.path_join(name)) == "mine");
	}
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] A world bake notices what happens in its folder meanwhile") {
	Vector<Gaussian> splats;
	for (int i = -100; i < 100; i++) {
		for (int j = -30; j < 30; j++) {
			splats.push_back(make_flat_splat(Vector3(i, 0, j) / 16.0, Vector3(0, 1, 0), 0.06));
		}
	}
	PagedWorld paged(splats);
	if (!paged.failure.is_empty()) {
		FAIL(paged.failure);
		return;
	}
	static PagedWorld *folder;
	static int calls;
	static Error inner_error;
	folder = &paged;
	const auto bake_with = [](real_t p_voxel_size, bool (*p_progress)(int, int)) {
		const Ref<GaussianSplatCollisionSettings> settings = make_settings();
		settings->set_voxel_size(p_voxel_size);
		calls = 0;
		return GaussianSplatCollisionBaker::bake_world(folder->world, folder->directory, settings, callable_mp_static(p_progress));
	};
	const auto count = +[](int, int) -> bool {
		calls++;
		return true;
	};
	static const auto write = [](const String &p_name, const String &p_text) {
		FileAccess::open(folder->directory.path_join(p_name), FileAccess::WRITE)->store_string(p_text);
	};
	const String table = paged.directory.path_join(GaussianSplatCollisionWorld::FILE_NAME);
	const String mark = paged.directory.path_join(".bake_running");
	static const auto take_over = []() {
		const String path = folder->directory.path_join(".bake_running");
		for (const String &owner : DirAccess::get_files_at(path)) {
			DirAccess::rename_absolute(path.path_join(owner), path.path_join("bake_another"));
		}
	};
	CHECK(bake_with(0.1, count)->get_error() == OK);
	CHECK(!DirAccess::dir_exists_absolute(mark));
	const PackedByteArray first = FileAccess::get_file_as_bytes(table);

	// A file of the user appears during the bake: it stays, so does the earlier bake, and the new one waits.
	const String mine = paged.directory.path_join("tile_50_0_0.res");
	Ref<GaussianSplatCollisionResult> result = bake_with(0.08, +[](int, int) -> bool {
		write("tile_50_0_0.res", "mine");
		return true;
	});
	CHECK(result->get_error() == ERR_ALREADY_EXISTS);
	CHECK(result->get_error_message().contains("tile_50_0_0.res"));
	CHECK(FileAccess::get_file_as_string(mine) == "mine");
	CHECK(FileAccess::get_file_as_bytes(table) == first);
	CHECK(!DirAccess::dir_exists_absolute(mark));
	DirAccess::remove_absolute(mine);
	CHECK(bake_with(0.08, count)->get_error() == OK);
	CHECK(calls == 1); // Only put in place.

	// A second bake into the same folder is refused, and the first one ends well.
	inner_error = OK;
	result = bake_with(0.1, +[](int p_done, int) -> bool {
		if (p_done == 0) {
			inner_error = GaussianSplatCollisionBaker::bake_world(folder->world, folder->directory, make_settings())->get_error();
		}
		return true;
	});
	CHECK(inner_error == ERR_BUSY);
	CHECK(result->get_error() == OK);
	const PackedByteArray second = FileAccess::get_file_as_bytes(table);

	// The mark was deleted by hand and another bake began: this one stops and leaves everything to it.
	result = bake_with(0.08, +[](int, int) -> bool {
		take_over();
		return true;
	});
	CHECK(result->get_error() == ERR_BUSY);
	CHECK(FileAccess::exists(mark.path_join("bake_another")));
	CHECK(FileAccess::get_file_as_bytes(table) == second);
	// However old its mark is, it stays the owner. The message says since when, and what to delete after a crash.
	const String owner = mark.path_join("bake_another");
	std::error_code failure;
	std::filesystem::last_write_time(owner.utf8().get_data(), std::filesystem::file_time_type::clock::now() - std::chrono::hours(48), failure);
	const int64_t since = FileAccess::get_modified_time(owner);
	CHECK(since < int64_t(OS::get_singleton()->get_unix_time()) - 47 * 3600);
	write(".bake/of_another.txt", "x");
	result = bake_with(0.08, count);
	CHECK(result->get_error() == ERR_BUSY);
	CHECK(result->get_error_message().contains(mark));
	CHECK(result->get_error_message().contains(Time::get_singleton()->get_datetime_string_from_unix_time(since + OS::get_singleton()->get_time_zone_info().bias * 60, true)));
	CHECK(FileAccess::exists(owner));
	CHECK(FileAccess::exists(paged.directory.path_join(".bake/of_another.txt")));
	CHECK(FileAccess::get_file_as_bytes(table) == second);
	// Once the user has deleted the mark, the bake runs.
	DirAccess::remove_absolute(paged.directory.path_join(".bake/of_another.txt"));
	DirAccess::remove_absolute(owner);
	DirAccess::remove_absolute(mark);
	CHECK(bake_with(0.08, count)->get_error() == OK);
	CHECK(!DirAccess::dir_exists_absolute(mark));
	// A crash can leave an empty mark. It has no owner.
	DirAccess::make_dir_absolute(mark);
	CHECK(bake_with(0.1, count)->get_error() == OK);
	CHECK(!DirAccess::dir_exists_absolute(mark));

	// Cancelled after another bake began: the staging folder is that of the other one and stays.
	result = bake_with(0.08, +[](int, int) -> bool {
		take_over();
		write(".bake/collision.res", ""); // What a bake in progress can look like.
		return false;
	});
	CHECK(result->get_error() == ERR_SKIP);
	CHECK(FileAccess::exists(paged.directory.path_join(".bake/collision.res")));
	CHECK(FileAccess::exists(mark.path_join("bake_another")));
	DirAccess::remove_absolute(mark.path_join("bake_another"));
	DirAccess::remove_absolute(mark);
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] Of two world bakes that start together, one gets the folder") {
	Vector<Gaussian> splats;
	for (int i = 0; i < 40; i++) {
		for (int j = 0; j < 40; j++) {
			splats.push_back(make_flat_splat(Vector3(i, 0, j) / 16.0, Vector3(0, 1, 0), 0.06));
		}
	}
	PagedWorld paged(splats);
	if (!paged.failure.is_empty()) {
		FAIL(paged.failure);
		return;
	}
	struct Race {
		PagedWorld *paged = nullptr;
		String directory;
		SafeNumeric<int> ready, entered, finished;
		uint64_t entry_usec[2] = {};
		Error errors[2] = { ERR_BUG, ERR_BUG };
		static bool wait_for_other(int p_done, int, uint64_t p_race) { // The one inside stays there until the other is in too, or refused.
			Race *race = reinterpret_cast<Race *>(p_race);
			if (p_done == 0) {
				const uint64_t now = OS::get_singleton()->get_ticks_usec();
				race->entry_usec[MIN(race->entered.postincrement(), 1)] = now;
				for (int i = 0; i < 10000 && race->entered.get() < 2 && race->finished.get() < 1; i++) {
					OS::get_singleton()->delay_usec(1000);
				}
			}
			return true;
		}
		struct Side {
			Race *race = nullptr;
			int index = 0;
		};
		static void run(void *p_side) {
			const Side *side = static_cast<Side *>(p_side);
			Race *race = side->race;
			const Callable progress = callable_mp_static(&Race::wait_for_other).bind(uint64_t(reinterpret_cast<uintptr_t>(race)));
			race->ready.increment();
			while (race->ready.get() < 2) {
			}
			race->errors[side->index] = GaussianSplatCollisionBaker::bake_world(race->paged->world, race->directory, make_settings(), progress)->get_error();
			race->finished.increment();
		}
	};
	// Rounds without a mark, and with an empty one that both want to replace.
	constexpr int ROUNDS = 60, EMPTY = 30;
	const auto folder_of = [&paged](int p_round) { return paged.directory.path_join(itos(p_round)); };
	DirAccess::make_dir_absolute(paged.directory);
	for (int round = 0; round < ROUNDS; round++) {
		DirAccess::make_dir_absolute(folder_of(round));
		if (round < EMPTY) {
			DirAccess::make_dir_absolute(folder_of(round).path_join(".bake_running"));
		}
	}
	int both_inside = 0, not_one_winner = 0, damaged = 0;
	for (int round = 0; round < ROUNDS; round++) {
		Race race;
		race.paged = &paged;
		race.directory = folder_of(round);
		Race::Side sides[2] = { { &race, 0 }, { &race, 1 } };
		Thread threads[2];
		for (int i = 0; i < 2; i++) {
			threads[i].start(&Race::run, &sides[i]);
		}
		for (Thread &thread : threads) {
			thread.wait_to_finish();
		}
		if (race.entered.get() > 1) {
			both_inside++;
			MESSAGE("both inside in round ", round, ", the second ", (race.entry_usec[1] - race.entry_usec[0]) / 1000, " ms after the first");
		}
		not_one_winner += !((race.errors[0] == OK && race.errors[1] == ERR_BUSY) || (race.errors[0] == ERR_BUSY && race.errors[1] == OK));
		// Whole: the table and every tile load, and nothing is left over.
		const Ref<GaussianSplatCollisionWorld> table = ResourceLoader::load(race.directory.path_join(GaussianSplatCollisionWorld::FILE_NAME), "", ResourceFormatLoader::CACHE_MODE_IGNORE);
		bool whole = table.is_valid() && table->get_tile_count() > 0 && DirAccess::get_files_at(race.directory).size() == table->get_tile_count() + 1;
		const Ref<DirAccess> dir = DirAccess::open(race.directory);
		dir->set_include_hidden(true);
		whole = whole && dir->get_directories().is_empty();
		for (const String &file : DirAccess::get_files_at(race.directory)) {
			const Ref<GaussianSplatCollisionTile> tile = file == GaussianSplatCollisionWorld::FILE_NAME ? Ref<GaussianSplatCollisionTile>() : Ref<GaussianSplatCollisionTile>(ResourceLoader::load(race.directory.path_join(file), "", ResourceFormatLoader::CACHE_MODE_IGNORE));
			whole = whole && (file == GaussianSplatCollisionWorld::FILE_NAME || (tile.is_valid() && tile->get_bake_key() == table->get_bake_key()));
		}
		damaged += !whole;
	}
	CHECK(both_inside == 0);
	CHECK(not_one_winner == 0);
	CHECK(damaged == 0);
	const Ref<DirAccess> cleaner = DirAccess::open(paged.directory);
	if (cleaner.is_valid()) {
		cleaner->set_include_hidden(true);
		cleaner->erase_contents_recursive();
	}
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] A second world bake updates the table that a scene holds") {
	Vector<Gaussian> splats;
	for (int i = 0; i < 40; i++) {
		for (int j = 0; j < 40; j++) {
			splats.push_back(make_flat_splat(Vector3(1 + i * 0.06, 3, 1 + j * 0.06), Vector3(0, 1, 0), 0.06));
		}
	}
	PagedWorld paged(splats);
	if (!paged.failure.is_empty()) {
		FAIL(paged.failure);
		return;
	}
	const String table = paged.directory.path_join(GaussianSplatCollisionWorld::FILE_NAME);
	if (bake(paged, 0.1).is_null()) {
		return;
	}
	const Ref<GaussianSplatCollisionWorld> held = ResourceLoader::load(table);
	CHECK(held.is_valid());
	if (held.is_null()) {
		return;
	}
	const int64_t first_key = held->get_bake_key();
	CHECK(first_key != 0);
	const Ref<GaussianSplatCollisionSettings> settings = make_settings();
	settings->set_voxel_size(0.05);
	const Ref<GaussianSplatCollisionResult> result = GaussianSplatCollisionBaker::bake_world(paged.world, paged.directory, settings);
	CHECK_MESSAGE(result->get_error() == OK, result->get_error_message());
	// Without its path, the next save would write the old table into the scene.
	CHECK(held->get_path() == table);
	CHECK(held->get_bake_key() != first_key);
	CHECK(Math::is_equal_approx(held->get_voxel_size(), real_t(0.05)));
	CHECK(result->get_collision_world() == held);
	const Ref<GaussianSplatCollisionWorld> on_disk = ResourceLoader::load(table, "", ResourceFormatLoader::CACHE_MODE_IGNORE);
	CHECK(on_disk.is_valid());
	if (on_disk.is_valid()) {
		CHECK(on_disk->get_bake_key() == held->get_bake_key());
		CHECK(on_disk->get_tiles() == held->get_tiles());
	}
	CHECK(held->is_usable());
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] Collision still matches a world that was loaded into memory") {
	Vector<Gaussian> splats;
	for (int i = 0; i < 40; i++) {
		for (int j = 0; j < 40; j++) {
			splats.push_back(make_flat_splat(Vector3(1 + i * 0.06, 3, 1 + j * 0.06), Vector3(0, 1, 0), 0.06));
		}
	}
	PagedWorld paged(splats);
	splats.resize(splats.size() - 40);
	PagedWorld other(splats);
	if (!paged.failure.is_empty() || !other.failure.is_empty()) {
		FAIL((paged.failure + other.failure));
		return;
	}
	const Ref<GaussianSplatCollisionWorld> baked = bake(paged, 0.1);
	if (baked.is_null()) {
		return;
	}
	CHECK(baked->matches(paged.world));
	CHECK(!baked->matches(other.world));
	paged.world->set_path_cache(paged.path); // As ResourceLoader does.
	String reason;
	CHECK(paged.world->materialize_paged_resident(uint64_t(1) << 32, reason) == OK);
	CHECK(!paged.world->has_hlod_paged_source());
	CHECK(baked->matches(paged.world)); // What GaussianSplatWorld3D does when it leaves the HLOD route.

	// The file was replaced by another world, or the world got other content: no match.
	CHECK(DirAccess::copy_absolute(other.path, paged.path) == OK);
	CHECK(!baked->matches(paged.world));
	CHECK(!baked->matches(Ref<GaussianSplatWorld>()));
	paged.world->set_path_cache(String());
	CHECK(!baked->matches(paged.world));
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] Damaged collision files are recognised") {
	Ref<GaussianSplatCollisionTile> tile;
	tile.instantiate();
	Vector<Vector3> faces;
	const PackedVector3Array corners = { Vector3(0, 0, 0), Vector3(1, 0, 0), Vector3(0, 0, 1) };
	tile->set_vertices(corners);
	tile->set_indices({ 0, 1, 2 });
	CHECK(tile->make_faces(faces));
	CHECK(faces.size() == 3);
	for (const PackedInt32Array &indices : { PackedInt32Array({ 0, 1, 3 }), PackedInt32Array({ 0, -1, 2 }), PackedInt32Array({ 0, 1 }), PackedInt32Array() }) {
		tile->set_indices(indices);
		CHECK(!tile->make_faces(faces));
	}
	tile->set_indices({ 0, 1, 2 });
	tile->set_vertices({ Vector3(0, 0, 0), Vector3(NAN, 0, 0), Vector3(0, 0, 1) });
	CHECK(!tile->make_faces(faces));

	Ref<GaussianSplatCollisionWorld> table;
	table.instantiate();
	table->set_tile_size(8.0);
	CHECK(!table->is_usable()); // No tiles.
	table->set_tiles({ 0, 0, 0, 12 });
	table->seal();
	CHECK(!table->is_usable()); // No checksum for the file of the tile.
	table->set_file_checksums({ 1 });
	CHECK(!table->is_usable()); // Changed without a new checksum of its own.
	table->seal();
	CHECK(table->is_usable());
	for (const double size : { 0.0, -8.0, 1e-30, 1e30, double(INFINITY), double(NAN) }) {
		table->set_tile_size(size);
		table->seal();
		CHECK_MESSAGE(!table->is_usable(), size);
	}
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] A world bake warns about tiles with too many triangles, and only then") {
	struct Warnings {
		int count = 0;
		static void add(void *p_self, const char *, const char *, int, const char *p_error, const char *p_message, bool, ErrorHandlerType) {
			if ((String::utf8(p_error) + String::utf8(p_message)).contains("collision tiles have more than")) {
				static_cast<Warnings *>(p_self)->count++;
			}
		}
	};
	Vector<Gaussian> splats; // A plate of 2 x 2 m inside one tile.
	for (int i = 0; i < 40; i++) {
		for (int j = 0; j < 40; j++) {
			splats.push_back(make_flat_splat(Vector3(3 + i * 0.05, 3, 3 + j * 0.05), Vector3(0, 1, 0), 0.06));
		}
	}
	PagedWorld paged(splats);
	if (!paged.failure.is_empty()) {
		FAIL(paged.failure);
		return;
	}
	const Ref<GaussianSplatCollisionSettings> settings = make_settings();
	settings->set_max_simplify_error(0.0);
	for (const real_t voxel_size : { 0.1, 0.02 }) {
		settings->set_voxel_size(voxel_size);
		Warnings warnings;
		ErrorHandlerList handler;
		handler.errfunc = Warnings::add;
		handler.userdata = &warnings;
		add_error_handler(&handler);
		const Ref<GaussianSplatCollisionResult> result = GaussianSplatCollisionBaker::bake_world(paged.world, paged.directory, settings);
		remove_error_handler(&handler);
		CHECK_MESSAGE(result->get_error() == OK, result->get_error_message());
		if (result->get_collision_world().is_null()) {
			return;
		}
		const int64_t triangles = result->get_collision_world()->get_triangle_count();
		CHECK((triangles > 20000) == (voxel_size < 0.05));
		CHECK_MESSAGE(warnings.count == (triangles > 20000 ? 1 : 0), vformat("%d triangles", triangles));
	}
}

TEST_CASE("[GaussianSplatting][Collision][SceneTree] The collision node warns about a missing setup, and only then") {
	GaussianSplatWorld3D *world_node = memnew(GaussianSplatWorld3D);
	GaussianSplatCollision3D *node = memnew(GaussianSplatCollision3D);
	CHECK(node->get_configuration_warnings().size() == 2); // No collision_world, and no world to compare it with.
	world_node->add_child(node);
	CHECK(node->get_configuration_warnings().size() == 1);
	Ref<GaussianSplatCollisionWorld> collision_world;
	collision_world.instantiate();
	node->set_collision_world(collision_world);
	CHECK(node->get_configuration_warnings().is_empty());
	node->set_position(Vector3(1, 0, 0)); // What GaussianSplatWorld3D.bake_transform() leaves behind.
	CHECK(node->get_configuration_warnings().size() == 1);
	memdelete(world_node);
}

} // namespace TestCollisionWorld

#endif // TESTS_ENABLED || TOOLS_ENABLED
