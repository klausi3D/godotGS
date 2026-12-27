#pragma once

#include "core/object/object_id.h"
#include "core/object/ref_counted.h"
#include "core/object/worker_thread_pool.h"
#include "core/string/ustring.h"

#include <atomic>
#include <cstdint>

class GaussianSplatHlodRuntimeData;
class GaussianSplatWorld;

// The automatic in-core HLOD tree of a resident world without a tree (one-route PR-6, owner decision OD-1; ADR
// docs/architecture/adr-one-route-many-producers.md section 12.7.2, case C2b).
//
// A GaussianSplatWorld3D whose world holds its payload in memory (GaussianSplatWorld::has_resident_gaussian_data()) but
// has no HLOD tree and is not a V4 paged package gets a rule-1 tree when it submits: build() copies the world's render
// inputs into a private candidate world and runs the public rule-1 bake on it (GaussianSplatWorld::bake_hlod(),
// MERGE_ONLY, the same tree the importer and bake_hlod() produce), under a gs_hlod::OfflineJob that enforces the budget
// below. The node then submits the candidate, which has a tree over a resident payload, so the automatic route takes it
// (lod/hlod_auto_route.h). The user's world resource is never modified: its payload, order, chunks and tree stay as they
// were, and a script that holds its GaussianData keeps editing the payload the node watches.
//
// Budget (constants, no project settings; a world above it is baked offline: bake_hlod() or the D2 auto tree):
//  - splats: at most MAX_SPLATS source splats, checked before anything is allocated;
//  - memory: the D2-1 reservation (gs_hlod::OfflineJob::reserve(), the bake's simultaneous-live upper bound, the baked
//    copy included) must fit MAX_BAKE_BYTES, also before anything is allocated;
//  - time: the bake stops at its next check point once MAX_WALL_USEC have passed (OfflineJob::check()).
// Over the budget, or when the bake or its snapshot fails, the world is refused loudly: the submission reports
// hlod_reason = one of the refusal_reason() keys (owners in docs/reference/hlod_refusal_owners.json), the process-wide
// counter refusals() (render stat hlod_auto_tree_refusals_total) counts it, the node warns once per key, and the world
// keeps the route it has without a tree. It is never thinned or partially baked.
//
// Edits: when the splats of a world that has such a tree change in place (commit_runtime_changes(), a GaussianData setter), a
// BackgroundBuild bakes a new one on a worker. The node draws the old one until the new one is complete, and keeps it when the
// bake is refused. Only the first tree of a payload is baked on the main thread, at submission: there is nothing to draw yet.
//
// Not this path: a streamed world (file-backed payload) or a plain-GSQ world without a tree (case C2a) is refused by name
// (lod/hlod_auto_route.h); the importer turns such a file into a paged package.
namespace gs_hlod_resident_auto_tree {

// The first bake is synchronous on the main thread at submission, so the splat budget bounds the load hitch: measured on the
// development workstation (dev build, contended), bake_hlod() took 1.3-1.5 s for 250k, 1.6 s for 300k, 2.2 s for 350k,
// 2.7 s for 500k, 6.3 s for 1M and 13.7 s for 2M splats. 300k keeps it under about 2 s. An asynchronous bake that lifts
// this is a follow-up. The deadline is the second safety for a slower machine; the byte budget covers 300k with margin.
static constexpr uint32_t MAX_SPLATS = 300000u;
static constexpr uint64_t MAX_BAKE_BYTES = uint64_t(1) << 30; // 1 GiB
static constexpr uint64_t MAX_WALL_USEC = uint64_t(5) * 1000000u; // 5 s
static constexpr uint64_t MAX_BACKGROUND_WALL_USEC = uint64_t(30) * 1000000u; // 30 s on a worker, where nobody waits for it

struct Budget {
	uint64_t max_splats = MAX_SPLATS;
	uint64_t max_bake_bytes = MAX_BAKE_BYTES;
	uint64_t max_wall_usec = MAX_WALL_USEC;
};

enum class Refusal {
	NONE,
	PAYLOAD_UNSUPPORTED, // animated or semantic (gs_ply_semantics) payload; the route refuses those
	OVER_SPLAT_BUDGET,
	OVER_MEMORY_BUDGET,
	OVER_TIME_BUDGET,
	BAKE_BUSY, // another offline HLOD job holds the process-wide job slot
	BAKE_FAILED,
	SNAPSHOT_REFUSED, // the baked candidate's runtime snapshot was refused
};

// The hlod_reason key of a refusal (nullptr for NONE). Every key is a string literal, so
// tests/ci/test_hlod_refusal_table.py derives the set from this function.
const char *refusal_reason(Refusal p_refusal);

// Process-wide counters (render stats hlod_auto_tree_builds_total, hlod_auto_tree_background_builds_total,
// hlod_auto_tree_refusals_total and hlod_auto_tree_last_build_usec). Incremented by GaussianSplatWorld3D, read by the render
// stats. builds() has the ones of background_builds() too.
std::atomic<uint64_t> &builds();
std::atomic<uint64_t> &background_builds();
std::atomic<uint64_t> &refusals();
std::atomic<uint64_t> &last_build_usec();

// The source a tree was built from (or refused for). A different world or payload object is a new source and is
// baked again; the same payload object with another content revision was edited in place.
struct SourceKey {
	ObjectID world;
	ObjectID data;
	uint64_t revision = 0;
	bool operator==(const SourceKey &p_other) const {
		return world == p_other.world && data == p_other.data && revision == p_other.revision;
	}
	bool operator!=(const SourceKey &p_other) const { return !(*this == p_other); }
};

// True for case C2b: a non-empty resident payload, no HLOD tree, no paged package.
bool applies(const GaussianSplatWorld &p_world);
SourceKey source_key(const GaussianSplatWorld &p_world);

struct Build {
	Ref<GaussianSplatWorld> world; // the candidate with its tree; null when refused
	Ref<GaussianSplatHlodRuntimeData> snapshot; // BackgroundBuild only: the candidate's, so that the main thread copies nothing
	SourceKey key; // The state of the source that the candidate shows: the splats are copied at the start of the bake.
	bool cancelled = false; // BackgroundBuild::cancel(); nothing else is set.
	Refusal refusal = Refusal::NONE;
	String detail; // human-readable cause for the warning
	uint64_t wall_usec = 0;
	uint64_t reserved_bytes = 0; // the job's reservation (0 when refused before it)
	// Centre snap (see build()): leaf splats whose centre moved to the route's reconstructed form, and the largest move on
	// any axis in ulps of that splat's cell-relative float position (the bake's, gs_hlod::BakeResult).
	uint64_t snapped_splats = 0;
	double max_snap_ulps = 0.0;
};

struct BuildOptions {
	bool snap_centres = true; // false (tests only): the bake keeps the input's leaf centres, as bake_hlod() did before #1582
};

// Main thread. Bakes a candidate from p_source within p_budget. p_source is not modified. The bake reads its own copy of the
// splats, so an edit of them meanwhile neither fails nor changes it.
//
// Centre snap (owner decision on #1582): the HLOD route's snapshot admits a node only when every leaf centre survives its
// float cell-relative form exactly (GaussianSplatWorld::capture_hlod_runtime_snapshot(),
// hlod_center_reconstruction_not_exact). An unquantized float scan fails that wherever p - c needs more float bits than
// p has (measured on two local scans: about half of the centres). The bake itself (gs_hlod::bake_world(), shared by
// bake_hlod(), the importer and the paged V4 bakes) moves each such leaf centre to the nearest exact form, below 1 ulp of
// the cell-relative float position (nanometres for metre cells), before it derives bounds and interiors from them; the
// candidate reports that move (snapped_splats, max_snap_ulps). The snapshot's own validation then decides
// (SNAPSHOT_REFUSED).
Build build(const Ref<GaussianSplatWorld> &p_source, const Budget &p_budget, const BuildOptions &p_options = BuildOptions());

// One bake on a worker thread, for its owner on the main thread. In the whole process one such bake runs at a time, beside at
// most one on the main thread, so together they reserve at most twice Budget::max_bake_bytes.
class BackgroundBuild {
	struct Job;
	Job *job = nullptr;
	WorkerThreadPool::TaskID task = WorkerThreadPool::INVALID_TASK_ID;

public:
	// False when another one runs or waits longer: ask again in the next frame, or cancel(). So two worlds that are edited all
	// the time take turns. The splats are copied on the worker.
	bool start(const Ref<GaussianSplatWorld> &p_source, const Budget &p_budget, const BuildOptions &p_options);
	bool is_running() const { return job != nullptr; }
	bool take(Build &r_build); // True once per start(), as soon as the bake is over.
	void cancel(); // Returns at once. take() then gives a Build that is `cancelled`. Also gives up a place in the queue.
	void wait() const; // Until take() returns true.
	BackgroundBuild() = default;
	BackgroundBuild(const BackgroundBuild &) = delete;
	BackgroundBuild &operator=(const BackgroundBuild &) = delete;
	~BackgroundBuild(); // Cancels and waits.
};

// The budget a node uses: the constants above, or (tests only) an override.
Budget effective_budget();
Budget effective_background_budget();
// The options a node uses: the defaults, or (tests only) an override.
BuildOptions effective_options();

#ifdef TESTS_ENABLED
// Test-only budget override (nullptr restores the constants). Lets a CPU doctest drive each refusal with a tiny world.
void set_budget_override_for_test(const Budget *p_budget);
// Test-only options override (nullptr restores the defaults): snap_centres = false shows the refusal the bake's snap avoids.
void set_options_override_for_test(const BuildOptions *p_options);
// Test-only: called on the worker of a BackgroundBuild after it copied the splats, before it bakes (nullptr: nothing).
void set_background_hook_for_test(void (*p_hook)(void *), void *p_userdata);
// Test-only: called on the same worker after it read the number of splats, before it copies them (nullptr: nothing).
void set_layout_hook_for_test(void (*p_hook)(void *), void *p_userdata);
#endif

} // namespace gs_hlod_resident_auto_tree
