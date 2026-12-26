#include "hlod_resident_auto_tree.h"

#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_hlod_bake.h"
#include "../core/gaussian_splat_hlod_job.h"
#include "../core/gaussian_splat_hlod_runtime_data.h"
// node_bound(): the D2 tile bound of a tree's node count (parent rule of #1741 included), reused for the in-core job.
#include "../core/gaussian_splat_hlod_tiled_internal.h"
#include "../core/gaussian_splat_world.h"

#include "core/error/error_macros.h"
#include "core/os/os.h"

#include <cmath>
#include <cstring>

namespace gs_hlod_resident_auto_tree {

const char *refusal_reason(Refusal p_refusal) {
	switch (p_refusal) {
		case Refusal::NONE:
			return nullptr;
		case Refusal::PAYLOAD_UNSUPPORTED:
			return "hlod_auto_tree_payload_unsupported";
		case Refusal::OVER_SPLAT_BUDGET:
			return "hlod_auto_tree_over_splat_budget";
		case Refusal::OVER_MEMORY_BUDGET:
			return "hlod_auto_tree_over_memory_budget";
		case Refusal::OVER_TIME_BUDGET:
			return "hlod_auto_tree_over_time_budget";
		case Refusal::BAKE_BUSY:
			return "hlod_auto_tree_bake_busy";
		case Refusal::BAKE_FAILED:
			return "hlod_auto_tree_bake_failed";
		case Refusal::SNAPSHOT_REFUSED:
			return "hlod_auto_tree_snapshot_refused";
	}
	return nullptr;
}

std::atomic<uint64_t> &builds() {
	static std::atomic<uint64_t> count{ 0 };
	return count;
}

std::atomic<uint64_t> &background_builds() {
	static std::atomic<uint64_t> count{ 0 };
	return count;
}

std::atomic<uint64_t> &refusals() {
	static std::atomic<uint64_t> count{ 0 };
	return count;
}

std::atomic<uint64_t> &last_build_usec() {
	static std::atomic<uint64_t> usec{ 0 };
	return usec;
}

bool applies(const GaussianSplatWorld &p_world) {
	if (!p_world.has_resident_gaussian_data() || p_world.has_hlod_tree() || p_world.has_hlod_paged_source()) {
		return false;
	}
	const Ref<GaussianData> data = p_world.get_gaussian_data();
	return data.is_valid() && data->get_count() > 0;
}

SourceKey source_key(const GaussianSplatWorld &p_world) {
	SourceKey key;
	key.world = p_world.get_instance_id();
	const Ref<GaussianData> data = p_world.get_gaussian_data();
	if (data.is_valid()) {
		key.data = data->get_instance_id();
		key.revision = data->get_content_revision();
	}
	return key;
}

namespace {

struct Deadline {
	uint64_t at = 0;
	const std::atomic<bool> *cancelled = nullptr;
};

Error check_deadline(void *p_deadline) {
	const Deadline *deadline = static_cast<const Deadline *>(p_deadline);
	if (deadline->cancelled && deadline->cancelled->load(std::memory_order_relaxed)) {
		return ERR_SKIP;
	}
	return OS::get_singleton()->get_ticks_usec() >= deadline->at ? ERR_TIMEOUT : OK;
}

// What a bake needs of a world. Taken on the main thread; the splats themselves are copied where the bake runs.
struct Input {
	Ref<GaussianData> data;
	AABB bounds;
	Dictionary metadata;
	SourceKey key;
	String problem; // Refusal::PAYLOAD_UNSUPPORTED when not empty.
};

// The one background bake of the process (BackgroundBuild).
std::atomic<bool> background_busy{ false };
// Who asked for it in vain, the first one first. Main thread.
LocalVector<const BackgroundBuild *> background_waiting;

// Copies the splats of one content revision. In pieces, because each one holds the lock that a setter on the main thread waits
// for: 300,000 splats at once took a visible part of a frame. An edit between two pieces starts the copy again, and after three of
// those, under steady edits, it is made at once.
bool copy_splats(const GaussianData &p_data, uint32_t p_count, LocalVector<Gaussian> &r_splats, LocalVector<Vector3> &r_sh, uint32_t &r_first_order,
		uint32_t &r_high_order, GaussianData::ChunkSnapshotMetadata &r_state) {
	constexpr uint32_t PIECE = 16384;
	LocalVector<Gaussian> splats;
	LocalVector<Vector3> sh;
	for (int attempt = 0; attempt < 3; ++attempt) {
		uint32_t done = 0;
		while (done < p_count) {
			const uint32_t count = MIN(PIECE, p_count - done);
			GaussianData::ChunkSnapshotMetadata state;
			uint32_t first_order = 0, high_order = 0;
			if (!p_data.capture_chunk_snapshot(done, count, splats, sh, first_order, high_order, &state) || splats.size() != count ||
					sh.size() != uint64_t(count) * high_order) {
				break; // Fewer splats than before.
			}
			if (done == 0) {
				r_state = state;
				r_first_order = first_order;
				r_high_order = high_order;
				r_splats.resize(p_count);
				r_sh.resize(p_count * high_order);
			} else if (state.content_revision != r_state.content_revision || high_order != r_high_order) {
				break;
			}
			memcpy(r_splats.ptr() + done, splats.ptr(), uint64_t(count) * sizeof(Gaussian));
			if (high_order > 0) {
				memcpy(r_sh.ptr() + uint64_t(done) * high_order, sh.ptr(), uint64_t(count) * high_order * sizeof(Vector3));
			}
			done += count;
		}
		if (done == p_count) {
			return true;
		}
	}
	return p_data.capture_chunk_snapshot(0, p_count, r_splats, r_sh, r_first_order, r_high_order, &r_state);
}

#ifdef TESTS_ENABLED
bool budget_override_active = false;
Budget budget_override;
bool options_override_active = false;
BuildOptions options_override;
void (*background_hook)(void *) = nullptr;
void *background_hook_userdata = nullptr;
void (*layout_hook)(void *) = nullptr;
void *layout_hook_userdata = nullptr;
#endif

} // namespace

Budget effective_budget() {
#ifdef TESTS_ENABLED
	if (budget_override_active) {
		return budget_override;
	}
#endif
	return Budget();
}

Budget effective_background_budget() {
#ifdef TESTS_ENABLED
	if (budget_override_active) {
		return budget_override;
	}
#endif
	Budget budget;
	budget.max_wall_usec = MAX_BACKGROUND_WALL_USEC;
	return budget;
}

BuildOptions effective_options() {
#ifdef TESTS_ENABLED
	if (options_override_active) {
		return options_override;
	}
#endif
	return BuildOptions();
}

#ifdef TESTS_ENABLED
void set_options_override_for_test(const BuildOptions *p_options) {
	options_override_active = p_options != nullptr;
	options_override = p_options ? *p_options : BuildOptions();
}

void set_budget_override_for_test(const Budget *p_budget) {
	budget_override_active = p_budget != nullptr;
	budget_override = p_budget ? *p_budget : Budget();
}

void set_background_hook_for_test(void (*p_hook)(void *), void *p_userdata) {
	background_hook = p_hook;
	background_hook_userdata = p_userdata;
}

void set_layout_hook_for_test(void (*p_hook)(void *), void *p_userdata) {
	layout_hook = p_hook;
	layout_hook_userdata = p_userdata;
}
#endif

namespace {

Input take_input(const Ref<GaussianSplatWorld> &p_source) {
	Input input;
	if (p_source.is_null() || !applies(**p_source)) {
		input.problem = "not a resident world without an HLOD tree";
		return input;
	}
	input.data = p_source->get_gaussian_data();
	input.key = source_key(**p_source);
	input.bounds = p_source->get_bounds();
	input.metadata = p_source->get_metadata().duplicate(true);
	if (input.data.is_null()) {
		input.problem = "no resident payload";
	} else if (input.data->get_animation_state_machine().is_valid()) {
		input.problem = "the payload has an animation state machine"; // The HLOD route's snapshot refuses it.
	} else if (input.data->has_meta("gs_ply_semantics")) {
		// It takes the semantic bake, which writes island files and is outside this job's reservation.
		input.problem = "the payload carries PLY semantics (bake it offline with bake_hlod())";
	}
	return input;
}

// Any thread. p_cancelled is null on the main thread, which takes the process's slot for an offline job. A background bake has
// a slot of its own, and captures the snapshot as well. p_attempts: how often it starts over when the splats change their number.
Build run(const Input &p_input, const Budget &p_budget, const BuildOptions &p_options, const std::atomic<bool> *p_cancelled, int p_attempts = 3) {
	Build out;
	out.key = p_input.key;
	const uint64_t started = OS::get_singleton()->get_ticks_usec();
	auto refuse = [&](Refusal p_refusal, const String &p_detail) {
		out.world.unref();
		out.refusal = p_refusal;
		out.detail = p_detail;
		out.wall_usec = OS::get_singleton()->get_ticks_usec() - started;
		return out;
	};
	if (!p_input.problem.is_empty()) {
		return refuse(Refusal::PAYLOAD_UNSUPPORTED, p_input.problem); // Before anything is allocated.
	}
	uint32_t source_count = 0, source_high = 0;
	if (p_input.data->capture_save_layout(source_count, source_high) != OK || source_count == 0) {
		return refuse(Refusal::PAYLOAD_UNSUPPORTED, "the payload has no splats");
	}
	const uint64_t count = source_count;
	const uint64_t high = source_high;
	if (count > p_budget.max_splats) {
		return refuse(Refusal::OVER_SPLAT_BUDGET, vformat("%d splats, budget %d", int64_t(count), int64_t(p_budget.max_splats)));
	}

	// The D2-1 in-core MERGE_ONLY job: bounded counts, the simultaneous-live reservation and a wall-clock deadline. Its
	// admission (gs_hlod::bake_admission::merge_only_job) also freezes the rule-1 parameters.
	Deadline deadline;
	gs_hlod::OfflineJob job;
	job.input = count;
	job.nodes = gs_hlod::tiled_bake::node_bound(uint32_t(count));
	job.prepared = MIN(uint64_t(UINT32_MAX), count + (count + 2u) / 3u + job.nodes);
	job.scratch = p_budget.max_bake_bytes;
	job.output = p_budget.max_bake_bytes;
	job.metric.scratch_peak_bytes = 0; // MERGE_ONLY never allocates the quality raster.
	job.check_callback = check_deadline;
	job.check_userdata = &deadline;
	// The reservation has the source in it. Here that is the copy below, and the world's own splats exist beside it.
	const uint64_t copy_bytes = count * (sizeof(Gaussian) + high * sizeof(Vector3));
	if (!job.reserve(count, high, 0u) || job.reserved > p_budget.max_bake_bytes - MIN(copy_bytes, p_budget.max_bake_bytes)) {
		return refuse(Refusal::OVER_MEMORY_BUDGET,
				vformat("the bake reservation for %d splats does not fit %d MiB", int64_t(count), int64_t(p_budget.max_bake_bytes >> 20)));
	}
	out.reserved_bytes = job.reserved + copy_bytes;

	// A copy of one state of the splats, which only the candidate has. So an edit of the source while the bake runs neither
	// fails the bake (it compares its source at the end) nor gets into it.
	Ref<GaussianData> data;
	data.instantiate();
#ifdef TESTS_ENABLED
	if (p_cancelled && layout_hook) {
		layout_hook(layout_hook_userdata);
	}
#endif
	bool same_layout = false;
	{
		LocalVector<Gaussian> splats;
		LocalVector<Vector3> sh;
		uint32_t first_order = 0, high_order = 0;
		GaussianData::ChunkSnapshotMetadata state;
		same_layout = copy_splats(**p_input.data, source_count, splats, sh, first_order, high_order, state) && high_order == source_high;
		// A source that grew gives its first splats without an error. Asked after the copy: if the number is still the same, then
		// either the copy has all splats of its revision, or that revision is out of date and the next bake follows.
		uint32_t now_count = 0, now_high = 0;
		same_layout = same_layout && p_input.data->capture_save_layout(now_count, now_high) == OK && now_count == source_count && now_high == source_high;
		if (same_layout) {
			out.key.revision = state.content_revision;
			data->set_gaussian_payload(splats, sh, first_order, high_order, state.is_2d_mode, state.is_antialiased);
		}
	}
	if (!same_layout) {
		if (p_attempts <= 1) {
			return refuse(Refusal::BAKE_FAILED, "the payload changed its size before it could be copied");
		}
		// The budgets have to hold for the new number, too. The revision is read before the layout, so a refusal is never
		// noted for a newer state than the one it is about.
		Input again = p_input;
		again.key.revision = p_input.data->get_content_revision();
		return run(again, p_budget, p_options, p_cancelled, p_attempts - 1);
	}
	// Names the first splat whose values make no sense (a negative scale, an opacity over 1). It refuses nothing: the bake decides.
	String invalid;
	if (data->validate_gpu_payload(&invalid) != OK) {
		ERR_PRINT(invalid);
	}
#ifdef TESTS_ENABLED
	if (p_cancelled && background_hook) {
		background_hook(background_hook_userdata);
	}
#endif
	Ref<GaussianSplatWorld> candidate;
	candidate.instantiate();
	candidate->set_gaussian_data(data);
	data.unref();
	candidate->set_bounds(p_input.bounds);
	candidate->set_metadata(p_input.metadata);

	deadline.at = started + MIN(p_budget.max_wall_usec, UINT64_MAX - started);
	deadline.cancelled = p_cancelled;
	Error error = OK;
	{
		struct JobScope {
			gs_hlod::OfflineJobScope *shared = nullptr;
			JobScope(gs_hlod::OfflineJob &p_job, bool p_background) {
				if (p_background) {
					gs_hlod::active_offline_job = &p_job; // Of this thread. BackgroundBuild holds the slot.
				} else {
					shared = memnew(gs_hlod::OfflineJobScope(p_job));
				}
			}
			~JobScope() {
				if (shared) {
					memdelete(shared);
				} else {
					gs_hlod::active_offline_job = nullptr;
				}
			}
		} scope(job, p_cancelled != nullptr);
		if (scope.shared && !scope.shared->acquired) {
			return refuse(Refusal::BAKE_BUSY, "another offline HLOD job is running");
		}
#ifdef TESTS_ENABLED
		// Tests only: snap_centres = false bakes with the leaf centres the input has (the behaviour before #1582).
		struct SnapRestore {
			bool active;
			~SnapRestore() {
				if (active) {
					gs_hlod::set_leaf_centre_snap_enabled_for_test(true);
				}
			}
		} snap_restore{ !p_options.snap_centres };
		if (snap_restore.active) {
			gs_hlod::set_leaf_centre_snap_enabled_for_test(false);
		}
#endif
		error = candidate->bake_hlod();
		if (error == OK) {
			error = job.check(); // the deadline also binds the bake's final publication
		}
	}
	if (p_cancelled && p_cancelled->load()) {
		out = Build();
		out.cancelled = true;
		return out;
	}
	if (error == ERR_TIMEOUT) {
		return refuse(Refusal::OVER_TIME_BUDGET, vformat("the bake of %d splats did not finish within %d ms", int64_t(count),
				int64_t(p_budget.max_wall_usec / 1000u)));
	}
	if (error == ERR_OUT_OF_MEMORY) {
		return refuse(Refusal::OVER_MEMORY_BUDGET, vformat("the bake of %d splats ran out of its reservation", int64_t(count)));
	}
	if (error != OK || !candidate->has_hlod_tree() || !candidate->has_resident_gaussian_data()) {
		return refuse(Refusal::BAKE_FAILED, vformat("bake_hlod() returned error %d", int(error)));
	}
	// The centre snap is the bake's own (#1582, gs_hlod::snap_leaf_axis()); the snapshot's validation then decides.
	const GaussianSplatWorld::HlodBakeCentreSnap snap = candidate->get_hlod_bake_centre_snap();
	out.snapped_splats = snap.snapped_leaf_splats;
	out.max_snap_ulps = snap.max_snap_ulps;
	if (p_cancelled) {
		String reason;
		if (candidate->capture_hlod_runtime_snapshot(out.snapshot, reason) != OK) {
			out.snapshot.unref();
			return refuse(Refusal::SNAPSHOT_REFUSED, reason);
		}
	}
	out.world = candidate;
	out.wall_usec = OS::get_singleton()->get_ticks_usec() - started;
	return out;
}

} // namespace

Build build(const Ref<GaussianSplatWorld> &p_source, const Budget &p_budget, const BuildOptions &p_options) {
	return run(take_input(p_source), p_budget, p_options, nullptr);
}

struct BackgroundBuild::Job {
	Input input;
	Budget budget;
	BuildOptions options;
	std::atomic<bool> cancelled{ false };
	Build result; // The worker's until its task is over.

	static void bake(void *p_job) {
		Job *job = static_cast<Job *>(p_job);
		job->result = run(job->input, job->budget, job->options, &job->cancelled);
		job->input = Input();
		background_busy.store(false);
	}
};

bool BackgroundBuild::start(const Ref<GaussianSplatWorld> &p_source, const Budget &p_budget, const BuildOptions &p_options) {
	if (job) {
		return false;
	}
	const bool first = background_waiting.is_empty() || background_waiting[0] == this;
	bool expected = false;
	if (!first || !background_busy.compare_exchange_strong(expected, true)) {
		if (background_waiting.find(this) < 0) {
			background_waiting.push_back(this);
		}
		return false;
	}
	background_waiting.erase(this);
	job = memnew(Job);
	job->input = take_input(p_source);
	job->budget = p_budget;
	job->options = p_options;
	task = WorkerThreadPool::get_singleton()->add_native_task(&Job::bake, job, false, "GaussianSplatWorld3D: HLOD tree after an edit");
	return true;
}

bool BackgroundBuild::take(Build &r_build) {
	if (!job || !WorkerThreadPool::get_singleton()->is_task_completed(task)) {
		return false;
	}
	WorkerThreadPool::get_singleton()->wait_for_task_completion(task); // Only then does the pool forget the task.
	if (job->cancelled.load()) { // Also when the bake was over before.
		r_build = Build();
		r_build.cancelled = true;
	} else {
		r_build = job->result;
	}
	memdelete(job);
	job = nullptr;
	task = WorkerThreadPool::INVALID_TASK_ID;
	return true;
}

void BackgroundBuild::cancel() {
	background_waiting.erase(this);
	if (job) {
		job->cancelled.store(true);
	}
}

void BackgroundBuild::wait() const {
	while (job && !WorkerThreadPool::get_singleton()->is_task_completed(task)) {
		OS::get_singleton()->delay_usec(200);
	}
}

BackgroundBuild::~BackgroundBuild() {
	cancel();
	wait();
	Build dropped;
	take(dropped);
}

} // namespace gs_hlod_resident_auto_tree
