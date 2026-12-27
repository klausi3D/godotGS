#ifndef GAUSSIAN_SPLAT_HLOD_RUNTIME_DATA_H
#define GAUSSIAN_SPLAT_HLOD_RUNTIME_DATA_H

#include "gaussian_data.h"
#include "gaussian_splat_hlod_tree.h"
#include "gaussian_splat_world_frame.h"
#include "../io/gaussian_splat_world_paged.h"

#include <atomic>

// Detached, same-generation input to the bounded resident runtime. Publication is by Ref;
// after capture succeeds every payload below is immutable. The source resource is retained,
// but no pointer into its mutable tree or GaussianData storage is borrowed.
class GaussianSplatHlodRuntimeData : public RefCounted {
public:
	// Option D step D1 (ADR one-route §12.6.5): the snapshot's count bounds are structural, not scale budgets. The
	// memory a snapshot may take is bounded by bytes: CPU_BYTE_LIMIT here (charged at capture), and on the GPU the
	// device ledger, the atlas limit and the whole-tree budget below.
	//  - MAX_PAYLOAD: leaf plus interior splats. Payload indices and atlas records are uint32 on the whole route
	//    (hlod_node_pack, the bundle tables, leaf_count + parent_count sums), so the total must fit a uint32.
	//    A resident capture holds the payload on the CPU, so CPU_BYTE_LIMIT binds it long before this; a paged (V4)
	//    capture holds none. Was 1,048,576 leaf and 1,572,864 payload splats.
	//  - MAX_NODES: the V4 reader's node bound (gs_world_paged::kMaxNodes). A node id is a 32-bit index everywhere
	//    on the route (the quantized record stores all 32 bits since #1413). Was 32,768.
	static constexpr uint64_t MAX_PAYLOAD = UINT32_MAX;
	static constexpr uint32_t MAX_NODES = gs_world_paged::kMaxNodes;
	static constexpr uint32_t DEFAULT_PAGE_SPLATS = 1024;
	// A deliberate budget: the CPU memory one snapshot (tables, payload, histories, packing scratch) may hold.
	static constexpr uint64_t CPU_BYTE_LIMIT = uint64_t(1) << 30;
	// A deliberate budget: the default of the device bytes a WHOLE-TREE (not streamed) HLOD bundle pair may own
	// before the tree streams instead. Configurable with rendering/gaussian_splatting/lod/hlod_whole_tree_vram_budget_mb
	// and never above the device ledger limit. A streamed bundle is not bounded by it: its pool is sized from the
	// device ledger and the atlas limit (resident_instance_contract_publisher.cpp). Was the fixed 512 MiB cap of both.
	static constexpr uint64_t WHOLE_TREE_GPU_BYTE_BUDGET = uint64_t(512) << 20;
	// The device-ledger limit on a device that reports no trustworthy heap size (fail closed, unchanged).
	static constexpr uint64_t UNKNOWN_HEAP_GS_BYTE_LIMIT = uint64_t(512) << 20;

	struct Node {
		GaussianSplatHlodNode topology;
		Vector3 payload_center;
		double exact_cell_center[3] = {};
		// Source-precision cell centre in asset space: tree origin (double) plus the integer lattice address,
		// never reconstructed from payload_center (a rounded float). The per-draw offset reads this.
		gs_world_frame::PreciseCoord precise_center;
		Vector3 bounds_center;
		double footprint = 0.0;
		// The factor a displaced selection copy (wind, ViewSet) folded into `footprint` for its record estimate; 1 everywhere
		// else. footprint / footprint_inflation is the payload's own footprint.
		double footprint_inflation = 1.0;
		uint32_t dc_encoding = 0;
		bool homogeneous_dc = true;
	};

	Ref<Resource> source_world;
	Ref<GaussianData> source_data;
	uint64_t source_epoch = 0;
	// Set by GaussianSplatWorld3D when the world has a newer state that cannot be submitted yet (a busy render thread, or an edit
	// right after bake_hlod()). The snapshot has its own copy of all it draws, so it stays current until another one replaces it;
	// without this the world would be gone for those frames.
	std::atomic<bool> keep_until_replaced{ false };
	uint64_t source_revision = 0;
	uint64_t owner_key = 0;
	uint64_t owned_cpu_bytes = 0;
	uint64_t preparation_usec = 0;
	uint32_t leaf_count = 0;
	uint32_t parent_count = 0;
	uint32_t high_order_count = 0;
	uint32_t sh_degree = 0;
	bool mode_2d = false;
	bool antialiased = false;
#ifdef TESTS_ENABLED
	bool coverage_candidate = false; // Resident test generation only. No package or edit inherits it.
#endif
	GaussianData::SaveSnapshot leaves;
	Vector<Node> nodes;
	// Prepared before publication; immutable readers (including render/streaming threads) never update this cache.
	// One node is one contiguous atlas allocation. Stale ancestors have no resident payload and are excluded.
	uint32_t max_node_payload_count = 0;
	// Exact sum of individually rounded live-node runs, valid only for placement_page_splats.
	uint64_t placement_node_pages = 0;
	uint32_t placement_page_splats = 0;
	bool placement_reserve_prepared = false;
	void prepare_placement_reserve(uint32_t p_page_splats = DEFAULT_PAGE_SPLATS); // After final nodes/edit_state, including edit/rebase.
	Vector<Gaussian> parents;
	Vector<Vector3> parent_sh;
	// Package E1: a snapshot of a V4 paged world describes the nodes (topology, footprint, DC metrics) from the
	// file's index and holds NO payload: `leaves`, `parents` and `parent_sh` stay empty and a node's splats are
	// read on demand through `paged_source`. gaussian()/sh() are only valid when !is_paged().
	Ref<GaussianSplatHlodPagedSource> paged_source;
	uint32_t paged_sh_first_order = 0;

	// Package F1 (editable regions, ADR 14.5): an edited snapshot is a NEW immutable snapshot derived from `base` by
	// lod/hlod_edit.*; the base, the world and a V4 package it may read are never modified. Edited leaves keep their
	// node slot (stable NodeKey) and carry their replacement payload in memory (`edited`), in the snapshot's own leaf
	// convention (absolute float32 positions). Every ancestor of an edited leaf is STALE: its baked payload no longer
	// represents its children, so the selector must never draw it or use it as a fallback until a rebake (package F2)
	// replaces it. edit_revision is 0 for an unedited snapshot and rises by exactly one per accepted edit.
	// OUTDATED (ADR 14.5.2) is the weaker state: the node shows the world before the edit, and may be loaded and drawn.
	// CutRequest::outdated_first can refine such nodes before others.
	enum EditState : uint8_t { EDIT_CLEAN = 0, EDIT_LEAF = 1, EDIT_STALE = 2, EDIT_OUTDATED = 3 };
	struct EditedLeaf {
		uint32_t node = 0;
		uint64_t revision = 0; // The edit that last replaced this leaf's payload.
		// The leaf's payload range in the BASE snapshot (the unedited world): gaussian()/sh() refuse these indices, because
		// the base leaf array still holds the OLD splats there while the node's payload_count describes the new ones.
		uint64_t base_first = 0;
		uint32_t base_count = 0;
		Vector<Gaussian> gaussians; // payload_count entries, leaf convention (absolute float32 positions).
		Vector<Vector3> sh; // payload_count * high_order_count entries (empty when there is no high-order SH).
	};
	uint64_t edit_revision = 0;
	// The object id of the snapshot this one was derived from (0 for a captured one): a staged edit must be a direct
	// derivative of the snapshot being served, not merely carry the next revision number.
	ObjectID edit_parent_id;
	Vector<uint8_t> edit_state; // Empty (no edits) or one EditState per node.
	Vector<EditedLeaf> edited; // Sorted by node.
	Vector<uint32_t> edited_by_base; // The indices of `edited` in the order of base_first, which is not the order of the nodes.
	bool sort_edited_by_base(); // After every change of `edited`, or every read of a payload index fails. False: no memory.

	bool has_edits() const { return edit_revision != 0 && !edit_state.is_empty(); }
	// True when payload index `p_index` lies in the base range of an edited leaf (the accessors below refuse it).
	bool index_in_edited_leaf(uint64_t p_index) const;
	// Package F1 is the only consumer that may read an edited snapshot's payload: through the node (hlod_node_pack,
	// which serves an edited leaf from its overlay) and never through a raw payload index.
	EditState node_edit_state(uint32_t p_node) const { return p_node < uint32_t(edit_state.size()) ? EditState(edit_state[p_node]) : EDIT_CLEAN; }
	bool is_stale(uint32_t p_node) const { return node_edit_state(p_node) == EDIT_STALE; }
	bool is_outdated(uint32_t p_node) const { return node_edit_state(p_node) == EDIT_OUTDATED; }
	// The replacement payload of an edited leaf, or null.
	const EditedLeaf *find_edited(uint32_t p_node) const;
	// Content identity of one node for NodeVersion: the source revision for an untouched node, a value that also
	// carries the edit revision for an edited leaf (the high bit separates the two spaces).
	uint64_t node_content_revision(uint32_t p_node) const;

	bool is_paged() const { return paged_source.is_valid(); }
	uint32_t sh_first_order_count() const { return is_paged() ? paged_sh_first_order : leaves.get_sh_first_order_count(); }
	bool is_current() const;
	const Gaussian &gaussian(uint64_t p_index) const;
	const Vector3 *sh(uint64_t p_index) const;
};

namespace gs_hlod_runtime {
// Counts the actual CowData rounded allocation (including its two uint64 headers).
// This also admits simulated narrower size_t limits without attempting huge allocations.
bool allocation_bytes(uint64_t p_count, uint64_t p_stride, uint64_t &r_bytes,
		uint64_t p_size_limit = SIZE_MAX);
// Unrepresentable allocation sizes are data errors, not transient allocator pressure.
inline Error checked_allocation_bytes(uint64_t p_count, uint64_t p_stride, uint64_t &r_bytes,
		uint64_t p_size_limit = SIZE_MAX) {
	return allocation_bytes(p_count, p_stride, r_bytes, p_size_limit) ? OK : ERR_PARAMETER_RANGE_ERROR;
}
// The structural count admission of a capture (both the resident and the paged one): nullptr when a tree of
// `p_nodes` nodes with this payload can be represented on the route, else "hlod_source_admission_limit". Memory is
// admitted separately, by bytes (CPU_BYTE_LIMIT at capture, the device ledger at publication).
const char *source_admission_refusal(uint64_t p_leaf_splats, uint64_t p_interior_splats, uint64_t p_nodes);
}

#endif
