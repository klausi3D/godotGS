#ifndef GS_HLOD_RUNTIME_SELECTION_H
#define GS_HLOD_RUNTIME_SELECTION_H

#include "../core/gaussian_splat_hlod_runtime_data.h"
#include "hlod_transition.h"
#include "core/math/plane.h"

#include <cmath>

namespace gs_hlod_runtime {

// Overlap-record estimate (ADR 6.5), the one rule every cost consumer uses: the cut, its temporal fades, the wind margin
// of the view set and the objects' view demand (renderer/hlod_world_instances.h).
//
// Tile coverage. A splat whose box is a x b pixels, placed at random on a grid of s x s tiles, touches
// (1 + a / s)(1 + b / s) = 1 + (a + b) / s + a b / s^2 tiles in the mean. Summed over a node of n splats this is
// n + edge + q, with the area term q = footprint x f^2 x w x <1 / d^2> / s^2 (the footprint is the baked sum of a x b in m^2).
// The bake stores no sum of a + b. For n equal square splats the edge term is exactly 2 sqrt(n q); a spread of sizes
// lowers it (Cauchy: sum sqrt(a b) / s <= sqrt(n q)), elongated splats raise it, and a frustum that cuts the node lowers
// all three terms (ViewWindow below). The factor is therefore empirical, between 0 and that 2 (#1734): with 1.25 the estimate stayed at 0.8 times
// the measured records or more; 0.5 and 1 did not. Not covered by any term: the low-pass filter widens each drawn splat to
// a few pixels, and splats below the cull threshold cost nothing. ADR 6.5 has the data, the rejected forms and the limits.
//
// Distance. <1 / d^2> is the mean of 1 / d^2 over the node's bounding ball (splats spread evenly in the ball), not 1 / d^2
// of its near surface: a camera inside or next to the ball is near a few of the splats, not near all of them. It is
// finite and continuous everywhere (3 / r^2 in the centre, 1.5 / r^2 on the surface, towards 1 / D^2 far away) and falls
// strictly with the distance D to the centre. With x = D / r:
//   r^2 <1 / d^2> = 3/4 (2 + (1 - x^2) / x ln((1 + x) / |1 - x|)), and for large x = 3 sum_k x^-2k / (4 k^2 - 1).
//
// View angle. f^2 / d^2 is the image area per area only in the middle of the image; at the angle t from the view axis it is
// f^2 / (d^2 cos^3 t). w is the mean of 1 / cos^3 t over the view's solid angle, which is the image area on the plane at
// distance 1 over the solid angle (view_angle_factor): 1.6 at a vertical field of view of 60 degrees in 16:9, 3.3 at 100.
// It is the same for every node of the view. Without it a wide view got up to 1.36 times the records it was admitted for.
//
// This is an estimate, not an upper bound: kRecordAdmissionFactor is the margin and the overflow counters the tripwire.
constexpr double kRecordEdgeFactor = 1.25;
constexpr double kRecordMinRadius = 1.0e-6; // Metres; keeps a node of radius 0 finite with the camera on it.
inline double mean_inverse_square_distance(double p_center_distance, double p_radius) {
	const double radius = p_radius > kRecordMinRadius ? p_radius : kRecordMinRadius;
	const double x = p_center_distance / radius;
	double scaled;
	if (x < 1.0e-8) {
		scaled = 3.0;
	} else if (x > 32.0) { // The closed form cancels; the series is exact to 1e-10 here.
		const double y = 1.0 / (x * x);
		scaled = y * (1.0 + y * (1.0 / 5.0 + y * (3.0 / 35.0)));
	} else if (x == 1.0) {
		scaled = 1.5;
	} else {
		const double log_ratio = x < 1.0 ? std::log1p(2.0 * x / (1.0 - x)) : std::log1p(2.0 / (x - 1.0));
		scaled = 0.75 * (2.0 + (1.0 - x) * (1.0 + x) / x * log_ratio);
	}
	return scaled / (radius * radius);
}
// w of a perspective view from its six planes (Projection::Planes order, normals outward), an off-centre one included. 1 for
// planes that span no angle (a parallel volume, or no planes set).
inline double view_angle_factor(const Plane *p_frustum) {
	const Vector3 backward = p_frustum[0].normal;
	double extent[4]; // Tangents of the angles from the view axis to the left, top, right and bottom plane.
	for (int i = 0; i < 4; ++i) {
		const double sine = double(p_frustum[i + 2].normal.dot(backward));
		if (!(std::fabs(sine) < 1.0)) { return 1.0; }
		extent[i] = sine / std::sqrt(1.0 - sine * sine);
	}
	auto corner = [](double p_a, double p_b) { return std::atan(p_a * p_b / std::sqrt(1.0 + p_a * p_a + p_b * p_b)); };
	const double area = (extent[0] + extent[2]) * (extent[1] + extent[3]);
	const double solid_angle = corner(extent[0], extent[1]) + corner(extent[0], extent[3]) + corner(extent[2], extent[1]) + corner(extent[2], extent[3]);
	return area > 1.0e-12 && solid_angle > 0.0 && area > solid_angle ? area / solid_angle : 1.0;
}
inline double tile_coverage_records(double p_splats, double p_area_tiles) {
	return p_splats + kRecordEdgeFactor * std::sqrt(p_splats * p_area_tiles) + p_area_tiles;
}
// p_area_limit: an upper bound of the area term q, if the caller has one (ViewWindow::bound()).
inline double estimate_overlap_records(double p_splats, double p_footprint, double p_center_distance, double p_radius,
		double p_focal_pixels, double p_tile_area, double p_view_angle_factor, double p_area_limit = INFINITY) {
	return tile_coverage_records(p_splats, MIN(p_area_limit, p_footprint * p_focal_pixels * p_focal_pixels * p_view_angle_factor / p_tile_area *
					mean_inverse_square_distance(p_center_distance, p_radius)));
}
// One-route PR-9: an orthographic view has the same pixels per metre at every distance.
inline double estimate_overlap_records_orthographic(double p_splats, double p_footprint, double p_pixels_per_metre, double p_tile_area,
		double p_area_limit = INFINITY) {
	return tile_coverage_records(p_splats, MIN(p_area_limit, p_footprint * p_pixels_per_metre * p_pixels_per_metre / p_tile_area));
}
// The part of a node outside the image costs nothing (#1754). n and q above count the whole node, so the closer the camera came, the
// more a node was priced for what lies beside the image, without limit: 14 times the records at 2.3 m of image height on a flat
// world, 133 times at 0.3 m. The cut then stopped at coarse levels, or found none that fits. Two bounds from the node's box:
//   q <= kViewMargin x footprint / A x (tiles of the image under the box),
//   n in the image <= n x min(1, kViewMargin x the share of the box inside the image edge that cuts off most of it).
// footprint / A is how many layers of splats lie on top of each other. A is the outline of the box along the view axis, which
// grass or a cloud fills with splats that face the camera. It never counts for more than the largest side of the box: a surface inside is
// that large. In a box thinner than its splats are wide they lie in its plane and look as narrow as the plane does, so the
// layers of a flat piece of ground do not rise when it is seen from the side; A is not below kViewMinOutline of the largest side.
// The margin stands for splats that are not spread evenly over the box. ADR 6.5 has the measurements and the limits.
constexpr double kViewMargin = 2.0;
constexpr double kViewMinOutline = 0.25;
constexpr double kViewNearDepth = 0.1; // Of the box's half depth: no step when a box beside the camera comes into the image.
struct ViewWindow {
	double axis[3][3] = {}; // Right, up and backward of the view.
	double low[2] = {}, high[2] = {}; // The image on the plane at distance 1 (perspective), or in metres from the camera.
	double edge[4][3] = {}; // Outward normals of the edges, which a perspective camera lies on.
	bool orthographic = false;
	bool valid = false; // false: the planes are no rectangular view, and nothing is bounded.

	ViewWindow(const Plane *p_frustum, const Vector3 &p_camera, bool p_orthographic) :
			orthographic(p_orthographic) {
		const Vector3 backward = p_frustum[0].normal;
		const int positive[2] = { 4, 3 }, negative[2] = { 2, 5 }; // Right and left, top and bottom.
		Vector3 directions[3] = { Vector3(), Vector3(), backward };
		for (int i = 0; i < 2; ++i) {
			const Vector3 &p = p_frustum[positive[i]].normal, &n = p_frustum[negative[i]].normal;
			const double sine_p = double(p.dot(backward)), sine_n = double(n.dot(backward));
			const double cosine_p = std::sqrt(1.0 - sine_p * sine_p), cosine_n = std::sqrt(1.0 - sine_n * sine_n);
			if (!(cosine_p > 1.0e-4) || !(cosine_n > 1.0e-4)) { return; }
			const Vector3 side = (p - backward * real_t(sine_p)) / real_t(cosine_p), other = (n - backward * real_t(sine_n)) / real_t(cosine_n);
			if (!(side.dot(other) < -0.999f)) { return; }
			directions[i] = side;
			high[i] = orthographic ? -double(p_frustum[positive[i]].distance_to(p_camera)) : sine_p / cosine_p;
			low[i] = orthographic ? double(p_frustum[negative[i]].distance_to(p_camera)) : -sine_n / cosine_n;
			if (!(high[i] > low[i])) { return; }
			for (int k = 0; k < 3; ++k) {
				edge[2 * i][k] = p[k];
				edge[2 * i + 1][k] = n[k];
			}
		}
		if (!(std::fabs(directions[0].dot(directions[1])) < 1.0e-3f)) { return; }
		for (int i = 0; i < 3; ++i) {
			for (int k = 0; k < 3; ++k) { axis[i][k] = directions[i][k]; }
		}
		valid = true;
	}
	static double reach(const double *p_axis, const double *p_half) {
		return std::fabs(p_axis[0]) * p_half[0] + std::fabs(p_axis[1]) * p_half[1] + std::fabs(p_axis[2]) * p_half[2];
	}
	static double dot(const double *p_a, const double *p_b) { return p_a[0] * p_b[0] + p_a[1] * p_b[1] + p_a[2] * p_b[2]; }
	// For a box at p_center from the camera: r_splats is lowered to the splats in the image, and q's bound is returned. p_half
	// are the half extents, p_rest those without a displacement margin: the box moves over the image, its splats stay as dense.
	double bound(const double *p_center, const double *p_half, const double *p_rest, double p_footprint, double p_focal_pixels, double p_tile_area, double &r_splats) const {
		const double sides[3] = { p_rest[1] * p_rest[2], p_rest[0] * p_rest[2], p_rest[0] * p_rest[1] };
		const int thin = sides[0] > sides[1] ? (sides[0] > sides[2] ? 0 : 2) : (sides[1] > sides[2] ? 1 : 2);
		if (!valid || !(sides[thin] > 0.0) || !(p_footprint > 0.0) || !(r_splats > 0.0)) { return INFINITY; }
		const double facing = MIN(1.0, std::fabs(axis[2][thin]));
		const double narrowed = MIN(1.0, facing + 2.0 * p_rest[thin] * std::sqrt(r_splats / p_footprint * (1.0 - facing * facing)));
		const double outline = reach(axis[2], sides) / MAX(narrowed, 1.0e-9);
		const double layers = p_footprint / (4.0 * MIN(sides[thin], MAX(outline, kViewMinOutline * sides[thin])));
		const double middle_depth = -dot(axis[2], p_center), half_depth = reach(axis[2], p_half), least_depth = MAX(kViewNearDepth * half_depth, 1.0e-6);
		const double far_depth = middle_depth + half_depth, near_depth = MAX(middle_depth - half_depth, least_depth);
		double area = p_focal_pixels * p_focal_pixels / p_tile_area, share = 1.0;
		if (!orthographic) { area *= CLAMP(far_depth / least_depth, 0.0, 1.0); } // Comes in from behind the camera.
		for (int i = 0; i < 2; ++i) {
			const double middle = dot(axis[i], p_center), half = reach(axis[i], p_half);
			double from = middle - half, to = middle + half;
			if (!orthographic && far_depth > 0.0) {
				from /= from < 0.0 ? near_depth : far_depth;
				to /= to > 0.0 ? near_depth : far_depth;
			}
			const double seen = MAX(0.0, MIN(to, high[i]) - MAX(from, low[i]));
			area *= seen;
			if (orthographic) {
				share = MIN(share, seen / MAX(2.0 * reach(axis[i], p_rest), 1.0e-9));
			} else {
				for (int k = 2 * i; k < 2 * i + 2; ++k) {
					const double depth = reach(edge[k], p_half);
					share = MIN(share, CLAMP(0.5 - 0.5 * dot(edge[k], p_center) / MAX(depth, 1.0e-9), 0.0, 1.0));
				}
			}
		}
		r_splats *= MIN(1.0, kViewMargin * share);
		return kViewMargin * layers * area;
	}
};
// The factor on the footprint that keeps the estimate from falling when a displacement margin enlarges the ball from
// p_rest_radius to p_radius: r^2 <1 / d^2> falls with x = D / r, so (p_radius / p_rest_radius)^2 suffices at every distance
// and is exact in the centre.
inline double inflated_radius_footprint_scale(double p_rest_radius, double p_radius) {
	const double ratio = (p_radius > kRecordMinRadius ? p_radius : kRecordMinRadius) /
			(p_rest_radius > kRecordMinRadius ? p_rest_radius : kRecordMinRadius);
	return ratio > 1.0 ? ratio * ratio : 1.0;
}
// The admission factor of the overlap-record cap (ADR 6.5): a cut is admitted while its record estimate stays within this
// fraction of the record budget (the allocated overlap storage). The estimate is a heuristic, so the rest is its margin.
constexpr double kRecordAdmissionFactor = 0.8;
// Refinement band factor h (ADR 6.4, 6.7): a node with tau < e <= h x tau sits in its band. Without the cross-fade the
// band is threshold hysteresis; with it (CutRequest::crossfade) the band is the parent -> children blend.
constexpr double kRefineBandFactor = 1.25;
// 2^100, above every projected error: puts outdated nodes first and keeps their order among themselves exactly.
constexpr double kOutdatedPriority = 1267650600228229401496703205376.0;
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
	Plane frustum[6]; // Culls only with frustum_enabled; a perspective view's record estimate reads its angles either way.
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
	// ADR 14.5.2: nodes that still show the world before an edit (EDIT_OUTDATED) are refined before all others, so that a
	// player sees his own edit soon. Only for views near the edit: elsewhere a large edited region would take the budget from
	// the foreground. The caps are the same, and an outdated group that does not fit is skipped, where any other ends the walk.
	// stationary_stream is ignored meanwhile, because its walk would hold back finer nodes that are drawn already until the
	// edited ones are loaded. false: selection is bit-identical to a snapshot without outdated nodes.
	bool outdated_first = false;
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
		uint32_t fade_refused_by_records = 0; // Those of them that only the record cap refused: more records would admit them.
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
