#include "hlod_resident_auto_tree.h"

#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_hlod_job.h"
// node_bound(): the D2 tile bound of a rule-1 tree's node count, reused for the in-core job.
#include "../core/gaussian_splat_hlod_tiled_internal.h"
#include "../core/gaussian_splat_world.h"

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

// The snapshot's leaf rule for one axis (GaussianSplatWorld::capture_hlod_runtime_snapshot()): the centre survives its
// float cell-relative form exactly.
bool leaf_axis_exact(float p_position, double p_cell_center) {
	const float relative = float(double(p_position) - p_cell_center);
	const float reconstructed = float(float(p_cell_center) + relative);
	return std::isfinite(p_position) && std::isfinite(relative) && reconstructed == p_position;
}

// The snapshot's interior rule for one axis: interiors are stored cell-relative.
bool interior_axis_exact(float p_relative, double p_cell_center) {
	const float canonical = float(p_cell_center + double(p_relative));
	const float reconstructed = float(float(p_cell_center) + p_relative);
	return std::isfinite(canonical) && std::isfinite(p_relative) && reconstructed == canonical;
}

// Moves every leaf centre of the candidate to the route's reconstructed form (see build() in the header) and installs the
// snapped payload with the same tree. Returns a refusal (NONE on success).
Refusal snap_centres(const Ref<GaussianSplatWorld> &p_candidate, Build &r_build, String &r_detail) {
	const Ref<GaussianData> baked = p_candidate->get_gaussian_data();
	const GaussianSplatHlodTree &tree = p_candidate->get_hlod_tree();
	if (baked.is_null() || tree.is_empty() || uint64_t(baked->get_count()) != tree.leaf_splat_count) {
		r_detail = "the baked candidate has no complete resident tree";
		return Refusal::BAKE_FAILED;
	}
	for (uint32_t i = 0; i < tree.nodes.size(); ++i) {
		const GaussianSplatHlodNode &node = tree.nodes[i];
		if (node.child_count == 0u) {
			continue;
		}
		double center[3];
		tree.node_cell_center(node, center);
		const uint64_t first = node.payload_first - tree.leaf_splat_count;
		if (node.payload_first < tree.leaf_splat_count || first + node.payload_count > tree.interior_gaussians.size()) {
			r_detail = vformat("interior node %d has a payload outside the interior range", i);
			return Refusal::BAKE_FAILED;
		}
		for (uint32_t j = 0; j < node.payload_count; ++j) {
			const Gaussian &g = tree.interior_gaussians[uint32_t(first + j)];
			for (int a = 0; a < 3; ++a) {
				if (!interior_axis_exact(g.position[a], center[a])) {
					r_detail = vformat("interior node %d: a cell-relative centre is not exact", i);
					return Refusal::BAKE_FAILED;
				}
			}
		}
	}
	const uint32_t count = baked->get_count();
	const uint32_t high = baked->get_sh_high_order_count();
	LocalVector<Gaussian> gaussians;
	gaussians.resize(count);
	std::memcpy(gaussians.ptr(), baked->get_gaussians(), size_t(count) * sizeof(Gaussian));
	uint64_t snapped = 0;
	double max_ulps = 0.0;
	for (uint32_t i = 0; i < tree.nodes.size(); ++i) {
		const GaussianSplatHlodNode &node = tree.nodes[i];
		if (node.child_count != 0u) {
			continue;
		}
		if (node.payload_first + node.payload_count > count) {
			r_detail = vformat("leaf node %d has a payload outside the leaf range", i);
			return Refusal::BAKE_FAILED;
		}
		double center[3];
		tree.node_cell_center(node, center);
		for (uint32_t j = 0; j < node.payload_count; ++j) {
			Gaussian &g = gaussians[uint32_t(node.payload_first) + j];
			bool moved = false;
			for (int a = 0; a < 3; ++a) {
				const float p = g.position[a];
				if (leaf_axis_exact(p, center[a])) {
					continue;
				}
				const float relative = float(double(p) - center[a]);
				const float next = float(float(center[a]) + relative);
				if (!leaf_axis_exact(next, center[a])) {
					r_detail = vformat("leaf node %d: a centre has no exact cell-relative form", i);
					return Refusal::BAKE_FAILED;
				}
				const float magnitude = std::fabs(relative);
				const double ulp = double(std::nextafter(magnitude, INFINITY)) - double(magnitude);
				max_ulps = MAX(max_ulps, std::fabs(double(next) - double(p)) / ulp);
				g.position[a] = next;
				moved = true;
			}
			snapped += moved ? 1u : 0u;
		}
	}
	r_build.snapped_splats = snapped;
	r_build.max_snap_ulps = max_ulps;
	if (snapped == 0u) {
		return Refusal::NONE; // already the route's form: the candidate is the bake itself
	}
	LocalVector<Vector3> sh;
	if (high > 0u) {
		sh.resize(count * high);
		std::memcpy(sh.ptr(), baked->get_sh_high_order_coefficients_ptr(), size_t(count) * high * sizeof(Vector3));
	}
	Ref<GaussianData> next;
	next.instantiate();
	next->set_gaussian_payload(gaussians, sh, baked->get_sh_first_order_count(), high, baked->get_2d_mode(), baked->get_antialiased());
	GaussianSplatHlodTree kept = tree; // topology, bounds and interiors unchanged
	Vector<StaticChunk> chunks;
	if (!GaussianSplatWorld::build_hlod_leaf_chunks(kept, chunks)) {
		r_detail = "cannot allocate the leaf chunks";
		return Refusal::OVER_MEMORY_BUDGET;
	}
	// set_gaussian_data() drops the tree and its chunks; the same tree is installed again over the snapped leaves.
	p_candidate->set_gaussian_data(next);
	p_candidate->set_static_chunks(chunks);
	p_candidate->set_hlod_tree(std::move(kept));
	if (!p_candidate->has_hlod_tree() || p_candidate->get_gaussian_data() != next) {
		r_detail = "the snapped payload could not be installed with its tree";
		return Refusal::BAKE_FAILED;
	}
	return Refusal::NONE;
}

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
	if (p_options.snap_centres) {
		String snap_detail;
		const Refusal snap = snap_centres(candidate, out, snap_detail);
		if (snap != Refusal::NONE) {
			return refuse(snap, "centre snap: " + snap_detail);
		}
	}
	out.world = candidate;
	out.wall_usec = OS::get_singleton()->get_ticks_usec() - started;
	return out;
}

} // namespace gs_hlod_resident_auto_tree
