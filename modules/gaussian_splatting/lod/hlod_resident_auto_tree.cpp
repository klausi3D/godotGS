#include "hlod_resident_auto_tree.h"

#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_hlod_bake.h"
#include "../core/gaussian_splat_hlod_job.h"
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
		case Refusal::SOURCE_EDITED:
			return "hlod_auto_tree_source_edited";
	}
	return nullptr;
}

std::atomic<uint64_t> &builds() {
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
};

Error check_deadline(void *p_deadline) {
	const Deadline *deadline = static_cast<const Deadline *>(p_deadline);
	return OS::get_singleton()->get_ticks_usec() >= deadline->at ? ERR_TIMEOUT : OK;
}

#ifdef TESTS_ENABLED
bool budget_override_active = false;
Budget budget_override;
bool options_override_active = false;
BuildOptions options_override;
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
#endif

Build build(const Ref<GaussianSplatWorld> &p_source, const Budget &p_budget, const BuildOptions &p_options) {
	Build out;
	const uint64_t started = OS::get_singleton()->get_ticks_usec();
	auto refuse = [&](Refusal p_refusal, const String &p_detail) {
		out.world.unref();
		out.refusal = p_refusal;
		out.detail = p_detail;
		out.wall_usec = OS::get_singleton()->get_ticks_usec() - started;
		return out;
	};
	if (p_source.is_null() || !applies(**p_source)) {
		return refuse(Refusal::PAYLOAD_UNSUPPORTED, "not a resident world without an HLOD tree");
	}
	const Ref<GaussianData> data = p_source->get_gaussian_data();
	if (data.is_null()) {
		return refuse(Refusal::PAYLOAD_UNSUPPORTED, "no resident payload");
	}
	// The HLOD route's snapshot refuses animated and runtime-edited payloads; a semantic payload takes the semantic bake,
	// which writes island files and is outside this job's reservation. Refused before anything is allocated.
	if (data->get_animation_state_machine().is_valid()) {
		return refuse(Refusal::PAYLOAD_UNSUPPORTED, "the payload has an animation state machine");
	}
	if (data->has_modifications()) {
		return refuse(Refusal::PAYLOAD_UNSUPPORTED, "the payload has runtime modifications");
	}
	if (data->has_meta("gs_ply_semantics")) {
		return refuse(Refusal::PAYLOAD_UNSUPPORTED, "the payload carries PLY semantics (bake it offline with bake_hlod())");
	}
	const uint64_t count = data->get_count();
	const uint64_t high = data->get_sh_high_order_count();
	if (count > p_budget.max_splats) {
		return refuse(Refusal::OVER_SPLAT_BUDGET, vformat("%d splats, budget %d", int64_t(count), int64_t(p_budget.max_splats)));
	}
	if (count > UINT32_MAX) {
		return refuse(Refusal::OVER_SPLAT_BUDGET, vformat("%d splats", int64_t(count)));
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
	if (!job.reserve(count, high, 0u)) {
		return refuse(Refusal::OVER_MEMORY_BUDGET,
				vformat("the bake reservation for %d splats does not fit %d MiB", int64_t(count), int64_t(p_budget.max_bake_bytes >> 20)));
	}
	out.reserved_bytes = job.reserved;

	// Names the first splat whose values make no sense (a negative scale, an opacity over 1). It refuses nothing: the bake decides.
	String invalid;
	if (data->validate_gpu_payload(&invalid) != OK) { ERR_PRINT(invalid); }

	Ref<GaussianSplatWorld> candidate;
	candidate.instantiate();
	// The candidate borrows the source payload: the bake snapshots it and publishes its own reordered copy into the
	// candidate only (GaussianSplatWorld::_bake_hlod()), so the source and its GaussianData are left as they are.
	candidate->set_gaussian_data(data);
	candidate->set_bounds(p_source->get_bounds());
	candidate->set_metadata(p_source->get_metadata().duplicate(true));

	deadline.at = started + MIN(p_budget.max_wall_usec, UINT64_MAX - started);
	Error error = OK;
	{
		gs_hlod::OfflineJobScope scope(job);
		if (!scope.acquired) {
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
	out.world = candidate;
	out.wall_usec = OS::get_singleton()->get_ticks_usec() - started;
	return out;
}

} // namespace gs_hlod_resident_auto_tree
