#pragma once

#include "../renderer/hlod_node_pack.h"

#include "core/object/ref_counted.h"
#include "core/object/worker_thread_pool.h"
#include "core/string/ustring.h"
#include "core/templates/local_vector.h"

#include <memory>

class GaussianSplatWorld;

// What a GaussianSplatWorld3D has a worker do when a world replaces the one it draws (#1933). For the owner on the main thread;
// both classes wait for their worker in the destructor, so none outlives the node, nor the program.
namespace gs_hlod_world_preparation {

// What a world's tree says about it without its splats: enough to price it for the renderer, never to draw it. Null when the tree
// or its numbers would be refused. Costs a look at every node.
Ref<GaussianSplatHlodRuntimeData> header_of(const Ref<GaussianSplatWorld> &p_world);

// Copies and checks a world with its tree in memory, and packs it for the GPU.
class Preparation {
public:
	struct Result {
		Error error = ERR_UNCONFIGURED;
		String reason; // Why the world was refused.
		Ref<GaussianSplatHlodRuntimeData> snapshot;
		std::shared_ptr<const gs_hlod_pack::PackedWorld> packed; // Null when there was no memory for it.
		bool cancelled = false; // Nothing else is set.
	};
	// With a snapshot only the packing is left to do. False while the last one still runs: ask again in the next frame.
	bool start(const Ref<GaussianSplatWorld> &p_world, const Ref<GaussianSplatHlodRuntimeData> &p_snapshot, const gs_hlod_pack::Params &p_params);
	bool is_running() const { return job != nullptr; }
	bool take(Result &r_result); // True once per start(), as soon as the worker is done.
	void cancel(); // Returns at once.
	void wait() const; // Until take() returns true.
	Preparation() = default;
	Preparation(const Preparation &) = delete;
	Preparation &operator=(const Preparation &) = delete;
	~Preparation(); // Cancels and waits.

private:
	struct Job;
	Job *job = nullptr;
	WorkerThreadPool::TaskID task = WorkerThreadPool::INVALID_TASK_ID;
};

// Frees the memory of a replaced world on a worker. It only gives up references: if the renderer or a script still holds one,
// that one frees it later, as ever. None of it owns anything on the GPU.
class Disposal {
public:
	struct Load {
		LocalVector<Ref<RefCounted>> data; // Known to nobody but this module: a script's object may have connections, which are not safe to end here.
		LocalVector<Ref<RefCounted>> kept; // What `data` refers to and a script may know. Freed on the main thread, after `data`.
		std::shared_ptr<const gs_hlod_pack::PackedWorld> packed;
	};
	void add(Load &&p_load);
	void collect(); // Once a frame.
	// So many frames after add() it begins: the render thread has let go by then, and does not become the one that frees it.
	static constexpr uint32_t FRAMES_BEFORE = 4;
	Disposal() = default;
	Disposal(const Disposal &) = delete;
	Disposal &operator=(const Disposal &) = delete;
	~Disposal(); // Waits.

private:
	struct Job {
		Load load;
		uint32_t frames_left = FRAMES_BEFORE;
		WorkerThreadPool::TaskID task = WorkerThreadPool::INVALID_TASK_ID;
	};
	static void _free(void *p_job);
	LocalVector<Job *> jobs;
};

#ifdef TESTS_ENABLED
// Called on the worker of a Preparation before it begins (nullptr: nothing).
void set_worker_hook_for_test(void (*p_hook)(void *), void *p_userdata);
#endif

} // namespace gs_hlod_world_preparation
