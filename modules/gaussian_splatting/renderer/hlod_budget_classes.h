#ifndef GS_HLOD_BUDGET_CLASSES_H
#define GS_HLOD_BUDGET_CLASSES_H

#include <cstdint>

// PR-11a-3c (docs/architecture/adr-one-route-many-producers.md section 13): the HLOD route's budget rules, pure, so every
// boundary is a CPU doctest. c1 adds the object admission at registration; the budget classes O/F/W and the route budget G
// follow in c3.
//
// Object admission (c1, plan section 2.1). A changed object set (an object spawned or its asset replaced) is admitted BEFORE
// the sorter grows and before any table is allocated: the old bundle stays where it is, so the check is old + new against
// the route's limit. "New" is what the refresh adds next to the live bytes:
// - the candidate's region tables (the new bundle's bytes without the atlas it takes over from the old one),
// - the growth of the sort buffers (the sorter frees and reallocates on growth, so the growth is new bytes),
// - the frame scratch of the added records (prepare_hlod_scratch sizes it from world + region).
// What does not fit is refused as a whole asset with INSTANCE_OVER_ROUTE_BUDGET; the bundle contract covers the admitted set,
// so the old bundle stays current and keeps drawing (no brake, no rebuild). In c1 the limit is the route's existing ledger
// limit (L, or the test override); c3 replaces it with G.
namespace gs_hlod_budget {

// The key of an object the route refused at registration (GaussianSplatRenderer::get_hlod_instance_refusal()).
static constexpr const char *INSTANCE_OVER_ROUTE_BUDGET = "hlod_instance_over_route_budget";

struct ObjectAdmissionInputs {
	uint64_t limit = 0; // The route's ledger limit (DeviceVramLedger::limit()).
	uint64_t live_bytes = 0; // The live measurement: the old bundle, its sort buffers and every deferred free included.
	uint64_t owned_cap = 0; // The HLOD-owned cap of a streamed bundle (hlod_owned_cap_for(true, limit)).
	uint64_t candidate_bundle_bytes = 0; // The new bundle's bytes, atlas included (hlod_bundle_bytes()).
	uint64_t retained_atlas_bytes = 0; // The atlas the candidate takes over from the old bundle (not allocated again).
	uint64_t sort_bytes = 0; // The sort buffers allocated now (GpuSortingPipeline::get_allocated_buffer_bytes()).
	uint32_t sort_capacity = 0; // Their capacity in elements.
	uint32_t needed_sort_capacity = 0; // What the candidate's relative capacity needs.
	uint64_t scratch_bytes_per_record = 0; // TileRenderer::get_hlod_scratch_reservation() per record.
	uint64_t old_region_records = 0; // Region records of the old bundle.
	uint64_t new_region_records = 0; // Region records of the candidate.
};

struct ObjectAdmission {
	bool admitted = false;
	uint64_t required_bytes = 0; // live + new; UINT64_MAX when an input overflows or is malformed.
	uint64_t new_bytes = 0; // What the refresh adds next to the live bytes.
};

// What a sort growth to p_needed elements adds next to the live bytes, scaled from the bytes allocated now (the sorter's
// buffers are linear in their capacity). PR-11a-3c2 (review MED-1): the new sort is built next to the old one and the old
// one is freed only after the frames in flight, so the WHOLE new sort is charged on top of the live bytes, which still hold
// the old one (old + new, not new - old). Nothing when the capacity suffices; a sorter with nothing allocated yet charges
// nothing (the caller's after-allocation measurement still bounds it).
inline uint64_t sort_rebuild_bytes(uint64_t p_sort_bytes, uint32_t p_capacity, uint32_t p_needed) {
	if (p_needed <= p_capacity || p_capacity == 0 || p_sort_bytes == 0) { return 0; }
	const uint64_t per_element = (p_sort_bytes + p_capacity - 1) / p_capacity;
	return uint64_t(p_needed) * per_element;
}

inline ObjectAdmission admit_registered_objects(const ObjectAdmissionInputs &p_in) {
	ObjectAdmission out;
	if (p_in.candidate_bundle_bytes < p_in.retained_atlas_bytes || p_in.candidate_bundle_bytes > p_in.owned_cap) {
		out.required_bytes = UINT64_MAX;
		return out;
	}
	const uint64_t tables = p_in.candidate_bundle_bytes - p_in.retained_atlas_bytes;
	const uint64_t sort = sort_rebuild_bytes(p_in.sort_bytes, p_in.sort_capacity, p_in.needed_sort_capacity);
	const uint64_t added_records = p_in.new_region_records > p_in.old_region_records ? p_in.new_region_records - p_in.old_region_records : 0;
	if (p_in.scratch_bytes_per_record != 0 && added_records > UINT64_MAX / p_in.scratch_bytes_per_record) {
		out.required_bytes = UINT64_MAX;
		return out;
	}
	const uint64_t scratch = added_records * p_in.scratch_bytes_per_record;
	if (sort > UINT64_MAX - tables || scratch > UINT64_MAX - tables - sort) {
		out.required_bytes = UINT64_MAX;
		return out;
	}
	out.new_bytes = tables + sort + scratch;
	if (out.new_bytes > UINT64_MAX - p_in.live_bytes) {
		out.required_bytes = UINT64_MAX;
		return out;
	}
	out.required_bytes = p_in.live_bytes + out.new_bytes;
	out.admitted = out.required_bytes <= p_in.limit;
	return out;
}

// The refusal key of an admission (tests/ci/test_hlod_refusal_table.py derives it from the literal returns below).
inline const char *object_admission_refusal_reason(const ObjectAdmission &p_admission) {
	if (p_admission.admitted) { return nullptr; }
	return "hlod_instance_over_route_budget";
}

// PR-11a-3c2 (plan section 2.2, owner decision 10): why a max_splats value (set_max_splats, a quality preset, LOD off, a
// world contract) was refused on the HLOD route. The old value stays. tests/ci/test_hlod_refusal_table.py derives the keys
// from the literal returns below.
enum class MaxSplatsRefusal {
	NONE,
	// The world's coarsest complete cut (the production selector, frustum off, every node visible; LOD off: every leaf)
	// does not fit the value.
	BELOW_COARSEST_CUT,
	// As above, but because the nodes the coarsest cut needs are not resident (a paged world before its children stream).
	BELOW_COARSEST_CUT_MISSING_RESIDENCY,
	// Above the route's splat reserve K_res, and a sort of the new reserve next to the old one does not fit the limit.
	ABOVE_ROUTE_RESERVE,
};

inline const char *max_splats_refusal_reason(MaxSplatsRefusal p_refusal) {
	switch (p_refusal) {
		case MaxSplatsRefusal::BELOW_COARSEST_CUT:
			return "max_splats_below_coarsest_cut";
		case MaxSplatsRefusal::BELOW_COARSEST_CUT_MISSING_RESIDENCY:
			return "max_splats_below_coarsest_cut:missing_residency";
		case MaxSplatsRefusal::ABOVE_ROUTE_RESERVE:
			return "max_splats_above_route_reserve";
		case MaxSplatsRefusal::NONE:
			break;
	}
	return nullptr;
}

} // namespace gs_hlod_budget

#endif // GS_HLOD_BUDGET_CLASSES_H
