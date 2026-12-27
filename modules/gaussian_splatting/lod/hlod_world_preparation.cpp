#include "hlod_world_preparation.h"

#include "../core/gaussian_splat_world.h"

#include "core/os/os.h"

#include <atomic>

namespace gs_hlod_world_preparation {

#ifdef TESTS_ENABLED
static std::atomic<void (*)(void *)> worker_hook{ nullptr };
static std::atomic<void *> worker_hook_userdata{ nullptr };

void set_worker_hook_for_test(void (*p_hook)(void *), void *p_userdata) {
	worker_hook_userdata.store(p_userdata);
	worker_hook.store(p_hook);
}
#endif

Ref<GaussianSplatHlodRuntimeData> header_of(const Ref<GaussianSplatWorld> &p_world) {
	const Ref<GaussianData> data = p_world->get_gaussian_data();
	const GaussianSplatHlodTree &tree = p_world->get_hlod_tree();
	String reason;
	if (data.is_null() || tree.nodes.is_empty() || !tree.interior_resident || !tree.instances.is_empty() || !tree.top_level_nodes.is_empty() ||
			gs_hlod_runtime::source_admission_refusal(tree.leaf_splat_count, tree.interior_splat_count, uint64_t(tree.nodes.size())) ||
			tree.sh_high_order_count > 21 || tree.interior_gaussians.size() != int64_t(tree.interior_splat_count) ||
			uint64_t(data->get_count()) != tree.leaf_splat_count || data->get_sh_high_order_count() != tree.sh_high_order_count ||
			!gs_hlod_validate_tree(tree, &reason)) {
		return Ref<GaussianSplatHlodRuntimeData>();
	}
	// capture_hlod_runtime_snapshot() charges the source, the copy and the packed records. Near its limit it decides itself.
	const uint64_t splats = uint64_t(tree.leaf_splat_count) + tree.interior_splat_count;
	const uint64_t splat_bytes = 3u * (sizeof(Gaussian) + tree.sh_high_order_count * sizeof(Vector3)) + 2u * MAX(sizeof(PackedGaussian), sizeof(PackedGaussianQuantized));
	if (splats > GaussianSplatHlodRuntimeData::CPU_BYTE_LIMIT / 4u * 3u / splat_bytes) {
		return Ref<GaussianSplatHlodRuntimeData>();
	}
	Ref<GaussianSplatHlodRuntimeData> header;
	header.instantiate();
	header->leaf_count = tree.leaf_splat_count;
	header->parent_count = tree.interior_splat_count;
	header->high_order_count = tree.sh_high_order_count;
	if (header->nodes.resize(tree.nodes.size()) != OK) {
		return Ref<GaussianSplatHlodRuntimeData>();
	}
	GaussianSplatHlodRuntimeData::Node *nodes = header->nodes.ptrw();
	for (int64_t i = 0; i < header->nodes.size(); ++i) {
		nodes[i].topology = tree.nodes[i];
	}
	header->prepare_placement_reserve();
	return header;
}

struct Preparation::Job {
	Ref<GaussianSplatWorld> world; // Given up on the main thread: a script may know it.
	gs_hlod_pack::Params params;
	std::atomic<bool> cancelled{ false };
	Result result; // The worker's until its task is over.

	static void run(void *p_job) {
		Job &job = *static_cast<Job *>(p_job);
#ifdef TESTS_ENABLED
		if (void (*hook)(void *) = worker_hook.load()) {
			hook(worker_hook_userdata.load());
		}
#endif
		Result &result = job.result;
		result.error = OK;
		if (!job.cancelled.load() && result.snapshot.is_null()) {
			result.error = job.world->capture_hlod_runtime_snapshot(result.snapshot, result.reason);
		}
		if (!job.cancelled.load() && result.error == OK) {
			result.packed = gs_hlod_pack::make_packed_world(result.snapshot, job.params, &job.cancelled);
		}
	}
};

bool Preparation::start(const Ref<GaussianSplatWorld> &p_world, const Ref<GaussianSplatHlodRuntimeData> &p_snapshot, const gs_hlod_pack::Params &p_params) {
	if (job) {
		return false;
	}
	job = memnew(Job);
	job->world = p_world;
	job->params = p_params;
	job->result.snapshot = p_snapshot;
	task = WorkerThreadPool::get_singleton()->add_native_task(&Job::run, job, false, "GaussianSplatWorld3D: the world to show next");
	return true;
}

bool Preparation::take(Result &r_result) {
	if (!job || !WorkerThreadPool::get_singleton()->is_task_completed(task)) {
		return false;
	}
	WorkerThreadPool::get_singleton()->wait_for_task_completion(task); // Only then does the pool forget the task.
	r_result = Result();
	if (job->cancelled.load()) {
		r_result.cancelled = true;
	} else {
		r_result = job->result;
	}
	memdelete(job);
	job = nullptr;
	task = WorkerThreadPool::INVALID_TASK_ID;
	return true;
}

void Preparation::cancel() {
	if (job) {
		job->cancelled.store(true);
	}
}

void Preparation::wait() const {
	while (job && !WorkerThreadPool::get_singleton()->is_task_completed(task)) {
		OS::get_singleton()->delay_usec(200);
	}
}

Preparation::~Preparation() {
	cancel();
	wait();
	Result dropped;
	take(dropped);
}

void Disposal::_free(void *p_job) {
	Load &load = static_cast<Job *>(p_job)->load;
	load.packed.reset();
	load.data.clear();
}

void Disposal::add(Load &&p_load) {
	Job *job = memnew(Job);
	job->load = std::move(p_load);
	jobs.push_back(job);
}

void Disposal::collect() {
	for (uint32_t i = jobs.size(); i > 0; --i) {
		Job *job = jobs[i - 1];
		if (job->task == WorkerThreadPool::INVALID_TASK_ID) {
			if (--job->frames_left == 0) {
				job->task = WorkerThreadPool::get_singleton()->add_native_task(&Disposal::_free, job, false, "GaussianSplatWorld3D: free the replaced world");
			}
		} else if (WorkerThreadPool::get_singleton()->is_task_completed(job->task)) {
			WorkerThreadPool::get_singleton()->wait_for_task_completion(job->task);
			memdelete(job);
			jobs.remove_at(i - 1);
		}
	}
}

Disposal::~Disposal() {
	for (Job *job : jobs) {
		if (job->task != WorkerThreadPool::INVALID_TASK_ID) {
			WorkerThreadPool::get_singleton()->wait_for_task_completion(job->task);
		}
		memdelete(job);
	}
}

} // namespace gs_hlod_world_preparation
