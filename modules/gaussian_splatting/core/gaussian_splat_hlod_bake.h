#ifndef GAUSSIAN_SPLAT_HLOD_BAKE_H
#define GAUSSIAN_SPLAT_HLOD_BAKE_H

// HLOD bake (ADR docs/architecture/adr-hlod-streaming.md §6.1-§6.3, slices S1a/S1b): builds the
// world-aligned octree over a world's splats, chooses merged/selected interior nodes bottom-up and lays the payload
// out node-contiguous and importance-ordered. Pure CPU, host-testable; no Resource or GPU state.
//
// The lattice is the world frame's (origin O = (0, 0, 0) for a world without one, see
// gaussian_splat_hlod_tree.h); the root is the smallest lattice cell holding every centre, or the
// origin-centred cube when the content straddles a plane through O.

#include "gaussian_splat_hlod_merge.h"
#include "gaussian_splat_hlod_tree.h"
#ifdef TESTS_ENABLED
#include "gaussian_splat_hlod_quality.h"
#endif

namespace gs_hlod {

#ifdef TESTS_ENABLED
// Test-only, explicit opt-in candidate capture (S1b matched-arm quality exporter, ADR §9 S1b).
// At every interior node of a QUALITY_SELECTION bake the baker builds a MERGED (SAT) candidate and
// a SELECTED (A-area) candidate of the same count and keeps one. With a capture attached, BOTH are
// kept here, together with the winner flag, before either is discarded. Positions are node-relative
// (the node's cell centre), exactly as the baker holds them. The existing payload types are reused;
// no file format is added. The capture never changes the baked tree: it only copies/shares.
struct CandidateCapture {
	struct Node {
		SplatList sat;         // MERGED candidate (the merge-only `sat`), children = the baker's chosen child payloads
		QualityPayload area;   // SELECTED candidate (A-area leaf-prefix selection), same count as `sat`
		bool use_merged = true; // true: the SAT candidate won (S1b choice)
		bool captured = false;
	};
	// REQUIRED, nonzero: byte ceiling for everything the capture retains (both candidates of all
	// interior nodes). Exceeding it fails the bake closed; nothing is truncated or dropped.
	uint64_t max_bytes = 0;
	LocalVector<Node> nodes; // indexed by tree node index; filled for interior nodes only
	uint64_t captured_bytes = 0;
	uint32_t captured_nodes = 0;
};
#endif

#ifdef TESTS_ENABLED
// Private generation for the resident A/B test. Deliberately outside the persisted rule set.
constexpr uint32_t kCoverageCandidateRule = 0x7fff1972u;

// #1883. A conservative interval instead of a mean: even the largest fine splat must be
// four times smaller in diameter than the smallest one in another octant. Min/max compose
// exactly across chunk orders, histogram levels and the direct-read fallback.
struct CoverageScale {
	double smallest = 0.0;
	double largest = 0.0;

	void add(const CoverageScale &p_other) {
		if (p_other.largest == 0.0) { return; }
		if (largest == 0.0 || p_other.smallest < smallest) { smallest = p_other.smallest; }
		if (p_other.largest > largest) { largest = p_other.largest; }
	}
	void observe(const Gaussian &p_g);
	bool fine(uint32_t p_count, double p_coarse) const {
		return p_count >= kMaxNodeSplats / 16u && p_count <= kMaxNodeSplats / 4u &&
				smallest > 0.0 && 16.0 * largest <= p_coarse;
	}
};
#endif

struct BakeParams {
	enum Mode { MERGE_ONLY, QUALITY_SELECTION };
	Mode mode = MERGE_ONLY; // Rule 5 (1 before #1741), or rule 6 (4) when preserving dense layers.
	uint32_t leaf_max_splats = kMaxNodeSplats; // <= kMaxNodeSplats; tests use smaller leaves
	InteriorBakeParams interior;
	// Optional ordinary lattice cell, borrowed for this synchronous call. Every
	// centre must lie in its half-open cube; invalid cells fail with ERR_INVALID_DATA.
	// The root is kept exactly, even if the input fits a smaller cell. nullptr
	// preserves automatic root selection, including the origin-centred case.
	const GaussianSplatHlodCell *forced_root = nullptr;
#ifdef TESTS_ENABLED
	// Test-only. nullptr (the default) is the production path: the capture branch is a single
	// pointer test per interior node and the baked tree is byte-identical either way.
	CandidateCapture *capture = nullptr;
	// The tiled planner has already separated this small octant from its larger siblings.
	bool fine_root = false;
#endif
};

struct BakeInput {
	const Gaussian *gaussians = nullptr; // absolute positions, as the loaders produce them
	const Vector3 *sh_high_order = nullptr; // count * sh_high_order_count, may be null if 0
	uint32_t count = 0u;
	uint32_t sh_high_order_count = 0u;
	uint32_t sh_first_order_count = 0u; // explicit compact prefix; high_count alone cannot distinguish SH0/SH1
};

struct BakeResult {
	// Nodes, grid, counts and the resident interior payload (node-relative positions).
	GaussianSplatHlodTree tree;
	// The leaf section in payload order, ABSOLUTE positions, for today's runtime; the saver makes them node-relative on
	// disk. Bit-identical to the input splats except for the leaf centre snap below (#1582): a centre the HLOD route
	// cannot reconstruct exactly from its cell-relative float form is moved, by less than one ulp of that form, to the
	// nearest one it can. Every other field is the input's.
	LocalVector<Gaussian> leaf_gaussians;
	LocalVector<Vector3> leaf_sh_high_order;
	// leaf_source_index[i] = index in the input of leaf payload splat i (a permutation).
	LocalVector<uint32_t> leaf_source_index;
	// Leaf centre snap (#1582, see snap_leaf_axis()): leaf splats with at least one moved axis, leaf splats with an axis
	// that has no exact form within the search (left unchanged; the route's snapshot refuses them as before), and the
	// largest move on any axis in ulps of that splat's cell-relative float position.
	uint64_t snapped_leaf_splats = 0u;
	uint64_t unsnapped_leaf_splats = 0u;
	double max_snap_ulps = 0.0;
};

// Leaf centre snap (#1582, owner decision: snap at bake time, the load-time checks stay strict). The HLOD route stores a
// leaf centre p of a leaf with cell centre c as the float r = float(p - c) and admits it only when both of its
// reconstructions give p back exactly: the resident snapshot's float(float(c) + r)
// (GaussianSplatWorld::capture_hlod_runtime_snapshot(), hlod_center_reconstruction_not_exact) and the V4 package's
// float(r + c) (gs_world_paged::reconstruct_leaf_positions()/compute_node_metrics(), v4_center_reconstruction_not_exact).
// An unquantized float scan fails that wherever |p - c| needs more float bits than p has (a centre nearer to a world
// axis plane than its cell's half edge). leaf_axis_exact() is that rule for one axis. snap_leaf_axis() returns p when it
// is exact, else the exact candidate float(float(c) + r') nearest to p, r' being r or one of its two float neighbours on
// either side (bounded and deterministic); false when none is exact.
bool leaf_axis_exact(float p_position, double p_cell_center);
bool snap_leaf_axis(float p_position, double p_cell_center, float &r_snapped);

#ifdef TESTS_ENABLED
// Test-only: false makes bake_world() keep every leaf centre as the input has it (the behaviour before #1582), so a
// test can show the refusal the snap avoids. Restore true.
void set_leaf_centre_snap_enabled_for_test(bool p_enabled);
#endif

// Chooses the root for centres within [p_min, p_max] on the lattice with origin p_origin (§6.1):
// the smallest cell (e >= -16) holding them all, or, if they straddle a plane through the origin,
// the origin-centred cube [O - 2^e, O + 2^e) (r_origin_centred = true, r_cell = (e, 0, 0, 0)).
// Returns false when nothing up to 2^62 m covers them (non-finite or absurd input).
bool choose_root_cell(const double p_origin[3], const double p_min[3], const double p_max[3],
		GaussianSplatHlodCell &r_cell, bool &r_origin_centred);

// Bakes p_input. Fails closed (returns false, r_error set) on empty input, non-finite splat
// fields (position, scale, rotation, opacity, SH), a leaf size outside [1, 16384], a payload
// that would not fit the 32-bit index space, or a splat-count-sized allocation that cannot be
// served. r_code, when given, receives ERR_OUT_OF_MEMORY for the last and ERR_INVALID_DATA
// otherwise (numeric image-domain range failures retain their typed error). The interior merge's per-node allocations
// are probed too (the bound comment in gaussian_splat_hlod_merge.h); the node-count-sized build stacks and the <=
// kMaxChildren child spans are not.
// Forced-root and offline MERGE_ONLY bakes leave r_result empty on any failure.
// Offline MERGE_ONLY requires a successful OfflineJob::reserve() for this input
// and the frozen default leaf/interior parameters; it writes bake rule 5 (1 before #1741).
bool bake_world(const BakeInput &p_input, const BakeParams &p_params, BakeResult &r_result, String *r_error,
		Error *r_code = nullptr);

} // namespace gs_hlod

#endif // GAUSSIAN_SPLAT_HLOD_BAKE_H
