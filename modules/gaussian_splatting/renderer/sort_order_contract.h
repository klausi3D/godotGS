#ifndef GS_SORT_ORDER_CONTRACT_H
#define GS_SORT_ORDER_CONTRACT_H

// #1544 (ADR instanced HLOD §9.3, A2b-1): sort stability is a refusing contract, not a preference.
//
// Every sorter reports whether the algorithm it runs is stable (IGPUSorter::is_stable_sort()). The
// depth (pre-)sort and the overlap (tile) sort each record the report of the sorter that actually ran.
// A frame in which either ran unstable reports instanced_sort_not_stable and withholds every placement
// in its cut (withheld_order_contract). Placements do not exist yet (A5), so the cut holds none and the
// base world draws as before; the refusal surface exists so placements cannot arrive without it.
//
// What remains open (A2b-2, with A3/A4): the depth stage takes its slots from atomicAdd
// (compute/depth_compute.glsl write_index). The depth-sort key is (fp32 depth, 32-bit identity tie),
// so the slots decide the order only for keys equal in all 64 bits, which the stable radix leaves in
// slot order. The depth-sort order audit (compute/depth_sort_order_audit.glsl) counts those adjacent
// equal pairs (depth_sort_equal_key_pairs) so that remaining dependence is visible, never silent.

#include "core/string/ustring.h"

#include <cstddef>
#include <cstdint>

#ifdef TESTS_ENABLED
#include "core/os/os.h"

#include <atomic>
#endif

namespace GaussianSplatting {

inline bool depth_presort_required(bool p_hlod, uint32_t p_tile_key_bits) {
	return !p_hlod || p_tile_key_bits != 64u;
}

// Per-stage report: an omitted pre-sort is neither a stable sort nor a missing measurement.
enum class SortStabilityState : uint8_t {
	NOT_MEASURED = 0, // no sort of this stage has run yet
	STABLE = 1,
	NOT_STABLE = 2,
	OMITTED = 3, // HLOD with exact tile depth keys; the tile order replaces the pre-sort
};

inline const char *sort_stability_state_name(SortStabilityState p_state) {
	switch (p_state) {
		case SortStabilityState::OMITTED:
			return "omitted";
		case SortStabilityState::STABLE:
			return "stable";
		case SortStabilityState::NOT_STABLE:
			return "not_stable";
		case SortStabilityState::NOT_MEASURED:
		default:
			return "not_measured";
	}
}

struct SortStageReport {
	SortStabilityState state = SortStabilityState::NOT_MEASURED;
	uint64_t sorts = 0; // sorts of this stage that ran
	uint64_t not_stable_sorts = 0; // of those, sorts whose sorter reported itself unstable
	String algorithm; // IGPUSorter::get_algorithm_name() of the sorter that ran last
	uint64_t omissions = 0;

	void record_omitted() {
		state = SortStabilityState::OMITTED;
		algorithm = String();
		omissions++;
	}

	void record(bool p_sorter_stable, const String &p_algorithm) {
		sorts++;
		algorithm = p_algorithm;
		if (p_sorter_stable) {
			state = SortStabilityState::STABLE;
		} else {
			state = SortStabilityState::NOT_STABLE;
			not_stable_sorts++;
		}
	}
};

struct SortOrderContractVerdict {
	// "stable", "not_stable" or "not_measured" (no stage has reported yet).
	SortStabilityState state = SortStabilityState::NOT_MEASURED;
	bool instanced_sort_not_stable = false;
	uint32_t withheld_order_contract = 0; // placements withheld from the cut by this contract
};

// Placements in a view's cut. None exist before A5; the contract counts withholding against this.
static constexpr uint32_t kPlacementsInCutBeforeInstancing = 0u;

// An omitted stage supplies no stability claim. The overlap sort must report before an omitted
// pre-sort can accompany a stable frame; any unstable stage still refuses placements.
inline SortOrderContractVerdict evaluate_sort_order_contract(const SortStageReport &p_depth, const SortStageReport &p_overlap,
		uint32_t p_placements_in_cut) {
	SortOrderContractVerdict verdict;
	const bool any_reported = p_depth.state == SortStabilityState::STABLE || p_overlap.state == SortStabilityState::STABLE;
	const bool any_unstable = p_depth.state == SortStabilityState::NOT_STABLE || p_overlap.state == SortStabilityState::NOT_STABLE;
	if (!any_reported && !any_unstable) {
		return verdict;
	}
	verdict.state = any_unstable ? SortStabilityState::NOT_STABLE : SortStabilityState::STABLE;
	verdict.instanced_sort_not_stable = any_unstable;
	verdict.withheld_order_contract = any_unstable ? p_placements_in_cut : 0u;
	return verdict;
}

// Host mirror of AuditStats (compute/depth_sort_order_audit.glsl, set 0 binding 2). Cumulative; never cleared.
struct DepthSortOrderStatsGPU {
	uint32_t equal_key_pairs = 0; // depth_sort_equal_key_pairs: adjacent sorted depth keys equal in every word
	uint32_t passes = 0; // dispatches of the audit
	uint32_t audited_keys = 0; // sum of the element counts the audit read (wraps)
	uint32_t reserved = 0;
};
static_assert(sizeof(DepthSortOrderStatsGPU) == 16, "DepthSortOrderStatsGPU must match the 16-byte AuditStats SSBO");
static_assert(offsetof(DepthSortOrderStatsGPU, passes) == 4, "passes is the second AuditStats word");

// Host mirror of AuditControl (compute/depth_sort_order_audit.glsl push constant).
struct DepthSortOrderControlGPU {
	uint32_t key_words = 2; // 1: 32-bit keys, 2: 64-bit keys
	uint32_t capacity = 0; // keys the keys buffer holds; the audit never reads past it
	uint32_t reserved0 = 0;
	uint32_t reserved1 = 0;
};
static_assert(sizeof(DepthSortOrderControlGPU) == 16, "DepthSortOrderControlGPU must match the 16-byte push constant");

// Local size of the audit (GS_DEPTH_ORDER_AUDIT_LOCAL_SIZE in the shader).
static constexpr uint32_t kDepthSortOrderAuditLocalSize = 256u;

} // namespace GaussianSplatting

#ifdef TESTS_ENABLED
// Test-only forcing hooks for the A2b-1 controls. Change only between frames.
namespace GSSortOrderTestControl {
// The radix sorter reports itself unstable (the report the contract reads); its sort is unchanged.
inline std::atomic<bool> force_radix_reports_unstable{ false };
// The depth-sort order audit is not recorded (control: the equal-pair signal disappears and the
// missing audit is counted).
inline std::atomic<bool> disable_depth_order_audit{ false };
// depth_compute.glsl writes tie word 0 for every splat, so splats at bitwise-equal depth have equal
// 64-bit depth keys (forces the slot-ordered ties the audit must see).
inline std::atomic<bool> force_depth_tie_zero{ false };
// Old/new comparison in one binary; changes only between frames. The environment variable does the same for a
// whole process (image and timing runs outside the GPU harness).
inline std::atomic<bool> force_hlod_presort{ false };
inline bool hlod_presort_forced() {
	static const bool from_environment = OS::get_singleton() && OS::get_singleton()->get_environment("GODOTGS_TEST_FORCE_HLOD_PRESORT") == "1";
	return from_environment || force_hlod_presort.load();
}
// Reverse the compacted splat slots (keys, refs and HLOD sidecar together) on alternate frames.
// This deliberately synchronous test hook runs before the optional pre-sort, never in production.
inline std::atomic<bool> permute_splat_slots{ false };
inline std::atomic<uint64_t> permuted_splat_pairs{ 0 };

inline uint32_t depth_shader_variant() { return uint32_t(force_depth_tie_zero.load()); }
inline String depth_shader_defines() {
	return force_depth_tie_zero.load() ? String("#define GS_TEST_DEPTH_TIE_ZERO 1\n") : String();
}
inline void reset() {
	force_radix_reports_unstable.store(false);
	disable_depth_order_audit.store(false);
	force_depth_tie_zero.store(false);
	force_hlod_presort.store(false);
	permute_splat_slots.store(false);
	permuted_splat_pairs.store(0);
}
} // namespace GSSortOrderTestControl
#endif

#endif // GS_SORT_ORDER_CONTRACT_H
