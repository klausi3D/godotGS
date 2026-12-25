#include "gaussian_splat_collision_voxels.h"

#include "core/math/aabb.h"
#include "core/math/face3.h"
#include "core/math/plane.h"
#include "core/templates/hash_set.h"
#include "scene/resources/surface_tool.h"

#include <algorithm>
#include <cmath>

namespace gs_collision {

bool Footprint::setup(const Splat &p_splat, double p_voxel_size) {
	if (!p_splat.position.is_finite() || !Math::is_finite(p_splat.opacity) || !(p_splat.opacity > 0.0f)) {
		return false;
	}
	for (int axis = 0; axis < 3; axis++) {
		if (!(p_splat.scale[axis] >= MIN_DRAWN_SCALE && p_splat.scale[axis] <= MAX_DRAWN_SCALE)) {
			return false;
		}
	}
	const real_t length_squared = p_splat.rotation.length_squared();
	if (!(length_squared >= 0.81f && length_squared <= 1.21f)) {
		return false;
	}

	const Basis basis(p_splat.rotation.normalized());
	thin = p_splat.scale[1] < p_splat.scale[0] ? 1 : 0;
	thin = p_splat.scale[2] < p_splat.scale[thin] ? 2 : thin;
	// The blur spreads a splat that is smaller than a voxel, so its peak drops by the share of the voxel it covers.
	// Many small splats side by side add up to the opacity of the surface they form.
	double coverage = 1.0;
	for (int a = 0; a < 3; a++) {
		const Vector3 column_vector = basis.get_column(a);
		for (int i = 0; i < 3; i++) {
			axes[a][i] = column_vector[i];
		}
		const double sigma = double(p_splat.scale[a]) / p_voxel_size;
		variance[a] = sigma * sigma + KERNEL * KERNEL;
		if (a != thin) {
			coverage *= sigma / std::sqrt(variance[a]);
		}
	}
	opacity = MIN(double(p_splat.opacity), MAX_OPACITY) * coverage;

	column = 0;
	for (int i = 0; i < 3; i++) {
		center[i] = double(p_splat.position[i]) / p_voxel_size;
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

bool Footprint::in_range() const {
	for (int i = 0; i < 3; i++) {
		if (!(low[i] > -MAX_COORDINATE && high[i] < MAX_COORDINATE)) {
			return false;
		}
	}
	return true;
}

double Footprint::count_visits(const VoxelBox *p_clip) const {
	double visits = 1.0;
	for (int i = 0; i < 3; i++) {
		const double from = p_clip ? MAX(low[i], double(p_clip->begin[i])) : low[i];
		const double to = p_clip ? MIN(high[i], double(p_clip->end[i])) : high[i];
		if (to < from) {
			return 0.0;
		}
		visits *= 1.0 + (i == column ? MIN(2.0 * column_reach, to - from) : to - from);
	}
	return visits;
}

bool Footprint::add_to(VoxelGrid &r_grid, const VoxelBox *p_clip) const {
	const int u = (column + 1) % 3;
	const int v = (column + 2) % 3;
	// The voxels i whose centre i + 0.5 is inside [low, high].
	int first[3];
	int last[3];
	for (int i = 0; i < 3; i++) {
		first[i] = int(std::ceil(low[i] - 0.5));
		last[i] = int(std::floor(high[i] - 0.5));
		if (p_clip) {
			first[i] = MAX(first[i], p_clip->begin[i]);
			last[i] = MIN(last[i], p_clip->end[i] - 1);
		}
	}
	// The full weight reaches half a voxel to either side, so a surface is equally opaque wherever it lies in the grid.
	const double plateau = KERNEL * KERNEL;

	Vector3i voxel;
	double from_center[3];
	for (int v_index = first[v]; v_index <= last[v]; v_index++) {
		voxel[v] = v_index;
		from_center[v] = v_index + 0.5 - center[v];
		for (int u_index = first[u]; u_index <= last[u]; u_index++) {
			voxel[u] = u_index;
			from_center[u] = u_index + 0.5 - center[u];
			const double middle = center[column] - (axes[thin][u] * from_center[u] + axes[thin][v] * from_center[v]) / axes[thin][column];
			const int begin = int(std::ceil(MAX(middle - column_reach, first[column] + 0.5) - 0.5));
			const int end = int(std::floor(MIN(middle + column_reach, last[column] + 0.5) - 0.5));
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

namespace {

struct VoxelOrder {
	bool operator()(const Vector3i &p_a, const Vector3i &p_b) const {
		if (p_a.z != p_b.z) {
			return p_a.z < p_b.z;
		}
		return p_a.y != p_b.y ? p_a.y < p_b.y : p_a.x < p_b.x;
	}
};

} // namespace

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

Vector3 surface_point(VoxelGrid &r_grid, const Vector3i &p_voxel) {
	const float *offset = r_grid.find(p_voxel)->voxels[block_index(p_voxel)].offset;
	return Vector3(p_voxel) + Vector3(0.5f + offset[0], 0.5f + offset[1], 0.5f + offset[2]);
}

namespace {

// The vertices at one voxel corner, by the octant of the empty voxel whose face asks. The two sides of a thin slope meet at
// corners where solid voxels only touch diagonally. They get a vertex each: with a shared one, the two layers would be a
// single tangled surface, and simplification would tear holes into it.
struct Corner {
	uint32_t vertices[8];
};

const Corner &corner_vertices(VoxelGrid &r_grid, const Vector3i &p_corner, const VoxelBox *p_tile, float p_separation, HashMap<Vector3i, Corner> &r_known, SurfaceMesh &r_mesh) {
	if (const Corner *known = r_known.getptr(p_corner)) {
		return *known;
	}
	// Octant i is the voxel on the positive side of every axis whose bit is set.
	Vector3 sum;
	int count = 0;
	bool empty[8];
	for (int i = 0; i < 8; i++) {
		const Vector3i voxel = p_corner + Vector3i(i & 1, (i >> 1) & 1, i >> 2) - Vector3i(1, 1, 1);
		empty[i] = !r_grid.is_solid(voxel);
		if (!empty[i]) {
			sum += surface_point(r_grid, voxel) - Vector3(p_corner);
			count++;
		}
	}
	int planes = 0;
	for (int axis = 0; p_tile && axis < 3; axis++) {
		planes += p_corner[axis] == p_tile->begin[axis] || p_corner[axis] == p_tile->end[axis] ? 1 : 0;
	}
	const Vector3 offset = sum / MAX(count, 1);
	Corner corner;
	for (uint32_t &vertex : corner.vertices) {
		vertex = UINT32_MAX;
	}
	for (int seed = 0; seed < 8; seed++) {
		if (!empty[seed] || corner.vertices[seed] != UINT32_MAX) {
			continue;
		}
		// All empty octants that connect to this one through faces.
		const uint32_t vertex = r_mesh.vertices.size();
		Vector3 outward;
		int queue[8] = { seed };
		int queued = 1;
		corner.vertices[seed] = vertex;
		for (int next = 0; next < queued; next++) {
			const int octant = queue[next];
			outward += Vector3(octant & 1, (octant >> 1) & 1, octant >> 2) - Vector3(0.5, 0.5, 0.5);
			for (int axis = 0; axis < 3; axis++) {
				const int neighbour = octant ^ (1 << axis);
				if (empty[neighbour] && corner.vertices[neighbour] == UINT32_MAX) {
					corner.vertices[neighbour] = vertex;
					queue[queued++] = neighbour;
				}
			}
		}
		SurfaceMesh::Source source;
		source.corner = p_corner;
		source.offset = offset + outward.normalized() * p_separation;
		source.side = seed;
		source.planes = planes;
		r_mesh.sources.push_back(source);
		r_mesh.vertices.push_back(Vector3(p_corner - r_mesh.origin) + source.offset);
		r_mesh.locked.push_back(source.planes > 0 ? 1 : 0);
	}
	return r_known.insert(p_corner, corner)->value;
}

} // namespace

uint64_t count_surface_faces(VoxelGrid &r_grid, const LocalVector<Vector3i> &p_solid, const VoxelBox *p_tile) {
	uint64_t faces = 0;
	for (const Vector3i &voxel : p_solid) {
		if (p_tile && !p_tile->has(voxel)) {
			continue;
		}
		for (int side = 0; side < 6; side++) {
			Vector3i normal;
			normal[side >> 1] = side & 1 ? 1 : -1;
			faces += r_grid.is_solid(voxel + normal) ? 0 : 1;
		}
	}
	return faces;
}

void make_surface(VoxelGrid &r_grid, const LocalVector<Vector3i> &p_solid, const VoxelBox *p_tile, float p_max_error, SurfaceMesh &r_mesh) {
	const float separation = MAX(p_max_error, MIN_SEPARATION);
	r_mesh.is_tile = p_tile != nullptr;
	HashMap<Vector3i, Corner> known;
	for (const Vector3i &voxel : p_solid) {
		if (p_tile && !p_tile->has(voxel)) {
			continue;
		}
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
			const Vector3i outside = voxel + normal;
			const Vector3i corners[4] = { base, base + v, base + u + v, base + u };
			uint32_t quad[4];
			for (int i = 0; i < 4; i++) {
				const Vector3i octant = outside - corners[i] + Vector3i(1, 1, 1);
				quad[i] = corner_vertices(r_grid, corners[i], p_tile, separation, known, r_mesh).vertices[octant.x | (octant.y << 1) | (octant.z << 2)];
			}
			const real_t diagonal_02 = r_mesh.vertices[quad[0]].distance_squared_to(r_mesh.vertices[quad[2]]);
			const real_t diagonal_13 = r_mesh.vertices[quad[1]].distance_squared_to(r_mesh.vertices[quad[3]]);
			const int first = diagonal_02 <= diagonal_13 ? 0 : 1;
			for (int triangle = 0; triangle < 2; triangle++) {
				r_mesh.indices.push_back(quad[first]);
				r_mesh.indices.push_back(quad[first + 1 + triangle]);
				r_mesh.indices.push_back(quad[(first + 2 + triangle) % 4]);
			}
		}
	}
}

namespace {

// Thins out the lines in which a tile's surface crosses its border. Every decision uses only what both tiles have in
// common, in the same order and the same arithmetic, so both keep the same points.
class BorderSimplifier {
	static constexpr int MAX_RUN = 16; // Longest edge in voxels. The triangles behind it are stretched by as much.

	SurfaceMesh &mesh;
	const double max_error;
	HashMap<uint32_t, LocalVector<uint32_t>> neighbours; // Along the border.
	HashSet<uint32_t> visited;
	HashMap<uint32_t, uint32_t> replacement;
	LocalVector<uint32_t> line;
	LocalVector<bool> kept;

	bool _is_end(uint32_t p_vertex) const { return mesh.sources[p_vertex].planes != 1 || neighbours.getptr(p_vertex)->size() != 2; }

	double _distance(uint32_t p_point, uint32_t p_from, uint32_t p_to) const {
		double to[3];
		double point[3];
		double length_squared = 0.0;
		double along = 0.0;
		const SurfaceMesh::Source &origin = mesh.sources[p_from];
		for (int axis = 0; axis < 3; axis++) {
			const auto relative = [&](uint32_t p_vertex) {
				const SurfaceMesh::Source &source = mesh.sources[p_vertex];
				return double(source.corner[axis] - origin.corner[axis]) + double(source.offset[axis]) - double(origin.offset[axis]);
			};
			to[axis] = relative(p_to);
			point[axis] = relative(p_point);
			length_squared += to[axis] * to[axis];
			along += to[axis] * point[axis];
		}
		const double fraction = length_squared > 0.0 ? CLAMP(along / length_squared, 0.0, 1.0) : 0.0;
		double distance_squared = 0.0;
		for (int axis = 0; axis < 3; axis++) {
			const double difference = point[axis] - to[axis] * fraction;
			distance_squared += difference * difference;
		}
		return std::sqrt(distance_squared);
	}

	void _split(uint32_t p_first, uint32_t p_last) {
		if (p_last - p_first < 2) {
			return;
		}
		uint32_t farthest = (p_first + p_last) / 2;
		double largest = 0.0;
		for (uint32_t i = p_first + 1; i < p_last; i++) {
			const double distance = _distance(line[i], line[p_first], line[p_last]);
			if (distance > largest) {
				largest = distance;
				farthest = i;
			}
		}
		if (largest <= max_error) {
			if (p_last - p_first <= MAX_RUN) {
				return;
			}
			farthest = (p_first + p_last) / 2;
		}
		kept[farthest] = true;
		_split(p_first, farthest);
		_split(farthest, p_last);
	}

	// Follows the line from p_start until it ends or closes.
	void _follow(uint32_t p_start, uint32_t p_next) {
		line.clear();
		line.push_back(p_start);
		uint32_t previous = p_start;
		uint32_t current = p_next;
		while (current != p_start && !_is_end(current)) {
			visited.insert(current);
			line.push_back(current);
			const LocalVector<uint32_t> &around = *neighbours.getptr(current);
			const uint32_t next = around[0] == previous ? around[1] : around[0];
			previous = current;
			current = next;
		}
		line.push_back(current);
		// The same direction in both tiles.
		const uint32_t count = line.size();
		const bool closed = line[0] == line[count - 1];
		if (mesh.sources[line[closed ? count - 2 : count - 1]] < mesh.sources[line[closed ? 1 : 0]]) {
			for (uint32_t i = 0; i < count / 2; i++) {
				SWAP(line[i], line[count - 1 - i]);
			}
		}
		kept.clear();
		kept.resize(count);
		for (uint32_t i = 0; i < count; i++) {
			kept[i] = i == 0 || i == count - 1;
		}
		_split(0, count - 1);
		uint32_t before = 0;
		for (uint32_t i = 1; i < count; i++) {
			if (!kept[i]) {
				continue;
			}
			for (uint32_t j = before + 1; j < i; j++) {
				replacement.insert(line[j], j - before <= i - j ? line[before] : line[i]);
			}
			before = i;
		}
	}

	void _replace(LocalVector<uint32_t> &r_indices) const {
		uint32_t size = 0;
		for (uint32_t i = 0; i < r_indices.size(); i += 3) {
			uint32_t triangle[3];
			for (int corner = 0; corner < 3; corner++) {
				const uint32_t *other = replacement.getptr(r_indices[i + corner]);
				triangle[corner] = other ? *other : r_indices[i + corner];
			}
			if (triangle[0] != triangle[1] && triangle[1] != triangle[2] && triangle[2] != triangle[0]) {
				for (const uint32_t vertex : triangle) {
					r_indices[size++] = vertex;
				}
			}
		}
		r_indices.resize(size);
	}

public:
	BorderSimplifier(SurfaceMesh &r_mesh, double p_max_error) :
			mesh(r_mesh), max_error(p_max_error) {}

	void run() {
		HashMap<Vector2i, int> balance; // Edges that the tile's own triangles use in one direction only.
		for (uint32_t i = 0; i < mesh.indices.size(); i++) {
			const int from = mesh.indices[i];
			const int to = mesh.indices[i % 3 == 2 ? i - 2 : i + 1];
			balance[Vector2i(MIN(from, to), MAX(from, to))] += from < to ? 1 : -1;
		}
		LocalVector<uint32_t> vertices;
		for (const KeyValue<Vector2i, int> &edge : balance) {
			if (edge.value == 0) {
				continue;
			}
			for (const Vector2i &way : { edge.key, Vector2i(edge.key.y, edge.key.x) }) {
				if (!neighbours.has(way.x)) {
					vertices.push_back(way.x);
				}
				neighbours[way.x].push_back(way.y);
			}
		}
		const auto by_source = [this](uint32_t p_a, uint32_t p_b) { return mesh.sources[p_a] < mesh.sources[p_b]; };
		std::sort(vertices.ptr(), vertices.ptr() + vertices.size(), by_source);
		for (const uint32_t vertex : vertices) {
			if (_is_end(vertex)) {
				for (const uint32_t next : *neighbours.getptr(vertex)) {
					if (!_is_end(next) && !visited.has(next)) {
						_follow(vertex, next);
					}
				}
			}
		}
		// What is left are closed lines, such as the outline of a pole. They start at their first vertex.
		for (const uint32_t vertex : vertices) {
			if (!_is_end(vertex) && !visited.has(vertex)) {
				visited.insert(vertex);
				_follow(vertex, (*neighbours.getptr(vertex))[0]);
			}
		}
		_replace(mesh.indices);
	}
};

} // namespace

namespace {

// Finds the distance from a point to the nearest triangle, if it is not farther than the reach.
class TriangleFinder {
	const LocalVector<Vector3> &vertices;
	const LocalVector<uint32_t> &indices;
	const real_t reach;
	const int cell_size; // In voxels.
	HashMap<Vector3i, LocalVector<uint32_t>> cells;

	Vector3i _cell(const Vector3 &p_point) const { return Vector3i((p_point / cell_size).floor()); }

public:
	TriangleFinder(const LocalVector<Vector3> &p_vertices, const LocalVector<uint32_t> &p_indices, real_t p_reach, int p_cell_size) :
			vertices(p_vertices), indices(p_indices), reach(p_reach), cell_size(p_cell_size) {
		for (uint32_t i = 0; i < indices.size(); i += 3) {
			AABB box(vertices[indices[i]], Vector3());
			box.expand_to(vertices[indices[i + 1]]);
			box.expand_to(vertices[indices[i + 2]]);
			box.grow_by(reach);
			const Plane plane(vertices[indices[i]], vertices[indices[i + 1]], vertices[indices[i + 2]]);
			const Vector3i first = _cell(box.position);
			const Vector3i last = _cell(box.get_end());
			const real_t cell_radius = cell_size * 0.8660254f + reach;
			for (int z = first.z; z <= last.z; z++) {
				for (int y = first.y; y <= last.y; y++) {
					for (int x = first.x; x <= last.x; x++) {
						const Vector3 center = (Vector3(x, y, z) + Vector3(0.5, 0.5, 0.5)) * cell_size;
						if (Math::abs(plane.distance_to(center)) <= cell_radius) {
							cells[Vector3i(x, y, z)].push_back(i);
						}
					}
				}
			}
		}
	}

	bool is_near(const Vector3 &p_point) const {
		const LocalVector<uint32_t> *found = cells.getptr(_cell(p_point));
		if (!found) {
			return false;
		}
		for (const uint32_t i : *found) {
			const Face3 face(vertices[indices[i]], vertices[indices[i + 1]], vertices[indices[i + 2]]);
			if (face.get_closest_point_to(p_point).distance_squared_to(p_point) <= reach * reach) {
				return true;
			}
		}
		return false;
	}
};

// Calls p_visit(point) for points all over the triangles: closely along the edges, where a flat triangle is farthest from the
// surface it replaces, and one per voxel inside.
template <typename Visit>
void visit_points(const LocalVector<Vector3> &p_vertices, const LocalVector<uint32_t> &p_indices, const Visit &p_visit) {
	constexpr real_t EDGE_SPACING = 0.25;
	for (uint32_t i = 0; i < p_indices.size(); i += 3) {
		const Vector3 &a = p_vertices[p_indices[i]];
		const Vector3 ab = p_vertices[p_indices[i + 1]] - a;
		const Vector3 ac = p_vertices[p_indices[i + 2]] - a;
		for (int corner = 0; corner < 3; corner++) {
			const uint32_t from = p_indices[i + corner];
			const uint32_t to = p_indices[i + (corner + 1) % 3];
			if (from > to) {
				continue; // The neighbour visits it.
			}
			const int steps = int(Math::ceil(p_vertices[from].distance_to(p_vertices[to]) / EDGE_SPACING));
			for (int step = 1; step < steps; step++) {
				p_visit(p_vertices[from].lerp(p_vertices[to], real_t(step) / steps));
			}
		}
		const int rows = int(ab.length());
		const int columns = int(ac.length());
		for (int row = 1; row < rows; row++) {
			for (int column = 1; column < columns; column++) {
				const real_t u = real_t(row) / rows;
				const real_t v = real_t(column) / columns;
				if (u + v < 1.0) {
					p_visit(a + ab * u + ac * v);
				}
			}
		}
	}
}

} // namespace

bool simplify_surface(SurfaceMesh &r_mesh, float p_max_error, int p_attempts) {
	if (p_max_error <= 0.0f || r_mesh.indices.is_empty()) {
		return true;
	}
	if (!SurfaceTool::simplify_with_attrib_func) {
		WARN_PRINT_ONCE("Collision shapes are not simplified, because this build has no meshoptimizer module.");
		return true;
	}
	LocalVector<uint32_t> original_vertices; // Those in use, each once.
	{
		LocalVector<bool> used;
		used.resize(r_mesh.vertices.size());
		for (bool &value : used) {
			value = false;
		}
		for (const uint32_t vertex : r_mesh.indices) {
			if (!used[vertex]) {
				used[vertex] = true;
				original_vertices.push_back(vertex);
			}
		}
	}
	// The simplifier keeps an average error, so it gets half of the limit.
	const float target_error = 0.5f * p_max_error;
	if (r_mesh.is_tile) {
		BorderSimplifier(r_mesh, target_error).run();
	}

	LocalVector<float> positions; // Vector3 may hold doubles.
	positions.resize(r_mesh.vertices.size() * 3);
	for (uint32_t i = 0; i < r_mesh.vertices.size(); i++) {
		for (int axis = 0; axis < 3; axis++) {
			positions[i * 3 + axis] = float(r_mesh.vertices[i][axis]);
		}
	}
	// Its error does not see everything: the edge of a thin wall can shrink within the wall's plane at no cost. So the result
	// is measured both ways: no corner of the full surface may be too far from it, and no point of it too far from the full
	// surface, or it could narrow a doorway. Where that fails, the surroundings are locked and it runs again.
	const TriangleFinder full_surface(r_mesh.vertices, r_mesh.indices, p_max_error, 2);
	LocalVector<uint8_t> locked = r_mesh.locked;
	LocalVector<uint32_t> simplified;
	for (int attempt = 0; attempt < p_attempts; attempt++) {
		simplified.resize(r_mesh.indices.size());
		float error = 0.0f;
		simplified.resize(SurfaceTool::simplify_with_attrib_func(simplified.ptr(), r_mesh.indices.ptr(), r_mesh.indices.size(),
				positions.ptr(), r_mesh.vertices.size(), sizeof(float) * 3, nullptr, 0, nullptr, 0, locked.ptr(), 0, target_error,
				SurfaceTool::SIMPLIFY_LOCK_BORDER | SurfaceTool::SIMPLIFY_ERROR_ABSOLUTE, &error));
		const TriangleFinder finder(r_mesh.vertices, simplified, p_max_error, 4);
		HashSet<Vector3i> bad_cells;
		for (const uint32_t vertex : original_vertices) {
			if (!finder.is_near(r_mesh.vertices[vertex])) {
				bad_cells.insert(Vector3i((r_mesh.vertices[vertex] / LOCK_CELL).floor()));
			}
		}
		visit_points(r_mesh.vertices, simplified, [&](const Vector3 &p_point) {
			if (!full_surface.is_near(p_point)) {
				bad_cells.insert(Vector3i((p_point / LOCK_CELL).floor()));
			}
		});
		if (bad_cells.is_empty()) {
			r_mesh.indices = simplified;
			return true;
		}
		for (const uint32_t vertex : original_vertices) {
			const Vector3i cell((r_mesh.vertices[vertex] / LOCK_CELL).floor());
			for (int i = 0; i < 27 && !locked[vertex]; i++) {
				locked[vertex] = bad_cells.has(cell + Vector3i(i % 3 - 1, i / 3 % 3 - 1, i / 9 - 1)) ? 1 : 0;
			}
		}
	}
	return false; // A tile keeps its thinned border, on which its neighbour relies. That stays within the limit by itself.
}

Vector<Vector3> surface_to_faces(const SurfaceMesh &p_mesh, real_t p_voxel_size) {
	const Vector3 origin(p_mesh.origin);
	LocalVector<Vector3> faces;
	faces.reserve(p_mesh.indices.size());
	for (uint32_t i = 0; i < p_mesh.indices.size(); i += 3) {
		const Vector3 &a = p_mesh.vertices[p_mesh.indices[i]];
		const Vector3 &b = p_mesh.vertices[p_mesh.indices[i + 1]];
		const Vector3 &c = p_mesh.vertices[p_mesh.indices[i + 2]];
		if ((b - a).cross(c - a).length_squared() > DEGENERATE_AREA * DEGENERATE_AREA) {
			faces.push_back((origin + a) * p_voxel_size);
			faces.push_back((origin + b) * p_voxel_size);
			faces.push_back((origin + c) * p_voxel_size);
		}
	}
	return Vector<Vector3>(faces);
}

} // namespace gs_collision
