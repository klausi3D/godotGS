#pragma once

// GaussianSplatCollisionBaker::bake_world() and GaussianSplatCollision3D. Bodies that walk on the tiles are in
// tests/runtime/test_splat_world_collision.gd.

#include "test_collision_baker.h"
#include "test_macros.h"

#include "../core/gaussian_splat_collision_voxels.h"
#include "../core/gaussian_splat_collision_world.h"
#include "../core/gaussian_splat_world.h"
#include "../io/gaussian_splat_world_io.h"
#include "../nodes/gaussian_splat_collision_3d.h"
#include "../nodes/gaussian_splat_world_3d.h"

#include "core/io/dir_access.h"
#include "core/math/face3.h"
#include "core/os/os.h"
#include "core/templates/hash_set.h"

#if defined(TESTS_ENABLED) || defined(TOOLS_ENABLED)

namespace TestCollisionWorld {

using TestCollisionBaker::add_sphere;
using TestCollisionBaker::make_flat_splat;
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
		const Ref<DirAccess> dir = DirAccess::open(directory);
		if (dir.is_valid()) {
			for (const String &file : dir->get_files()) {
				dir->remove(file);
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

// The full surface of the splats, ready for simplification.
inline void make_full_surface(const Vector<Gaussian> &p_splats, float p_max_error, gs_collision::SurfaceMesh &r_mesh) {
	gs_collision::VoxelGrid grid;
	gs_collision::Footprint footprint;
	for (const Gaussian &splat : p_splats) {
		if (footprint.setup(splat, VOXEL)) {
			footprint.add_to(grid);
		}
	}
	LocalVector<Vector3i> solid;
	gs_collision::find_solid_voxels(grid, 0.5, solid);
	gs_collision::make_surface(grid, solid, nullptr, p_max_error, r_mesh);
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

TEST_CASE("[GaussianSplatting][Collision][SceneTree] A slanted sheet has no tunnels from one side to the other") {
	RandomPCG random(29);
	for (int i = 0; i < 40; i++) {
		const Vector3 normal = Vector3(random.random(-1.0, 1.0), random.random(-1.0, 1.0), random.random(0.1, 1.0)).normalized();
		Vector<Gaussian> splats;
		TestCollisionBaker::add_sheet(splats, Vector3(0.31, -0.17, 0.43), normal, 1.0);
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
	const Ref<GaussianSplatCollisionResult> whole = GaussianSplatCollisionBaker::bake_asset(TestCollisionBaker::make_asset(splats), settings, GaussianSplatCollisionBaker::TRIMESH);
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

TEST_CASE("[GaussianSplatting][Collision][SceneTree] A world bake is repeatable, replaces the old one and reports every failure") {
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
	FileAccess::open(paged.directory.path_join("tile_99_0_0.res"), FileAccess::WRITE)->store_8(1); // Left over from a larger world.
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
	settings->set_voxel_size(0.01);
	expect(paged.world, settings, ERR_PARAMETER_RANGE_ERROR);
	settings->set_voxel_size(VOXEL);
	settings->set_min_component_size(1000);
	expect(paged.world, settings, ERR_PARAMETER_RANGE_ERROR);
	CHECK(FileAccess::exists(table));

	settings->set_min_component_size(1);
	expect(paged.world, settings, ERR_SKIP, callable_mp_static(+[](int p_done, int p_total) -> bool { return false; }));
	CHECK(!FileAccess::exists(table));
	CHECK(read_all().is_empty());

	settings->set_min_component_size(64);
	settings->set_alpha_threshold(0.99);
	for (Gaussian &g : splats) {
		g.opacity = 0.05f;
	}
	PagedWorld haze(splats);
	expect(haze.world, settings, ERR_INVALID_DATA);
	CHECK(!FileAccess::exists(table));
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
