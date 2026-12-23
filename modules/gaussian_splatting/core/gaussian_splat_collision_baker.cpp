#include "gaussian_splat_collision_baker.h"

#include "gaussian_data.h"

#include "core/object/class_db.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "scene/resources/3d/concave_polygon_shape_3d.h"
#include "scene/resources/3d/convex_polygon_shape_3d.h"

#include <algorithm>
#include <cmath>

// How the bake works
//
// 1. Every splat adds its optical depth to the voxels it covers. Seen from a voxel, a splat is blurred by half a voxel
//    (KERNEL), so a flat splat cannot slip between two voxel centres.
// 2. Each voxel also collects where the splats are, not only that they are there: the blurred splat's displacement from
//    the voxel centre to the unblurred surface. The mean of these is the voxel's surface point.
// 3. A voxel is solid when its opacity reaches the threshold and its surface point lies inside it. The second condition
//    keeps the blur from thickening the surface.
// 4. Trimesh: the faces between solid and empty voxels, each corner moved to the mean surface point of the solid voxels
//    around it. This is a closed surface on the splats, not a staircase of blocks. A thin wall becomes two layers of
//    triangles in the same place, one facing each way.
//    Convex: the surface points and splat centres that reach farthest in a fixed set of directions. A surface point is a
//    mean, so on its own it would cut the edges and corners of a box, and the box would rock.

namespace {

constexpr double KERNEL = 0.5; // Blur in voxels: the standard deviation added to every axis of a splat.
constexpr double CUTOFF_SQUARED = 9.0; // Splats end at three (blurred) standard deviations.
constexpr double SURFACE_REACH = 0.6; // Half a voxel, plus a tolerance so that rounding opens no hole.
constexpr double MAX_OPACITY = 0.99; // tile_binning.glsl clamps the base opacity to it.
constexpr float MIN_DRAWN_SCALE = 1e-6f; // tile_binning.glsl, project_gaussian_2d: outside this range nothing is drawn.
constexpr float MAX_DRAWN_SCALE = 100.0f;
constexpr double DEGENERATE_AREA = 1e-4; // Twice the area, in voxel faces.

constexpr int BLOCK_SHIFT = 3;
constexpr int BLOCK_SIZE = 1 << BLOCK_SHIFT;
constexpr int BLOCK_MASK = BLOCK_SIZE - 1;
constexpr int BLOCK_VOXELS = BLOCK_SIZE * BLOCK_SIZE * BLOCK_SIZE;
constexpr uint32_t MAX_BLOCKS = 1u << 17; // About 1.1 GB.
constexpr double MAX_VOXEL_VISITS = 2e9; // Minutes at most.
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

int block_index(const Vector3i &p_voxel) {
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
	bool setup(const Gaussian &p_gaussian, double p_voxel_size) {
		if (!p_gaussian.position.is_finite() || !Math::is_finite(p_gaussian.opacity) || !(p_gaussian.opacity > 0.0f)) {
			return false;
		}
		for (int axis = 0; axis < 3; axis++) {
			if (!(p_gaussian.scale[axis] >= MIN_DRAWN_SCALE && p_gaussian.scale[axis] <= MAX_DRAWN_SCALE)) {
				return false;
			}
		}
		const real_t length_squared = p_gaussian.rotation.length_squared();
		if (!(length_squared >= 0.81f && length_squared <= 1.21f)) {
			return false;
		}

		const Basis basis(p_gaussian.rotation.normalized());
		thin = p_gaussian.scale[1] < p_gaussian.scale[0] ? 1 : 0;
		thin = p_gaussian.scale[2] < p_gaussian.scale[thin] ? 2 : thin;
		// The blur spreads a splat that is smaller than a voxel, so its peak drops by the share of the voxel it covers.
		// Many small splats side by side add up to the opacity of the surface they form.
		double coverage = 1.0;
		for (int a = 0; a < 3; a++) {
			const Vector3 column_vector = basis.get_column(a);
			for (int i = 0; i < 3; i++) {
				axes[a][i] = column_vector[i];
			}
			const double sigma = double(p_gaussian.scale[a]) / p_voxel_size;
			variance[a] = sigma * sigma + KERNEL * KERNEL;
			if (a != thin) {
				coverage *= sigma / std::sqrt(variance[a]);
			}
		}
		opacity = MIN(double(p_gaussian.opacity), MAX_OPACITY) * coverage;

		column = 0;
		for (int i = 0; i < 3; i++) {
			center[i] = double(p_gaussian.position[i]) / p_voxel_size;
			double extent = 0.0;
			for (int a = 0; a < 3; a++) {
				extent += axes[a][i] * axes[a][i] * variance[a];
			}
			extent = std::sqrt(CUTOFF_SQUARED * extent);
			low[i] = center[i] - extent;
			high[i] = center[i] + extent;
			if (std::abs(axes[thin][i]) > std::abs(axes[thin][column])) {
				column = i;
			}
		}
		column_reach = std::sqrt(CUTOFF_SQUARED * variance[thin]) / std::abs(axes[thin][column]);
		return true;
	}

	bool in_range() const {
		for (int i = 0; i < 3; i++) {
			if (!(low[i] > -MAX_COORDINATE && high[i] < MAX_COORDINATE)) {
				return false;
			}
		}
		return true;
	}

	double count_visits() const {
		double visits = 1.0 + MIN(2.0 * column_reach, high[column] - low[column]);
		for (int i = 0; i < 3; i++) {
			if (i != column) {
				visits *= 1.0 + high[i] - low[i];
			}
		}
		return visits;
	}

	// False when the grid is full.
	bool add_to(VoxelGrid &r_grid) const {
		const int u = (column + 1) % 3;
		const int v = (column + 2) % 3;
		// The voxels i whose centre i + 0.5 is inside [low, high].
		const int u_begin = int(std::ceil(low[u] - 0.5));
		const int u_end = int(std::floor(high[u] - 0.5));
		const int v_begin = int(std::ceil(low[v] - 0.5));
		const int v_end = int(std::floor(high[v] - 0.5));
		// The full weight reaches half a voxel to either side, so a surface is equally opaque wherever it lies in the grid.
		const double plateau = KERNEL * KERNEL;

		Vector3i voxel;
		double from_center[3];
		for (int v_index = v_begin; v_index <= v_end; v_index++) {
			voxel[v] = v_index;
			from_center[v] = v_index + 0.5 - center[v];
			for (int u_index = u_begin; u_index <= u_end; u_index++) {
				voxel[u] = u_index;
				from_center[u] = u_index + 0.5 - center[u];
				const double middle = center[column] - (axes[thin][u] * from_center[u] + axes[thin][v] * from_center[v]) / axes[thin][column];
				const int begin = int(std::ceil(MAX(middle - column_reach, low[column]) - 0.5));
				const int end = int(std::floor(MIN(middle + column_reach, high[column]) - 0.5));
				for (int index = begin; index <= end; index++) {
					voxel[column] = index;
					from_center[column] = index + 0.5 - center[column];

					double local[3];
					double exponent = 0.0;
					double distance_squared = 0.0;
					for (int a = 0; a < 3; a++) {
						local[a] = axes[a][0] * from_center[0] + axes[a][1] * from_center[1] + axes[a][2] * from_center[2];
						const double q = local[a] * local[a];
						distance_squared += q / variance[a];
						exponent += (a == thin ? MAX(q - plateau, 0.0) : q) / variance[a];
					}
					if (distance_squared > CUTOFF_SQUARED) {
						continue;
					}
					Block *block = r_grid.find_or_create(voxel);
					if (!block) {
						return false;
					}
					const double depth = -std::log1p(-opacity * std::exp(-0.5 * exponent));
					Voxel &target = block->voxels[block_index(voxel)];
					target.depth += float(depth);
					// The mean of (blur around the voxel centre) times (splat), relative to the voxel centre: a flat axis
					// moves all the way to the splat, an axis much longer than a voxel hardly moves.
					for (int i = 0; i < 3; i++) {
						double offset = 0.0;
						for (int a = 0; a < 3; a++) {
							offset -= axes[a][i] * local[a] * (KERNEL * KERNEL) / variance[a];
						}
						target.offset[i] += float(depth * offset);
					}
				}
			}
		}
		return true;
	}
};

struct VoxelOrder {
	bool operator()(const Vector3i &p_a, const Vector3i &p_b) const {
		if (p_a.z != p_b.z) {
			return p_a.z < p_b.z;
		}
		return p_a.y != p_b.y ? p_a.y < p_b.y : p_a.x < p_b.x;
	}
};

// Marks the solid voxels and lists them in grid order, so the output does not depend on the order of the hash map.
void find_solid_voxels(VoxelGrid &r_grid, double p_alpha_threshold, LocalVector<Vector3i> &r_solid) {
	const float min_depth = float(-std::log1p(-p_alpha_threshold));
	for (const KeyValue<Vector3i, Block *> &entry : r_grid.get_blocks()) {
		Block &block = *entry.value;
		const Vector3i origin = entry.key * BLOCK_SIZE;
		for (int i = 0; i < BLOCK_VOXELS; i++) {
			Voxel &voxel = block.voxels[i];
			if (!(voxel.depth >= min_depth)) {
				continue;
			}
			bool inside = true;
			for (int axis = 0; axis < 3; axis++) {
				voxel.offset[axis] /= voxel.depth;
				inside = inside && std::abs(voxel.offset[axis]) <= float(SURFACE_REACH);
			}
			if (inside) {
				block.state[i] = VOXEL_SOLID;
				r_solid.push_back(origin + Vector3i(i & BLOCK_MASK, (i >> BLOCK_SHIFT) & BLOCK_MASK, i >> (2 * BLOCK_SHIFT)));
			}
		}
	}
	std::sort(r_solid.ptr(), r_solid.ptr() + r_solid.size(), VoxelOrder());
}

// Empties every connected group of solid voxels that has fewer than p_min_size of them.
void remove_small_components(VoxelGrid &r_grid, uint32_t p_min_size, LocalVector<Vector3i> &r_solid) {
	if (p_min_size <= 1) {
		return;
	}
	LocalVector<Vector3i> component; // Also the queue.
	for (const Vector3i &seed : r_solid) {
		uint8_t &seed_state = r_grid.find(seed)->state[block_index(seed)];
		if (seed_state != VOXEL_SOLID) {
			continue;
		}
		seed_state = VOXEL_VISITED;
		component.clear();
		component.push_back(seed);
		for (uint32_t next = 0; next < component.size(); next++) {
			const Vector3i voxel = component[next];
			for (int neighbour = 0; neighbour < 27; neighbour++) {
				const Vector3i other = voxel + Vector3i(neighbour % 3 - 1, neighbour / 3 % 3 - 1, neighbour / 9 - 1);
				Block *block = r_grid.find(other);
				if (block && block->state[block_index(other)] == VOXEL_SOLID) {
					block->state[block_index(other)] = VOXEL_VISITED;
					component.push_back(other);
				}
			}
		}
		if (component.size() < p_min_size) {
			for (const Vector3i &voxel : component) {
				r_grid.find(voxel)->state[block_index(voxel)] = VOXEL_EMPTY;
			}
		}
	}
	uint32_t kept = 0;
	for (uint32_t i = 0; i < r_solid.size(); i++) {
		if (r_grid.is_solid(r_solid[i])) {
			r_solid[kept++] = r_solid[i];
		}
	}
	r_solid.resize(kept);
}

// In voxels.
Vector3 surface_point(VoxelGrid &r_grid, const Vector3i &p_voxel) {
	const float *offset = r_grid.find(p_voxel)->voxels[block_index(p_voxel)].offset;
	return Vector3(p_voxel) + Vector3(0.5f + offset[0], 0.5f + offset[1], 0.5f + offset[2]);
}

Vector3 corner_point(VoxelGrid &r_grid, const Vector3i &p_corner, HashMap<Vector3i, Vector3> &r_cache) {
	if (const Vector3 *cached = r_cache.getptr(p_corner)) {
		return *cached;
	}
	Vector3 sum;
	int count = 0;
	for (int i = 0; i < 8; i++) {
		const Vector3i voxel = p_corner - Vector3i(i & 1, (i >> 1) & 1, i >> 2);
		if (r_grid.is_solid(voxel)) {
			sum += surface_point(r_grid, voxel) - Vector3(p_corner);
			count++;
		}
	}
	const Vector3 point = Vector3(p_corner) + sum / count; // Only corners of a solid voxel are asked for.
	r_cache.insert(p_corner, point);
	return point;
}

Vector<Vector3> make_trimesh(VoxelGrid &r_grid, const LocalVector<Vector3i> &p_solid, real_t p_voxel_size) {
	LocalVector<Vector3> faces;
	HashMap<Vector3i, Vector3> corners;
	for (const Vector3i &voxel : p_solid) {
		for (int side = 0; side < 6; side++) {
			const int axis = side >> 1;
			const bool positive = side & 1;
			Vector3i normal;
			normal[axis] = positive ? 1 : -1;
			if (r_grid.is_solid(voxel + normal)) {
				continue;
			}
			Vector3i u;
			Vector3i v;
			u[(axis + 1) % 3] = 1;
			v[(axis + 2) % 3] = 1;
			if (!positive) {
				SWAP(u, v);
			}
			Vector3i base = voxel;
			base[axis] += positive ? 1 : 0;
			// Clockwise seen from outside, Godot's front.
			const Vector3 quad[4] = {
				corner_point(r_grid, base, corners),
				corner_point(r_grid, base + v, corners),
				corner_point(r_grid, base + u + v, corners),
				corner_point(r_grid, base + u, corners),
			};
			const int first = quad[0].distance_squared_to(quad[2]) <= quad[1].distance_squared_to(quad[3]) ? 0 : 1;
			for (int triangle = 0; triangle < 2; triangle++) {
				const Vector3 &a = quad[first];
				const Vector3 &b = quad[first + 1 + triangle];
				const Vector3 &c = quad[(first + 2 + triangle) % 4];
				if ((b - a).cross(c - a).length_squared() <= DEGENERATE_AREA * DEGENERATE_AREA) {
					continue;
				}
				faces.push_back(a * p_voxel_size);
				faces.push_back(b * p_voxel_size);
				faces.push_back(c * p_voxel_size);
			}
		}
	}
	return Vector<Vector3>(faces);
}

Vector<Vector3> make_convex(VoxelGrid &r_grid, const LocalVector<Vector3i> &p_solid, const Ref<GaussianData> &p_data, real_t p_voxel_size) {
	LocalVector<Vector3> points;
	points.reserve(p_solid.size());
	for (const Vector3i &voxel : p_solid) {
		points.push_back(surface_point(r_grid, voxel));
	}
	const Gaussian *gaussians = p_data->get_gaussians();
	Footprint footprint;
	for (int i = 0; i < p_data->get_count(); i++) {
		if (!footprint.setup(gaussians[i], p_voxel_size)) {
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

void GaussianSplatCollisionSettings::_bind_methods() {
	ClassDB::bind_method(D_METHOD("set_voxel_size", "size"), &GaussianSplatCollisionSettings::set_voxel_size);
	ClassDB::bind_method(D_METHOD("get_voxel_size"), &GaussianSplatCollisionSettings::get_voxel_size);
	ClassDB::bind_method(D_METHOD("set_alpha_threshold", "threshold"), &GaussianSplatCollisionSettings::set_alpha_threshold);
	ClassDB::bind_method(D_METHOD("get_alpha_threshold"), &GaussianSplatCollisionSettings::get_alpha_threshold);
	ClassDB::bind_method(D_METHOD("set_min_component_size", "voxels"), &GaussianSplatCollisionSettings::set_min_component_size);
	ClassDB::bind_method(D_METHOD("get_min_component_size"), &GaussianSplatCollisionSettings::get_min_component_size);

	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "voxel_size", PROPERTY_HINT_RANGE, "0.001,1,0.001,or_greater,suffix:m"), "set_voxel_size", "get_voxel_size");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "alpha_threshold", PROPERTY_HINT_RANGE, "0.01,0.99,0.01"), "set_alpha_threshold", "get_alpha_threshold");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "min_component_size", PROPERTY_HINT_RANGE, "1,1000,1,or_greater"), "set_min_component_size", "get_min_component_size");
}

void GaussianSplatCollisionResult::_bind_methods() {
	ClassDB::bind_method(D_METHOD("get_error"), &GaussianSplatCollisionResult::get_error);
	ClassDB::bind_method(D_METHOD("get_error_message"), &GaussianSplatCollisionResult::get_error_message);
	ClassDB::bind_method(D_METHOD("get_shape"), &GaussianSplatCollisionResult::get_shape);

	const uint32_t usage = PROPERTY_USAGE_READ_ONLY;
	ADD_PROPERTY(PropertyInfo(Variant::INT, "error", PROPERTY_HINT_NONE, "", usage), "", "get_error");
	ADD_PROPERTY(PropertyInfo(Variant::STRING, "error_message", PROPERTY_HINT_NONE, "", usage), "", "get_error_message");
	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "shape", PROPERTY_HINT_RESOURCE_TYPE, "Shape3D", usage), "", "get_shape");
}

void GaussianSplatCollisionBaker::_bind_methods() {
	ClassDB::bind_static_method("GaussianSplatCollisionBaker", D_METHOD("bake_asset", "asset", "settings", "kind"), &GaussianSplatCollisionBaker::bake_asset);

	BIND_ENUM_CONSTANT(TRIMESH);
	BIND_ENUM_CONSTANT(CONVEX);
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
	if (p_kind != TRIMESH && p_kind != CONVEX) {
		return fail(ERR_INVALID_PARAMETER, vformat("%d is not a GaussianSplatCollisionBaker.Kind.", int(p_kind)));
	}
	if (!p_asset->is_loaded()) {
		return fail(ERR_INVALID_DATA, "The asset has no splats.");
	}
	// A copy of the asset's own splats. Unlike get_gaussian_data() it does not seal the asset.
	Ref<GaussianData> data;
	if (!p_asset->populate_gaussian_data(data)) {
		return fail(ERR_INVALID_DATA, "The asset's splats could not be read.");
	}

	const real_t voxel_size = p_settings->get_voxel_size();
	const String advice = vformat(" Increase voxel_size (%s m) or remove stray splats that are very large or far away.", String::num(voxel_size));
	const Gaussian *gaussians = data->get_gaussians();
	const int count = data->get_count();
	uint32_t drawn = 0;
	double visits = 0.0;
	Footprint footprint;
	for (int i = 0; i < count; i++) {
		if (footprint.setup(gaussians[i], voxel_size)) {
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
		if (footprint.setup(gaussians[i], voxel_size) && !footprint.add_to(grid)) {
			return fail(ERR_OUT_OF_MEMORY, "The splats cover too many voxels." + advice);
		}
	}

	LocalVector<Vector3i> solid;
	find_solid_voxels(grid, p_settings->get_alpha_threshold(), solid);
	if (solid.is_empty()) {
		return fail(ERR_INVALID_DATA, vformat("No voxel reaches alpha_threshold (%s). Lower it, or increase voxel_size.",
				String::num(p_settings->get_alpha_threshold())));
	}
	remove_small_components(grid, uint32_t(p_settings->get_min_component_size()), solid);
	if (solid.is_empty()) {
		return fail(ERR_INVALID_DATA, vformat("Every connected part has fewer voxels than min_component_size (%d). Lower it, or decrease voxel_size.",
				p_settings->get_min_component_size()));
	}

	if (p_kind == TRIMESH) {
		const Vector<Vector3> faces = make_trimesh(grid, solid, voxel_size);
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
		shape->set_points(make_convex(grid, solid, data, voxel_size));
		result->shape = shape;
	}
	result->error = OK;
	return result;
}
