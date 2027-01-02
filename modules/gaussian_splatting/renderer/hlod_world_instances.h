#ifndef GS_HLOD_WORLD_INSTANCES_H
#define GS_HLOD_WORLD_INSTANCES_H

#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_world_frame.h"
#include "../lod/hlod_runtime_selection.h"
#include "core/math/plane.h"
#include "core/math/vector3.h"
#include "hlod_bundle_rows.h"
#include "hlod_drawn_node.h"
#include "hlod_object_detail.h"
#include "sorting_contract.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

// PR1b of "world + movable instances in one frame" (docs/architecture/adr-one-route-many-producers.md, sections 4.1 to
// 4.5): the HLOD route draws the world (row 0) and the visible GaussianSplatNode3D instances (rows 1..N) in one draw list,
// one depth sort and one byte ledger. This header is the device-free part, tested on the CPU:
//
// - the instance region of a bundle: every distinct node asset is packed once, after the world, as whole chunks
//   (atlas records [world_records, +records), chunk tables [node_count, +chunk_count)); instances of one asset share it;
// - the ledger and the capacities of a bundle with that region (for an empty region they are PR1a's exactly);
// - the budget rule (ADR 4.5): visible objects reserve their need first, in a deterministic screen-importance order with
//   ties broken by the stable instance key; the world keeps a fixed floor of each performance cap; an object that does
//   not fit the object share is refused whole, with a reason, never drawn partially;
// - the per-view instance draw records: one DrawnNodeGPU per (admitted row, chunk), with the offset T - camera formed in
//   double (the payload is asset-local, so the node centre c of R s c + T - camera is 0).
namespace gs_hlod_bundle {

// The world floor F (ADR 4.5, decision 3): the fraction of each performance cap of a view (the splat cap and the
// overlap-record cap) the world always keeps, whatever the objects ask for. Objects may reserve at most the rest.
// One half: the objects of a game frame can never take more than the world keeps, and the world's cut under
// half its caps is at most a little coarser (the selector refines in priority order, so a halved budget stops the
// same refinement sequence earlier; it never drops a region). An internal constant on purpose: a project setting
// would be a settings change (R3, follow-up F3 of the ADR).
constexpr uint32_t WORLD_FLOOR_NUMERATOR = 1;
constexpr uint32_t WORLD_FLOOR_DENOMINATOR = 2;

// The explicit refusal of an object that does not fit the object share (ADR 4.5).
constexpr const char *INSTANCE_REFUSAL_REASON = "hlod_instance_reserve_exceeds_object_share";

// One packed node asset. Chunk and record positions are region-local (0-based); the bundle places the region after the
// world: chunk table index node_count + first_chunk + c, atlas record world_records + first_record + i.
struct InstanceAsset {
	uint64_t asset_id = 0;
	uint32_t first_chunk = 0;
	uint32_t chunk_count = 0;
	uint64_t first_record = 0;
	uint64_t splat_count = 0;
	uint32_t max_chunk_splats = 0;
	// Overlap footprint of the asset at scale 1 (the HLOD bake's per-node rule: sum of 36 * s1 * s2 over the splats,
	// s1, s2 the two largest axes), so objects and world nodes are priced by one record-cost model.
	double footprint = 0.0;
	Vector3 bounds_center; // Asset-local.
	float bounds_radius = 0.0f;
	// The director can replace GaussianData under the same asset_id. Revisions are local to one GaussianData.
	uint64_t data_id = 0;
	uint64_t data_revision = 0;
	gs_object_detail::Source detail_source;

	void capture_source(const GaussianData &p_data) {
		data_id = uint64_t(p_data.get_instance_id());
		data_revision = p_data.get_content_revision();
	}
};

struct InstanceRegion {
	LocalVector<InstanceAsset> assets; // Ascending asset_id; dense id = 1 + index (0 is the world).
	uint32_t chunk_count = 0;
	uint64_t records = 0;
	uint64_t reserved_records = 0; // Fixed atlas tail; charged even when empty. Zero retains the legacy exact tail.
	uint32_t max_chunk_splats = 0;
	// Row tallies (tally_rows): rows that name a packed node asset add that asset's chunks and splats; world rows count
	// separately (exactly one in a director-built bundle; the PR1a helpers take any number of world rows).
	uint64_t row_chunks = 0;
	uint64_t row_splats = 0;
	uint32_t world_rows = 1;
	uint32_t detail_divisor = 1;
	uint32_t reduced_rows = 0;
	uint32_t detail_unmerged_chunks = 0;
	uint64_t source_row_splats = 0;
	// #2048: packed assets that no row names: hidden, removed or out of range. They stay until their memory is needed.
	// unused_records counts the gaps between the assets too.
	uint32_t unused_assets = 0;
	uint64_t unused_records = 0;
	uint64_t drawn_records() const { return records - unused_records; } // What the next packing keeps: the price of the objects.

	int find(uint64_t p_asset_id) const {
		uint32_t lo = 0, hi = assets.size();
		while (lo < hi) {
			const uint32_t mid = lo + (hi - lo) / 2;
			if (assets[mid].asset_id < p_asset_id) {
				lo = mid + 1;
			} else {
				hi = mid;
			}
		}
		return (lo < assets.size() && assets[lo].asset_id == p_asset_id) ? int(lo) : -1;
	}
};

// #2048: the packed asset with the same splats as p_asset (planned, not packed), or -1. Ask for regions of the same level.
inline int find_same_splats(const InstanceRegion &p_packed, const InstanceAsset &p_asset) {
	const int index = p_packed.find(p_asset.asset_id);
	if (index < 0 || p_asset.data_id == 0) { return -1; }
	const InstanceAsset &packed = p_packed.assets[index];
	return packed.data_id == p_asset.data_id && packed.data_revision == p_asset.data_revision &&
			packed.detail_source.eligible == p_asset.detail_source.eligible ? index : -1;
}
// How many assets of p_needed the atlas already holds: the same splats at the same level.
inline uint32_t count_held(const InstanceRegion &p_packed, const InstanceRegion &p_needed) {
	uint32_t held = 0;
	for (const InstanceAsset &asset : p_needed.assets) { held += uint32_t(find_same_splats(p_packed, asset) >= 0); }
	return p_packed.detail_divisor == p_needed.detail_divisor ? held : 0;
}
inline bool region_holds(const InstanceRegion &p_packed, const InstanceRegion &p_needed) {
	return p_packed.detail_divisor == p_needed.detail_divisor && count_held(p_packed, p_needed) == p_needed.assets.size();
}
// A run of records or of chunk tables.
struct RegionSpan {
	uint64_t first = 0;
	uint64_t count = 0;
};
// The first place below p_end where p_count entries touch no taken one, or UINT64_MAX.
inline uint64_t find_free_place(LocalVector<RegionSpan> p_taken, uint64_t p_count, uint64_t p_end) {
	std::sort(p_taken.ptr(), p_taken.ptr() + p_taken.size(), [](const RegionSpan &a, const RegionSpan &b) { return a.first < b.first; });
	uint64_t at = 0;
	for (const RegionSpan &span : p_taken) {
		if (span.first >= at && span.first - at >= p_count) { break; }
		at = MAX(at, span.first + span.count);
	}
	return at <= p_end && p_count <= p_end - at ? at : UINT64_MAX;
}
// Unused assets keep their place up to this share of the route's memory limit (on a card with 8 GB: about 600 MB).
constexpr uint64_t UNUSED_ASSETS_SHARE = 8;
inline bool unused_assets_may_stay(const InstanceRegion &p_region, uint64_t p_record_stride, uint64_t p_route_limit) {
	return p_region.unused_records <= p_route_limit / UNUSED_ASSETS_SHARE / p_record_stride;
}

// Holding out new assets may leave the same IDs but new payloads in the admitted set.
inline bool can_reuse_instance_region(const InstanceRegion &p_prepared, const InstanceRegion &p_candidate,
		const LocalVector<uint64_t> &p_held_out) {
	if (p_prepared.detail_divisor != p_candidate.detail_divisor) { return false; }
	uint32_t admitted = 0;
	for (const InstanceAsset &asset : p_candidate.assets) {
		if (p_held_out.has(asset.asset_id)) { continue; }
		const int index = p_prepared.find(asset.asset_id);
		if (index < 0 || asset.data_id == 0) { return false; }
		const InstanceAsset &packed = p_prepared.assets[index];
		if (packed.data_id != asset.data_id || packed.data_revision != asset.data_revision ||
				packed.detail_source.eligible != asset.detail_source.eligible || packed.splat_count != asset.splat_count ||
				(p_prepared.unused_assets && !packed.detail_source.copies)) { return false; }
		++admitted;
	}
	return admitted + p_prepared.unused_assets == p_prepared.assets.size();
}

// Dense id of an asset in a bundle with this region, or UINT32_MAX when the bundle does not pack it.
inline uint32_t dense_id_for_asset(uint64_t p_asset_id, const InstanceRegion &p_region) {
	if (p_asset_id == WORLD_ASSET_ID) {
		return WORLD_DENSE_ID;
	}
	const int index = p_region.find(p_asset_id);
	return index < 0 ? UINT32_MAX : uint32_t(index) + 1u;
}

// Fills the row tallies of `r_region` from `p_rows`. False when a row names an asset the region does not pack.
inline bool tally_rows(const Rows &p_rows, InstanceRegion &r_region) {
	r_region.row_chunks = 0;
	r_region.row_splats = 0;
	r_region.source_row_splats = 0;
	r_region.reduced_rows = 0;
	r_region.world_rows = 0;
	for (InstanceAsset &asset : r_region.assets) { asset.detail_source.copies = 0; }
	for (uint32_t i = 0; i < p_rows.asset_ids.size(); ++i) {
		if (p_rows.asset_ids[i] == WORLD_ASSET_ID) {
			++r_region.world_rows;
			continue;
		}
		const int index = r_region.find(p_rows.asset_ids[i]);
		if (index < 0) {
			return false;
		}
		r_region.row_chunks += r_region.assets[index].chunk_count;
		InstanceAsset &asset = r_region.assets[index];
		++asset.detail_source.copies;
		r_region.row_splats += asset.splat_count;
		r_region.source_row_splats += asset.detail_source.count;
		r_region.reduced_rows += uint32_t(asset.splat_count < asset.detail_source.count);
	}
	r_region.unused_assets = 0;
	uint64_t drawn = 0;
	for (const InstanceAsset &asset : r_region.assets) {
		if (asset.detail_source.copies) { drawn += asset.splat_count; } else { ++r_region.unused_assets; }
	}
	r_region.unused_records = r_region.records > drawn ? r_region.records - drawn : 0;
	return true;
}

// Visible/draw-list capacity. Canonical (GPU-culled): a slot per (row, chunk) pair, world rows over every node. Relative
// (CPU-written): the world's node-indexed entries, then one entry per (instance row, chunk).
inline uint64_t visible_chunk_capacity(uint64_t p_node_count, bool p_relative, const InstanceRegion &p_region) {
	return p_relative ? p_node_count + p_region.row_chunks : p_node_count * uint64_t(p_region.world_rows) + p_region.row_chunks;
}

// nullptr when the rows can be packed with this region into a bundle of `p_node_count` world nodes; otherwise the reason.
// Row 0 must be the world (the director builds it first; every world draw record names row 0).
inline const char *rows_refusal(const Rows &p_rows, uint64_t p_node_count, const InstanceRegion &p_region) {
	const uint32_t n = p_rows.count();
	if (n == 0) { return "hlod_bundle_rows_empty"; }
	if (p_rows.grading.size() != n || p_rows.asset_ids.size() != n) { return "hlod_bundle_rows_mismatched"; }
	if (p_rows.asset_ids[WORLD_ROW] != WORLD_ASSET_ID) { return "hlod_world_row_unavailable"; }
	for (uint32_t i = 0; i < n; ++i) {
		if (dense_id_for_asset(p_rows.asset_ids[i], p_region) == UINT32_MAX) { return "hlod_bundle_row_asset_not_packed"; }
	}
	InstanceRegion tallied = p_region;
	if (!tally_rows(p_rows, tallied) || tallied.row_chunks != p_region.row_chunks || tallied.row_splats != p_region.row_splats ||
			tallied.world_rows != p_region.world_rows) {
		return "hlod_bundle_rows_region_mismatch";
	}
	// Equal total splats can still hide a changed mix of eligible and fixed assets.
	for (uint32_t i = 0; i < p_region.assets.size(); ++i) {
		if (p_region.assets[i].detail_source.count &&
				tallied.assets[i].detail_source.copies != p_region.assets[i].detail_source.copies) {
			return "hlod_bundle_rows_region_mismatch";
		}
	}
	// Every buffer of the bundle is created with a 32-bit size (hlod_create_buffer).
	if (uint64_t(n) * sizeof(InstanceDataGPU) > UINT32_MAX ||
			visible_chunk_capacity(p_node_count, false, p_region) * sizeof(VisibleChunkRefGPU) > UINT32_MAX ||
			visible_chunk_capacity(p_node_count, true, p_region) * sizeof(DrawnNodeGPU) > UINT32_MAX ||
			(p_node_count + p_region.chunk_count) * sizeof(ChunkQuantizationGPU) > UINT32_MAX) {
		return "hlod_bundle_rows_exceed_capacity";
	}
	return nullptr;
}

// The rows exactly as the bundle uploads them: each row names its asset's dense id (ids[0]); every other byte is the
// director's row. Only valid for rows that passed rows_refusal() with the same region.
inline void pack_instance_rows(const Rows &p_rows, const InstanceRegion &p_region, LocalVector<InstanceDataGPU> &r_packed) {
	r_packed = p_rows.instances;
	for (uint32_t i = 0; i < r_packed.size(); ++i) {
		r_packed[i].ids[0] = dense_id_for_asset(p_rows.asset_ids[i], p_region);
	}
}

// Bytes of one HLOD bundle with an instance region: the PR1a ledger plus the region's atlas records and chunk tables,
// one AssetMetaGPU per packed node asset and the instance draw/visible slots. For an empty region this is
// bundle_bytes(..., p_rows) of hlod_bundle_rows.h exactly (world_rows == p_rows).
inline uint64_t bundle_bytes(uint64_t p_node_count, uint64_t p_records, bool p_relative, bool p_quantized, uint32_t p_capacity,
		uint32_t p_rows, const InstanceRegion &p_region) {
	return (p_records + MAX(p_region.records, p_region.reserved_records)) * (p_quantized ? sizeof(PackedGaussianQuantized) : sizeof(PackedGaussian)) +
			(p_node_count + p_region.chunk_count) * (sizeof(ChunkMetaGPU) + sizeof(AssetChunkIndexGPU) + (p_quantized ? sizeof(ChunkQuantizationGPU) : 0)) +
			visible_chunk_capacity(p_node_count, p_relative, p_region) * (p_relative ? sizeof(DrawnNodeGPU) : sizeof(VisibleChunkRefGPU)) +
			(1u + uint64_t(p_region.assets.size())) * sizeof(AssetMetaGPU) + uint64_t(p_rows) * (sizeof(InstanceDataGPU) + sizeof(InstanceGradingGPU)) +
			uint64_t(p_capacity) * (sizeof(SplatRefGPU) + (p_relative ? sizeof(uint32_t) : 0)) +
			6 * sizeof(uint32_t) + 2 * sizeof(GaussianSplatting::IndirectDispatchLayout);
}

// The bundle retains K_res for future admissions. A standalone draw can
// emit at most one reference per splat of each registered row, even if the
// GPU draws every row. Count repeated instances separately. Never infer this
// bound from the atlas size, frustum visibility or a delayed GPU count.
inline uint32_t draw_splat_bound(uint32_t p_capacity, bool p_objects_only, uint64_t p_row_splats) {
	return p_objects_only && p_row_splats && p_row_splats < p_capacity ? uint32_t(p_row_splats) : p_capacity;
}

// The world's share of a splat cap: ceil(cap * F). The objects' share is the rest. PR-11a-3c2: only the fallback of a
// world whose coarsest cut is not known yet (WORLD_MIN_UNKNOWN below); a validated world keeps its coarsest cut instead.
inline uint64_t world_floor_splats(uint64_t p_cap) {
	return (p_cap * WORLD_FLOOR_NUMERATOR + WORLD_FLOOR_DENOMINATOR - 1u) / WORLD_FLOOR_DENOMINATOR;
}
// PR-11a-3c2 (plan section 2.2, C-M5): the world keeps the splats of its coarsest complete cut (splats_min, what the
// renderer's validation selected with the production selector, GaussianSplatRenderer::hlod_validate_splat_budget); the
// objects may take everything else of the cap ("objects first, the world's cut as the floor"). WORLD_MIN_UNKNOWN: no
// validated cut for this world yet, so the fixed floor F above protects it.
constexpr uint64_t WORLD_MIN_UNKNOWN = UINT64_MAX;
inline uint64_t world_keep_splats(uint64_t p_cap, uint64_t p_world_min) {
	return p_world_min == WORLD_MIN_UNKNOWN ? world_floor_splats(p_cap) : MIN(p_cap, p_world_min);
}
// P0-absent mode (ADR one-route §12.7, PR-1): the floor protects the world cut. Without a world cut there is nothing to
// protect, so the objects' share is the whole cap; applied anyway, it would silently halve every node-only scene.
inline uint64_t object_share_splats(uint64_t p_cap, bool p_world_present = true, uint64_t p_world_min = WORLD_MIN_UNKNOWN) {
	return p_world_present ? p_cap - world_keep_splats(p_cap, p_world_min) : p_cap;
}
inline double world_floor_records(double p_cap) {
	return p_cap * double(WORLD_FLOOR_NUMERATOR) / double(WORLD_FLOOR_DENOMINATOR);
}
inline double object_share_records(double p_cap) {
	return MAX(0.0, p_cap - world_floor_records(p_cap));
}
// The objects' share of the overlap records: at most C_view - F (C_view = the configured record cap, or the storage when
// none is configured), and never more than the allocated storage holds beyond the world's need (capped at its floor),
// so the world keeps min(world need, storage / 2) and is not degraded at all when the storage holds both.
// Without a world cut (P0 absent) the objects may use the whole allocated storage.
inline double object_share_records(double p_view_cap, double p_storage, double p_world_need, bool p_world_present = true) {
	if (!p_world_present) { return MAX(0.0, p_storage); }
	const double view = MAX(p_view_cap, p_storage);
	return MAX(0.0, MIN(object_share_records(view), p_storage - MIN(p_world_need, world_floor_records(p_storage))));
}

// The overlap storage is shared: the route grows it to the world's record need plus the objects' estimate
// (TileRenderer::ensure_hlod_overlap_capacity). The world's need is tracked apart from the storage, because a storage
// already grown for the objects is not the world's need: read as such, the same object demand is added on top of it
// again every frame, and a stationary view regrows the storage (reallocating the overlap buffers and rebuilding the
// sorter) until the record cap or the ledger headroom stops it.
struct OverlapWorldNeed {
	uint64_t world_records = 0; // The world's need the route last sized the storage for.
	uint64_t storage_records = 0; // The storage capacity right after that sizing (0: never sized).
	uint64_t source_world = 0; // Resource instance ID of the committed world, independent of snapshot epochs. Render thread only.

	// A retained sorter is still available, but its last world's share above this admission is not
	// demand of the replacement. Clearing storage_records would instead charge the entire sorter again.
	void commit_world(uint64_t p_source_world, uint64_t p_admitted_records) {
		if (source_world && p_source_world && source_world != p_source_world) {
			world_records = MIN(world_records, p_admitted_records);
		}
		source_world = p_source_world;
	}
};
// The world's own record need this frame: the tracked need while the storage is still the one the route last sized.
// Any other storage (the first frame, a measured-overflow growth, a new device) is read whole as the world's: at most one
// object estimate too much, once, after which the tracked need holds. Never below `p_seed` (the world's seed rule).
inline uint64_t world_overlap_need(const OverlapWorldNeed &p_tracked, uint64_t p_storage, uint64_t p_seed) {
	const bool same_storage = p_tracked.storage_records != 0 && p_storage == p_tracked.storage_records;
	return MAX(same_storage ? p_tracked.world_records : p_storage, p_seed);
}
// #1709: the world's part of this frame's single overlap growth, from the step-by-step rule it replaces: the measured
// overflow first (exactly), then the world's demand with its slack (or exactly when only that fits), the world only if its
// demand exceeds what the storage holds after the measured step. `exact`/`padded` are the request (headroom-independent;
// the growth charges it against the headroom); `storage` is what that request leaves, each step counted only if
// `p_fits(records)` says its storage fits the headroom, so a refused growth leaves the storage as it is (Codex P2 on
// #1766: a refused growth must not count as world need). Request and storage come from the same steps, so the size the
// route asks for and the size it reads as the world's share cannot differ (Codex P2 on #1766: a world slack the measured
// step already covers must not be asked for). Records are clamped by the caller.
struct WorldOverlapGrowthPlan {
	uint32_t exact = 0; // 0: neither step grows.
	uint32_t padded = 0;
	uint64_t storage = 0;
};
template <typename Fits>
inline WorldOverlapGrowthPlan world_overlap_growth_plan(uint64_t p_capacity, uint32_t p_measured, uint32_t p_world_exact,
		uint32_t p_world_padded, const Fits &p_fits) {
	WorldOverlapGrowthPlan plan;
	plan.storage = p_capacity;
	uint64_t requested = p_capacity; // What the request reaches when every step fits.
	if (p_measured > requested) {
		plan.exact = plan.padded = p_measured;
		requested = p_measured;
		if (p_fits(p_measured)) { plan.storage = p_measured; }
	}
	if (p_world_exact > requested) {
		const uint32_t padded = MAX(p_world_padded, p_world_exact);
		plan.exact = MAX(plan.exact, p_world_exact);
		plan.padded = MAX(plan.padded, padded);
	}
	if (p_world_exact > plan.storage && p_fits(p_world_exact)) {
		const uint32_t padded = MAX(p_world_padded, p_world_exact);
		plan.storage = MAX<uint64_t>(plan.storage, p_fits(padded) ? padded : p_world_exact);
	}
	return plan;
}
template <typename Fits>
inline uint64_t world_overlap_storage_after_growth(uint64_t p_capacity, uint32_t p_measured, uint32_t p_world_exact, uint32_t p_world_padded,
		const Fits &p_fits) {
	return world_overlap_growth_plan(p_capacity, p_measured, p_world_exact, p_world_padded, p_fits).storage;
}
// The absolute storage requirement of a view: the world's need plus the objects' estimate, counted once (32-bit clamp).
// Unchanged content gives an unchanged requirement, so a storage that already holds it is never grown again.
inline uint32_t world_plus_objects_overlap_records(uint64_t p_world_need, double p_object_records) {
	const double objects = std::isfinite(p_object_records) && p_object_records > 0.0 ? std::ceil(MIN(p_object_records, double(UINT32_MAX))) : 0.0;
	return uint32_t(MIN<uint64_t>(MIN<uint64_t>(p_world_need, UINT32_MAX) + uint64_t(objects), UINT32_MAX));
}
// What the route grows the storage to once the requirement above exceeds it: the world's need plus 3/2 of the objects'
// estimate (the slack grow_hlod_overlap_storage gives a measured overflow), so objects that move and whose estimate
// rises a little each frame do not reallocate the storage on every rise. The route falls back to the exact requirement
// when the slack does not fit the headroom. Whether to grow is still decided by the exact requirement.
inline uint32_t world_plus_objects_overlap_growth(uint64_t p_world_need, double p_object_records) {
	return world_plus_objects_overlap_records(p_world_need, std::isfinite(p_object_records) ? p_object_records * 1.5 : 0.0);
}

// Two caps (PR1b): S = max(1, max_splats) bounds what the WORLD can draw (the world contract clamps it to the world's
// data count), C = the view's performance cap the objects reserve from (C >= S; renderer get_hlod_view_splat_cap).
// The world's need W = min(leaf_count, S) is PR1a's world cap.
inline uint64_t world_need_splats(uint32_t p_leaf_count, int p_max_splats) {
	return MIN(uint64_t(p_leaf_count), uint64_t(MAX(1, p_max_splats)));
}

// Splat-ref capacity of the relative bundle: the world's need W plus what the rows can be admitted to (at most the
// object share of C), never above max(C, W). For an empty region it is PR1a's min(leaf_count, S).
// P0 absent (`p_world_present` false, leaf_count 0): the rows may fill the whole view cap.
inline uint32_t relative_capacity(uint32_t p_leaf_count, int p_max_splats, uint64_t p_view_cap, const InstanceRegion &p_region,
		bool p_world_present = true, uint64_t p_world_min = WORLD_MIN_UNKNOWN) {
	const uint64_t world = p_world_present ? world_need_splats(p_leaf_count, p_max_splats) : 0u;
	const uint64_t view = MAX(MAX(p_view_cap, uint64_t(1)), world);
	const uint64_t objects = MIN(p_region.row_splats, object_share_splats(view, p_world_present, p_world_min));
	return uint32_t(MIN(MIN(world + objects, view), uint64_t(UINT32_MAX)));
}

// PR-11a-3c2 (plan section 2.2, K3): the route's splat reserve K_res. Fixed when a world (or an objects-only bundle) is
// admitted: K_need = relative_capacity(...) without the instance tail (reserve_need below), then
// K_res = ceil(K_need x 5/4) rounded up to the sort padding (sorting_contract.h get_sort_padding: the sort buffers are
// that size anyway), never above the view cap C and never below K_need. Every bundle capacity, the sort buffers and the
// overlap seed are sized from K_res, not from max_splats, so lowering max_splats and raising it by up to a quarter (and
// objects that fill the tail) rebuild nothing. K_res sinks only with a new admission (another snapshot), never through
// max_splats. Raising max_splats above K_res is a re-admission (owner decision 10, GaussianSplatRenderer).
constexpr uint64_t SPLAT_RESERVE_NUMERATOR = 5;
constexpr uint64_t SPLAT_RESERVE_DENOMINATOR = 4;
inline uint32_t splat_reserve(uint64_t p_need, uint64_t p_view_cap) {
	const uint64_t need = MIN<uint64_t>(MAX<uint64_t>(p_need, 1u), UINT32_MAX);
	const uint64_t grown = MIN<uint64_t>((need * SPLAT_RESERVE_NUMERATOR + SPLAT_RESERVE_DENOMINATOR - 1u) / SPLAT_RESERVE_DENOMINATOR,
			UINT32_MAX);
	// get_sort_padding rounds to a power of two; above 2^31 that does not exist in 32 bits, so the grown value stands.
	const uint64_t padded = grown > (uint64_t(1) << 31) ? grown : uint64_t(GaussianSplatting::get_sort_padding(uint32_t(grown)).padded_elements);
	return uint32_t(MAX(need, MIN(padded, MAX<uint64_t>(p_view_cap, need))));
}
// The sorter a renderer starts with, before any bundle exists (#2045). Objects without a world get room for a small scene,
// not for the whole splat limit: the bundle of the scene grows the sorter to what its objects need, in the steps of
// splat_reserve(). A world (`p_world_view_cap`, 0 without one) starts with max_splats, as before.
constexpr uint32_t FIRST_OBJECT_SORT_SPLATS = 500000;
inline uint32_t first_sort_capacity(int p_max_splats, int p_world_view_cap) {
	const uint32_t limit = uint32_t(MAX(0, p_max_splats));
	return p_world_view_cap > 0 ? limit : MIN(limit, FIRST_OBJECT_SORT_SPLATS);
}
// K_res of a bundle. Objects without a world that fit the first sorter reserve no more than it holds: the padding would
// replace a sorter that is large enough.
inline uint32_t route_splat_reserve(uint64_t p_need, uint64_t p_view_cap, bool p_world_present) {
	const bool fits_first = !p_world_present && p_need <= FIRST_OBJECT_SORT_SPLATS;
	return splat_reserve(p_need, fits_first ? MIN<uint64_t>(p_view_cap, FIRST_OBJECT_SORT_SPLATS) : p_view_cap);
}

// The need K_res is sized from: the world's drawn budget plus the region's object splats (relative_capacity). The
// streamed world's reserved tail is NOT counted: the tail is placed from the capacity (the page budget prices the sort and
// scratch of the capacity), so counting it would make the capacity depend on itself. Objects the tail takes later fit the
// reserve's quarter of headroom, or the in-place region refresh raises the reserve (a regrowth, no bundle rebuild).
inline uint32_t reserve_need(uint32_t p_leaf_count, int p_max_splats, uint64_t p_view_cap, const InstanceRegion &p_region,
		bool p_world_present, uint64_t p_world_min) {
	return relative_capacity(p_leaf_count, p_max_splats, p_view_cap, p_region, p_world_present, p_world_min);
}

// #1472, the world's overlap-record seed: what a streamed or paged world's overlap storage is created with, before any
// frame measured or estimated its demand. It was 50 records for EVERY leaf (what a canonical warmup frame of the whole
// world would allocate), capped only by max_overlap_records: 100M records, 2.9 GB of the device ledger, for a 4.2M-leaf
// world whose cut is estimated at 2.7M records. The pool can only grow into what the seed leaves.
//
// The seed now follows the estimate: 3/2 of the splats the world can draw, W = min(leaf_count, max_splats) (PR1a's world
// cap; a drawn splat is at least one record, the rest is the slack every other growth of this storage gets). It is never
// above the former rule, and never below a floor that is cheap (2^20 records, about 30 MB) unless the former rule was
// already below it, so a small world is seeded exactly as before. The caller clamps it to the configured cap
// (TileRenderer::clamp_hlod_overlap_records), as before.
//
// A seed below a view's demand does not overflow: the storage is the cut's record budget (world_view_caps), so the
// selector holds the cut coarse instead, and the measured-overflow growth never sees it. The selector therefore reports
// the record demand its cap alone refused (CutHistory::Result::record_demand) and the route grows the storage to it at
// the same safe point, by the same call the objects' estimate uses (TileRenderer::ensure_hlod_overlap_capacity).
constexpr uint64_t WORLD_OVERLAP_RECORDS_PER_LEAF = 50; // The former seed rule: now only the upper bound.
constexpr uint64_t WORLD_OVERLAP_SEED_FLOOR_RECORDS = uint64_t(1) << 20;
inline uint32_t world_overlap_seed_records(uint32_t p_leaf_count, int p_max_splats) {
	const uint64_t every_leaf = uint64_t(p_leaf_count) * WORLD_OVERLAP_RECORDS_PER_LEAF;
	const uint64_t drawn = world_need_splats(p_leaf_count, p_max_splats);
	const uint64_t estimate = MAX<uint64_t>(drawn + drawn / 2u, WORLD_OVERLAP_SEED_FLOOR_RECORDS);
	return uint32_t(MIN<uint64_t>(MIN<uint64_t>(every_leaf, estimate), UINT32_MAX));
}
// The storage that admits a world cut of `p_world_demand` estimated records under the selector's admission factor, next
// to the objects' reserve the world's record budget is reduced by (one record of rounding margin). 0: no demand.
inline uint32_t world_demand_overlap_records(double p_world_demand, double p_object_records) {
	if (!std::isfinite(p_world_demand) || p_world_demand <= 0.0) { return 0u; }
	const double objects = std::isfinite(p_object_records) && p_object_records > 0.0 ? std::ceil(p_object_records) : 0.0;
	const double wanted = std::ceil(p_world_demand / gs_hlod_runtime::kRecordAdmissionFactor) + 1.0 + objects;
	return wanted >= double(UINT32_MAX) ? UINT32_MAX : uint32_t(wanted);
}
// A paid step needs no allocation margin. Preserve its world share for
// the first stationary cut, never the objects or the storage high-water
// mark. The current view retains its exact fractional cap separately.
inline bool recognize_used_world_records(OverlapWorldNeed &r_tracked, double p_used, uint32_t p_capacity, double p_paid) {
	if (r_tracked.storage_records != p_capacity || !std::isfinite(p_used) || !std::isfinite(p_paid) ||
			p_used <= 0.0 || p_paid > p_capacity || p_used > gs_hlod_runtime::kRecordAdmissionFactor * p_paid) { return false; }
	const double world = std::ceil(p_used / gs_hlod_runtime::kRecordAdmissionFactor);
	r_tracked.world_records = MAX(r_tracked.world_records, uint64_t(MIN(p_paid, world)));
	return true;
}

// The selector can refuse a refinement even though the shared storage
// already covers its exact cost. No allocation will then advance the
// tracked world share. Remember only the world part, so a moving object's
// reserve is neither lost nor added again on the next frame.
inline void recognize_funded_world_demand(OverlapWorldNeed &r_tracked, double p_demand, double p_objects,
		uint32_t p_physical, uint32_t p_admitted, uint32_t p_target) {
	if (r_tracked.storage_records != p_physical || !std::isfinite(p_objects) || p_objects < 0.0) { return; }
	const uint32_t world = world_demand_overlap_records(p_demand, 0.0);
	// A saturated request cannot prove that the entire demand fits.
	if (world == UINT32_MAX || (p_target && world > p_target)) { return; }
	if (double(world) + std::ceil(p_objects) <= double(MIN(p_physical, p_admitted))) {
		r_tracked.world_records = MAX<uint64_t>(r_tracked.world_records, world);
	}
}

// Keep the conservative request for growth. At an already paid boundary
// there is no allocation to pad: rounding up the objects and world
// separately plus a spare record could otherwise strand a cold view.
inline uint32_t streamed_world_record_request(OverlapWorldNeed &r_tracked, double p_demand, double p_objects,
		uint32_t p_physical, uint32_t p_admitted, uint32_t p_target) {
	const uint32_t need = world_demand_overlap_records(p_demand, p_objects);
	const uint32_t held = MIN(p_physical, p_admitted);
	if (need <= held && (!p_target || world_demand_overlap_records(p_demand, 0.0) <= p_target)) {
		recognize_funded_world_demand(r_tracked, p_demand, p_objects, p_physical, p_admitted, p_target);
		return need;
	}
	if (!std::isfinite(p_objects) || p_objects < 0.0) { return need; }
	const double room = double(held) - p_objects;
	const double paid = p_target ? MIN(room, double(p_target)) : room;
	if (!recognize_used_world_records(r_tracked, p_demand, p_physical, paid)) { return need; }
	// The same 80% test proved this fits. Round the sum once and guard
	// against the inverse floating-point division adding a record.
	return uint32_t(MIN(double(held), std::ceil(p_demand / gs_hlod_runtime::kRecordAdmissionFactor + p_objects)));
}

// What the route grows the storage to for that requirement: 3/2 of it (the slack grow_hlod_overlap_storage gives a
// measured overflow), so a camera whose demand rises a little each frame does not reallocate the storage on every rise.
// The route falls back to the exact requirement when the slack does not fit the headroom.
inline uint32_t world_demand_overlap_growth(uint32_t p_records) {
	return uint32_t(MIN<uint64_t>(uint64_t(p_records) + p_records / 2u, UINT32_MAX));
}

// The record target of a streamed world at 1920 x 1080: the seed's growth taken as the world's estimate, as storage at the admission
// factor, with the padding of a growth. The admission prices the pool with it.
inline uint32_t world_overlap_target(uint32_t p_growth) {
	return world_demand_overlap_growth(world_demand_overlap_records(p_growth, 0.0));
}
// The record limit of one streamed view: that target times its pixels, never below the target, never above what R_F may hold
// (`p_cap`). It follows from max_splats, the size and the budget alone, so the same view always has the same limit.
inline uint32_t view_overlap_limit(uint32_t p_target, uint64_t p_pixels, uint32_t p_cap) {
	constexpr double REFERENCE_PIXELS = 1920.0 * 1080.0;
	return uint32_t(MIN(double(p_target) * MAX(1.0, double(p_pixels) / REFERENCE_PIXELS), double(p_cap)));
}

// The record storage a route needs for one streamed view (#1727): the view's limit, beside every loaded object at its present distance
// with a growth's slack, so that nothing it was given back for grows it again; never below 5/4 of what the view was measured to use. A
// growth takes 3/2 of that, which is not spare then (record_storage_is_spare).
inline uint32_t record_storage_target(uint32_t p_view_limit, double p_object_records, uint32_t p_measured, uint32_t p_cap) {
	return MIN(p_cap, MAX(world_plus_objects_overlap_growth(p_view_limit, p_object_records), uint32_t(MIN<uint64_t>(uint64_t(p_measured) * 5u / 4u, UINT32_MAX))));
}
// Less than a quarter above it is not worth a new sorter.
inline bool record_storage_is_spare(uint32_t p_held, uint32_t p_target) {
	return p_target != 0 && uint64_t(p_held) * 4u >= uint64_t(p_target) * 5u;
}
// How long it is spare before it is replaced (an object that comes near and leaves again); at once if a larger pool waits. And how long that
// pool waits for it before it takes the room itself.
static constexpr uint64_t RECORD_STORAGE_SPARE_USEC = 1000000;
static constexpr uint64_t RECORD_STORAGE_WAIT_USEC = 3000000;
// A storage that grows again soon after it was exchanged has to be spare for twice as long the next time: a demand that goes up and down
// costs a few exchanges, not one each time.
static constexpr uint64_t RECORD_STORAGE_CALM_USEC = 60000000;
inline uint64_t record_storage_next_wait(uint64_t p_wait_usec, uint64_t p_since_exchange_usec) {
	return p_since_exchange_usec >= RECORD_STORAGE_CALM_USEC ? RECORD_STORAGE_SPARE_USEC : MIN(p_wait_usec * 2u, RECORD_STORAGE_CALM_USEC);
}

// One visible object's demand in one view.
struct ObjectDemand {
	uint64_t instance_key = 0; // Stable instance id (the node's ObjectID): breaks importance ties.
	uint32_t row = 0; // Bundle row (>= 1).
	uint32_t asset_index = 0; // Into InstanceRegion::assets.
	uint64_t splats = 0;
	uint64_t chunks = 0;
	double records = 0.0; // Overlap-record estimate (object_view_demand).
	double importance = 0.0; // Projected radius in pixels; larger is more important.
};

struct ObjectShare {
	uint64_t splats = 0;
	uint64_t nodes = 0;
	double records = 0.0;
};

struct Admission {
	LocalVector<uint32_t> admitted; // Indices into the demand array, in ascending row order.
	LocalVector<uint32_t> refused; // Indices into the demand array, in admission order.
	uint64_t splats = 0;
	uint64_t nodes = 0;
	double records = 0.0;
};

// Admission order: screen importance (descending), then the stable instance key, then the row. A NaN importance sorts
// as 0, so the order is total and the same view always admits the same objects.
inline bool admits_before(const ObjectDemand &p_a, const ObjectDemand &p_b) {
	const double ia = std::isfinite(p_a.importance) ? p_a.importance : 0.0;
	const double ib = std::isfinite(p_b.importance) ? p_b.importance : 0.0;
	if (ia != ib) { return ia > ib; }
	if (p_a.instance_key != p_b.instance_key) { return p_a.instance_key < p_b.instance_key; }
	return p_a.row < p_b.row;
}

// ADR 4.5: objects are admitted in admits_before() order while the cumulative reserve fits the object share of every
// cap. An object that does not fit is refused whole and the next one is still tried: objects are never dropped as a
// group because one of them does not fit.
inline void admit_objects(const ObjectDemand *p_demands, uint32_t p_count, const ObjectShare &p_share, Admission &r_admission) {
	r_admission = Admission();
	LocalVector<uint32_t> order;
	order.resize(p_count);
	for (uint32_t i = 0; i < p_count; ++i) { order[i] = i; }
	std::sort(order.ptr(), order.ptr() + p_count, [&](uint32_t a, uint32_t b) { return admits_before(p_demands[a], p_demands[b]); });
	for (uint32_t k = 0; k < p_count; ++k) {
		const ObjectDemand &d = p_demands[order[k]];
		const bool records_ok = std::isfinite(d.records) && d.records >= 0.0 && r_admission.records + d.records <= p_share.records;
		if (d.splats <= p_share.splats - r_admission.splats && d.chunks <= p_share.nodes - r_admission.nodes && records_ok) {
			r_admission.splats += d.splats;
			r_admission.nodes += d.chunks;
			r_admission.records += d.records;
			r_admission.admitted.push_back(order[k]);
		} else {
			r_admission.refused.push_back(order[k]);
		}
	}
	std::sort(r_admission.admitted.ptr(), r_admission.admitted.ptr() + r_admission.admitted.size(),
			[&](uint32_t a, uint32_t b) { return p_demands[a].row < p_demands[b].row; });
}

// Why the last main view did not draw a splat object, for the warning of its node.
struct UndrawnObject {
	enum Cause { DRAWN, VIEW_SPLATS, VIEW_RECORDS, MEMORY };
	Cause cause = DRAWN;
	uint64_t needed = 0; // VIEW_SPLATS: the splats of all objects in the view.
	uint64_t limit = 0; // VIEW_SPLATS: in splats. MEMORY: in bytes.
};

struct UndrawnObjects {
	LocalVector<uint64_t> over_view; // Instance keys the view's admission refused, ascending.
	LocalVector<uint64_t> over_memory; // Instance keys refused before any view, ascending.
	bool all_over_memory = false; // No bundle of the objects fits, so none is drawn.
	uint64_t refused_splats = 0;
	uint64_t view_splats = 0;
	uint64_t splat_limit = 0;
	uint64_t memory_limit = 0;

	// view_splats alone is no change: it moves with the camera.
	bool same_as(const UndrawnObjects &p_other) const {
		const auto equal = [](const LocalVector<uint64_t> &p_a, const LocalVector<uint64_t> &p_b) {
			return p_a.size() == p_b.size() && std::equal(p_a.ptr(), p_a.ptr() + p_a.size(), p_b.ptr());
		};
		return equal(over_view, p_other.over_view) && equal(over_memory, p_other.over_memory) && all_over_memory == p_other.all_over_memory &&
				refused_splats == p_other.refused_splats && splat_limit == p_other.splat_limit && memory_limit == p_other.memory_limit;
	}
	UndrawnObject find(uint64_t p_key) const {
		const auto has = [p_key](const LocalVector<uint64_t> &p_keys) {
			return std::binary_search(p_keys.ptr(), p_keys.ptr() + p_keys.size(), p_key);
		};
		if (all_over_memory || has(over_memory)) { return { UndrawnObject::MEMORY, 0, memory_limit }; }
		if (!has(over_view)) { return {}; }
		return { view_splats > splat_limit ? UndrawnObject::VIEW_SPLATS : UndrawnObject::VIEW_RECORDS, view_splats, splat_limit };
	}
};

// The world cut's caps after the objects reserved theirs (ADR 4.5): splats min(W, C - R), where W = min(leaf_count, S) is
// the world's need and C the view cap (a streamed atlas caps it further); records: the overlap storage minus the objects'
// estimate (the storage is grown to hold both, see TileRenderer::ensure_hlod_overlap_capacity). The admission never
// reserves more than the object share C - F, so the world keeps min(W, F) at least; when W + R <= C nothing is taken
// from the world at all. Without objects these are the PR1a caps exactly.
inline void world_view_caps(uint32_t p_leaf_count, int p_max_splats, uint64_t p_view_cap, bool p_streaming, uint64_t p_stream_records,
		double p_records, const Admission &p_admission, uint64_t &r_splat_budget, double &r_record_budget) {
	const uint64_t need = world_need_splats(p_leaf_count, p_max_splats);
	const uint64_t view = MAX(MAX(p_view_cap, uint64_t(1)), need);
	const uint64_t world = MIN(need, view - MIN(p_admission.splats, view));
	r_splat_budget = p_streaming ? MIN(world, p_stream_records) : world;
	r_record_budget = p_records - p_admission.records;
}

constexpr double kObjectNearFraction = 0.25; // Of the object's radius; see object_view_demand().
// One object's view demand: false when its bounding sphere (asset bounds under R s + T) is outside the frustum (the
// object is not visible in this view: it reserves nothing and is not refused). Otherwise its importance (projected
// radius in pixels) and its overlap-record estimate, with the selector's own function (estimate_overlap_records in
// lod/hlod_runtime_selection.h), raised to the near-surface estimate where that is higher.
inline bool object_view_demand(const InstanceAsset &p_asset, const Vector3 &p_world_center, float p_uniform_scale,
		const Plane *p_frustum, bool p_frustum_enabled, const Vector3 &p_camera, double p_focal_pixels, double p_tile_area,
		double &r_importance, double &r_records, double p_displacement_margin = 0.0, bool p_orthographic = false) {
	const double scale = std::fabs(double(p_uniform_scale));
	const double rest_radius = double(p_asset.bounds_radius) * scale;
	const double radius = rest_radius + std::sqrt(3.0) * MAX(0.0, p_displacement_margin);
	if (p_frustum_enabled && p_frustum) {
		for (int i = 0; i < 6; ++i) {
			if (double(p_frustum[i].distance_to(p_world_center)) > radius) { return false; }
		}
	}
	if (p_orthographic) {
		// One-route PR-9: p_focal_pixels is the orthographic view's pixels per metre; neither term depends on the distance
		// (the selector's orthographic cost rule).
		const double tile_area = p_tile_area > 0.0 ? p_tile_area : 1.0;
		r_importance = radius * p_focal_pixels;
		r_records = gs_hlod_runtime::estimate_overlap_records_orthographic(double(p_asset.splat_count), p_asset.footprint * scale * scale,
				p_focal_pixels, tile_area);
		return true;
	}
	const double dx = double(p_world_center.x) - double(p_camera.x);
	const double dy = double(p_world_center.y) - double(p_camera.y);
	const double dz = double(p_world_center.z) - double(p_camera.z);
	const double dist = std::sqrt(dx * dx + dy * dy + dz * dz);
	r_importance = radius * p_focal_pixels / MAX(dist, 1.0e-6);
	const double tile_area = p_tile_area > 0.0 ? p_tile_area : 1.0;
	// Enlarging the ball by the displacement margin must not reduce the record estimate.
	r_records = gs_hlod_runtime::estimate_overlap_records(double(p_asset.splat_count),
			p_asset.footprint * scale * scale * gs_hlod_runtime::inflated_radius_footprint_scale(rest_radius, radius), dist, radius,
			p_focal_pixels, tile_area, p_frustum ? gs_hlod_runtime::view_angle_factor(p_frustum) : 1.0);
	// That estimate spreads the splats over the ball. An imported object can be a dense core with a few outliers, far above it
	// for a camera near the core, so an object never costs less than with all its splats at the near surface of the ball,
	// at least kObjectNearFraction x radius away (the rule before #1734).
	const double near_distance = MAX(MAX(dist - radius, 1.0e-6), kObjectNearFraction * radius);
	const double margin_ratio = MAX(1.0, radius / MAX(1.0e-6, rest_radius)); // Keeps the margin from lowering it inside the ball.
	r_records = MAX(r_records, double(p_asset.splat_count) + p_asset.footprint * scale * scale * margin_ratio * margin_ratio *
					p_focal_pixels * p_focal_pixels / (MAX(near_distance * near_distance, 1.0e-12) * tile_area));
	return true;
}

// The draw records of one admitted row: one DrawnNodeGPU per chunk of its asset, all naming the row (instance_id) and the
// chunk's table index after the world's `p_world_nodes` nodes, all with the row's per-view offset.
inline void append_instance_draws(const InstanceRegion &p_region, uint32_t p_world_nodes, uint32_t p_row, uint32_t p_asset_index,
		const Vector3 &p_camera_offset, LocalVector<DrawnNodeGPU> &r_draws) {
	const InstanceAsset &asset = p_region.assets[p_asset_index];
	for (uint32_t c = 0; c < asset.chunk_count; ++c) {
		r_draws.push_back(gs_hlod_gpu::make_drawn_node(p_row, p_world_nodes + asset.first_chunk + c, p_camera_offset));
	}
}

// The per-view offset of an instance record: T - camera in double (c = 0), converted to float last.
inline bool instance_camera_offset(const Vector3 &p_translation, const gs_world_frame::PreciseCoord &p_origin,
		const gs_world_frame::PreciseCoord &p_camera, Vector3 &r_offset) {
	gs_world_frame::PrecisePlacement placement;
	if (!gs_world_frame::PrecisePlacement::from_frame_transform(Transform3D(Basis(), p_translation), p_origin, placement)) {
		return false;
	}
	return gs_world_frame::camera_relative_offset(placement, gs_world_frame::PreciseCoord(), p_camera, r_offset);
}

} // namespace gs_hlod_bundle

#endif // GS_HLOD_WORLD_INSTANCES_H
