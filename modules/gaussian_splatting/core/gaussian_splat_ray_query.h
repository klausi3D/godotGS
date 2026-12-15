#ifndef GAUSSIAN_SPLAT_RAY_QUERY_H
#define GAUSSIAN_SPLAT_RAY_QUERY_H

#include "core/math/vector3.h"
#include "core/object/ref_counted.h"
#include "core/templates/hash_map.h"
#include "core/templates/local_vector.h"
#include "core/variant/typed_array.h"
#include "gaussian_data.h"
#include "scene/main/node.h" // The default argument TypedArray<Node>() needs the complete type.

// Input of GaussianSplatSceneDirector::intersect_ray(). Reusable between queries.
class GaussianSplatRayQueryParameters3D : public RefCounted {
	GDCLASS(GaussianSplatRayQueryParameters3D, RefCounted);

	Vector3 from;
	Vector3 to;
	uint32_t pick_mask = UINT32_MAX;
	real_t alpha_threshold = 0.5;
	LocalVector<ObjectID> exclude; // Ids, not pointers: an excluded node may be freed while this object lives on.

protected:
	static void _bind_methods();

public:
	static constexpr real_t MIN_ALPHA_THRESHOLD = 0.01;
	static constexpr real_t MAX_ALPHA_THRESHOLD = 0.99;

	static Ref<GaussianSplatRayQueryParameters3D> create(const Vector3 &p_from, const Vector3 &p_to,
			uint32_t p_pick_mask = UINT32_MAX, const TypedArray<Node> &p_exclude = TypedArray<Node>());

	void set_from(const Vector3 &p_from) { from = p_from; }
	Vector3 get_from() const { return from; }
	void set_to(const Vector3 &p_to) { to = p_to; }
	Vector3 get_to() const { return to; }
	void set_pick_mask(uint32_t p_mask) { pick_mask = p_mask; }
	uint32_t get_pick_mask() const { return pick_mask; }
	void set_alpha_threshold(real_t p_threshold);
	real_t get_alpha_threshold() const { return alpha_threshold; }
	void set_exclude(const TypedArray<Node> &p_exclude);
	TypedArray<Node> get_exclude() const;
	bool is_excluded(ObjectID p_node_id) const { return exclude.has(p_node_id); }
};

// Output of GaussianSplatSceneDirector::intersect_ray(). Every query resets it completely first.
class GaussianSplatRayQueryResult3D : public RefCounted {
	GDCLASS(GaussianSplatRayQueryResult3D, RefCounted);
	friend class GaussianSplatSceneDirector;

	ObjectID collider_id;
	Vector3 position;
	real_t distance = 0.0;
	int splat_index = -1;
	bool partial = false;
	bool rest_pose_only = false;

	void _reset();

protected:
	static void _bind_methods();

public:
	Object *get_collider() const;
	uint64_t get_collider_id() const { return collider_id; }
	Vector3 get_position() const { return position; }
	real_t get_distance() const { return distance; }
	int get_splat_index() const { return splat_index; }
	bool is_partial() const { return partial; }
	bool is_rest_pose_only() const { return rest_pose_only; }
};

// Bounding-volume hierarchy over one GaussianData, in its own space. Each splat is bounded by its ellipsoid at the
// raster's cut-off radius. Holds indices only; the splats stay in the GaussianData.
class GaussianSplatRayIndex {
public:
	// Depth first: an interior node's left child is the next node.
	struct Node {
		float min[3];
		uint32_t right_or_first = 0; // Interior: right child. Leaf: first entry of `order`.
		float max[3];
		uint32_t count = 0; // 0 for an interior node.
	};
	static_assert(sizeof(Node) == 32);
	static constexpr uint32_t MAX_LEAF_SPLATS = 16;

	// The raster's cut-off, shaders/includes/gs_alpha_threshold.glsl (GS_RASTER_ALPHA_REJECT_Q and its square root).
	static constexpr double REJECT_Q = 11.08252716;
	static constexpr double MAX_SIGMA = 3.32904339;

	void build(const Gaussian *p_gaussians, uint32_t p_count);
	const LocalVector<Node> &get_nodes() const { return nodes; }
	const LocalVector<uint32_t> &get_order() const { return order; }
	uint64_t get_memory_usage() const;
	// Hands the nodes over; the index is empty afterwards.
	LocalVector<Node> take_nodes();

private:
	struct BuildEntry {
		float center[3];
		uint32_t splat;
	};
	LocalVector<Node> nodes;
	LocalVector<uint32_t> order;

	uint32_t _build_range(const Gaussian *p_gaussians, LocalVector<BuildEntry> &r_entries, uint32_t p_begin, uint32_t p_end);
};

// The director's lazily built indices, one per GaussianData (nodes that share an asset share its index).
// Main thread only, so it has no lock.
class GaussianSplatRayIndexCache {
public:
	// A box around all splats. Not tight, but one pass over them; min > max when nothing can be hit.
	struct Bounds {
		float min[3];
		float max[3];
	};

private:
	struct Entry {
		uint64_t revision = 0;
		int count = -1;
		bool built = false;
		Bounds bounds;
		GaussianSplatRayIndex index;
	};
	HashMap<ObjectID, Entry *> entries;
	uint32_t requests_since_sweep = 0;

	Entry &_current_entry(const Ref<GaussianData> &p_data);
	void _sweep();

public:
	// Both follow p_data's current content: they are renewed when the content revision or the count changed. The bounds
	// alone do not build the index, so an object no ray comes near never pays for one.
	const Bounds &get_bounds(const Ref<GaussianData> &p_data) { return _current_entry(p_data).bounds; }
	const GaussianSplatRayIndex &get_or_build(const Ref<GaussianData> &p_data);
	uint32_t built_count() const;
	uint32_t size() const { return entries.size(); }
	void clear();
	~GaussianSplatRayIndexCache() { clear(); }
};

#endif // GAUSSIAN_SPLAT_RAY_QUERY_H
