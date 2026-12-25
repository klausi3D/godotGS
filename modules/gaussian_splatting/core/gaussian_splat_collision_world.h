#ifndef GAUSSIAN_SPLAT_COLLISION_WORLD_H
#define GAUSSIAN_SPLAT_COLLISION_WORLD_H

#include "core/io/resource.h"
#include "core/math/aabb.h"
#include "core/math/vector3i.h"
#include "core/templates/hash_map.h"

class GaussianSplatWorld;

// One cell of a world's collision: an indexed triangle mesh relative to the cell's corner. Written by
// GaussianSplatCollisionBaker::bake_world(), read by GaussianSplatCollision3D on a worker thread.
class GaussianSplatCollisionTile : public Resource {
	GDCLASS(GaussianSplatCollisionTile, Resource);

	int format_version = 0; // Zero in a file that does not say.
	int64_t bake_key = 0; // Equal in all files of one bake.
	Vector3i coordinates;
	PackedVector3Array vertices;
	PackedInt32Array indices;

protected:
	static void _bind_methods();

public:
	static constexpr int FORMAT_VERSION = 2; // Of tiles and table of contents. Raise it when older files must not be read.

	void set_format_version(int p_version) { format_version = p_version; }
	int get_format_version() const { return format_version; }
	void set_bake_key(int64_t p_key) { bake_key = p_key; }
	int64_t get_bake_key() const { return bake_key; }
	void set_coordinates(const Vector3i &p_coordinates) { coordinates = p_coordinates; }
	Vector3i get_coordinates() const { return coordinates; }
	void set_vertices(const PackedVector3Array &p_vertices) { vertices = p_vertices; }
	PackedVector3Array get_vertices() const { return vertices; }
	void set_indices(const PackedInt32Array &p_indices) { indices = p_indices; }
	PackedInt32Array get_indices() const { return indices; }

	// Three points per triangle. False when the mesh is damaged.
	bool make_faces(Vector<Vector3> &r_faces) const;
};

// The table of contents of a baked world: which tiles exist, and which world they were baked from. The tiles lie in the same
// folder. A cell that is not listed holds no surface; a listed tile whose file is missing is an error.
class GaussianSplatCollisionWorld : public Resource {
	GDCLASS(GaussianSplatCollisionWorld, Resource);

	int format_version = 0;
	int64_t content_generation = 0; // Of the V4 package.
	int64_t bake_key = 0;
	real_t voxel_size = 0.0;
	real_t tile_size = 0.0; // A whole number of voxels.
	PackedInt32Array tiles; // x, y, z, triangle count per tile.
	PackedInt64Array file_checksums; // Of the tile files, in the order of `tiles`.
	int64_t checksum = 0; // Of everything above.
	HashMap<Vector3i, int> triangle_counts; // From `tiles`.
	HashMap<Vector3i, int> places; // In `file_checksums`, from `tiles`.

	int64_t _make_checksum() const;

protected:
	static void _bind_methods();

public:
	static constexpr const char *FILE_NAME = "collision.res";
	static String tile_file_name(const Vector3i &p_coordinates);
	static bool is_tile_file_name(const String &p_name); // Exactly what tile_file_name() makes, nothing like it.

	void set_format_version(int p_version) { format_version = p_version; }
	int get_format_version() const { return format_version; }
	void set_content_generation(int64_t p_generation) { content_generation = p_generation; }
	int64_t get_content_generation() const { return content_generation; }
	void set_bake_key(int64_t p_key) { bake_key = p_key; }
	int64_t get_bake_key() const { return bake_key; }
	void set_voxel_size(real_t p_size) { voxel_size = p_size; }
	real_t get_voxel_size() const { return voxel_size; }
	void set_tile_size(real_t p_size) { tile_size = p_size; }
	real_t get_tile_size() const { return tile_size; }
	void set_tiles(const PackedInt32Array &p_tiles);
	PackedInt32Array get_tiles() const { return tiles; }
	void set_file_checksums(const PackedInt64Array &p_checksums) { file_checksums = p_checksums; }
	PackedInt64Array get_file_checksums() const { return file_checksums; }
	void set_checksum(int64_t p_checksum) { checksum = p_checksum; }
	int64_t get_checksum() const { return checksum; }
	void seal() { checksum = _make_checksum(); } // After the last change of a table that is made here.

	// Godot loads a compressed file whose end is missing without noticing, and may crash on what it finds in memory instead. So
	// the bytes of a tile are compared before it is loaded. 0 if the file cannot be read.
	static int64_t make_file_checksum(const String &p_path);
	int64_t get_file_checksum(const Vector3i &p_coordinates) const;

	// Whether the numbers make sense. The file may be damaged or made by hand.
	bool is_usable() const;
	const HashMap<Vector3i, int> &get_triangle_counts() const { return triangle_counts; }
	bool has_tile(const Vector3i &p_coordinates) const { return triangle_counts.has(p_coordinates); }
	int get_tile_count() const { return triangle_counts.size(); }
	int64_t get_triangle_count() const;
	Vector3i tile_at(const Vector3 &p_position) const { return Vector3i((p_position / tile_size).floor()); }
	Vector3 tile_origin(const Vector3i &p_coordinates) const { return Vector3(p_coordinates) * tile_size; }
	String get_tile_path(const Vector3i &p_coordinates) const;

	// Whether the tiles were baked from exactly this content of the world. For a world that was loaded into memory this reads
	// the index of its file, so do not call it in every frame.
	bool matches(const Ref<GaussianSplatWorld> &p_world) const;
};

#endif // GAUSSIAN_SPLAT_COLLISION_WORLD_H
