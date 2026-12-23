#ifndef GS_HLOD_RUNTIME_SELECTION_H
#define GS_HLOD_RUNTIME_SELECTION_H

#include "../core/gaussian_splat_hlod_runtime_data.h"
#include "hlod_transition.h"
#include "core/math/plane.h"

namespace gs_hlod_runtime {

// Overlap-record estimate (ADR 6.5): the distance used for a node's footprint term is never smaller than this fraction
// of the node's bounding radius, so a camera inside a node's sphere (or in the shell up to radius x 1.25 outside it) gets
// a finite estimate. A heuristic, not a bound (see CutHistory::select()).
constexpr double kCostInsideDistanceFraction = 0.25;
// The admission factor of the overlap-record cap (ADR 6.5): a cut is admitted while its record estimate stays within this
// fraction of the record budget (the allocated overlap storage). The estimate is a heuristic, so the rest is its margin.
constexpr double kRecordAdmissionFactor = 0.8;
// Refinement band factor h (ADR 6.4, 6.7): a node with tau < e <= h x tau sits in its band. Without the cross-fade the
// band is threshold hysteresis; with it (CutRequest::crossfade) the band is the parent -> children blend.
constexpr double kRefineBandFactor = 1.25;
// #1450: the finest splat a main view refines into, as the mean 3-sigma diameter in pixels of a node's splats. Without a
// limit the cut took levels whose splats are far below a pixel, and the per-splat size tests of the depth pass then dropped
// them one by one, which left holes in far ground.
// The value is a measured compromise, NOT derived from sampling. Two samples across a splat would ask for 2 px, but merged
// levels are darker and cover less than the levels they replace (#1741), so at 2 px a far view of a large streamed world is
// further from its reference than it was without the limit. 1 px is closest there and costs up to twice the GPU time. 1.5 px
// was closer to the reference than no limit in the five views measured for #1450 (RTX 3090, 1080p). Measure it again once
// #1741 or #1737 (opacity of sub-pixel splats) changes what a level looks like. Not a setting: it is the route's own rule.
constexpr double kResolvableSplatPixels = 1.5;
// An old-configuration node whose remaining weight would fall below this is dropped rather than drawn.
constexpr float kFadeMinWeight = 1.0f / 64.0f;
// Bounded fade bookkeeping per history: groups and old-configuration members beyond these snap (hard switch, counted).
constexpr uint32_t kMaxFadeGroups = 4096;
constexpr uint32_t kMaxFadeMembers = 32768;
// The route's fade length in selections (about 0.27 s at 60 fps).
constexpr uint32_t kDefaultFadeFrames = 16;
// Weight of one side of a blend at progress p (0..1): overlapping, so the incoming side reaches full weight at p = 0.5
// and the outgoing side keeps it until then. Two configurations each cover a leaf once; drawn at fade_cover(p) and
// fade_cover(1 - p) they cover it between once and twice, never less, so an opaque surface never turns see-through
// mid-blend (a p / 1 - p blend of two opaque layers is only ~75% opaque at p = 0.5).
inline float fade_cover(double p_progress) { return float(CLAMP(2.0 * p_progress, 0.0, 1.0)); }

struct CutRequest {
	Vector3 camera;
	Plane frustum[6];
	bool frustum_enabled = true;
	double focal_pixels = 0.0;
	// One-route PR-9: an orthographic view. focal_pixels is then the view's pixels per metre (in this request's frame),
	// and a node's screen error is geometric_error x focal_pixels, independent of the distance; the record estimate drops
	// the distance the same way. false (every perspective view) leaves selection bit-identical to before.
	bool orthographic = false;
	double tau_pixels = 1.0;
	// #1450: a node is not refined into children whose splats are smaller than this many pixels (kResolvableSplatPixels). It
	// bounds the refinement error (refinement_error_pixels()), so the band, the cross-fade and the hysteresis work on it
	// unchanged. 0: no such limit (light views, LOD off, the bake's oracle), and selection is bit-identical to before.
	double resolvable_pixels = 0.0;
	double record_budget = 0.0;
	double tile_area = 256.0;
	uint64_t splat_budget = 0;
	uint32_t node_budget = 0;
	// Tests exercise unavailable children through the same production selection path.
	const uint8_t *resident = nullptr;
	uint32_t resident_count = 0;
	// Optional per-node tie rank (ADR 6.9, 14.1): equal-priority nodes are ordered by rank, then by index.
	// A caller that wants array-order independence passes the rank of each node's stable key. Null keeps
	// the node index as the tie-break (the pre-existing behaviour).
	const uint32_t *tie_rank = nullptr;
	uint32_t tie_rank_count = 0;
	// Page admission for the cut and residency demand (ADR 6.6): when page_splats != 0, a node occupies
	// ceil(payload / page) atlas pages. Every transition must fit page_budget together with the cut, every
	// ancestor of it, and already demanded transitions, leaving the largest non-stale node's run as reserve.
	// Unprepared snapshots retain option-1 admission without reserve. Parents stay charged during overlap.
	// The mandatory root uses physical page_budget.
	uint32_t page_splats = 0;
	uint64_t page_budget = 0;
	// S6 cross-fade (ADR 6.7). A node is refined whenever e > tau. Inside its band (tau < e < h x tau) the node and its
	// complete visible children are drawn together: with t = (e - tau) / ((h - 1) x tau), children at fade_cover(t), the
	// node at fade_cover(1 - t).
	// t is a function of the camera only, so a parked camera holds a fixed blend. Band groups are decided after every
	// refinement outside the band (no history bonus), in error order, each at its own position (#1654): the pair (node
	// kept, children on top) must fit the page cap with the cut and the demand so far, and the splat, node and record
	// caps with the cut (a resident pair) or with the cut and the demand planned so far (a missing group, which is then
	// requested). One that does not fit is neither drawn as a pair nor requested; its node is drawn alone (a hard
	// switch) and the walk goes on. With an unchanged camera a requested group is drawn once resident unless the walk
	// before its position grew meanwhile. Children of a fade pair are not refined further.
	// false keeps the threshold hysteresis of ADR 6.4 (1) and draws every node at fade 1.
	bool crossfade = false;
	// S6b temporal fade. 0: off. Otherwise every change of the drawn configuration (a refinement, a merge, a budget or
	// residency driven switch, the start or end of a band fade) is blended over this many selections by default.
	// An out-of-range proxy giving way to delayed full detail can advance faster (ADR 6.7.1). The changed region
	// (the highest node whose subtree changed) is drawn as fade_cover(t) x (live configuration) + fade_cover(1 - t) x (the
	// configuration drawn before the change), normally t = age / fade_frames. A region over fading ones subsumes them; further
	// changes inside a fading region join its live configuration. Per leaf the weights cover between once and twice.
	// The cut is selected exactly as without the fade (full caps); the old configuration is drawn only from the cap
	// headroom the cut leaves (splats, nodes, records). A region that does not fit is switched at once and counted
	// (fade_snapped), so fades never feed back into the cut. Depends on the selection sequence, not on wall clock
	// or atlas placement; a parked camera draws identical frames once fade_frames selections have passed.
	uint32_t fade_frames = 0;
	// The same streamed view in successive selections uses its cold priority order.
	// Keep the fade history, including any movement already in progress.
	bool stationary_stream = false;
	// Optional limit on regular refinements and fades. The mandatory
	// bootstrap still sees the entire admitted record budget. Zero disables.
	uint32_t refinement_record_limit = 0;
	// Only ordinary groups may use paid headroom while moving. Band
	// pairs and temporal fades keep refinement_record_budget().
	uint32_t ordinary_record_limit = 0;
	double ordinary_record_budget() const {
		return ordinary_record_limit ? MIN(record_budget, double(ordinary_record_limit)) : refinement_record_budget();
	}
	double refinement_record_budget() const {
		return refinement_record_limit ? MIN(record_budget, double(refinement_record_limit)) : record_budget;
	}
};

// One invocation of the shared world page planner. Entries are node IDs,
// never atlas addresses. Positive-size claims fit in min(pages,nodes)
// slots. Other views supply only their accepted targets, in two ranges:
// a mandatory frontier and the optional prefix after it.
class SharedPagePlan {
	friend class CutHistory;
	friend class ViewSet;

public:
	static constexpr uint32_t MAX_VIEWS = 20;
private:
	struct Peer {
		const uint32_t *nodes = nullptr;
		uint32_t mandatory = 0;
		uint32_t count = 0;
		bool earlier = false;
	};
	Peer peers[MAX_VIEWS];
	uint32_t peer_count = 0;
	uint32_t *nodes = nullptr;
	uint32_t capacity = 0;
	uint32_t mandatory = 0;
	uint32_t count = 0;
	uint64_t total_pages = 0;
};

// The error in pixels the refinement of p_node would remove, compared with tau_pixels: the node's projected geometric error
// (ADR 6.4), bounded for a resolution limit (CutRequest::resolvable_pixels) by tau x (child splat diameter / limit). The
// bound reaches tau exactly where the children's splats reach the limit, and it is continuous in the camera like the error.
double refinement_error_pixels(const GaussianSplatHlodRuntimeData &p_data, const CutRequest &p_request, uint32_t p_node);

// One complete view history. All storage is admitted before rendering; select() never
// allocates, grows, reads GPU data or scans the complete payload/node table.
class CutHistory {
public:
	// Every non-COMPLETE/EMPTY status means "no complete cut": selected_count is 0 and callers must
	// not publish an active (empty) cut. When the root alone fails admission, a bounded bootstrap
	// (ADR section 14.2) looks for a complete visible child frontier that fits every cap; its failure
	// is reported as exactly one of the BOOTSTRAP_* statuses:
	//   BOOTSTRAP_EXHAUSTED          - the configured search-work bound ran out; says nothing about feasibility.
	//   BOOTSTRAP_ARITHMETIC         - a non-finite or overflowing cap computation was met.
	//   BOOTSTRAP_MISSING_RESIDENCY  - expansion needed a visible child that is not resident.
	//   BOOTSTRAP_INFEASIBLE         - the deterministic search expanded every admissible node and no
	//                                  frontier fits (not a proof over all frontiers; see select()).
	// Not named `Status`: X11/Xlib.h #defines Status, and this header reaches the X11 display server TU.
	enum SelectStatus { COMPLETE, EMPTY, INVALID, UNAVAILABLE, BOOTSTRAP_EXHAUSTED, BOOTSTRAP_ARITHMETIC,
		BOOTSTRAP_MISSING_RESIDENCY, BOOTSTRAP_INFEASIBLE };
	enum PlacementReason { PLACEMENT_NONE, RESERVE_ROOT_ONLY };
	// Stable report-only trace codes: absent -> null/-1; unprepared -> option-1 physical-page admission.
	enum PlacementReserveState { RESERVE_ABSENT = -1, RESERVE_UNPREPARED = 0, RESERVE_MEASURED = 1 };
	struct Result {
		SelectStatus status = INVALID;
		PlacementReason placement_reason = PLACEMENT_NONE; // COMPLETE root retained when reserve prevents expansion.
		uint32_t selected_count = 0;
		uint32_t visited_nodes = 0;
		uint64_t selected_splats = 0;
		double estimated_records = 0.0;
		bool budget_bound = false; // Existing splat/node/record selection caps only; pages use page_refused_groups.
		// #1472: the record estimate of the largest step the RECORD cap alone refused (0: it refused none): a refinement
		// or a residency demand whose splats, nodes and pages fit, or the cheapest bootstrap frontier (the root included)
		// that fits every other cap. The overlap storage is the record budget, so this is what a storage sized below the view's demand
		// costs the cut; the route grows the storage from it instead of leaving the cut coarse. A refusal by another
		// cap reports nothing: more records would not admit it.
		double record_demand = 0.0;
		double funded_records = 0.0; // A paid ordinary refinement, never an allocation request.
		bool bootstrapped = false; // Root failed admission and a child frontier was selected instead.
		bool edit_forced = false; // Package F1: stale ancestors of edited leaves were replaced by their children (ADR 14.5).
		// Report-only diagnostics of this invocation. A refusal includes a demand-plan/page cap or
		// bootstrap node cap; budget_bound above retains its existing selection semantics.
		int32_t first_cap_refused_node = -1;
		uint32_t hysteresis_held_count = 0;
		uint32_t residency_missed_count = 0;
		// Effective headroom: measured zero when the whole live tree fits; unprepared uses zero without a measurement.
		PlacementReserveState placement_reserve_state = RESERVE_ABSENT;
		bool placement_reserve_measured = false;
		uint64_t placement_reserve_pages = 0;
		// Report-only union of the current cut, its ancestors, and every visible child of an
		// issued transition (including resident siblings). Parents remain charged during overlap.
		// These fields never participate in selection or admission. page_splats == 0 is unmeasured.
		bool closure_measured = false;
		uint64_t demanded_closure_pages = 0;
		uint64_t page_budget = 0;
		uint64_t bootstrap_bypass_pages = 0;
		uint64_t resident_refinement_bypass_pages = 0;
		bool bootstrap_bypass_over_budget = false;
		bool resident_refinement_bypass_over_budget = false;
		uint32_t page_refused_groups = 0; // Ready or missing child groups whose page-cap predicate failed (root included).
		uint32_t fade_pairs = 0; // Cross-fade: parents drawn together with their fading children (ADR 6.7).
		uint32_t fade_refused = 0; // Cross-fade: resident band groups a cap refused, each counted; drawn as their coarse node.
		uint32_t fade_groups = 0; // S6b: regions blending this selection.
		uint32_t fade_snapped = 0; // S6b: regions switched at once (cap headroom or bookkeeping bound).
		uint64_t fade_extra_splats = 0; // S6b: splats of old-configuration nodes drawn on top of the cut (in selected_splats).
	};
	enum DiagnosticFlag : uint8_t { HYSTERESIS_HELD = 1, RESIDENCY_MISSED = 2, MISS_DEMANDED = 4 };
	// Per-node flags, valid until the next select/invalidate/reserve. HYSTERESIS_HELD means an
	// ordinary transition actually taken solely in the history band, never a bootstrap expansion.
	uint8_t diagnostic_flags(uint32_t p_node) const { return diagnostics[p_node] & (HYSTERESIS_HELD | RESIDENCY_MISSED | MISS_DEMANDED); }
	bool reserve(uint32_t p_nodes);
	// Drops everything: refinement stamps, demand and the S6b temporal fade history (what was drawn, fading groups).
	void invalidate();
	// Drops the refinement stamps and demand only. The temporal fade history stays, so a cut change caused by new caps
	// (instances entering or leaving the view re-divide the reserve) blends when the caps leave headroom for it, and a
	// running fade continues (thread 4676033881 on #1542). The epoch keeps counting: the drawn stamps stay comparable.
	void invalidate_refinement();
	// Desired(view) (ADR 14.1), ordered by the selector's own refinement priority (highest first): the
	// non-resident visible children of every parent whose replacement the quality rule asked for and whose
	// whole transition fits every cap, plus the root when it is not resident. Children of one parent are
	// consecutive. This is demand only: a listed node is never drawable until the residency layer reports it
	// resident, and the selector itself refines a parent only when every visible child is resident.
	// Valid until the next select(); preallocated, so select() still never allocates.
	uint32_t demand_count() const { return demand_size; }
	uint32_t demand_node(uint32_t p_index) const { return demand[p_index]; }
	const TransitionGroup &demand_transition(uint32_t p_index) const { return demand_groups[p_index]; }
	// BOOTSTRAP_MISSING_RESIDENCY only: the resident part of the frontier the bootstrap had reached when it ran
	// out of residency (nodes the quality rule wants kept, already resident). It is not a cut and is never
	// drawn, but the residency layer must not evict it while the rest of the frontier loads: a complete group
	// is not in demand (nothing is missing), yet discarding it would undo the work every frame.
	// Valid until the next select(); 0 for every other status.
	uint32_t partial_frontier_count() const { return partial_size; }
	uint32_t partial_frontier_node(uint32_t p_index) const { return selected[p_index]; }
	// Nodes the cut refined into nothing (#1654): visible, every child outside the frustum. The walk replaced such a node by
	// its visible children, of which there are none, so the cut does not draw it, but its pages stay booked in the closure
	// and its parent is refined only while it is resident. Neither a drawn node nor an ancestor of one names it, so the
	// residency layer must protect it like the drawn set: evicted, it would be missing again, the cut would fall back to
	// the parent and it would be requested again, for as long as anything else wants pages. Resident, never stale, not in
	// the demand, and drawn only while it still fades out of an old configuration. Set by a COMPLETE, EMPTY or BOOTSTRAP_MISSING_RESIDENCY selection, 0 for
	// every other status. Valid until the next select(): it belongs to this cut only.
	uint32_t booked_count() const { return booked_size; }
	uint32_t booked_node(uint32_t p_index) const { return demand[capacity - 1u - p_index]; }
	// With fade_frames != 0 the published set is the cut plus the old configuration of fading regions; the
	// selected_*() accessors and selected_count/selected_splats/estimated_records describe that drawn set.
	Result select(const GaussianSplatHlodRuntimeData &p_data, const CutRequest &p_request, SharedPagePlan *p_plan = nullptr);
	uint32_t selected_node(uint32_t p_index) const { return selected[p_index]; }
	// Draw fade of a selected node (ADR 6.7): 1 unless it belongs to a fade pair of this selection.
	float selected_fade(uint32_t p_index) const {
		const uint32_t node = selected[p_index];
		return diagnostics[node] & FADING ? fade[node] : 1.0f;
	}
	uint64_t allocated_bytes() const;
	// Selection workspace charge (CowData-rounded, fade factors included); 0 if the count overflows. The existing diagnostic
	// byte (also holding the page-plan bit) stays excluded to preserve the charge; allocated_bytes() includes it.
	static uint64_t workspace_bytes(uint32_t p_nodes);

private:
	Result select_cut(const GaussianSplatHlodRuntimeData &p_data, const CutRequest &p_request, SharedPagePlan *p_plan);
	void apply_temporal_fade(const GaussianSplatHlodRuntimeData &p_data, const CutRequest &p_request, uint64_t p_previous, Result &r_out);
	static_assert(kMaxFadeMembers <= UINT16_MAX);
	struct FadeGroup {
		uint32_t root = 0;
		uint32_t start = 0;
		uint16_t first_member = 0;
		uint16_t member_count = 0;
		float rate = 1.0f; // Frozen when the group starts, including through later camera motion.
	};
	static_assert(sizeof(FadeGroup) == 16);
	struct FadeMember { uint32_t node = 0; float weight = 0.0f; };
	Vector<uint32_t> drawn_stamp; // Per node: low 32 bits of the epoch of the last selection that drew it.
	Vector<float> shown; // Per node: weight drawn by that selection.
	Vector<uint32_t> group_mark; // Low bits: 1 + group index, else 0. WAITING marks a fully shown proxy awaiting children.
	Vector<uint32_t> prev_drawn; // The previous selection's drawn nodes.
	uint32_t prev_drawn_count = 0;
	Vector<FadeGroup> groups, next_groups;
	Vector<FadeMember> members, next_members;
	uint32_t group_count = 0, member_count = 0;
	// Spare bits in already admitted diagnostic scratch; no additional allocation or admission charge.
	enum PageDiagnosticFlag : uint8_t { PAGE_ACCOUNTED = 8, BOOTSTRAP_PAGE_ACCOUNTED = 16, RESIDENT_PAGE_ACCOUNTED = 32 };
	// Separate policy bit in the same preallocated byte: an emitted group's pages are reserved exactly once.
	enum PagePlanFlag : uint8_t { TRANSITION_PLANNED = 64 };
	// The node is part of an admitted fade pair of this selection; `fade` holds its factor. Cleared per selection.
	enum FadeFlag : uint8_t { FADING = 128 };
	struct Candidate { uint32_t node = 0; uint32_t tie = 0; double priority = 0.0; };
	Vector<Candidate> heap;
	Vector<uint32_t> selected;
	Vector<uint32_t> selected_position;
	Vector<uint64_t> refined;
	Vector<uint32_t> demand; // Front: the demand. Back: the booked_node() list (resident, so disjoint from the demand).
	Vector<TransitionGroup> demand_groups; // Parallel to demand; admitted before select(), owner-thread only.
	Vector<uint8_t> diagnostics; // Preallocated; cleared per selection. Only TRANSITION_PLANNED participates in admission.
	Vector<float> fade; // Per node; valid only where diagnostics has FADING.
	uint32_t demand_size = 0;
	uint32_t booked_size = 0;
	uint32_t partial_size = 0;
	uint64_t epoch = 0;
	uint32_t capacity = 0;
};

}
#endif
