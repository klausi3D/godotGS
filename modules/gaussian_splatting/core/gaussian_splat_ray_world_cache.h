#ifndef GAUSSIAN_SPLAT_RAY_WORLD_CACHE_H
#define GAUSSIAN_SPLAT_RAY_WORLD_CACHE_H

#include "core/object/worker_thread_pool.h"
#include "core/os/mutex.h"
#include "core/templates/hash_map.h"
#include "gaussian_splat_hlod_runtime_data.h"
#include "gaussian_splat_ray_query.h"

// What a ray needs of one world splat. The member names match Gaussian's, so the query tests both with the same code.
struct GaussianSplatRaySplat {
	Vector3 position;
	float opacity = 0.0f;
	Vector3 scale;
	uint32_t region_and_index = 0; // Low half: baked region (0 without a valid semantic word). High half: index in the leaf.
	Quaternion rotation;

	uint32_t region() const { return region_and_index & 0xFFFFu; }
	uint32_t index() const { return region_and_index >> 16; }
};

// The full-detail leaves of HLOD splat worlds that rays can be tested against, loaded on demand on a worker thread and
// dropped least recently used first. One byte limit covers the leaves with their search structures and the working memory
// of the load in progress, which is reserved before the load starts.
//
// Ownership (#1700): entries hold copies. A request holds the opened package (a file catalog) or the resident payload
// vector, never the snapshot, because a snapshot refers to its world.
//
// `mutex` guards everything. It is a leaf lock: no other director lock is taken while it is held. A query holds it while it
// uses leaves, so none is dropped under it.
class GaussianSplatRayWorldCache {
public:
	static constexpr uint32_t MAX_LIMIT_MB = 64;
	static constexpr uint32_t MAX_REQUESTS_PER_FRAME = 8; // New requests by rays; asking again for a waiting leaf is free.
	static constexpr uint32_t MAX_WAITING_RAY_REQUESTS = 32;
	static constexpr uint64_t STALE_FRAMES = 30; // A ray's request that no ray repeated for this long is dropped.
	static constexpr uint64_t RETRY_MSEC = 5000; // A leaf that could not be loaded is not tried again before.

	// The payload a leaf comes from. Stays the same when the world is only resubmitted or moved.
	struct Source {
		uint64_t object = 0;
		uint64_t epoch = 0;
		uint64_t revision = 0;
		bool operator==(const Source &p_other) const { return object == p_other.object && epoch == p_other.epoch && revision == p_other.revision; }
	};
	static Source source_of(const GaussianSplatHlodRuntimeData &p_snapshot);

	struct Leaf {
		LocalVector<GaussianSplatRayIndex::Node> nodes; // A leaf node's right_or_first indexes `splats`.
		LocalVector<GaussianSplatRaySplat> splats;
	};

	struct Stats {
		uint64_t limit_bytes = 0;
		uint64_t used_bytes = 0; // Loaded leaves.
		uint64_t reserved_bytes = 0; // Working memory of the load in progress.
		uint64_t peak_bytes = 0; // Highest used + reserved so far.
		uint32_t leaves = 0;
		uint32_t waiting = 0;
		uint64_t loads = 0;
		uint64_t evictions = 0;
		uint64_t stale_requests = 0;
		uint64_t failures = 0;
	};

	GaussianSplatRayWorldCache() = default;
	~GaussianSplatRayWorldCache();

	Mutex &get_mutex() const { return mutex; }

	// Call at the start of a query or region request. Also applies a changed limit.
	void begin(uint64_t p_frame, uint64_t p_limit_bytes);

	// The leaf when it is loaded, else null. The pointer is valid while the caller holds the mutex.
	const Leaf *use(const Source &p_source, const GaussianSplatHlodRuntimeData &p_snapshot, uint32_t p_node);
	// Asks for a leaf on behalf of a ray. Never blocks.
	void request(const Source &p_source, const GaussianSplatHlodRuntimeData &p_snapshot, uint32_t p_node);
	// Asks for all p_nodes together. OK when all are loaded, ERR_BUSY while some are loading, ERR_OUT_OF_MEMORY when they do
	// not fit the limit together, ERR_FILE_CANT_READ when the rest is loaded but some could not be read. One region at a time:
	// every call replaces the one before, whose leaves become ordinary ones and whose waiting requests are dropped.
	Error request_region(const Source &p_source, const GaussianSplatHlodRuntimeData &p_snapshot, const LocalVector<uint32_t> &p_nodes);
	// Starts the worker when something waits. Main thread only.
	void start_loading();

	// Drops the leaves and requests of every source that is not listed, and the result of a load in progress for one.
	void retain(const LocalVector<Source> &p_live);

	Stats get_stats() const;
	// Blocks until nothing waits. For tests.
	void wait_until_idle();
#ifdef TESTS_ENABLED
	void _test_hold_loading(bool p_hold) { hold_loading = p_hold; }
	// Runs on the worker during every load, without the mutex. Set it only while nothing loads.
	void _test_set_during_load(void (*p_function)(void *), void *p_userdata) {
		test_during_load = p_function;
		test_userdata = p_userdata;
	}
#endif

private:
	struct Key {
		Source source;
		uint64_t content_revision = 0;
		uint32_t node = 0;
		bool operator==(const Key &p_other) const { return node == p_other.node && content_revision == p_other.content_revision && source == p_other.source; }
	};
	struct KeyHasher {
		static uint32_t hash(const Key &p_key);
	};
	struct Entry {
		Leaf leaf;
		uint64_t bytes = 0;
		uint64_t last_used = 0;
		bool in_region = false; // Named by the latest request_region(): not dropped for another leaf of that region.
	};
	struct Request {
		Key key;
		Ref<GaussianSplatHlodPagedSource> package; // Null when `payload` is set.
		Vector<Gaussian> payload; // Shares the snapshot's immutable memory.
		uint64_t first = 0;
		uint32_t count = 0;
		uint64_t working_bytes = 0;
		uint64_t frame = 0;
		bool for_region = false;
	};
	struct Failure {
		Error error = FAILED;
		uint64_t msec = 0;
	};

	mutable Mutex mutex;
	HashMap<Key, Entry *, KeyHasher> entries;
	HashMap<Key, Failure, KeyHasher> failures;
	LocalVector<Request> waiting;
	LocalVector<WorkerThreadPool::TaskID> tasks; // Started and not yet waited for.
	Key loading;
	bool is_loading = false;
	bool loading_for_region = false; // Named by the latest request_region(), whoever asked for it first.
	bool loading_dropped = false;
	bool worker_active = false;
	bool stopping = false;
	bool hold_loading = false;
	uint64_t frame = 0;
	uint64_t tick = 0;
	uint32_t requests_this_frame = 0;
	Stats stats;
#ifdef TESTS_ENABLED
	void (*test_during_load)(void *) = nullptr;
	void *test_userdata = nullptr;
#endif

	static Key _key(const Source &p_source, const GaussianSplatHlodRuntimeData &p_snapshot, uint32_t p_node);
	static bool _fill_request(const Key &p_key, const GaussianSplatHlodRuntimeData &p_snapshot, Request &r_request);
	static Error _load(const Request &p_request, Leaf &r_leaf, String &r_reason);
	static void _worker(void *p_self);
	bool _take_next(Request &r_request);
	void _finish(const Request &p_request, Entry *p_entry, Error p_error);
	const Failure *_recent_failure(const Key &p_key);
	Request *_find_waiting(const Key &p_key);
	void _drop_stale_requests();
	bool _make_room(uint64_t p_bytes, bool p_keep_region);
	void _erase(const Key &p_key);
	void _note_peak() { stats.peak_bytes = MAX(stats.peak_bytes, stats.used_bytes + stats.reserved_bytes); }
};

#endif // GAUSSIAN_SPLAT_RAY_WORLD_CACHE_H
