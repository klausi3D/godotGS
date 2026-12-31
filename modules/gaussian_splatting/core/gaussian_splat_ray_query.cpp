#include "gaussian_splat_ray_query.h"

#include "gaussian_splat_ray_world_cache.h"
#include "scene_director_world_registry.h"

#include "../lod/hlod_auto_route.h"
#include "../nodes/gaussian_splat_node_3d.h"
#include "../nodes/gaussian_splat_world_3d.h"
#include "../renderer/gaussian_splat_renderer.h" // SharedWorld holds a Ref to it.
#include "../renderer/hlod_world_placement.h"
#include "gs_project_settings.h"

#include "core/config/engine.h"
#include "core/object/class_db.h"
#include "core/os/thread.h"

#include <algorithm>
#include <cmath>
#include <utility>

// ---------------------------------------------------------------------------------------------------------------------
// Parameters and result.

Ref<GaussianSplatRayQueryParameters3D> GaussianSplatRayQueryParameters3D::create(const Vector3 &p_from, const Vector3 &p_to,
		uint32_t p_pick_mask, const TypedArray<Node> &p_exclude) {
	Ref<GaussianSplatRayQueryParameters3D> parameters;
	parameters.instantiate();
	parameters->set_from(p_from);
	parameters->set_to(p_to);
	parameters->set_pick_mask(p_pick_mask);
	parameters->set_exclude(p_exclude);
	return parameters;
}

void GaussianSplatRayQueryParameters3D::set_alpha_threshold(real_t p_threshold) {
	ERR_FAIL_COND_MSG(!Math::is_finite(p_threshold), "alpha_threshold must be finite.");
	alpha_threshold = CLAMP(p_threshold, MIN_ALPHA_THRESHOLD, MAX_ALPHA_THRESHOLD);
}

void GaussianSplatRayQueryParameters3D::set_exclude(const TypedArray<Node> &p_exclude) {
	exclude.clear();
	for (int i = 0; i < p_exclude.size(); i++) {
		const Object *object = p_exclude[i];
		if (object) {
			exclude.push_back(object->get_instance_id());
		}
	}
}

TypedArray<Node> GaussianSplatRayQueryParameters3D::get_exclude() const {
	TypedArray<Node> nodes;
	for (const ObjectID &id : exclude) {
		if (Node *node = ObjectDB::get_instance<Node>(id)) {
			nodes.push_back(node);
		}
	}
	return nodes;
}

void GaussianSplatRayQueryParameters3D::_bind_methods() {
	ClassDB::bind_static_method("GaussianSplatRayQueryParameters3D", D_METHOD("create", "from", "to", "pick_mask", "exclude"),
			&GaussianSplatRayQueryParameters3D::create, DEFVAL(UINT32_MAX), DEFVAL(TypedArray<Node>()));
	ClassDB::bind_method(D_METHOD("set_from", "from"), &GaussianSplatRayQueryParameters3D::set_from);
	ClassDB::bind_method(D_METHOD("get_from"), &GaussianSplatRayQueryParameters3D::get_from);
	ClassDB::bind_method(D_METHOD("set_to", "to"), &GaussianSplatRayQueryParameters3D::set_to);
	ClassDB::bind_method(D_METHOD("get_to"), &GaussianSplatRayQueryParameters3D::get_to);
	ClassDB::bind_method(D_METHOD("set_pick_mask", "mask"), &GaussianSplatRayQueryParameters3D::set_pick_mask);
	ClassDB::bind_method(D_METHOD("get_pick_mask"), &GaussianSplatRayQueryParameters3D::get_pick_mask);
	ClassDB::bind_method(D_METHOD("set_exclude", "exclude"), &GaussianSplatRayQueryParameters3D::set_exclude);
	ClassDB::bind_method(D_METHOD("get_exclude"), &GaussianSplatRayQueryParameters3D::get_exclude);
	ClassDB::bind_method(D_METHOD("set_alpha_threshold", "threshold"), &GaussianSplatRayQueryParameters3D::set_alpha_threshold);
	ClassDB::bind_method(D_METHOD("get_alpha_threshold"), &GaussianSplatRayQueryParameters3D::get_alpha_threshold);

	ADD_PROPERTY(PropertyInfo(Variant::VECTOR3, "from"), "set_from", "get_from");
	ADD_PROPERTY(PropertyInfo(Variant::VECTOR3, "to"), "set_to", "get_to");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "pick_mask", PROPERTY_HINT_LAYERS_3D_RENDER), "set_pick_mask", "get_pick_mask");
	ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "exclude", PROPERTY_HINT_ARRAY_TYPE, "Node"), "set_exclude", "get_exclude");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "alpha_threshold", PROPERTY_HINT_RANGE, "0.01,0.99,0.01"), "set_alpha_threshold", "get_alpha_threshold");
}

void GaussianSplatRayQueryResult3D::_reset() {
	collider_id = ObjectID();
	position = Vector3();
	distance = 0.0;
	splat_index = -1;
	partial = false;
	rest_pose_only = false;
}

Object *GaussianSplatRayQueryResult3D::get_collider() const {
	return collider_id.is_valid() ? ObjectDB::get_instance(collider_id) : nullptr;
}

void GaussianSplatRayQueryResult3D::_bind_methods() {
	ClassDB::bind_method(D_METHOD("get_collider"), &GaussianSplatRayQueryResult3D::get_collider);
	ClassDB::bind_method(D_METHOD("get_collider_id"), &GaussianSplatRayQueryResult3D::get_collider_id);
	ClassDB::bind_method(D_METHOD("get_position"), &GaussianSplatRayQueryResult3D::get_position);
	ClassDB::bind_method(D_METHOD("get_distance"), &GaussianSplatRayQueryResult3D::get_distance);
	ClassDB::bind_method(D_METHOD("get_splat_index"), &GaussianSplatRayQueryResult3D::get_splat_index);
	ClassDB::bind_method(D_METHOD("is_partial"), &GaussianSplatRayQueryResult3D::is_partial);
	ClassDB::bind_method(D_METHOD("is_rest_pose_only"), &GaussianSplatRayQueryResult3D::is_rest_pose_only);

	const uint32_t usage = PROPERTY_USAGE_READ_ONLY;
	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "collider", PROPERTY_HINT_NONE, "", usage, "Object"), "", "get_collider");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "collider_id", PROPERTY_HINT_NONE, "", usage), "", "get_collider_id");
	ADD_PROPERTY(PropertyInfo(Variant::VECTOR3, "position", PROPERTY_HINT_NONE, "", usage), "", "get_position");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "distance", PROPERTY_HINT_NONE, "", usage), "", "get_distance");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "splat_index", PROPERTY_HINT_NONE, "", usage), "", "get_splat_index");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "partial", PROPERTY_HINT_NONE, "", usage), "", "is_partial");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "rest_pose_only", PROPERTY_HINT_NONE, "", usage), "", "is_rest_pose_only");
}

// ---------------------------------------------------------------------------------------------------------------------
// Index.

namespace {

// The splats that some node could draw. The raster's scale range applies to the scale after the node's scale
// (tile_binning.glsl, project_gaussian_2d), so it is checked per node in _drawn_at_scale(), not here.
bool _is_indexable(const Gaussian &p_gaussian) {
	if (!p_gaussian.position.is_finite() || !Math::is_finite(p_gaussian.opacity) || p_gaussian.opacity <= 0.0f) {
		return false;
	}
	for (int axis = 0; axis < 3; axis++) {
		if (!(p_gaussian.scale[axis] > 0.0f && Math::is_finite(p_gaussian.scale[axis]))) {
			return false;
		}
	}
	const real_t length_squared = p_gaussian.rotation.length_squared();
	return length_squared >= 0.81f && length_squared <= 1.21f;
}

// The raster refuses a splat whose scale, times the node's scale, leaves (0, 100]. Float, as the shader computes it.
template <typename Splat>
bool _drawn_at_scale(const Splat &p_gaussian, float p_node_scale) {
	for (int axis = 0; axis < 3; axis++) {
		const float scale = p_gaussian.scale[axis] * p_node_scale;
		if (!(scale > 0.0f && scale <= 100.0f)) {
			return false;
		}
	}
	return true;
}

struct Ray {
	double origin[3] = {};
	double direction[3] = {}; // to - from, so a parameter in [0, 1] covers the segment in every space.
	double inverse[3] = {};

	Ray() = default; // LocalVector needs it.
	Ray(const Vector3 &p_origin, const Vector3 &p_direction) {
		for (int axis = 0; axis < 3; axis++) {
			origin[axis] = p_origin[axis];
			direction[axis] = p_direction[axis];
			inverse[axis] = direction[axis] != 0.0 ? 1.0 / direction[axis] : 0.0;
		}
	}

	// Entry parameter of the segment [0, p_limit] into a box.
	template <typename T>
	bool enters(const T *p_min, const T *p_max, double p_limit, double &r_entry) const {
		double entry = 0.0;
		double exit = p_limit;
		for (int axis = 0; axis < 3; axis++) {
			if (direction[axis] == 0.0) {
				if (origin[axis] < double(p_min[axis]) || origin[axis] > double(p_max[axis])) {
					return false;
				}
				continue;
			}
			const double a = (double(p_min[axis]) - origin[axis]) * inverse[axis];
			const double b = (double(p_max[axis]) - origin[axis]) * inverse[axis];
			entry = MAX(entry, MIN(a, b));
			exit = MIN(exit, MAX(a, b));
		}
		r_entry = entry;
		return entry <= exit;
	}
};

// Opacity of one splat on the ray, and the parameter of the ray point nearest its centre in units of sigma. The ray is
// taken into the splat's unit sphere; double, because a millimetre splat 100 m away is 1e5 sigma from the origin.
template <typename Splat>
bool _splat_on_ray(const Splat &p_gaussian, const Ray &p_ray, double p_opacity_scale, double &r_parameter, double &r_alpha) {
	const Basis basis(p_gaussian.rotation.normalized());
	double offset[3];
	double inverse_scale[3];
	for (int axis = 0; axis < 3; axis++) {
		offset[axis] = p_ray.origin[axis] - double(p_gaussian.position[axis]);
		inverse_scale[axis] = 1.0 / double(p_gaussian.scale[axis]);
	}
	double direction_squared = 0.0;
	double origin_dot_direction = 0.0;
	for (int axis = 0; axis < 3; axis++) {
		const Vector3 column = basis.get_column(axis);
		double origin = 0.0;
		double direction = 0.0;
		for (int i = 0; i < 3; i++) {
			origin += offset[i] * double(column[i]);
			direction += p_ray.direction[i] * double(column[i]);
		}
		origin *= inverse_scale[axis];
		direction *= inverse_scale[axis];
		direction_squared += direction * direction;
		origin_dot_direction += origin * direction;
	}
	if (!(direction_squared > 0.0)) {
		return false;
	}
	r_parameter = -origin_dot_direction / direction_squared;
	if (!(r_parameter >= 0.0 && r_parameter <= 1.0)) {
		return false;
	}
	// Distance to the line in sigma units: |origin x direction| / |direction|.
	// Evaluating origin + t * direction can miss a direct hit by thousands of sigma
	// when even two axes are thin. Cross before rotation and scaling so a line through
	// the centre stays so. Compensate the rounded second product in each difference.
	double cross[3];
	for (int axis = 0; axis < 3; axis++) {
		const int u = (axis + 1) % 3;
		const int v = (axis + 2) % 3;
		const double product = offset[v] * p_ray.direction[u];
		cross[axis] = std::fma(offset[u], p_ray.direction[v], -product) + std::fma(-offset[v], p_ray.direction[u], product);
	}
	const double length = std::sqrt(direction_squared);
	double q = 0.0;
	for (int axis = 0; axis < 3; axis++) {
		const Vector3 column = basis.get_column(axis);
		const double area = cross[0] * column.x + cross[1] * column.y + cross[2] * column.z;
		// In the local basis, component i of the cross product scales with the other two axes.
		const double distance = area * inverse_scale[(axis + 1) % 3] * inverse_scale[(axis + 2) % 3] / length;
		q += distance * distance;
	}
	if (q > GaussianSplatRayIndex::REJECT_Q) {
		return false;
	}
	// Clamped before the falloff, as tile_binning.glsl clamps base_opacity; the raster's cap then holds by itself.
	const double opacity = CLAMP(double(p_gaussian.opacity) * p_opacity_scale, 0.0, 0.99);
	r_alpha = opacity * std::exp(-0.5 * q);
	return r_alpha > 1.0 / 255.0; // GS_RASTER_ALPHA_THRESHOLD.
}

} // namespace

void GaussianSplatRayIndex::build(const Gaussian *p_gaussians, uint32_t p_count) {
	nodes.reset();
	order.reset();
	LocalVector<BuildEntry> entries;
	entries.reserve(p_count);
	for (uint32_t i = 0; i < p_count; i++) {
		const Gaussian &g = p_gaussians[i];
		if (_is_indexable(g)) {
			entries.push_back({ { float(g.position.x), float(g.position.y), float(g.position.z) }, i });
		}
	}
	if (entries.is_empty()) {
		return;
	}
	nodes.reserve(entries.size() / 4 + 1);
	_build_range(p_gaussians, entries, 0, entries.size());
	order.resize(entries.size());
	for (uint32_t i = 0; i < entries.size(); i++) {
		order[i] = entries[i].splat;
	}
	// Give the growth slack back: the index lives as long as the asset.
	LocalVector<Node> exact;
	exact.reserve(nodes.size());
	for (const Node &node : nodes) {
		exact.push_back(node);
	}
	nodes = std::move(exact);
}

uint32_t GaussianSplatRayIndex::_build_range(const Gaussian *p_gaussians, LocalVector<BuildEntry> &r_entries, uint32_t p_begin,
		uint32_t p_end) {
	const uint32_t self = nodes.size();
	nodes.push_back(Node());
	const uint32_t count = p_end - p_begin;

	Node node;
	if (count <= MAX_LEAF_SPLATS) {
		for (int axis = 0; axis < 3; axis++) {
			node.min[axis] = INFINITY;
			node.max[axis] = -INFINITY;
		}
		for (uint32_t i = p_begin; i < p_end; i++) {
			const Gaussian &g = p_gaussians[r_entries[i].splat];
			const Basis basis(g.rotation.normalized());
			for (int axis = 0; axis < 3; axis++) {
				// Exact half extent of the cut-off ellipsoid on this axis, plus a margin for the float rounding.
				// Squaring a positive thickness such as 1e-24 in float would flatten this box to zero.
				const Vector3 &row = basis.rows[axis];
				const double x = double(row.x) * g.scale.x;
				const double y = double(row.y) * g.scale.y;
				const double z = double(row.z) * g.scale.z;
				const float extent = float(MAX_SIGMA * std::sqrt(x * x + y * y + z * z) * 1.00001 + std::abs(double(g.position[axis])) * 1e-6);
				node.min[axis] = MIN(node.min[axis], float(g.position[axis]) - extent);
				node.max[axis] = MAX(node.max[axis], float(g.position[axis]) + extent);
			}
		}
		node.right_or_first = p_begin;
		node.count = count;
		nodes[self] = node;
		return self;
	}

	float low[3] = { INFINITY, INFINITY, INFINITY };
	float high[3] = { -INFINITY, -INFINITY, -INFINITY };
	for (uint32_t i = p_begin; i < p_end; i++) {
		for (int axis = 0; axis < 3; axis++) {
			low[axis] = MIN(low[axis], r_entries[i].center[axis]);
			high[axis] = MAX(high[axis], r_entries[i].center[axis]);
		}
	}
	int split_axis = 0;
	for (int axis = 1; axis < 3; axis++) {
		if (high[axis] - low[axis] > high[split_axis] - low[split_axis]) {
			split_axis = axis;
		}
	}
	// Split at the middle of the centres. A lopsided split (outliers, coincident centres) falls back to the median, which
	// bounds the depth.
	const float middle = low[split_axis] + 0.5f * (high[split_axis] - low[split_axis]);
	BuildEntry *entries = r_entries.ptr();
	uint32_t split = uint32_t(std::partition(entries + p_begin, entries + p_end,
									  [split_axis, middle](const BuildEntry &p_entry) { return p_entry.center[split_axis] < middle; }) -
			entries);
	const uint32_t smallest = count / 8;
	if (split - p_begin < smallest || p_end - split < smallest) {
		split = p_begin + count / 2;
		std::nth_element(entries + p_begin, entries + split, entries + p_end,
				[split_axis](const BuildEntry &p_a, const BuildEntry &p_b) { return p_a.center[split_axis] < p_b.center[split_axis]; });
	}

	const uint32_t left = _build_range(p_gaussians, r_entries, p_begin, split);
	const uint32_t right = _build_range(p_gaussians, r_entries, split, p_end);
	for (int axis = 0; axis < 3; axis++) {
		node.min[axis] = MIN(nodes[left].min[axis], nodes[right].min[axis]);
		node.max[axis] = MAX(nodes[left].max[axis], nodes[right].max[axis]);
	}
	node.right_or_first = right;
	node.count = 0;
	nodes[self] = node;
	return self;
}

LocalVector<GaussianSplatRayIndex::Node> GaussianSplatRayIndex::take_nodes() {
	LocalVector<Node> taken = std::move(nodes);
	nodes.reset();
	order.reset();
	return taken;
}

uint64_t GaussianSplatRayIndex::get_memory_usage() const {
	return uint64_t(nodes.get_capacity()) * sizeof(Node) + uint64_t(order.get_capacity()) * sizeof(uint32_t);
}

const GaussianSplatRayIndex &GaussianSplatRayIndexCache::get_or_build(const Ref<GaussianData> &p_data) {
	Entry &entry = _current_entry(p_data);
	if (!entry.built) {
		const LocalVector<Gaussian> &gaussians = p_data->get_gaussian_storage();
		entry.index.build(gaussians.ptr(), gaussians.size());
		entry.built = true;
	}
	return entry.index;
}

GaussianSplatRayIndexCache::Entry &GaussianSplatRayIndexCache::_current_entry(const Ref<GaussianData> &p_data) {
	const ObjectID key = p_data->get_instance_id();
	Entry **found = entries.getptr(key);
	if (++requests_since_sweep >= 4096 || !found) {
		_sweep();
		found = entries.getptr(key);
	}
	Entry *entry = found ? *found : nullptr;
	const uint64_t revision = p_data->get_content_revision();
	const int count = p_data->get_count();
	if (entry && entry->revision == revision && entry->count == count) {
		return *entry;
	}
	if (!entry) {
		entry = memnew(Entry);
		entries.insert(key, entry);
	}
	for (int axis = 0; axis < 3; axis++) {
		entry->bounds.min[axis] = INFINITY;
		entry->bounds.max[axis] = -INFINITY;
	}
	for (const Gaussian &g : p_data->get_gaussian_storage()) {
		if (!_is_indexable(g)) {
			continue;
		}
		const float radius = float(GaussianSplatRayIndex::MAX_SIGMA) * MAX(g.scale.x, MAX(g.scale.y, g.scale.z)) * 1.00001f;
		for (int axis = 0; axis < 3; axis++) {
			const float extent = radius + Math::abs(float(g.position[axis])) * 1e-6f;
			entry->bounds.min[axis] = MIN(entry->bounds.min[axis], float(g.position[axis]) - extent);
			entry->bounds.max[axis] = MAX(entry->bounds.max[axis], float(g.position[axis]) + extent);
		}
	}
	entry->built = false;
	entry->revision = revision;
	entry->count = count;
	return *entry;
}

uint32_t GaussianSplatRayIndexCache::built_count() const {
	uint32_t built = 0;
	for (const KeyValue<ObjectID, Entry *> &item : entries) {
		built += item.value->built ? 1 : 0;
	}
	return built;
}

// Drops the indices of freed data. Object ids are never reused, so a stale entry is only memory, never a wrong answer.
void GaussianSplatRayIndexCache::_sweep() {
	requests_since_sweep = 0;
	LocalVector<ObjectID> dead;
	for (const KeyValue<ObjectID, Entry *> &item : entries) {
		if (!ObjectDB::get_instance(item.key)) {
			dead.push_back(item.key);
		}
	}
	for (const ObjectID &id : dead) {
		memdelete(entries[id]);
		entries.erase(id);
	}
}

void GaussianSplatRayIndexCache::clear() {
	for (const KeyValue<ObjectID, Entry *> &item : entries) {
		memdelete(item.value);
	}
	entries.clear();
}

// ---------------------------------------------------------------------------------------------------------------------
// Query.

namespace {

struct Candidate {
	ObjectID node_id;
	Ref<GaussianData> data;
	Ref<GSRegionOverrideState> regions;
};

// One searched structure: an object, or one loaded leaf of the world.
struct Target {
	ObjectID node_id;
	const GaussianSplatRayIndex::Node *nodes = nullptr;
	const uint32_t *order = nullptr; // Objects only.
	const Gaussian *gaussians = nullptr; // Objects only.
	const GaussianSplatRaySplat *world_splats = nullptr; // World leaves only, in the order of the nodes.
	int64_t first_index = 0; // World leaves only: the leaf's first splat in the world; -1 when it has no index there.
	const GSRegionOverrideState *regions = nullptr; // Null when nothing is overridden.
	Ray ray;
	double opacity = 1.0;
	float scale = 1.0f; // The node's scale as drawn (the largest axis).
};

// Work list of the traversal: boxes and splats of all objects and of the world in one queue, ordered by ray parameter. A
// box is entered no later than any splat inside it is passed, so a splat at the front of the queue is the next one along
// the ray.
struct QueueItem {
	double parameter;
	double alpha;
	uint32_t target; // WORLD_TREE for a node of the world's HLOD tree.
	uint32_t index; // Node or splat.
	bool is_splat;

	// Heap order: nearest first, and a box before a splat at the same parameter.
	bool operator<(const QueueItem &p_other) const {
		return parameter != p_other.parameter ? parameter > p_other.parameter : (is_splat && !p_other.is_splat);
	}
};

void _push(LocalVector<QueueItem> &r_queue, const QueueItem &p_item) {
	r_queue.push_back(p_item);
	std::push_heap(r_queue.ptr(), r_queue.ptr() + r_queue.size());
}

QueueItem _pop(LocalVector<QueueItem> &r_queue) {
	std::pop_heap(r_queue.ptr(), r_queue.ptr() + r_queue.size());
	const QueueItem item = r_queue[r_queue.size() - 1];
	r_queue.resize(r_queue.size() - 1);
	return item;
}

constexpr uint32_t WORLD_TREE = UINT32_MAX;

// The box of an HLOD node as rays test it. The baked box holds its splats to 3 sigma, the raster draws them to 3.33. Grown
// about its own middle by that ratio it holds them to the raster's cut-off, and a child's box stays inside its parent's.
void _hlod_box(const GaussianSplatHlodRuntimeData::Node &p_node, double *r_low, double *r_high) {
	double center[3];
	p_node.precise_center.to_doubles(center);
	for (int axis = 0; axis < 3; axis++) {
		const double low = double(p_node.topology.aabb_min[axis]);
		const double high = double(p_node.topology.aabb_max[axis]);
		const double middle = center[axis] + 0.5 * (low + high);
		// The margin covers the leaf positions' float rounding.
		const double extent = 0.5 * (high - low) * (GaussianSplatRayIndex::MAX_SIGMA / 3.0) * 1.00001 + Math::abs(middle) * 1e-6;
		r_low[axis] = middle - extent;
		r_high[axis] = middle + extent;
	}
}

// Calls p_visit(child index) for every valid child.
template <typename Visitor>
void _for_each_hlod_child(const GaussianSplatHlodRuntimeData &p_snapshot, uint32_t p_node, Visitor p_visit) {
	const GaussianSplatHlodNode &topology = p_snapshot.nodes[p_node].topology;
	for (uint32_t child = 0; child < topology.child_count; child++) {
		const uint32_t child_index = topology.first_child + child;
		if (child_index > p_node && child_index < uint32_t(p_snapshot.nodes.size())) {
			p_visit(child_index);
		}
	}
}

// Whether a chunk of a splat world without an HLOD tree starts on the ray before p_limit. Its splats are never tested.
bool _world_chunk_before(const Vector<StaticChunk> &p_chunks, const AABB &p_bounds, const Ray &p_ray, double p_limit) {
	double entry = 0.0;
	const auto box_before = [&](const AABB &p_box) {
		const Vector3 low = p_box.position;
		const Vector3 high = p_box.get_end();
		return p_ray.enters(low.coord, high.coord, p_limit, entry) && entry < p_limit;
	};
	if (p_chunks.is_empty()) {
		return p_bounds.has_volume() && box_before(p_bounds);
	}
	for (const StaticChunk &chunk : p_chunks) {
		if (box_before(chunk.bounds)) {
			return true;
		}
	}
	return false;
}

} // namespace

void GaussianSplatSceneDirector::prepare_ray_query(const Ref<World3D> &p_world) {
	ERR_FAIL_COND_MSG(!Thread::is_main_thread(), "prepare_ray_query() must be called on the main thread.");
	ERR_FAIL_COND(p_world.is_null());
	LocalVector<Ref<GaussianData>> data;
	{
		GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
		SharedWorld *world = world_registry.find(p_world->get_scenario());
		if (!world) {
			return;
		}
		world->instance_store.rebuild_stale_assets();
		for (const InstanceRecord &record : world->instance_store.records()) {
			const AssetRecord *asset = world->instance_store.find_asset(record.asset_id);
			if (asset && asset->data.is_valid()) {
				data.push_back(asset->data);
			}
		}
	}
	if (!ray_index_cache) {
		ray_index_cache = memnew(GaussianSplatRayIndexCache);
	}
	for (const Ref<GaussianData> &item : data) {
		ray_index_cache->get_or_build(item);
	}
}

uint32_t GaussianSplatSceneDirector::get_built_ray_index_count() const {
	return ray_index_cache ? ray_index_cache->built_count() : 0;
}

Error GaussianSplatSceneDirector::prepare_ray_query_region(const Ref<World3D> &p_world, const AABB &p_region) {
	ERR_FAIL_COND_V_MSG(!Thread::is_main_thread(), ERR_UNAVAILABLE, "prepare_ray_query_region() must be called on the main thread.");
	ERR_FAIL_COND_V(p_world.is_null(), ERR_INVALID_PARAMETER);
	ERR_FAIL_COND_V_MSG(!p_region.is_finite(), ERR_INVALID_PARAMETER, "The region must be finite.");
	ObjectID owner_id;
	Transform3D placement;
	Ref<GaussianSplatHlodRuntimeData> snapshot;
	{
		GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
		const SharedWorld *world = world_registry.find(p_world->get_scenario());
		if (!world || !world->submission_store.is_active()) {
			return OK;
		}
		const WorldSubmissionRecord &record = world->submission_store.get_record();
		owner_id = record.owner_id;
		placement = record.transform;
		snapshot = record.hlod_snapshot;
	}
	if (snapshot.is_null() || snapshot->nodes.is_empty()) {
		return ERR_UNAVAILABLE;
	}
	const Node3D *owner = ObjectDB::get_instance<Node3D>(owner_id);
	if (owner && owner->is_inside_tree()) {
		placement = owner->get_global_transform();
	}
	if (!gs_hlod_world_placement::transform_supported(placement)) {
		return ERR_UNAVAILABLE;
	}
	const AABB region = placement.affine_inverse().xform(p_region.abs());

	LocalVector<uint32_t> leaves;
	LocalVector<uint32_t> stack;
	stack.push_back(0);
	while (!stack.is_empty()) {
		const uint32_t current = stack[stack.size() - 1];
		stack.resize(stack.size() - 1);
		double low[3];
		double high[3];
		_hlod_box(snapshot->nodes[current], low, high);
		bool touches = true;
		for (int axis = 0; axis < 3; axis++) {
			touches = touches && low[axis] <= double(region.position[axis]) + double(region.size[axis]) && high[axis] >= double(region.position[axis]);
		}
		if (!touches) {
			continue;
		}
		if (snapshot->nodes[current].topology.is_leaf()) {
			leaves.push_back(current);
			continue;
		}
		_for_each_hlod_child(**snapshot, current, [&stack](uint32_t p_child) { stack.push_back(p_child); });
	}

	ray_world_cache->begin(Engine::get_singleton()->get_process_frames(), _ray_world_cache_limit());
	Error error = OK;
	{
		MutexLock lock(ray_world_cache->get_mutex());
		error = ray_world_cache->request_region(GaussianSplatRayWorldCache::source_of(**snapshot), **snapshot, leaves);
	}
	ray_world_cache->start_loading();
	return error;
}

uint64_t GaussianSplatSceneDirector::_ray_world_cache_limit() {
	const int64_t megabytes = gs::settings::get_int(ProjectSettings::get_singleton(), "rendering/gaussian_splatting/ray_query/world_cache_mb",
			int(GaussianSplatRayWorldCache::MAX_LIMIT_MB));
	return uint64_t(CLAMP(megabytes, int64_t(0), int64_t(GaussianSplatRayWorldCache::MAX_LIMIT_MB))) << 20;
}

void GaussianSplatSceneDirector::get_ray_world_cache_usage(uint64_t &r_bytes, uint64_t &r_limit_bytes) const {
	const GaussianSplatRayWorldCache::Stats stats = ray_world_cache->get_stats();
	r_bytes = stats.used_bytes + stats.reserved_bytes;
	r_limit_bytes = _ray_world_cache_limit();
}

void GaussianSplatSceneDirector::_drop_unused_ray_leaves() {
	LocalVector<GaussianSplatRayWorldCache::Source> live;
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	for (const KeyValue<RID, SharedWorld> &item : world_registry) {
		const WorldSubmissionRecord &record = item.value.submission_store.get_record();
		if (record.active && record.hlod_snapshot.is_valid()) {
			live.push_back(GaussianSplatRayWorldCache::source_of(**record.hlod_snapshot));
		}
	}
	ray_world_cache->retain(live);
}

bool GaussianSplatSceneDirector::intersect_ray(const Ref<World3D> &p_world, const Ref<GaussianSplatRayQueryParameters3D> &p_parameters,
		const Ref<GaussianSplatRayQueryResult3D> &p_result) {
	ERR_FAIL_COND_V(p_result.is_null(), false);
	p_result->_reset();
	ERR_FAIL_COND_V_MSG(!Thread::is_main_thread(), false, "intersect_ray() must be called on the main thread.");
	ERR_FAIL_COND_V(p_world.is_null(), false);
	ERR_FAIL_COND_V(p_parameters.is_null(), false);
	const Vector3 from = p_parameters->get_from();
	const Vector3 segment = p_parameters->get_to() - from;
	ERR_FAIL_COND_V_MSG(!from.is_finite() || !segment.is_finite(), false, "The ray's endpoints must be finite.");
	if (segment.is_zero_approx()) {
		return false;
	}

	// Copy the lists under the lock; everything below works on nodes and immutable or main-thread data.
	LocalVector<Candidate> candidates;
	bool world_active = false;
	ObjectID world_owner;
	Transform3D world_transform;
	AABB world_bounds;
	Vector<StaticChunk> world_chunks;
	Ref<GaussianSplatHlodRuntimeData> world_snapshot;
	Ref<GSRegionOverrideState> world_regions;
	// The opacity the raster draws with (tile_binning.glsl): every splat is multiplied by the world's renderer's
	// opacity_multiplier, and a splat whose stored opacity is at or below alpha_clip is never drawn.
	float opacity_multiplier = 1.0f;
	// Read and clamped as GPUCuller::update_culling_settings() does; no node overrides it.
	const float alpha_clip = CLAMP(gs::settings::get_float(ProjectSettings::get_singleton(), "rendering/gaussian_splatting/culling/alpha_clip", 0.0f),
			0.0f, 0.99f);
	{
		GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
		SharedWorld *world = world_registry.find(p_world->get_scenario());
		if (!world) {
			return false;
		}
		world->instance_store.rebuild_stale_assets();
		candidates.reserve(world->instance_store.records().size());
		for (const InstanceRecord &record : world->instance_store.records()) {
			const AssetRecord *asset = world->instance_store.find_asset(record.asset_id);
			if (asset && asset->data.is_valid()) {
				candidates.push_back({ record.node_id, asset->data, record.region_overrides });
			}
		}
		if (world->submission_store.is_active()) {
			const WorldSubmissionRecord &record = world->submission_store.get_record();
			// Nothing of a world that is not drawn is still to come: one that is only in an old file, or one submitted without
			// splats. The exception is a world whose transform could not be placed: its node may be straight again since, and
			// then the world is submitted with its splats before the next frame. The node's transform now decides, see below.
			const bool submitted_unplaced = record.hlod_reason == "hlod_world_transform_unsupported" || !gs_hlod_world_placement::transform_supported(record.transform);
			world_active = record.hlod_reason != gs_hlod_auto_route::FILE_BACKED_TREE_REASON && record.hlod_reason != gs_hlod_auto_route::FILE_BACKED_WORLD_REASON &&
					(SubmissionStore::record_has_renderable_payload(record) || submitted_unplaced);
			world_owner = record.owner_id;
			world_transform = record.transform;
			world_bounds = record.bounds;
			world_chunks = record.static_chunks;
			world_snapshot = record.hlod_snapshot;
			world_regions = record.region_overrides;
		}
		if (world->renderer_owner.is_valid()) {
			opacity_multiplier = world->renderer_owner.ptr()->get_opacity_multiplier();
		}
		// The world's override is what SubmissionStore::build_contract() hands the renderer; read it from the record, so the
		// answer does not wait for the deferred apply and holds where no renderer exists.
		if (world->submission_store.is_active()) {
			const Dictionary &overrides = world->submission_store.get_record().desired_renderer_overrides;
			const StringName key("opacity_multiplier");
			if (overrides.has(key)) {
				const Variant value = overrides[key];
				opacity_multiplier = value.get_type() == Variant::INT ? float(int64_t(value)) : float(double(value));
			}
		}
	}
	// As RenderConfigOrchestrator::set_opacity_multiplier() stores it; a non-finite value draws nothing, as in the shadow
	// caster (gs_shadow_caster.cpp).
	opacity_multiplier = Math::is_finite(opacity_multiplier) ? CLAMP(opacity_multiplier, 0.0f, 8.0f) : 0.0f;

	LocalVector<Target> targets;
	LocalVector<QueueItem> queue;
	for (const Candidate &candidate : candidates) {
		const GaussianSplatNode3D *node = ObjectDB::get_instance<GaussianSplatNode3D>(candidate.node_id);
		if (!node || !node->is_inside_tree() || !node->is_visible_in_tree() || (node->get_pick_layer() & p_parameters->get_pick_mask()) == 0 ||
				p_parameters->is_excluded(candidate.node_id)) {
			continue;
		}
		const double opacity = node->get_opacity();
		if (opacity <= 0.0 || (candidate.regions.is_valid() && candidate.regions->is_hidden())) {
			continue;
		}
		// The live transform: the director's record follows a move only with the deferred transform notification. Drawn as
		// rotation, position and the largest axis scale (_fill_instance_row), so tested the same way.
		const Transform3D transform = node->get_global_transform();
		if (!transform.is_finite() || transform.basis.determinant() == 0) {
			continue;
		}
		const Vector3 axis_scale = transform.basis.get_scale_abs();
		const real_t scale = MAX(axis_scale.x, MAX(axis_scale.y, axis_scale.z));
		const Quaternion to_local = transform.basis.get_rotation_quaternion().normalized().inverse();
		const Ray ray(to_local.xform(from - transform.origin) / scale, to_local.xform(segment) / scale);

		if (!ray_index_cache) {
			ray_index_cache = memnew(GaussianSplatRayIndexCache);
		}
		double entry = 0.0;
		const GaussianSplatRayIndexCache::Bounds &bounds = ray_index_cache->get_bounds(candidate.data);
		if (!ray.enters(bounds.min, bounds.max, 1.0, entry)) {
			continue;
		}
		const GaussianSplatRayIndex &index = ray_index_cache->get_or_build(candidate.data);
		if (index.get_nodes().is_empty()) {
			continue;
		}
		const GaussianSplatRayIndex::Node &root = index.get_nodes()[0];
		if (!ray.enters(root.min, root.max, 1.0, entry)) {
			continue;
		}
		const bool has_overrides = candidate.regions.is_valid() && candidate.regions->has_overrides();
		_push(queue, { entry, 0.0, targets.size(), 0, false });
		Target target;
		target.node_id = candidate.node_id;
		target.nodes = index.get_nodes().ptr();
		target.order = index.get_order().ptr();
		target.gaussians = candidate.data->get_gaussian_storage().ptr();
		target.regions = has_overrides ? candidate.regions.ptr() : nullptr;
		target.ray = ray;
		target.opacity = opacity * double(opacity_multiplier);
		target.scale = float(scale);
		targets.push_back(target);
	}

	// The splat world. An HLOD world is tested leaf by leaf; every other world is only known by its chunks' boxes.
	const Node3D *owner = world_active ? ObjectDB::get_instance<Node3D>(world_owner) : nullptr;
	const bool owner_in_tree = owner && owner->is_inside_tree();
	const GaussianSplatWorld3D *world_node = Object::cast_to<GaussianSplatWorld3D>(owner);
	const uint32_t world_layer = world_node ? world_node->get_pick_layer() : 1u;
	// A world is drawn only with a rigid, uniformly scaled transform (hlod_world_placement.h).
	const Transform3D placement = owner_in_tree ? owner->get_global_transform() : world_transform;
	const bool world_pickable = world_active && gs_hlod_world_placement::transform_supported(placement) && !(world_regions.is_valid() && world_regions->is_hidden()) &&
			(!owner_in_tree || owner->is_visible_in_tree()) && (world_layer & p_parameters->get_pick_mask()) != 0 &&
			!p_parameters->is_excluded(world_owner);
	const bool has_tree = world_snapshot.is_valid() && !world_snapshot->nodes.is_empty();
	Target world_target; // What every leaf shares.
	GaussianSplatRayWorldCache::Source world_source;
	if (world_pickable && has_tree) {
		InstanceDataGPU row = {};
		Transform3D drawn;
		gs_hlod_world_placement::fill_row(placement, row);
		gs_hlod_world_placement::row_transform(row, drawn);
		const Transform3D to_local = drawn.affine_inverse();
		world_target.node_id = world_owner;
		world_target.regions = world_regions.is_valid() && world_regions->has_overrides() ? world_regions.ptr() : nullptr;
		world_target.ray = Ray(to_local.xform(from), to_local.basis.xform(segment));
		world_target.opacity = opacity_multiplier; // The world's own opacity is this multiplier.
		world_target.scale = row.translation_scale[3];
		world_source = GaussianSplatRayWorldCache::source_of(**world_snapshot);
		double low[3];
		double high[3];
		double entry = 0.0;
		_hlod_box(world_snapshot->nodes[0], low, high);
		if (world_target.ray.enters(low, high, 1.0, entry)) {
			_push(queue, { entry, 0.0, WORLD_TREE, 0, false });
		}
	}

	ray_world_cache->begin(Engine::get_singleton()->get_process_frames(), _ray_world_cache_limit());
	// Held to the end, so the loader cannot drop a leaf under the query. The loader never holds it while it reads or builds.
	MutexLock cache_lock(ray_world_cache->get_mutex());

	double transmittance = 1.0;
	const double blocked = 1.0 - double(p_parameters->get_alpha_threshold());
	bool hit = false;
	double limit = 1.0;
	while (!queue.is_empty()) {
		const QueueItem item = _pop(queue);
		if (item.target == WORLD_TREE) {
			if (!world_snapshot->nodes[item.index].topology.is_leaf()) {
				_for_each_hlod_child(**world_snapshot, item.index, [&](uint32_t p_child) {
					double low[3];
					double high[3];
					double entry = 0.0;
					_hlod_box(world_snapshot->nodes[p_child], low, high);
					if (world_target.ray.enters(low, high, 1.0, entry)) {
						_push(queue, { entry, 0.0, WORLD_TREE, p_child, false });
					}
				});
				continue;
			}
			const GaussianSplatRayWorldCache::Leaf *leaf = ray_world_cache->use(world_source, **world_snapshot, item.index);
			if (!leaf) {
				// The ray reached this leaf before any hit, so what it holds could change the answer.
				p_result->partial = true;
				ray_world_cache->request(world_source, **world_snapshot, item.index);
				continue;
			}
			double entry = 0.0;
			if (!leaf->nodes.is_empty() && world_target.ray.enters(leaf->nodes[0].min, leaf->nodes[0].max, 1.0, entry)) {
				_push(queue, { entry, 0.0, targets.size(), 0, false });
				Target target = world_target;
				target.nodes = leaf->nodes.ptr();
				target.world_splats = leaf->splats.ptr();
				target.first_index = world_snapshot->find_edited(item.index) ? -1 : int64_t(world_snapshot->nodes[item.index].topology.payload_first);
				targets.push_back(target);
			}
			continue;
		}
		const Target &target = targets[item.target];
		if (item.is_splat) {
			transmittance *= 1.0 - item.alpha;
			if (transmittance <= blocked) {
				hit = true;
				limit = item.parameter;
				p_result->collider_id = target.node_id;
				p_result->position = from + segment * real_t(limit);
				p_result->distance = segment.length() * real_t(limit);
				if (!target.world_splats) {
					p_result->splat_index = int(item.index);
				} else if (target.first_index >= 0) {
					const int64_t splat_index = target.first_index + target.world_splats[item.index].index();
					p_result->splat_index = splat_index <= INT32_MAX ? int(splat_index) : -1;
				}
				p_result->rest_pose_only = true;
				break;
			}
			continue;
		}
		const GaussianSplatRayIndex::Node *nodes = target.nodes;
		const GaussianSplatRayIndex::Node &node = nodes[item.index];
		if (node.count == 0) {
			for (const uint32_t child : { item.index + 1, node.right_or_first }) {
				double entry = 0.0;
				if (target.ray.enters(nodes[child].min, nodes[child].max, 1.0, entry)) {
					_push(queue, { entry, 0.0, item.target, child, false });
				}
			}
			continue;
		}
		const auto test_splat = [&](const auto &p_splat, int p_region, uint32_t p_index) {
			// The raster's alpha clip tests the stored opacity, before any multiplier (tile_binning.glsl).
			if (p_splat.opacity <= alpha_clip || !_drawn_at_scale(p_splat, target.scale)) {
				return;
			}
			const double opacity = target.regions ? target.opacity * target.regions->resolve_opacity(p_region) : target.opacity;
			double parameter = 0.0;
			double alpha = 0.0;
			if (_splat_on_ray(p_splat, target.ray, opacity, parameter, alpha)) {
				_push(queue, { parameter, alpha, item.target, p_index, true });
			}
		};
		for (uint32_t i = node.right_or_first; i < node.right_or_first + node.count; i++) {
			if (target.world_splats) {
				test_splat(target.world_splats[i], target.world_splats[i].region(), i);
			} else {
				const Gaussian &gaussian = target.gaussians[target.order[i]];
				test_splat(gaussian, gaussian_semantic_valid(gaussian.semantic) ? gaussian_semantic_region(gaussian.semantic) : 0, target.order[i]);
			}
		}
	}
	ray_world_cache->start_loading();

	// A world without a tree is drawn from memory where it was authored. Its splats are not tested.
	if (world_pickable && world_target.node_id.is_null()) {
		p_result->partial = _world_chunk_before(world_chunks, world_bounds, Ray(from, segment), limit);
	}
	return hit;
}
