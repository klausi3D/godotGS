#pragma once

#include "../core/gaussian_splat_hlod_runtime_data.h"
#include "../lod/hlod_runtime_selection.h"

#include <cfloat>
#include <cstdint>

// One-route PR-7 (owner decision OD-3, docs/architecture/adr-one-route-many-producers.md section 12.7.4): LOD off is a
// leaves cut on the relative HLOD path. The world stays on the HLOD route and draws its leaves only, at full detail; it
// is never thinned and never moved to another route. A leaves cut the view's caps (splat, node, record and page caps,
// after the objects' reserve) cannot hold is refused: NOT_ADMITTED, with its own reason key
// (hlod_lod_off_refusal_reason()) and counter (render stat hlod_lod_off_not_admitted_frames). The refused view draws no
// world splats; its admitted objects still draw. Pure, so the policy and the verdict are CPU doctests
// (tests/test_hlod_lod_off_cut.cpp); GaussianSplatRenderer::prepare_hlod_frame() applies them.
//
// The selector (lod/hlod_runtime_selection.*, in the Tier A tree key) is not changed: a leaves cut is the selector's own
// cut at the smallest positive threshold. A validated tree gives every interior node a positive geometric error
// (core/gaussian_splat_hlod_tree.cpp), so every visible interior node asks for refinement and the cut reaches the
// leaves unless a cap or missing residency stops it. The verdict below then decides from the FINAL cut alone; a cut that
// still names an interior node is never drawn. Intermediate selection state is not a refusal: the selector sets
// budget_bound (and first_cap_refused_node, page_refused_groups) when the root alone is over a cap and keeps it after its
// bootstrap refined to a frontier that fits (Codex review of #1583), so a leaves cut far below every cap would read as
// refused.
namespace gs_hlod_lod_off {

// The selection policy of a leaves cut, applied to a view request (gs_hlod_runtime::ViewSpec or CutRequest). No
// cross-fade and no temporal fade: the drawn set is exactly the cut, never a parent blended over it.
template <typename Request>
inline void apply_leaves_policy(Request &r_request) {
	r_request.tau_pixels = DBL_MIN;
	r_request.crossfade = false;
	r_request.fade_frames = 0u;
}

enum class Verdict {
	LEAVES, // The final cut is leaves only and fits the splat, node and record caps: the complete leaves cut of this view.
	LOADING, // A streamed world whose leaves are not all resident yet: the final cut keeps an interior node for residency.
	NOT_ADMITTED, // The final cut keeps an interior node, exceeds a cap, or cannot be checked (no diagnostics).
};

// The final cut of the view and the caps it was selected under (the world instance's caps).
struct CutFacts {
	bool diagnostics = false; // The selection's own result for this view is available. False: fail closed.
	bool residency_missed = false; // The final cut met a visible child that is not resident.
	uint32_t selected_nodes = 0;
	uint64_t selected_splats = 0;
	double estimated_records = 0.0;
	uint64_t splat_cap = 0;
	uint32_t node_cap = 0;
	double record_budget = 0.0; // The record cap before the selector's admission factor.
};

// The facts of a final cut. Deliberately ignores budget_bound, first_cap_refused_node and page_refused_groups: they
// describe the selection's way to the cut (a bootstrap past an over-cap root), not the cut itself.
inline CutFacts final_cut_facts(const gs_hlod_runtime::CutHistory::Result &p_cut, uint64_t p_splat_cap, uint32_t p_node_cap,
		double p_record_budget) {
	CutFacts facts;
	facts.diagnostics = p_cut.status == gs_hlod_runtime::CutHistory::COMPLETE || p_cut.status == gs_hlod_runtime::CutHistory::EMPTY;
	facts.residency_missed = p_cut.residency_missed_count > 0;
	facts.selected_nodes = p_cut.selected_count;
	facts.selected_splats = p_cut.selected_splats;
	facts.estimated_records = p_cut.estimated_records;
	facts.splat_cap = p_splat_cap;
	facts.node_cap = p_node_cap;
	facts.record_budget = p_record_budget;
	return facts;
}

// `p_count` drawn nodes, `p_node_of(i)` names the i-th. They must be the cut the facts describe.
template <typename NodeOf>
inline Verdict classify(const GaussianSplatHlodRuntimeData &p_data, uint32_t p_count, NodeOf p_node_of, const CutFacts &p_facts) {
	if (!p_facts.diagnostics || p_count != p_facts.selected_nodes) {
		return Verdict::NOT_ADMITTED;
	}
	uint64_t splats = 0;
	for (uint32_t i = 0; i < p_count; ++i) {
		const uint32_t node = p_node_of(i);
		if (node >= uint32_t(p_data.nodes.size())) {
			return Verdict::NOT_ADMITTED;
		}
		if (!p_data.nodes[node].topology.is_leaf()) {
			return p_facts.residency_missed ? Verdict::LOADING : Verdict::NOT_ADMITTED;
		}
		splats += p_data.nodes[node].topology.payload_count;
	}
	// The drawn leaves themselves must fit every cap; the drawn splats are counted here and must match the selector's.
	if (splats != p_facts.selected_splats || splats > p_facts.splat_cap || p_count > p_facts.node_cap ||
			!(p_facts.estimated_records <= gs_hlod_runtime::kRecordAdmissionFactor * p_facts.record_budget)) {
		return Verdict::NOT_ADMITTED;
	}
	return Verdict::LEAVES;
}

// The refusal key of a verdict (docs/reference/hlod_refusal_owners.json, source hlod_lod_off_refusal), or nullptr.
inline const char *hlod_lod_off_refusal_reason(Verdict p_verdict) {
	if (p_verdict == Verdict::NOT_ADMITTED) {
		return "hlod_lod_off_leaves_not_admitted";
	}
	return nullptr;
}

} // namespace gs_hlod_lod_off
