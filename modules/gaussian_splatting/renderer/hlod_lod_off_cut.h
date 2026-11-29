#pragma once

#include "../core/gaussian_splat_hlod_runtime_data.h"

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
// leaves unless a cap or missing residency stops it. The verdict below then decides; a cut that still names an interior
// node is never drawn.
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
	LEAVES, // Every drawn node is a leaf and no cap refused anything: the complete leaves cut of this view.
	LOADING, // A streamed world whose leaves are not all resident yet, with nothing refused by a cap.
	NOT_ADMITTED, // A cap refused part of the leaves cut, or the cut names an interior node for any other reason.
};

struct CutFacts {
	bool cap_refused = false; // budget_bound, a first cap-refused node or a page-refused group of the selection
	bool residency_missed = false; // the selection met a visible child that is not resident
};

// `p_node_of(i)` names the i-th drawn node.
template <typename NodeOf>
inline Verdict classify(const GaussianSplatHlodRuntimeData &p_data, uint32_t p_count, NodeOf p_node_of, const CutFacts &p_facts) {
	if (p_facts.cap_refused) {
		return Verdict::NOT_ADMITTED;
	}
	for (uint32_t i = 0; i < p_count; ++i) {
		const uint32_t node = p_node_of(i);
		if (node >= uint32_t(p_data.nodes.size())) {
			return Verdict::NOT_ADMITTED;
		}
		if (!p_data.nodes[node].topology.is_leaf()) {
			return p_facts.residency_missed ? Verdict::LOADING : Verdict::NOT_ADMITTED;
		}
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
