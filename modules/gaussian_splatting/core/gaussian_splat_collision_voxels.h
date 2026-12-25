#ifndef GAUSSIAN_SPLAT_COLLISION_VOXELS_H
#define GAUSSIAN_SPLAT_COLLISION_VOXELS_H

#include "core/math/quaternion.h"
#include "core/math/vector3.h"
#include "core/math/vector3i.h"
#include "core/os/memory.h"
#include "core/templates/hash_map.h"
#include "core/templates/local_vector.h"
#include "core/templates/vector.h"

// The inner workings of GaussianSplatCollisionBaker, shared by its object and its world bake.
//
// How a bake works
//
// 1. Every splat adds its optical depth to the voxels it covers. Seen from a voxel, a splat is blurred by half a voxel
//    (KERNEL), so a flat splat cannot slip between two voxel centres.
// 2. Each voxel also collects where the splats are, not only that they are there: the blurred splat's displacement from
//    the voxel centre to the unblurred surface. The mean of these is the voxel's surface point.
// 3. A voxel is solid when its opacity reaches the threshold and its surface point lies inside it. The second condition
//    keeps the blur from thickening the surface.
// 4. Trimesh: the faces between solid and empty voxels, each corner moved to the mean surface point of the solid voxels
//    around it. This is a closed surface on the splats, not a staircase of blocks. A thin wall becomes two layers of
//    triangles, one facing each way.
//    Simplification then merges flat areas into large triangles. It moves each layer a little, so the corners first step
//    outward by at least as much (the separation). Otherwise the back of a floor would poke through its front, and in Godot Physics
//    characters get stuck on the edges of triangles that face away from them.
//    Convex: the surface points and splat centres that reach farthest in a fixed set of directions. A surface point is a
//    mean, so on its own it would cut the edges and corners of a box, and the box would rock.
//
// A world is baked in tiles. A tile's grid also holds a margin of its neighbours' voxels, so both sides of a border compute
// the same solid voxels and the same corners. The line in which the surface crosses a border is simplified on its own, from
// numbers that are equal on both sides, and then stays: the tiles fit together.
//
// Everything is measured in voxels unless it says otherwise. The grid is fixed to the origin.
namespace gs_collision {

constexpr double KERNEL = 0.5; // Blur in voxels: the standard deviation added to every axis of a splat.
constexpr double CUTOFF_SQUARED = 9.0; // Splats end at three (blurred) standard deviations.
constexpr double SURFACE_REACH = 0.6; // Half a voxel, plus a tolerance so that rounding opens no hole.
constexpr double MAX_OPACITY = 0.99; // tile_binning.glsl clamps the base opacity to it.
constexpr float MIN_DRAWN_SCALE = 1e-6f; // tile_binning.glsl, project_gaussian_2d: outside this range nothing is drawn.
constexpr float MAX_DRAWN_SCALE = 100.0f;
constexpr double DEGENERATE_AREA = 1e-4; // Twice the area, in voxel faces.
// Corners stand at least this far outside the splats. Parts about one voxel thick, such as posts, would otherwise collapse to a
// line or a sheet without a side, depending on where they lie in the grid.
constexpr float MIN_SEPARATION = 0.1f;

constexpr int MAX_SIMPLIFY_ATTEMPTS = 6;
constexpr int LOCK_CELL = 2; // Where simplification went too far, all corners in cells of this size and their neighbours stay.

constexpr int BLOCK_SHIFT = 3;
constexpr int BLOCK_SIZE = 1 << BLOCK_SHIFT;
constexpr int BLOCK_MASK = BLOCK_SIZE - 1;
constexpr int BLOCK_VOXELS = BLOCK_SIZE * BLOCK_SIZE * BLOCK_SIZE;
constexpr uint32_t MAX_BLOCKS = 1u << 17; // About 1.1 GB.
constexpr double MAX_VOXEL_VISITS = 2e9; // Minutes at most.
constexpr uint64_t MAX_SURFACE_FACES = 1u << 21; // Of voxels, before simplification: two triangles and about 150 bytes of result each.
constexpr double MAX_COORDINATE = double(1 << 24); // In voxels. Beyond it, a float cannot hold a position to a voxel's width.

struct Voxel {
	float depth = 0.0f; // Optical depth: -log(1 - opacity).
	float offset[3] = {}; // Voxel centre to surface; a depth-weighted sum first, the mean once the voxel is solid.
};

struct Block {
	Voxel voxels[BLOCK_VOXELS];
	uint8_t state[BLOCK_VOXELS] = {};
};

enum VoxelState : uint8_t {
	VOXEL_EMPTY,
	VOXEL_SOLID,
	VOXEL_VISITED, // Solid, and its component has been measured.
};

inline int block_index(const Vector3i &p_voxel) {
	return (p_voxel.x & BLOCK_MASK) | ((p_voxel.y & BLOCK_MASK) << BLOCK_SHIFT) | ((p_voxel.z & BLOCK_MASK) << (2 * BLOCK_SHIFT));
}

class VoxelGrid {
	HashMap<Vector3i, Block *> blocks;
	Vector3i last_key;
	Block *last_block = nullptr;

	static Vector3i _key(const Vector3i &p_voxel) {
		return Vector3i(p_voxel.x >> BLOCK_SHIFT, p_voxel.y >> BLOCK_SHIFT, p_voxel.z >> BLOCK_SHIFT);
	}

public:
	const HashMap<Vector3i, Block *> &get_blocks() const { return blocks; }

	Block *find(const Vector3i &p_voxel) {
		const Vector3i key = _key(p_voxel);
		if (!last_block || key != last_key) {
			Block **found = blocks.getptr(key);
			if (!found) {
				return nullptr;
			}
			last_key = key;
			last_block = *found;
		}
		return last_block;
	}

	// Null when the grid is full.
	Block *find_or_create(const Vector3i &p_voxel) {
		Block *block = find(p_voxel);
		if (!block && blocks.size() < MAX_BLOCKS) {
			block = memnew(Block);
			last_key = _key(p_voxel);
			last_block = block;
			blocks.insert(last_key, block);
		}
		return block;
	}

	bool is_solid(const Vector3i &p_voxel) {
		const Block *block = find(p_voxel);
		return block && block->state[block_index(p_voxel)] != VOXEL_EMPTY;
	}

	VoxelGrid() = default;
	VoxelGrid(const VoxelGrid &) = delete;
	VoxelGrid &operator=(const VoxelGrid &) = delete;
	~VoxelGrid() {
		for (KeyValue<Vector3i, Block *> &entry : blocks) {
			memdelete(entry.value);
		}
	}
};

// Half open: `end` is the first voxel outside.
struct VoxelBox {
	Vector3i begin;
	Vector3i end;

	bool has(const Vector3i &p_voxel) const {
		return p_voxel.x >= begin.x && p_voxel.y >= begin.y && p_voxel.z >= begin.z && p_voxel.x < end.x && p_voxel.y < end.y && p_voxel.z < end.z;
	}
};

// What a bake needs of a splat.
struct Splat {
	Vector3 position;
	Vector3 scale;
	Quaternion rotation;
	float opacity = 0.0f;
};

// One splat in voxel units, blurred.
struct Footprint {
	double center[3];
	double axes[3][3]; // axes[a] is the unit vector of the splat's axis a.
	double variance[3]; // Of the blurred splat.
	double opacity = 0.0; // Peak opacity of the blurred splat, seen along its thinnest axis.
	int thin = 0;
	int column = 0; // The grid axis closest to the thinnest one. The voxels are walked in columns along it.
	double low[3];
	double high[3];
	double column_reach = 0.0; // Half length of a column inside the splat's slab.

	// False when the renderer would not draw the splat either.
	bool setup(const Splat &p_splat, double p_voxel_size);
	bool in_range() const;
	double count_visits(const VoxelBox *p_clip = nullptr) const;
	// Only fills voxels in p_clip, if there is one. False when the grid is full.
	bool add_to(VoxelGrid &r_grid, const VoxelBox *p_clip = nullptr) const;
};

// Marks the solid voxels and lists them in grid order, so the output does not depend on the order of the hash map.
void find_solid_voxels(VoxelGrid &r_grid, double p_alpha_threshold, LocalVector<Vector3i> &r_solid);
// Empties every connected group of solid voxels that has fewer than p_min_size of them.
void remove_small_components(VoxelGrid &r_grid, uint32_t p_min_size, LocalVector<Vector3i> &r_solid);
Vector3 surface_point(VoxelGrid &r_grid, const Vector3i &p_voxel);

struct SurfaceMesh {
	LocalVector<Vector3> vertices; // Relative to `origin`.
	LocalVector<uint32_t> indices; // Clockwise seen from outside, Godot's front.
	LocalVector<uint8_t> locked; // Per vertex: 1 when it lies on the border of the tile.
	// Where a vertex comes from. Equal for both tiles at a border.
	struct Source {
		Vector3i corner;
		Vector3 offset; // From the corner.
		uint8_t side = 0; // Tells the vertices of one corner apart.
		uint8_t planes = 0; // On how many planes of the tile's box it lies.

		bool operator<(const Source &p_other) const { return corner != p_other.corner ? corner < p_other.corner : side < p_other.side; }
	};
	LocalVector<Source> sources; // Per vertex.
	Vector3i origin;
	bool is_tile = false;
};

// How many faces make_surface() will produce.
uint64_t count_surface_faces(VoxelGrid &r_grid, const LocalVector<Vector3i> &p_solid, const VoxelBox *p_tile);
// The faces between solid and empty voxels, ready for simplify_surface() with the same p_max_error. With p_tile only those of
// the voxels in it; its border is locked.
void make_surface(VoxelGrid &r_grid, const LocalVector<Vector3i> &p_solid, const VoxelBox *p_tile, float p_max_error, SurfaceMesh &r_mesh);
// Merges triangles. Neither surface has a point farther than p_max_error from the other. Returns false when that could not be
// reached within p_attempts; the surface is then left as it was. Locked vertices stay.
bool simplify_surface(SurfaceMesh &r_mesh, float p_max_error, int p_attempts = MAX_SIMPLIFY_ATTEMPTS);
// Three points per triangle, in meters and relative to the origin of the grid.
Vector<Vector3> surface_to_faces(const SurfaceMesh &p_mesh, real_t p_voxel_size);

} // namespace gs_collision

#endif // GAUSSIAN_SPLAT_COLLISION_VOXELS_H
