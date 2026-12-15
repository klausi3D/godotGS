#include "gaussian_splat_ray_world_cache.h"

#include "core/os/os.h"

#include <utility>

namespace {

// Bookkeeping of one entry beyond its two arrays: the Entry, its hash slot and the allocation headers, rounded up.
constexpr uint64_t ENTRY_OVERHEAD = 256;
// Working memory of a leaf's build per splat: 16 B of centres, 4 B of order, the finished 48 B and at most 128 B of tree
// nodes (one per splat at worst, with the old and the new array alive while it grows).
constexpr uint64_t BUILD_BYTES_PER_SPLAT = 16 + 4 + sizeof(GaussianSplatRaySplat) + 4 * sizeof(GaussianSplatRayIndex::Node);
// Expected size of a loaded leaf per splat, for the early answer that a region cannot fit. The limit itself uses real sizes.
constexpr uint64_t EXPECTED_BYTES_PER_SPLAT = sizeof(GaussianSplatRaySplat) + 6;

} // namespace

GaussianSplatRayWorldCache::Source GaussianSplatRayWorldCache::source_of(const GaussianSplatHlodRuntimeData &p_snapshot) {
	Source source;
	if (p_snapshot.is_paged()) {
		// An opened package never changes, and a file replaced on disk is refused when it is read.
		source.object = p_snapshot.paged_source->get_instance_id();
		source.revision = p_snapshot.source_revision;
	} else if (p_snapshot.owner_key != 0) {
		source.object = p_snapshot.owner_key;
		source.epoch = p_snapshot.source_epoch;
		source.revision = p_snapshot.source_revision;
	} else {
		source.object = p_snapshot.get_instance_id();
	}
	return source;
}

uint32_t GaussianSplatRayWorldCache::KeyHasher::hash(const Key &p_key) {
	uint32_t h = hash_murmur3_one_64(p_key.source.object);
	h = hash_murmur3_one_64(p_key.source.epoch, h);
	h = hash_murmur3_one_64(p_key.source.revision, h);
	h = hash_murmur3_one_64(p_key.content_revision, h);
	return hash_fmix32(hash_murmur3_one_32(p_key.node, h));
}

GaussianSplatRayWorldCache::Key GaussianSplatRayWorldCache::_key(const Source &p_source, const GaussianSplatHlodRuntimeData &p_snapshot,
		uint32_t p_node) {
	return { p_source, p_snapshot.node_content_revision(p_node), p_node };
}

GaussianSplatRayWorldCache::~GaussianSplatRayWorldCache() {
	{
		MutexLock lock(mutex);
		stopping = true;
		waiting.clear();
	}
	for (const WorkerThreadPool::TaskID task : tasks) {
		WorkerThreadPool::get_singleton()->wait_for_task_completion(task);
	}
	for (const KeyValue<Key, Entry *> &item : entries) {
		memdelete(item.value);
	}
}

void GaussianSplatRayWorldCache::begin(uint64_t p_frame, uint64_t p_limit_bytes) {
	MutexLock lock(mutex);
	if (frame != p_frame) {
		frame = p_frame;
		requests_this_frame = 0;
	}
	tick++;
	stats.limit_bytes = MIN(p_limit_bytes, uint64_t(MAX_LIMIT_MB) << 20);
	_make_room(0, false);
}

const GaussianSplatRayWorldCache::Leaf *GaussianSplatRayWorldCache::use(const Source &p_source, const GaussianSplatHlodRuntimeData &p_snapshot,
		uint32_t p_node) {
	Entry **entry = entries.getptr(_key(p_source, p_snapshot, p_node));
	if (!entry) {
		return nullptr;
	}
	(*entry)->last_used = tick;
	return &(*entry)->leaf;
}

bool GaussianSplatRayWorldCache::_fill_request(const Key &p_key, const GaussianSplatHlodRuntimeData &p_snapshot, Request &r_request) {
	const GaussianSplatHlodNode &node = p_snapshot.nodes[p_key.node].topology;
	r_request.key = p_key;
	r_request.count = node.payload_count;
	if (node.payload_count == 0 || node.payload_count > 65536) {
		return false; // 16 bits of index per splat.
	}
	r_request.working_bytes = uint64_t(node.payload_count) * BUILD_BYTES_PER_SPLAT + ENTRY_OVERHEAD;
	if (const GaussianSplatHlodRuntimeData::EditedLeaf *edited = p_snapshot.find_edited(p_key.node)) {
		r_request.payload = edited->gaussians;
	} else if (p_snapshot.is_paged()) {
		r_request.package = p_snapshot.paged_source;
		// The store variant is the plain sum of the buffers alive during a read: the record, the decoded arrays and the
		// decoder. read_node_payload() allocates the same ones.
		r_request.working_bytes += p_snapshot.paged_source->get_node_read_working_set_bytes(p_key.node, true);
		return p_key.node < uint32_t(p_snapshot.paged_source->get_nodes().size());
	} else {
		r_request.payload = p_snapshot.leaves.get_gaussians();
		r_request.first = node.payload_first;
	}
	const uint64_t available = uint64_t(r_request.payload.size());
	return r_request.first <= available && r_request.count <= available - r_request.first;
}

GaussianSplatRayWorldCache::Request *GaussianSplatRayWorldCache::_find_waiting(const Key &p_key) {
	for (Request &item : waiting) {
		if (item.key == p_key) {
			return &item;
		}
	}
	return nullptr;
}

const GaussianSplatRayWorldCache::Failure *GaussianSplatRayWorldCache::_recent_failure(const Key &p_key) {
	const Failure *failure = failures.getptr(p_key);
	if (failure && OS::get_singleton()->get_ticks_msec() - failure->msec >= RETRY_MSEC) {
		failures.erase(p_key);
		return nullptr;
	}
	return failure;
}

void GaussianSplatRayWorldCache::_drop_stale_requests() {
	for (uint32_t i = 0; i < waiting.size();) {
		if (!waiting[i].for_region && frame - waiting[i].frame > STALE_FRAMES) {
			waiting.remove_at(i);
			stats.stale_requests++;
		} else {
			i++;
		}
	}
}

void GaussianSplatRayWorldCache::request(const Source &p_source, const GaussianSplatHlodRuntimeData &p_snapshot, uint32_t p_node) {
	if (stats.limit_bytes == 0) {
		return;
	}
	const Key key = _key(p_source, p_snapshot, p_node);
	if (is_loading && loading == key) {
		return;
	}
	if (Request *found = _find_waiting(key)) {
		found->frame = frame;
		return;
	}
	if (requests_this_frame >= MAX_REQUESTS_PER_FRAME || _recent_failure(key)) {
		return;
	}
	_drop_stale_requests();
	uint32_t by_rays = 0;
	for (const Request &item : waiting) {
		by_rays += item.for_region ? 0 : 1;
	}
	if (by_rays >= MAX_WAITING_RAY_REQUESTS) {
		return;
	}
	Request item;
	if (!_fill_request(key, p_snapshot, item)) {
		failures[key] = { ERR_INVALID_DATA, OS::get_singleton()->get_ticks_msec() };
		return;
	}
	item.frame = frame;
	waiting.push_back(item);
	requests_this_frame++;
}

Error GaussianSplatRayWorldCache::request_region(const Source &p_source, const GaussianSplatHlodRuntimeData &p_snapshot,
		const LocalVector<uint32_t> &p_nodes) {
	// The region before ends here, whatever this call returns. A load in progress for it becomes an ordinary one.
	for (const KeyValue<Key, Entry *> &item : entries) {
		item.value->in_region = false;
	}
	loading_for_region = false;
	uint32_t kept = 0;
	for (uint32_t i = 0; i < waiting.size(); i++) {
		if (!waiting[i].for_region) {
			if (kept != i) {
				waiting[kept] = waiting[i];
			}
			kept++;
		}
	}
	waiting.resize(kept);
	uint64_t expected = 0;
	uint64_t load_extra = 0; // What the last load needs beyond the leaf it leaves behind.
	LocalVector<Request> missing;
	Error failed = OK;
	for (const uint32_t node : p_nodes) {
		const Key key = _key(p_source, p_snapshot, node);
		if (Entry **entry = entries.getptr(key)) {
			(*entry)->last_used = tick;
			(*entry)->in_region = true;
			expected += (*entry)->bytes;
			continue;
		}
		if (const Failure *failure = _recent_failure(key)) {
			failed = failure->error == ERR_OUT_OF_MEMORY ? ERR_OUT_OF_MEMORY : (failed == OK ? ERR_FILE_CANT_READ : failed);
			continue;
		}
		Request item;
		if (!_fill_request(key, p_snapshot, item)) {
			failed = failed == OK ? ERR_FILE_CANT_READ : failed;
			continue;
		}
		const uint64_t leaf_bytes = uint64_t(item.count) * EXPECTED_BYTES_PER_SPLAT + ENTRY_OVERHEAD;
		expected += leaf_bytes;
		load_extra = MAX(load_extra, item.working_bytes - MIN(item.working_bytes, leaf_bytes));
		missing.push_back(item);
		// The last leaf is loaded while all others are there. Stop early: the list may name a million nodes.
		if (expected + load_extra > stats.limit_bytes) {
			return ERR_OUT_OF_MEMORY;
		}
	}
	if (failed == ERR_OUT_OF_MEMORY) {
		return failed;
	}
	if (missing.is_empty()) {
		return failed;
	}
	for (Request &item : missing) {
		if (is_loading && loading == item.key) {
			loading_for_region = true;
			continue;
		}
		if (Request *found = _find_waiting(item.key)) {
			found->for_region = true;
			continue;
		}
		item.for_region = true;
		item.frame = frame;
		waiting.push_back(item);
	}
	return ERR_BUSY;
}

void GaussianSplatRayWorldCache::start_loading() {
	WorkerThreadPool *pool = WorkerThreadPool::get_singleton();
	{
		MutexLock lock(mutex);
		if (!pool || worker_active || hold_loading || waiting.is_empty()) {
			return;
		}
		worker_active = true;
	}
	// worker_active was false, so every earlier task is past its last use of this object; collecting it does not block.
	for (const WorkerThreadPool::TaskID task : tasks) {
		pool->wait_for_task_completion(task);
	}
	tasks.clear();
	tasks.push_back(pool->add_native_task(&GaussianSplatRayWorldCache::_worker, this, false, "GaussianSplatRayLeafLoad"));
}

void GaussianSplatRayWorldCache::_worker(void *p_self) {
	GaussianSplatRayWorldCache *self = static_cast<GaussianSplatRayWorldCache *>(p_self);
	while (true) {
		Request request;
		if (!self->_take_next(request)) {
			return;
		}
		Entry *entry = memnew(Entry);
		String reason;
#ifdef TESTS_ENABLED
		if (self->test_during_load) {
			self->test_during_load(self->test_userdata);
		}
#endif
		const Error error = _load(request, entry->leaf, reason);
		if (error != OK) {
			WARN_PRINT(vformat("The ray query could not load leaf %d of a splat world (%s). Rays through it report partial.", request.key.node, reason));
		}
		// The inputs go before the reservation is given back.
		request.payload = Vector<Gaussian>();
		request.package.unref();
		self->_finish(request, entry, error);
	}
}

// The next request with its working memory reserved, or false when the worker is done.
bool GaussianSplatRayWorldCache::_take_next(Request &r_request) {
	MutexLock lock(mutex);
	while (true) {
		_drop_stale_requests();
		if (stopping || hold_loading || waiting.is_empty()) {
			worker_active = false;
			return false;
		}
		// Rays first, the latest frame first, and within it in the order along the ray.
		uint32_t best = 0;
		for (uint32_t i = 1; i < waiting.size(); i++) {
			const Request &a = waiting[i];
			const Request &b = waiting[best];
			if (a.for_region != b.for_region ? b.for_region : (!a.for_region && a.frame > b.frame)) {
				best = i;
			}
		}
		r_request = waiting[best];
		waiting.remove_at(best);
		// A region must not push out its own leaves, or it would never be complete.
		if (_make_room(r_request.working_bytes, r_request.for_region)) {
			break;
		}
		failures[r_request.key] = { ERR_OUT_OF_MEMORY, OS::get_singleton()->get_ticks_msec() };
		stats.failures++;
	}
	stats.reserved_bytes = r_request.working_bytes;
	_note_peak();
	loading = r_request.key;
	is_loading = true;
	loading_for_region = r_request.for_region;
	loading_dropped = false;
	return true;
}

void GaussianSplatRayWorldCache::_finish(const Request &p_request, Entry *p_entry, Error p_error) {
	MutexLock lock(mutex);
	is_loading = false;
	stats.reserved_bytes = 0;
	if (loading_dropped || p_error != OK) {
		memdelete(p_entry);
		if (!loading_dropped) {
			failures[p_request.key] = { p_error, OS::get_singleton()->get_ticks_msec() };
			stats.failures++;
		}
		return;
	}
	p_entry->bytes = uint64_t(p_entry->leaf.nodes.get_capacity()) * sizeof(GaussianSplatRayIndex::Node) +
			uint64_t(p_entry->leaf.splats.get_capacity()) * sizeof(GaussianSplatRaySplat) + ENTRY_OVERHEAD;
	p_entry->last_used = tick;
	p_entry->in_region = loading_for_region;
	entries.insert(p_request.key, p_entry);
	stats.used_bytes += p_entry->bytes;
	stats.loads++;
	_note_peak();
	_make_room(0, false); // The limit may have been lowered meanwhile.
}

Error GaussianSplatRayWorldCache::_load(const Request &p_request, Leaf &r_leaf, String &r_reason) {
	Vector<Gaussian> read;
	const Gaussian *gaussians = p_request.payload.ptr() + p_request.first;
	if (p_request.package.is_valid()) {
		Vector<Vector3> sh;
		const Error error = p_request.package->read_node_payload(p_request.key.node, read, sh, r_reason);
		if (error != OK) {
			return error;
		}
		gaussians = read.ptr();
	}
	GaussianSplatRayIndex index;
	index.build(gaussians, p_request.count);
	const LocalVector<uint32_t> &order = index.get_order();
	r_leaf.splats.reserve(order.size());
	for (const uint32_t source : order) {
		const Gaussian &g = gaussians[source];
		GaussianSplatRaySplat splat;
		splat.position = g.position;
		splat.opacity = g.opacity;
		splat.scale = g.scale;
		splat.region_and_index = (gaussian_semantic_valid(g.semantic) ? gaussian_semantic_region(g.semantic) : 0u) | (source << 16);
		splat.rotation = g.rotation;
		r_leaf.splats.push_back(splat);
	}
	r_leaf.nodes = index.take_nodes();
	return OK;
}

// Drops the least recently used leaves until p_bytes more fit. With p_keep_region the current region's leaves stay.
bool GaussianSplatRayWorldCache::_make_room(uint64_t p_bytes, bool p_keep_region) {
	while (stats.used_bytes + stats.reserved_bytes + p_bytes > stats.limit_bytes) {
		const Key *oldest = nullptr;
		uint64_t oldest_use = UINT64_MAX;
		for (const KeyValue<Key, Entry *> &item : entries) {
			if (item.value->last_used < oldest_use && !(p_keep_region && item.value->in_region)) {
				oldest = &item.key;
				oldest_use = item.value->last_used;
			}
		}
		if (!oldest) {
			return false;
		}
		const Key key = *oldest;
		_erase(key);
		stats.evictions++;
	}
	return true;
}

void GaussianSplatRayWorldCache::_erase(const Key &p_key) {
	Entry *entry = entries[p_key];
	stats.used_bytes -= entry->bytes;
	entries.erase(p_key);
	memdelete(entry);
}

void GaussianSplatRayWorldCache::retain(const LocalVector<Source> &p_live) {
	MutexLock lock(mutex);
	const auto is_dead = [&p_live](const Key &p_key) { return !p_live.has(p_key.source); };
	LocalVector<Key> dead;
	for (const KeyValue<Key, Entry *> &item : entries) {
		if (is_dead(item.key)) {
			dead.push_back(item.key);
		}
	}
	for (const Key &key : dead) {
		_erase(key);
	}
	dead.clear();
	for (const KeyValue<Key, Failure> &item : failures) {
		if (is_dead(item.key)) {
			dead.push_back(item.key);
		}
	}
	for (const Key &key : dead) {
		failures.erase(key);
	}
	for (uint32_t i = 0; i < waiting.size();) {
		if (is_dead(waiting[i].key)) {
			waiting.remove_at(i);
		} else {
			i++;
		}
	}
	if (is_loading && is_dead(loading)) {
		loading_dropped = true;
	}
}

GaussianSplatRayWorldCache::Stats GaussianSplatRayWorldCache::get_stats() const {
	MutexLock lock(mutex);
	Stats result = stats;
	result.leaves = entries.size();
	result.waiting = waiting.size();
	return result;
}

void GaussianSplatRayWorldCache::wait_until_idle() {
	start_loading();
	for (const WorkerThreadPool::TaskID task : tasks) {
		WorkerThreadPool::get_singleton()->wait_for_task_completion(task);
	}
	tasks.clear();
}
