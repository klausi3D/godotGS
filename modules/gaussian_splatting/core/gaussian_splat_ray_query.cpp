#include "gaussian_splat_ray_query.h"

#include "scene_director_world_registry.h"

#include "../nodes/gaussian_splat_node_3d.h"
#include "../renderer/gaussian_splat_renderer.h" // SharedWorld holds a Ref to it.
#include "gs_project_settings.h"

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

// The raster refuses a splat whose scale, times the node's scale, leaves [1e-6, 100]. Float, as the shader computes it.
bool _drawn_at_scale(const Gaussian &p_gaussian, float p_node_scale) {
	for (int axis = 0; axis < 3; axis++) {
		const float scale = p_gaussian.scale[axis] * p_node_scale;
		if (!(scale >= 1e-6f && scale <= 100.0f)) {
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
bool _splat_on_ray(const Gaussian &p_gaussian, const Ray &p_ray, double p_opacity_scale, double &r_parameter, double &r_alpha) {
	const Basis basis(p_gaussian.rotation.normalized());
	double origin[3];
	double direction[3];
	double direction_squared = 0.0;
	double origin_dot_direction = 0.0;
	for (int axis = 0; axis < 3; axis++) {
		const Vector3 column = basis.get_column(axis);
		const double inverse_scale = 1.0 / double(p_gaussian.scale[axis]);
		origin[axis] = 0.0;
		direction[axis] = 0.0;
		for (int i = 0; i < 3; i++) {
			origin[axis] += (p_ray.origin[i] - double(p_gaussian.position[i])) * double(column[i]);
			direction[axis] += p_ray.direction[i] * double(column[i]);
		}
		origin[axis] *= inverse_scale;
		direction[axis] *= inverse_scale;
		direction_squared += direction[axis] * direction[axis];
		origin_dot_direction += origin[axis] * direction[axis];
	}
	if (!(direction_squared > 0.0)) {
		return false;
	}
	r_parameter = -origin_dot_direction / direction_squared;
	if (!(r_parameter >= 0.0 && r_parameter <= 1.0)) {
		return false;
	}
	double q = 0.0;
	for (int axis = 0; axis < 3; axis++) {
		const double offset = origin[axis] + r_parameter * direction[axis];
		q += offset * offset;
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

void GaussianSplatRayIndex::build(const LocalVector<Gaussian> &p_gaussians) {
	nodes.reset();
	order.reset();
	LocalVector<BuildEntry> entries;
	entries.reserve(p_gaussians.size());
	for (uint32_t i = 0; i < p_gaussians.size(); i++) {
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

uint32_t GaussianSplatRayIndex::_build_range(const LocalVector<Gaussian> &p_gaussians, LocalVector<BuildEntry> &r_entries, uint32_t p_begin,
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
				const Vector3 row = basis.rows[axis] * g.scale;
				const float extent = float(MAX_SIGMA) * row.length() * 1.00001f + Math::abs(float(g.position[axis])) * 1e-6f;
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

uint64_t GaussianSplatRayIndex::get_memory_usage() const {
	return uint64_t(nodes.get_capacity()) * sizeof(Node) + uint64_t(order.get_capacity()) * sizeof(uint32_t);
}

const GaussianSplatRayIndex &GaussianSplatRayIndexCache::get_or_build(const Ref<GaussianData> &p_data) {
	Entry &entry = _current_entry(p_data);
	if (!entry.built) {
		entry.index.build(p_data->get_gaussian_storage());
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

struct Target {
	ObjectID node_id;
	const GaussianSplatRayIndex *index = nullptr;
	const Gaussian *gaussians = nullptr;
	const GSRegionOverrideState *regions = nullptr; // Null when nothing is overridden.
	Ray ray;
	double opacity = 1.0;
	float scale = 1.0f; // The node's scale as drawn (the largest axis).
};

// Work list of the traversal: boxes and splats of all objects in one queue, ordered by ray parameter. A box is entered
// no later than any splat inside it is passed, so a splat at the front of the queue is the next one along the ray.
struct QueueItem {
	double parameter;
	double alpha;
	uint32_t target;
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

// Whether a region of the splat world starts on the ray before p_limit. Table lookups only, no file access.
bool _world_region_before(const Ref<GaussianSplatHlodRuntimeData> &p_snapshot, const Vector<StaticChunk> &p_chunks, const AABB &p_bounds,
		const Ray &p_ray, double p_limit) {
	double entry = 0.0;
	if (p_snapshot.is_valid() && !p_snapshot->nodes.is_empty()) {
		const GaussianSplatHlodRuntimeData::Node *nodes = p_snapshot->nodes.ptr();
		const uint32_t node_count = p_snapshot->nodes.size();
		LocalVector<uint32_t> stack;
		stack.push_back(0);
		while (!stack.is_empty()) {
			const uint32_t current = stack[stack.size() - 1];
			stack.resize(stack.size() - 1);
			const GaussianSplatHlodRuntimeData::Node &node = nodes[current];
			double center[3];
			node.precise_center.to_doubles(center);
			double low[3];
			double high[3];
			for (int axis = 0; axis < 3; axis++) {
				low[axis] = center[axis] + double(node.topology.aabb_min[axis]);
				high[axis] = center[axis] + double(node.topology.aabb_max[axis]);
			}
			if (!p_ray.enters(low, high, p_limit, entry) || entry >= p_limit) {
				continue;
			}
			if (node.topology.is_leaf()) {
				return true;
			}
			for (uint32_t child = 0; child < node.topology.child_count; child++) {
				const uint32_t child_index = node.topology.first_child + child;
				if (child_index > current && child_index < node_count) {
					stack.push_back(child_index);
				}
			}
		}
		return false;
	}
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
		const SharedWorld *world = world_registry.find(p_world->get_scenario());
		if (!world) {
			return;
		}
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
		const SharedWorld *world = world_registry.find(p_world->get_scenario());
		if (!world) {
			return false;
		}
		candidates.reserve(world->instance_store.records().size());
		for (const InstanceRecord &record : world->instance_store.records()) {
			const AssetRecord *asset = world->instance_store.find_asset(record.asset_id);
			if (asset && asset->data.is_valid()) {
				candidates.push_back({ record.node_id, asset->data, record.region_overrides });
			}
		}
		if (world->submission_store.is_active()) {
			const WorldSubmissionRecord &record = world->submission_store.get_record();
			world_active = true;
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
		targets.push_back({ candidate.node_id, &index, candidate.data->get_gaussian_storage().ptr(),
				has_overrides ? candidate.regions.ptr() : nullptr, ray, opacity * double(opacity_multiplier), float(scale) });
	}

	double transmittance = 1.0;
	const double blocked = 1.0 - double(p_parameters->get_alpha_threshold());
	bool hit = false;
	double limit = 1.0;
	while (!queue.is_empty()) {
		const QueueItem item = _pop(queue);
		const Target &target = targets[item.target];
		if (item.is_splat) {
			transmittance *= 1.0 - item.alpha;
			if (transmittance <= blocked) {
				hit = true;
				limit = item.parameter;
				p_result->collider_id = target.node_id;
				p_result->position = from + segment * real_t(limit);
				p_result->distance = segment.length() * real_t(limit);
				p_result->splat_index = int(item.index);
				p_result->rest_pose_only = true;
				break;
			}
			continue;
		}
		const LocalVector<GaussianSplatRayIndex::Node> &nodes = target.index->get_nodes();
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
		for (uint32_t i = 0; i < node.count; i++) {
			const uint32_t splat = target.index->get_order()[node.right_or_first + i];
			const Gaussian &gaussian = target.gaussians[splat];
			// The raster's alpha clip tests the stored opacity, before any multiplier (tile_binning.glsl).
			if (gaussian.opacity <= alpha_clip || !_drawn_at_scale(gaussian, target.scale)) {
				continue;
			}
			double opacity = target.opacity;
			if (target.regions) {
				opacity *= target.regions->resolve_opacity(gaussian_semantic_valid(gaussian.semantic) ? gaussian_semantic_region(gaussian.semantic) : 0);
			}
			double parameter = 0.0;
			double alpha = 0.0;
			if (_splat_on_ray(gaussian, target.ray, opacity, parameter, alpha)) {
				_push(queue, { parameter, alpha, item.target, splat, true });
			}
		}
	}

	// The splat world itself is not tested yet, so any of its regions before the hit leaves the answer open.
	if (world_active && !(world_regions.is_valid() && world_regions->is_hidden())) {
		const Node3D *owner = ObjectDB::get_instance<Node3D>(world_owner);
		const bool owner_in_tree = owner && owner->is_inside_tree();
		if (!owner_in_tree || owner->is_visible_in_tree()) {
			// Only the HLOD route places the world by its node; every other route draws it where it was authored.
			Transform3D placement;
			if (world_snapshot.is_valid()) {
				placement = owner_in_tree ? owner->get_global_transform() : world_transform;
			}
			if (placement.is_finite() && placement.basis.determinant() != 0) {
				const Basis to_local = placement.basis.inverse();
				const Ray ray(to_local.xform(from - placement.origin), to_local.xform(segment));
				p_result->partial = _world_region_before(world_snapshot, world_chunks, world_bounds, ray, limit);
			}
		}
	}
	return hit;
}
