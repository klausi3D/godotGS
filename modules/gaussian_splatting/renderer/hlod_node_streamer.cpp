#include "hlod_node_streamer.h"

#include "../core/gs_chunk_constants.h"
#include "../core/gs_upload_sizing.h"
#include "../core/gs_vector_alloc.h"
#include "../lod/hlod_edit.h"
#include "../io/gs_payload_page_store.h"
#include "../shaders/includes/gs_hlod_page_constants.glsl"
#include "core/os/os.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <utility>

using gs_hlod_runtime::NodeResidency;

// The HLOD page geometry matches the chunk route and shared budget math.
static_assert(HlodNodeStreamer::Config::DEFAULT_PAGE_SPLATS == gs_chunk::ATLAS_PAGE_SPLATS, "HLOD node runs use the streaming atlas page size");
// Paged shader addressing (page_table[...] * GS_HLOD_PAGE_SPLATS + (i & GS_HLOD_PAGE_MASK)) uses the same page size.
// The check lives here, not in gaussian_splat_hlod_runtime_data.h, because that header is a tree-key source.
static_assert(HlodNodeStreamer::Config::DEFAULT_PAGE_SPLATS == GS_HLOD_PAGE_SPLATS, "HLOD host page size must match the shader page constant");

HlodNodeStreamer::~HlodNodeStreamer() {
	shutdown();
}

void HlodNodeStreamer::Config::set_worker_pool(uint32_t p_logical_cpus, uint32_t p_pool_threads) {
	logical_cpus = p_logical_cpus;
	pool_threads = p_pool_threads;
	// These jobs wait for the separate IO service. Reserve the pool capacity
	// beyond HLOD's ceiling, and at least one slot for other engine work when
	// HLOD could otherwise fill the pool. Preserve progress on a one-thread
	// pool; an unknown pool size imposes no reservation or clamp.
	reserved_pool_threads = pool_threads <= 1 ? 0 : MAX(1u, pool_threads - MIN(pool_threads, max_jobs_in_flight));
}

uint32_t HlodNodeStreamer::Config::page_store_reader_count() const {
	return MAX(1u, GSUploadSizing::worker_count(max_jobs_in_flight, logical_cpus, pool_threads, reserved_pool_threads));
}

HlodNodeStreamer::RefusingGate HlodNodeStreamer::classify_admission_refusal(bool p_oversized_latch,
		bool p_transport_full, bool p_oversized_wait_live, bool p_retained_full) {
	if (p_oversized_latch) { return REFUSING_OVERSIZED_LATCH; }
	if (p_transport_full) { return REFUSING_TRANSPORT_BUDGET; }
	if (p_oversized_wait_live) { return REFUSING_OVERSIZED_WAIT_LIVE; }
	if (p_retained_full) { return REFUSING_RETAINED_BUDGET; }
	return REFUSING_NONE;
}

Array HlodNodeStreamer::get_pressure_eviction_events() const {
	// Residency, frame and this cache are render-thread-owned. Workers never
	// touch them. Build only the current-frame batch at the report boundary;
	// avoid copying the native 4096-entry ring on every metrics query.
	if (eviction_export_frame == frame && eviction_export_total == telemetry.evicted_total) { return eviction_export.duplicate(true); }
	eviction_export = Array(); // Do not mutate a prior report's shared Array.
	for (uint32_t i = residency.eviction_event_count(); i > 0; --i) {
		NodeResidency::EvictionEvent event;
		if (!residency.eviction_event(i - 1, event) || event.frame != frame) { break; }
		Dictionary item;
		item["sequence"] = int64_t(event.sequence);
		item["frame"] = int64_t(event.frame);
		item["node"] = event.node;
		item["class"] = int(event.classification);
		eviction_export.push_front(item);
	}
	eviction_export_frame = frame;
	eviction_export_total = telemetry.evicted_total;
	return eviction_export.duplicate(true); // The caller's own: a script may write into it (#1030).
}

Array HlodNodeStreamer::get_upload_events() const {
	Array out;
	if (upload_events_frame != frame) { return out; }
	for (const UploadEvent &e : upload_events) {
		Dictionary item;
		item["node"] = e.node;
		item["priority"] = e.priority;
		item["rank"] = e.rank == UINT32_MAX ? Variant() : Variant(int64_t(e.rank));
		item["requested_frame"] = int64_t(e.requested_frame);
		item["uploaded_frame"] = int64_t(e.uploaded_frame);
		item["inversion"] = e.inversion;
		item["ready_inversion"] = e.ready_inversion;
		out.push_back(item);
	}
	return out;
}

// --- Service order (ADR adr-hlod-streaming.md 6.6: missing children are requested in refinement-priority order) ---
// The streamer used to serve its queues first-in-first-out: tickets in request order across frames and decoded
// payloads in IO completion order, so a near transition demanded after a far one waited behind it. Now every
// update() re-derives each node's key from the current demand, and both queues are served by that key.

HlodNodeStreamer::ServiceKey HlodNodeStreamer::service_key(uint32_t p_node) const {
	ServiceKey key;
	if (p_node < uint32_t(service.size()) && service[p_node].frame == frame) {
		key.priority = service[p_node].priority;
		key.rank = service[p_node].rank;
	}
	return key;
}

bool HlodNodeStreamer::serves_before(const ServiceKey &p_a, uint32_t p_node_a, const ServiceKey &p_b, uint32_t p_node_b) {
	if (p_a.priority != p_b.priority) { return p_a.priority > p_b.priority; }
	if (p_a.rank != p_b.rank) { return p_a.rank < p_b.rank; }
	return p_node_a < p_node_b;
}

void HlodNodeStreamer::prioritize_demand() {
	// demand_scratch and transition_scratch are parallel; every member of one emitted group carries the same priority
	// and the members are consecutive, so a stable sort by priority keeps every group whole and keeps the emission
	// order (instance order, then the selector's pop order) among equal priorities.
	const uint32_t count = demand_scratch.size();
	if (count < 2 || transition_scratch.size() != count) { return; }
	bool sorted = true;
	for (uint32_t i = 1; i < count && sorted; ++i) {
		sorted = !(transition_scratch[i].priority > transition_scratch[i - 1].priority);
	}
	if (sorted) { return; }
	LocalVector<uint32_t> order;
	order.resize(count);
	for (uint32_t i = 0; i < count; ++i) { order[i] = i; }
	std::stable_sort(order.ptr(), order.ptr() + count, [&](uint32_t a, uint32_t b) {
		return transition_scratch[a].priority > transition_scratch[b].priority;
	});
	LocalVector<uint32_t> nodes;
	LocalVector<gs_hlod_runtime::TransitionGroup> groups;
	nodes.resize(count);
	groups.resize(count);
	for (uint32_t i = 0; i < count; ++i) {
		nodes[i] = demand_scratch[order[i]];
		groups[i] = transition_scratch[order[i]];
	}
	demand_scratch = nodes;
	transition_scratch = groups;
	if (demand_instance_scratch.size() == count) {
		// ADR A7a: the instance of each entry (several instance owners in one update) moves with it.
		LocalVector<uint64_t> instances;
		instances.resize(count);
		for (uint32_t i = 0; i < count; ++i) { instances[i] = demand_instance_scratch[order[i]]; }
		demand_instance_scratch = instances;
	}
}

void HlodNodeStreamer::stamp_demand_priority() {
	// A bundle may be updated more than once per frame (several views): ranks continue, a node keeps its best key.
	if (service_rank_frame != frame) {
		service_rank_frame = frame;
		service_next_rank = 0;
	}
	const uint32_t count = demand_scratch.size();
	for (uint32_t i = 0; i < count; ++i) {
		const uint32_t node = demand_scratch[i];
		if (node >= uint32_t(service.size())) { continue; }
		float priority = transition_scratch.size() == count ? transition_scratch[i].priority : 0.0f;
		if (std::isnan(priority)) { priority = 0.0f; } // Never let a NaN break the strict weak order.
		const uint32_t rank = service_next_rank++;
		ServiceState &s = service.write[node];
		if (s.frame != frame) {
			s.frame = frame;
			s.priority = priority;
			s.rank = rank;
		} else {
			s.priority = MAX(s.priority, priority);
			s.rank = MIN(s.rank, rank);
		}
	}
}

void HlodNodeStreamer::prioritize_queues() {
	if (fifo_service) { return; }
	// Reads not started yet: strictly by the current key. Ties on node id, then request generation, are total.
	std::sort(pending.ptr(), pending.ptr() + pending.size(), [this](const NodeResidency::Ticket &a, const NodeResidency::Ticket &b) {
		const ServiceKey ka = service_key(a.node), kb = service_key(b.node);
		if (ka.priority != kb.priority || ka.rank != kb.rank || a.node != b.node) { return serves_before(ka, a.node, kb, b.node); }
		return a.request_generation < b.request_generation;
	});
	// Decoded payloads: a node already part-way through its transfer finishes first (it holds charged output and
	// its pages are half written), then the current key. Moves only; payload storage is never copied.
	MutexLock lock(ledger->mutex);
	std::sort(ready.ptr(), ready.ptr() + ready.size(), [this](const PackResult &a, const PackResult &b) {
		const bool partial_a = a.uploaded_bytes != 0, partial_b = b.uploaded_bytes != 0;
		if (partial_a != partial_b) { return partial_a; }
		const ServiceKey ka = service_key(a.ticket.node), kb = service_key(b.ticket.node);
		if (ka.priority != kb.priority || ka.rank != kb.rank || a.ticket.node != b.ticket.node) {
			return serves_before(ka, a.ticket.node, kb, b.ticket.node);
		}
		return a.ticket.request_generation < b.ticket.request_generation;
	});
}

void HlodNodeStreamer::observe_job_start(const NodeResidency::Ticket &p_ticket, uint32_t p_rest) {
	// Report-only: a read started while a strictly higher-priority current ticket stayed queued behind it.
	const ServiceKey started = service_key(p_ticket.node);
	bool inversion = false;
	for (uint32_t i = p_rest; i < pending.size() && !inversion; ++i) {
		inversion = residency.is_pending(pending[i]) && service_key(pending[i].node).priority > started.priority;
	}
	++telemetry.priority_jobs_started_total;
	telemetry.priority_start_inversions_total += inversion ? 1 : 0;
}

void HlodNodeStreamer::observe_upload_service(uint32_t p_node, uint32_t p_ready_index) {
	// Report-only; never feeds a decision. Called at a successful ordinary publication, before ready.remove_at().
	const ServiceKey served = service_key(p_node);
	bool inversion = false, ready_inversion = false;
	for (uint32_t node : demand_scratch) {
		if (node == p_node || residency.state(node) != NodeResidency::LOADING) { continue; }
		if (service_key(node).priority > served.priority) { inversion = true; break; }
	}
	for (uint32_t i = 0; i < ready.size(); ++i) {
		if (i == p_ready_index || ready[i].ticket.node == p_node || !residency.is_pending(ready[i].ticket)) { continue; }
		if (service_key(ready[i].ticket.node).priority > served.priority) { ready_inversion = true; break; }
	}
	++telemetry.priority_uploads_total;
	telemetry.priority_inversions_total += inversion ? 1 : 0;
	telemetry.priority_ready_inversions_total += ready_inversion ? 1 : 0;
	if (upload_events_frame != frame) {
		upload_events.clear();
		upload_events_frame = frame;
	}
	if (upload_events.size() < 4096) {
		UploadEvent e;
		e.node = p_node;
		e.rank = served.rank;
		e.priority = served.priority;
		e.requested_frame = p_node < uint32_t(service.size()) ? service[p_node].requested_frame : 0;
		e.uploaded_frame = frame;
		e.inversion = inversion;
		e.ready_inversion = ready_inversion;
		upload_events.push_back(e);
	}
}

Variant HlodNodeStreamer::get_payload_telemetry() const {
	// Render-thread owner fields; workers only mutate the ledger under its mutex.
	if (!active || !page_store || ledger.is_null() || data.is_null() || !data->is_paged()) { return Variant(); }
	Dictionary out = page_store->get_telemetry("hlod"); // Never take the store lock under the ledger lock.
	MutexLock lock(ledger->mutex);
	out["pack_calls"] = int64_t(ledger->pack_calls);
	out["pack_nsec"] = int64_t(ledger->pack_nsec);
	uint64_t packed = 0, shadow = 0;
	for (uint32_t i = 0; i < 4; ++i) { packed += ledger->output[i]; shadow += ledger->shadow_output[i]; }
	out["packed_bytes"] = int64_t(packed);
	out["packed_bytes_peak"] = int64_t(ledger->packed_peak);
	out["mailbox_bytes"] = int64_t(ledger->output[OUTPUT_MAILBOX]);
	out["mailbox_bytes_peak"] = int64_t(ledger->owner_peak[OUTPUT_MAILBOX]);
	out["ready_bytes"] = int64_t(ledger->output[OUTPUT_READY]);
	out["ready_bytes_peak"] = int64_t(ledger->owner_peak[OUTPUT_READY]);
	out["partial_transfer_bytes"] = int64_t(ledger->output[OUTPUT_UPLOAD]);
	out["partial_transfer_bytes_peak"] = int64_t(ledger->owner_peak[OUTPUT_UPLOAD]);
	out["active_bytes"] = int64_t(ledger->decoded + ledger->output[OUTPUT_WORKER]);
	out["active_bytes_peak"] = int64_t(ledger->active_peak);
	out["stored_bytes"] = int64_t(ledger->stored);
	out["stored_bytes_peak"] = int64_t(ledger->stored_peak);
	out["stored_bytes_scope"] = "admitted_stored_capacity";
	out["shadow_bytes"] = int64_t(shadow);
	out["shadow_bytes_peak"] = int64_t(ledger->shadow_peak);
	out["shadow_bytes_scope"] = "packed_output";
	out["queue_residence_nsec"] = int64_t(ledger->queue_residence_nsec);
	out["queue_residence_samples"] = int64_t(ledger->queue_residence_samples);
	out["upload_bytes"] = int64_t(ledger->upload_bytes);
	out["upload_bytes_this_frame"] = int64_t(telemetry.uploaded_bytes_this_frame);
	out["upload_slices"] = int64_t(ledger->upload_slices);
	out["upload_completions"] = int64_t(ledger->upload_completions);
	out["upload_completion_nsec"] = int64_t(ledger->upload_completion_nsec);
	out["upload_time_scope"] = "cpu_submission_wall_sum"; // No fence/readback: not GPU execution time.
	Dictionary queues, retained, ready_output;
	const uint64_t effective_bound = MAX(retained_byte_cap, ledger->oversized);
	retained["owner"] = "hlod_shared_reservation_ledger";
	retained["bytes"] = int64_t(ledger->stored + ledger->decoded + packed);
	retained["peak_bytes"] = int64_t(ledger->collection_storage_peak);
	retained["byte_bound"] = int64_t(effective_bound);
	retained["peak_byte_bound"] = int64_t(ledger->storage_peak_bound);
	retained["bound_violations"] = int64_t(ledger->bound_violations);
	retained["jobs"] = int64_t(ledger->live);
	retained["peak_jobs"] = int64_t(ledger->peak_live);
	retained["job_bound"] = Variant();
	retained["job_bound_reason"] = "shared byte admission; no independent retained job limit";
	ready_output["owner"] = "hlod_shared_reservation_ledger";
	ready_output["bytes"] = int64_t(ledger->output[OUTPUT_READY] + ledger->output[OUTPUT_UPLOAD]);
	ready_output["peak_bytes"] = int64_t(ledger->ready_output_peak);
	ready_output["byte_bound"] = int64_t(effective_bound);
	ready_output["peak_byte_bound"] = int64_t(ledger->ready_peak_bound);
	ready_output["bound_violations"] = int64_t(ledger->bound_violations);
	ready_output["jobs"] = int64_t(ledger->output_jobs[OUTPUT_READY] + ledger->output_jobs[OUTPUT_UPLOAD]);
	ready_output["peak_jobs"] = int64_t(ledger->ready_jobs_peak);
	ready_output["job_bound"] = Variant();
	ready_output["job_bound_reason"] = "shared byte admission; no independent ready job limit";
	queues["retained"] = retained;
	queues["ready"] = ready_output;
	out["queue_observations"] = queues;
	out["retained_bytes"] = retained["bytes"];
	out["retained_bytes_peak"] = retained["peak_bytes"];
	out["retained_bound_scope"] = "all_reservation_storage";
	out["configured_read_byte_cap"] = int64_t(cfg.max_inflight_read_bytes);
	out["configured_max_jobs_in_flight"] = int64_t(cfg.max_jobs_in_flight);
	out["configured_upload_bytes_per_frame"] = int64_t(cfg.upload_bytes_per_frame);
	out["normal_retained_byte_bound"] = int64_t(retained_byte_cap);
	out["normal_retained_concurrency"] = int64_t(normal_retained_concurrency);
	out["normal_retained_job_charge"] = int64_t(normal_retained_job_charge);
	out["normal_retained_output_charge"] = int64_t(normal_retained_output_charge);
	out["oversized_reservation_bytes"] = int64_t(ledger->oversized);
	out["live_reservations"] = int64_t(ledger->live);
	out["oversized_node_events"] = int64_t(ledger->oversized_events);
	out["staging_allowance_bytes"] = int64_t(upload_allowance());
	out["admission_waits"] = int64_t(ledger->admission_waits - ledger->collection_admission_waits_base);
	out["stale_generation_publications"] = int64_t(ledger->stale_generation_publications);
	out["upload_hold_frames"] = int64_t(ledger->upload_hold_frames);
	return out;
}

namespace {
uint64_t payload_clock_nsec() {
	return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
// Reuse the runtime's checked CowData allocation accounting, including the
// rounded capacity and both headers (core/templates/cowdata.h).
uint64_t storage_bytes(uint64_t p_count, uint64_t p_stride) {
	uint64_t bytes = 0;
	return gs_hlod_runtime::allocation_bytes(p_count, p_stride, bytes) ? bytes : UINT64_MAX;
}

template <typename T>
uint64_t vector_storage_bytes(const Vector<T> &p_vector) {
	return storage_bytes(uint64_t(p_vector.size()), sizeof(T));
}
} // namespace

void HlodNodeStreamer::ReservationLedger::observe_peak() {
	const uint64_t bytes = stored + decoded + output[0] + output[1] + output[2] + output[3];
	const uint64_t ready_bytes = output[OUTPUT_READY] + output[OUTPUT_UPLOAD];
	const uint64_t effective_bound = MAX(normal_byte_bound, oversized);
	peak_storage = MAX(peak_storage, bytes);
	if (bytes >= collection_storage_peak) { collection_storage_peak = bytes; storage_peak_bound = effective_bound; }
	if (ready_bytes >= ready_output_peak) { ready_output_peak = ready_bytes; ready_peak_bound = effective_bound; }
	if (bytes > effective_bound || charged > effective_bound || bytes > charged || (oversized != 0 && live != 1)) {
		++bound_violations;
	}
	uint64_t packed = 0, shadow = 0;
	for (uint32_t i = 0; i < 4; ++i) {
		owner_peak[i] = MAX(owner_peak[i], output[i]);
		packed += output[i];
		shadow += shadow_output[i];
	}
	stored_peak = MAX(stored_peak, stored);
	active_peak = MAX(active_peak, decoded + output[OUTPUT_WORKER]);
	packed_peak = MAX(packed_peak, packed);
	shadow_peak = MAX(shadow_peak, shadow);
	ready_jobs_peak = MAX(ready_jobs_peak, output_jobs[OUTPUT_READY] + output_jobs[OUTPUT_UPLOAD]);
}

void HlodNodeStreamer::ReservationLedger::reset_measurements() {
	for (uint32_t i = 0; i < 4; ++i) { owner_peak[i] = 0; }
	stored_peak = active_peak = packed_peak = shadow_peak = 0;
	collection_storage_peak = ready_output_peak = 0;
	storage_peak_bound = ready_peak_bound = MAX(normal_byte_bound, oversized);
	bound_violations = 0;
	peak_live = live;
	collection_admission_waits_base = admission_waits;
	ready_jobs_peak = 0;
	stale_generation_publications = upload_hold_frames = oversized_events = 0;
	pack_calls = pack_nsec = queue_residence_nsec = queue_residence_samples = 0;
	upload_bytes = upload_slices = upload_completions = upload_completion_nsec = 0;
	observe_peak();
}

HlodNodeStreamer::Reservation::Reservation(const Ref<ReservationLedger> &p_ledger, uint64_t p_charge, bool p_oversized, uint64_t p_transport, bool p_shadow) :
		ledger(p_ledger), charge(p_charge), transport(p_transport), oversized(p_oversized), shadow(p_shadow) {
	MutexLock lock(ledger->mutex);
	ledger->charged += charge;
	ledger->transport_reserved += transport;
	++ledger->acquired;
	++ledger->live;
	ledger->peak_live = MAX(ledger->peak_live, ledger->live);
	++ledger->jobs;
	++ledger->jobs_started;
	ledger->peak_jobs = MAX(ledger->peak_jobs, ledger->jobs);
	if (oversized) { ledger->oversized = charge; ++ledger->oversized_events; }
#ifdef TESTS_ENABLED
	if (shadow) { ++ledger->shadow_live; }
#endif
	ledger->observe_peak();
}

HlodNodeStreamer::Reservation::~Reservation() {
	MutexLock lock(ledger->mutex);
	ledger->stored -= stored;
	ledger->decoded -= decoded;
	ledger->output[owner] -= output;
	if (output != 0) { --ledger->output_jobs[owner]; }
	if (shadow) { ledger->shadow_output[owner] -= output; }
	ledger->transport_reserved -= transport;
	if (running) { --ledger->jobs; }
	if (token_live) {
		ledger->charged -= charge;
		--ledger->live;
		++ledger->released;
#ifdef TESTS_ENABLED
		if (shadow) { --ledger->shadow_live; }
#endif
		if (oversized) { ledger->oversized = 0; }
	}
	ledger->observe_peak();
}

void HlodNodeStreamer::Reservation::storage_changed(uint64_t p_stored, uint64_t p_decoded) {
	MutexLock lock(ledger->mutex);
	ledger->stored = ledger->stored - stored + p_stored;
	ledger->decoded = ledger->decoded - decoded + p_decoded;
	stored = p_stored;
	decoded = p_decoded;
	ledger->observe_peak();
}

void HlodNodeStreamer::Reservation::output_changed(uint64_t p_bytes) {
	MutexLock lock(ledger->mutex);
	if (output == 0 && p_bytes != 0) { ++ledger->output_jobs[owner]; }
	if (output != 0 && p_bytes == 0) { --ledger->output_jobs[owner]; }
	ledger->output[owner] = ledger->output[owner] - output + p_bytes;
	if (shadow) { ledger->shadow_output[owner] = ledger->shadow_output[owner] - output + p_bytes; }
	output = p_bytes;
	ledger->observe_peak();
}

void HlodNodeStreamer::Reservation::move_output(OutputOwner p_owner) {
	MutexLock lock(ledger->mutex);
	ledger->output[owner] -= output;
	ledger->output[p_owner] += output;
	if (output != 0) { --ledger->output_jobs[owner]; ++ledger->output_jobs[p_owner]; }
	if (shadow) {
		ledger->shadow_output[owner] -= output;
		ledger->shadow_output[p_owner] += output;
	}
	owner = p_owner;
	ledger->observe_peak();
}

void HlodNodeStreamer::Reservation::finish_work() {
	MutexLock lock(ledger->mutex);
	// This runs only after the stored page, decoder and decoded arrays are freed.
	DEV_ASSERT(stored == 0 && decoded == 0 && transport == 0 && output <= charge);
	ledger->charged -= charge - output;
	charge = output;
	ledger->observe_peak();
}

void HlodNodeStreamer::Reservation::finish_transport() {
	MutexLock lock(ledger->mutex);
	ledger->transport_reserved -= transport;
	transport = 0;
}

void HlodNodeStreamer::Reservation::finish_worker() {
	MutexLock lock(ledger->mutex);
	if (running) { --ledger->jobs; running = false; }
}

#ifdef TESTS_ENABLED
void HlodNodeStreamer::Reservation::drop_output_charge() {
	MutexLock lock(ledger->mutex);
	if (token_live) {
		// The real output allocation and observation survive; only its permit is
		// released. This deliberately opens the admission escape under test.
		ledger->charged -= charge;
		charge = 0;
		--ledger->live;
		++ledger->released;
		if (shadow) { --ledger->shadow_live; }
		token_live = false;
		if (oversized) { ledger->oversized = 0; }
	}
	ledger->observe_peak();
}
#endif

void HlodNodeStreamer::ReadObservation::storage_changed(uint64_t p_stored, uint64_t p_decoded, uint64_t p_workspace) {
	if (reservation) { reservation->storage_changed(p_stored, p_decoded + p_workspace); }
}

HlodNodeStreamer::PackResult::PackResult(PackResult &&p_other) noexcept {
	*this = std::move(p_other);
}

HlodNodeStreamer::PackResult &HlodNodeStreamer::PackResult::operator=(PackResult &&p_other) noexcept {
	if (this != &p_other) {
		// LocalVector::remove_at moves over an existing owner. Free its storage
		// BEFORE move-assignment releases the old permit.
		raw.clear();
		quantized.clear();
		reservation.reset();
		ticket = p_other.ticket;
		cancellation = std::move(p_other.cancellation);
		ok = p_other.ok;
		failure_class = p_other.failure_class;
		source_instance_id = p_other.source_instance_id;
		content_generation = p_other.content_generation;
		reservation = std::move(p_other.reservation);
		raw = std::move(p_other.raw);
		quantized = std::move(p_other.quantized);
		meta = p_other.meta;
		quant = p_other.quant;
		uploaded_bytes = p_other.uploaded_bytes;
		queue_enter_nsec = p_other.queue_enter_nsec;
		upload_start_nsec = p_other.upload_start_nsec;
#ifdef TESTS_ENABLED
		test_first_write = p_other.test_first_write;
#endif
	}
	return *this;
}

Error HlodNodeStreamer::init_with_page_store(const Ref<GaussianSplatHlodRuntimeData> &p_data, const Config &p_config,
		uint64_t p_world_generation, uint64_t p_device_generation, PayloadPageStore &p_store) {
	if (p_data.is_null() || !p_data->is_paged()) { return ERR_INVALID_PARAMETER; }
	shutdown();
	// The external store outlives this binding, including an explicit shutdown(). Its catalog
	// generation must advance even when shutdown() has already cleared page_store.
	const uint64_t next_generation = p_store.stats().source_generation + 1;
	if (next_generation == 0) { return ERR_INVALID_PARAMETER; }
	const Error installed = p_data->paged_source->install_in_page_store(p_store, next_generation);
	if (installed != OK) { return installed; }
	if (!init(p_data, p_config, p_world_generation, p_device_generation)) { return ERR_INVALID_DATA; }
	page_store = &p_store;
	store_generation = next_generation;
	const Error budget_error = configure_retained_budget();
	if (budget_error != OK) { shutdown(); return budget_error; }
	return OK;
}

bool HlodNodeStreamer::node_reservation_bytes(const GaussianSplatHlodRuntimeData &p_source, uint32_t p_node,
		bool p_use_store, uint64_t &r_bytes, uint64_t &r_output) const {
	if (p_node >= uint32_t(p_source.nodes.size())) { return false; }
	const uint64_t count = p_source.nodes[p_node].topology.payload_count;
	r_output = storage_bytes(count, record_stride());
	r_bytes = r_output;
	if (r_output == UINT64_MAX) { return false; }
	if (!p_source.is_paged() || p_source.find_edited(p_node)) { return true; }
	const uint64_t read_working = p_source.paged_source->get_node_read_working_set_bytes(p_node, p_use_store);
	const uint64_t gaussians = storage_bytes(count, sizeof(Gaussian));
	const uint64_t sh = storage_bytes(count * p_source.high_order_count, sizeof(Vector3));
	if (gaussians == UINT64_MAX || sh > UINT64_MAX - gaussians || r_output > UINT64_MAX - gaussians - sh) { return false; }
	const uint64_t packing_peak = gaussians + sh + r_output;
	if (p_use_store) {
		// #1466(b): read_node_payload_from_store::release_transport frees the
		// raw window or complete GSQ record and decoder before allocate_output.
		// Charge MAX(phase A: stored+decoded+workspace, phase B: decoded+output);
		// all Vector terms use rounded CowData allocations, including output.
		r_bytes = MAX(read_working, packing_peak);
	} else {
		// Preserve conservative offline/shadow admission for both codecs.
		const uint64_t packed = count * record_stride();
		if (read_working > UINT64_MAX - packed) { return false; }
		r_bytes = MAX(read_working + packed, packing_peak);
	}
	return r_bytes != UINT64_MAX;
}

Error HlodNodeStreamer::configure_retained_budget() {
	retained_byte_cap = cfg.max_inflight_read_bytes;
	normal_retained_concurrency = 0;
	normal_retained_job_charge = 0;
	normal_retained_output_charge = 0;
	const auto observe_bound = [&]() {
		MutexLock lock(ledger->mutex);
		ledger->normal_byte_bound = retained_byte_cap;
		ledger->observe_peak();
	};
	if (!page_store || data.is_null() || !data->is_paged()) { observe_bound(); return OK; }
	if (data->paged_source->get_nodes().size() != data->nodes.size()) { return ERR_INVALID_DATA; }
	const uint32_t slots = MIN(cfg.max_jobs_in_flight, uint32_t(data->nodes.size()));
	if (slots == 0) { observe_bound(); return OK; }
	Vector<uint64_t> smallest_base;
	if (!gs_resize_or_fail(smallest_base, slots, "HLOD base admission measurements")) { return ERR_OUT_OF_MEMORY; }
	uint32_t used = 0;
	uint64_t largest_charge = 0, largest_output = 0;
	for (uint32_t node = 0; node < uint32_t(data->nodes.size()); ++node) {
		uint64_t charge = 0, output = 0;
		if (!node_reservation_bytes(*data.ptr(), node, true, charge, output)) { return ERR_INVALID_DATA; }
		const uint64_t packed = uint64_t(data->nodes[node].topology.payload_count) * record_stride();
		const uint64_t stored = data->paged_source->get_nodes()[node].stored_bytes;
		if (stored > UINT64_MAX - packed) { return ERR_INVALID_DATA; }
		const uint64_t base = stored + packed;
		// Oversized nodes retain the existing single-node exception, independent
		// of this derived cap. They cannot inflate the normal-work allowance.
		if (charge > cfg.max_inflight_read_bytes || base > cfg.max_inflight_read_bytes) { continue; }
		largest_charge = MAX(largest_charge, charge);
		largest_output = MAX(largest_output, output);
		uint32_t position = used;
		while (position > 0 && smallest_base[position - 1] > base) { --position; }
		if (position >= slots) { continue; }
		if (used < slots) { ++used; }
		for (uint32_t i = used - 1; i > position; --i) { smallest_base.write[i] = smallest_base[i - 1]; }
		smallest_base.write[position] = base;
	}
	uint32_t concurrency = 0;
	uint64_t base_sum = 0;
	for (uint32_t i = 0; i < used; ++i) {
		if (smallest_base[i] > cfg.max_inflight_read_bytes - base_sum) { break; }
		base_sum += smallest_base[i];
		++concurrency;
	}
	// D3-2 applies to codec-none and GSQ store streams. B is the explicit base
	// input (8 MiB by default), J the unchanged job cap. K is the largest <=J
	// count of normal nodes whose base charges (stored + logical packed) fit B.
	// R is their largest honest node_reservation_bytes(..., true) charge:
	// for GSQ, MAX(rounded stored + decoded + W, rounded decoded + output),
	// with W derived in get_node_read_working_set_bytes. O is their largest
	// rounded output allocation, storage_bytes(count, record_stride()).
	// Reserve K*R for work plus K*O for one completed batch retained across
	// mailbox/ready/upload: C=max(B,K*(R+O)). No corpus or timing constant enters
	// the formula. R,O<=B and K<=J bound C by max(B,2*J*B); all arithmetic is
	// checked. Further held output still stops admission at C.
	if (largest_output > UINT64_MAX - largest_charge) { return ERR_INVALID_DATA; }
	const uint64_t per_slot = largest_charge + largest_output;
	if (concurrency != 0 && per_slot > UINT64_MAX / concurrency) { return ERR_INVALID_DATA; }
	retained_byte_cap = MAX(retained_byte_cap, uint64_t(concurrency) * per_slot);
	normal_retained_concurrency = concurrency;
	normal_retained_job_charge = largest_charge;
	normal_retained_output_charge = largest_output;
	observe_bound();
	return OK;
}

#ifdef TESTS_ENABLED
Error HlodNodeStreamer::_test_set_upload_hold(bool p_hold) {
	if (!active || ledger.is_null()) { return ERR_UNAVAILABLE; }
	MutexLock lock(ledger->mutex);
	ledger->control.hold_uploads = p_hold;
	return OK;
}

bool HlodNodeStreamer::_test_upload_hold() const {
	if (ledger.is_null()) { return false; }
	MutexLock lock(ledger->mutex);
	return ledger->control.hold_uploads;
}

Error HlodNodeStreamer::_test_set_control(const TestControl &p_control) {
	if (ledger.is_null() || !active) { return ERR_UNAVAILABLE; }
	if (p_control.cpu_upload_sink && (test_metadata.size() != data->nodes.size() || test_quantization.size() != data->nodes.size())) {
		if (!gs_resize_or_fail(test_metadata, data->nodes.size(), "HLOD test metadata sink") ||
				!gs_resize_or_fail(test_quantization, data->nodes.size(), "HLOD test quantization sink")) { return ERR_OUT_OF_MEMORY; }
		test_metadata.fill(ChunkMetaGPU{});
		test_quantization.fill(ChunkQuantizationGPU{});
	}
	MutexLock lock(ledger->mutex);
	const bool release_workers = ledger->control.hold_workers && !p_control.hold_workers;
	if (p_control.reverse_free_pages && !ledger->control.reverse_free_pages) { residency.test_reverse_free_pages(); }
	ledger->control = p_control;
	if (release_workers) { ledger->worker_gate.post(ledger->held_workers); }
	return OK;
}

Error HlodNodeStreamer::_test_set_fault(TestFault p_fault) {
	if (ledger.is_null() || !active) { return ERR_UNAVAILABLE; }
	MutexLock lock(ledger->mutex);
	if (ledger->live != 0 || ledger->jobs != 0) { return ERR_BUSY; }
	if (p_fault < TEST_FAULT_NONE || p_fault >= TEST_FAULT_MAX) { return ERR_INVALID_PARAMETER; }
	ledger->fault = p_fault;
	ledger->faults_triggered = 0;
	return OK;
}

HlodNodeStreamer::TestSnapshot HlodNodeStreamer::_test_snapshot() const {
	TestSnapshot result;
	if (ledger.is_null()) { return result; }
	MutexLock lock(ledger->mutex);
	result.observation_error = OK;
	result.stored_bytes = ledger->stored;
	result.decode_bytes = ledger->decoded;
	result.worker_output_bytes = ledger->output[OUTPUT_WORKER] - ledger->shadow_output[OUTPUT_WORKER];
	result.mailbox_bytes = ledger->output[OUTPUT_MAILBOX] - ledger->shadow_output[OUTPUT_MAILBOX];
	result.ready_bytes = ledger->output[OUTPUT_READY] - ledger->shadow_output[OUTPUT_READY];
	result.partial_upload_bytes = ledger->output[OUTPUT_UPLOAD] - ledger->shadow_output[OUTPUT_UPLOAD];
	if (ledger->observe_shadows) {
		result.shadow_observation_error = OK;
		result.shadow_worker_output_bytes = ledger->shadow_output[OUTPUT_WORKER];
		result.shadow_mailbox_bytes = ledger->shadow_output[OUTPUT_MAILBOX];
		result.shadow_ready_bytes = ledger->shadow_output[OUTPUT_READY];
		result.shadow_partial_upload_bytes = ledger->shadow_output[OUTPUT_UPLOAD];
		result.shadow_live_reservations = ledger->shadow_live;
		result.shadow_transferred_bytes = shadow_transferred_bytes;
		result.shadow_transfer_count = shadow_transfer_count;
		result.shadow_ready_outputs = shadow_ready.size();
		result.shadow_pending_tickets = shadow_pending.size();
		// shadow_pending contains Tickets; shadow_transferred contains ShadowTransfers.
		// Neither type has a payload owner; the zero fields describe actual storage.
	}
	// V4 leases are transient, so there are no retained idle decoder contexts.
	result.charged_bytes = ledger->charged;
	result.transport_reserved_bytes = ledger->transport_reserved;
	result.peak_retained_bytes = ledger->peak_storage;
	result.peak_jobs_in_flight = ledger->peak_jobs;
	result.oversized_reservation_bytes = ledger->oversized;
	result.reservations_acquired = ledger->acquired;
	result.reservations_released = ledger->released;
	result.live_reservations = ledger->live;
	result.jobs_started = ledger->jobs_started;
	result.admission_waits = ledger->admission_waits;
	result.jobs_in_flight = ledger->jobs;
	result.tasks_outstanding = tasks.size();
	result.mailbox_publications = ledger->mailbox_publications;
	result.pending_tickets = pending.size();
	if (mailbox.is_valid()) {
		for (const PackResult &r : mailbox->done) { if (!r.ticket.shadow) { ++result.mailbox_outputs; } }
	}
	result.ready_outputs = ready.size();
	result.faults_triggered = ledger->faults_triggered;
	return result;
}

Error HlodNodeStreamer::_test_observe_publications(uint32_t p_capacity) {
	if (ledger.is_null()) { return ERR_UNAVAILABLE; }
	if (p_capacity == 0) { return ERR_INVALID_PARAMETER; }
	MutexLock lock(ledger->mutex);
	ledger->observe_publications = true;
	ledger->publication_capacity = p_capacity;
	ledger->publications.clear();
	ledger->publications_dropped = 0;
	return OK;
}

Error HlodNodeStreamer::_test_publications(Vector<TestPublication> &r_publications, uint64_t *r_dropped) const {
	r_publications.clear();
	if (r_dropped) { *r_dropped = 0; }
	if (ledger.is_null()) { return ERR_UNAVAILABLE; }
	MutexLock lock(ledger->mutex);
	if (!ledger->observe_publications) { return ERR_UNAVAILABLE; }
	r_publications = ledger->publications;
	if (r_dropped) { *r_dropped = ledger->publications_dropped; }
	return OK;
}

Error HlodNodeStreamer::_test_take_publications(Vector<TestPublication> &r_publications, uint64_t *r_dropped) {
	r_publications.clear();
	if (r_dropped) { *r_dropped = 0; }
	if (ledger.is_null()) { return ERR_UNAVAILABLE; }
	MutexLock lock(ledger->mutex);
	if (!ledger->observe_publications) { return ERR_UNAVAILABLE; }
	r_publications = ledger->publications;
	if (r_dropped) { *r_dropped = ledger->publications_dropped; }
	ledger->publications.clear();
	ledger->publications_dropped = 0;
	return OK;
}

Error HlodNodeStreamer::_test_observe_shadow_transfers() {
	if (ledger.is_null() || !active) { return ERR_UNAVAILABLE; }
	MutexLock lock(ledger->mutex);
	ledger->observe_shadows = true;
	return OK;
}

Error HlodNodeStreamer::_test_shadow_writes(Vector<TestWrite> &r_writes) const {
	if (ledger.is_null()) { return ERR_UNAVAILABLE; }
	MutexLock lock(ledger->mutex);
	if (!ledger->observe_shadows) { return ERR_UNAVAILABLE; }
	r_writes = ledger->writes;
	return OK;
}

Error HlodNodeStreamer::_test_shadow_runs(Vector<NodeResidency::Ticket> &r_runs) const {
	if (ledger.is_null() || !active) { return ERR_UNAVAILABLE; }
	MutexLock lock(ledger->mutex);
	if (!ledger->observe_shadows) { return ERR_UNAVAILABLE; }
	r_runs.clear();
	if (staged_data.is_valid()) {
		for (const auto &leaf : staged_data->edited) {
			NodeResidency::Ticket ticket;
			if (residency.shadow_ticket(leaf.node, ticket)) { r_runs.push_back(ticket); }
		}
	}
	return OK;
}

Error HlodNodeStreamer::_test_replace_source(const Ref<GaussianSplatHlodRuntimeData> &p_data, uint64_t p_world, uint64_t p_device) {
	if (!active || !page_store || p_data.is_null() || !p_data->is_paged()) { return ERR_UNAVAILABLE; }
	const bool had_edit = residency.is_edit_staged();
	if (had_edit) { cancel_staged_edit(); }
	{
		MutexLock lock(ledger->mutex);
		ledger->control.hold_workers = false;
		ledger->worker_gate.post(ledger->held_workers);
	}
	// Keep real old outputs in the mailbox/ready queues; only their input-side
	// transport callers must drain before replacing the one store's catalog.
	collect_finished_tasks(true);
	if (had_edit) { release_staged_edit_data(); } // Drop shadow completions that arrived during the join.
	const Error installed = p_data->paged_source->install_in_page_store(*page_store, store_generation + 1);
	if (installed != OK) { return installed; }
	Vector<NodeResidency::NodeInfo> infos;
	if (!gs_hlod_runtime::make_node_infos(*p_data.ptr(), infos)) { return ERR_INVALID_DATA; }
	const NodeResidency::Config rc = residency.config();
	if (!residency.reset(infos, rc, p_world, p_device)) { return ERR_INVALID_DATA; }
	published_page_table = residency.page_table();
	// reset() leaves every CPU owner FREE, also the GPU reverse-table sentinel.
	published_page_owner = residency.page_owners();
	released_pages.clear();
	released_slots.clear();
	pending.clear();
	if (!had_edit) {
		test_metadata.fill(ChunkMetaGPU{});
		test_quantization.fill(ChunkQuantizationGPU{});
	}
	data = p_data;
	world_generation = p_world;
	device_generation = p_device;
	++store_generation;
	{ MutexLock lock(ledger->mutex); ledger->reset_measurements(); }
	const Error budget_error = configure_retained_budget();
	if (budget_error != OK) { shutdown(); }
	return budget_error;
}

Error HlodNodeStreamer::_test_cancel_node(uint32_t p_node) {
	if (!active || p_node >= residency.node_count()) { return ERR_INVALID_PARAMETER; }
	residency.cancel(p_node);
	return OK;
}

Error HlodNodeStreamer::_test_evict_node(uint32_t p_node) {
	if (!active || p_node >= residency.node_count()) { return ERR_INVALID_PARAMETER; }
	return residency.evict(p_node) ? OK : ERR_BUSY;
}
#endif

bool HlodNodeStreamer::init(const Ref<GaussianSplatHlodRuntimeData> &p_data, const Config &p_config, uint64_t p_world_generation, uint64_t p_device_generation) {
	shutdown();
	uint64_t atlas_bytes = 0;
	if (p_data.is_null() || p_config.atlas_pages == 0 || p_config.page_splats != Config::DEFAULT_PAGE_SPLATS || p_config.upload_bytes_per_frame == 0 ||
			p_data->nodes.is_empty() || !GSUploadSizing::checked_byte_count(uint64_t(p_config.atlas_pages) * p_config.page_splats,
					p_config.quantized ? sizeof(PackedGaussianQuantized) : sizeof(PackedGaussian), atlas_bytes)) {
		return false;
	}
	Vector<NodeResidency::NodeInfo> infos;
	if (!gs_hlod_runtime::make_node_infos(*p_data.ptr(), infos)) {
		return false;
	}
	NodeResidency::Config rc;
	rc.page_capacity = p_config.atlas_pages;
	rc.page_splats = p_config.page_splats;
	rc.retire_delay_frames = p_config.retire_delay_frames;
	rc.committed_edit_revision = p_data->edit_revision;
	if (!residency.reset(infos, rc, p_world_generation, p_device_generation)) {
		return false;
	}
	published_page_table = residency.page_table();
	// reset() leaves every CPU owner FREE, also the GPU reverse-table sentinel.
	published_page_owner = residency.page_owners();
	released_pages.clear();
	released_slots.clear();
	base_nodes.clear();
	// The root is the complete coarse fallback and the pinned base of every cut: it must fit on its own.
	if (!p_data->is_stale(0) && residency.pages_for(0) > p_config.atlas_pages) {
		return false;
	}
	cfg = p_config;
	retained_byte_cap = p_config.max_inflight_read_bytes;
	normal_retained_concurrency = 0;
	normal_retained_job_charge = 0;
	normal_retained_output_charge = 0;
	data = p_data;
	world_generation = p_world_generation;
	device_generation = p_device_generation;
	mailbox.instantiate();
	read_stats.instantiate();
	ledger.instantiate();
	ledger->normal_byte_bound = retained_byte_cap;
	ledger->observe_peak();
	mailbox->ledger = ledger;
	frame = 0;
	frame_eviction_start_total = frame_eviction_truncated = 0;
	gate_counted_frame = eviction_export_frame = eviction_export_total = UINT64_MAX;
	frame_admission_refusing_gate = REFUSING_NONE;
	eviction_export = Array();
	frame_written_bytes = shadow_transferred_bytes = staged_publication_bytes = 0;
	shadow_transfer_count = 0;
	frame_edit_uploads = in_edit_commit = false;
	next_shadow_upload = next_shadow_job = true;
	last_commit_result = pending_commit_result = COMMIT_NOTHING;
#ifdef TESTS_ENABLED
	test_metadata.clear();
	test_quantization.clear();
#endif
	telemetry = Telemetry();
	owner_stalls.clear();
	permanent_failure_reported = false;
	// A reset restarts residency counters and eviction sequence numbers, even
	// when the same world/device snapshot is reused. Reports need that boundary.
	static std::atomic<uint64_t> pressure_epoch_serial{ 0 };
	telemetry.pressure_epoch = pressure_epoch_serial.fetch_add(1, std::memory_order_relaxed) + 1;
	telemetry.pages_capacity = p_config.atlas_pages;
	telemetry.edit_revision = p_data->edit_revision;
	if (!gs_resize_or_fail(service, p_data->nodes.size(), "HLOD stream service order")) { return false; }
	service.fill(ServiceState());
	service_rank_frame = upload_events_frame = UINT64_MAX;
	service_next_rank = 0;
	upload_events.clear();
	fifo_service = false;
#ifdef TESTS_ENABLED
	// FORCING control: restores the pre-fix first-in-first-out service of both queues (request order, IO completion
	// order) so the same binary can measure the old order; the inversion metric stays on either way.
	fifo_service = OS::get_singleton() && OS::get_singleton()->get_environment("GODOTGS_TEST_HLOD_FIFO_SERVICE") == "1";
	// FORCING control (ADR A7a negative control): several owners take the pre-A7a legacy admission again.
	residency.test_set_legacy_shared_owners(OS::get_singleton() &&
			OS::get_singleton()->get_environment("GODOTGS_TEST_HLOD_LEGACY_SHARED_OWNERS") == "1");
	telemetry.legacy_shared_owners_forced = residency.test_legacy_shared_owners();
#endif
	telemetry.priority_fifo_forced = fifo_service;
	active = true;
	transition_owner_bound = false;
	const uint32_t node_count = data->nodes.size();
	demand_scratch.reserve(uint64_t(node_count) * 2);
	prefetch_scratch.reserve(uint64_t(node_count) * 2);
	drawn_scratch.reserve(node_count);
	kept_scratch.reserve(node_count);
	transition_scratch.reserve(uint64_t(node_count) * 2);
	demand_instance_scratch.reserve(uint64_t(node_count) * 2);
	owner_demand_scratch.reserve(uint64_t(node_count) * 2);
	owner_transition_scratch.reserve(uint64_t(node_count) * 2);
	owner_kept_scratch.reserve(node_count);
	owner_drawn_scratch.reserve(node_count);
	owner_instances_scratch.reserve(gs_hlod_runtime::NodeResidency::MAX_OWNERS);
	return true;
}

void HlodNodeStreamer::cancel_outstanding_jobs() {
	if (ledger.is_null()) { return; }
	{
		MutexLock lock(ledger->mutex);
		// Mark EVERY sibling before draining any requester. A worker cannot
		// publish after this boundary, or start another stage/window unnoticed.
		for (const Task &task : tasks) { task.cancellation->cancelled.store(true); }
	}
	// Never call the store under the ledger lock: a draining reader/observer
	// may need it. Task controls outlive Job, including completed tasks.
	for (const Task &task : tasks) {
		if (task.cancellation->store) {
			task.cancellation->store->cancel_requester(task.cancellation->requester);
		}
	}
}

void HlodNodeStreamer::cancel_withdrawn_jobs() {
	// tasks and residency are render-thread owned. The existing ledger mutex closes the worker's
	// mailbox-publication race; never call the store while holding that mutex.
	{
		MutexLock lock(ledger->mutex);
		for (const Task &task : tasks) {
			if (!task.ticket.shadow && residency.was_cancelled(task.ticket)) { task.cancellation->cancelled.store(true); }
		}
		for (PackResult &result : mailbox->done) {
			if (!result.ticket.shadow && residency.was_cancelled(result.ticket) && result.cancellation.is_valid()) {
				result.cancellation->cancelled.store(true);
			}
		}
		for (PackResult &result : ready) {
			if (residency.was_cancelled(result.ticket) && result.cancellation.is_valid()) { result.cancellation->cancelled.store(true); }
		}
	}
	for (const Task &task : tasks) {
		if (task.cancellation->cancelled.load() && task.cancellation->store) {
			task.cancellation->store->cancel_requester(task.cancellation->requester);
		}
	}
}

void HlodNodeStreamer::collect_finished_tasks(bool p_wait_all) {
	WorkerThreadPool *pool = WorkerThreadPool::get_singleton();
	for (uint32_t i = 0; i < tasks.size();) {
		if (pool && (p_wait_all || pool->is_task_completed(tasks[i].id))) {
			if (!pool->is_task_completed(tasks[i].id)) { ++blocking_waits; } // The render thread blocks on a running job.
			pool->wait_for_task_completion(tasks[i].id); // Returns at once for a completed task and releases it.
			tasks[i] = tasks[tasks.size() - 1];
			tasks.resize(tasks.size() - 1);
		} else if (!pool) {
			tasks.clear();
		} else {
			++i;
		}
	}
}

void HlodNodeStreamer::shutdown() {
	telemetry.transitions_measured = false;
	telemetry.transition_state = NodeResidency::TRANSITIONS_ABSENT;
	telemetry.protected_sibling_nodes = telemetry.abandoned_transitions_this_frame = 0;
	telemetry.placement_reserve_state = gs_hlod_runtime::CutHistory::RESERVE_ABSENT;
	telemetry.placement_reserve_measured = false;
	telemetry.placement_reserve_pages = 0;
	if (mailbox.is_null() && tasks.is_empty()) {
		return;
	}
	active = false;
	drain_jobs_and_output();
	mailbox.unref();
	data.unref();
	read_stats.unref();
	page_store = nullptr;
}

// MF-6: this runs on the render thread (teardown, rebuild through init(), and the fail-closed path) and it must join.
// Why it cannot detach the jobs instead:
// - Each job borrows `job->store`, a raw PayloadPageStore pointer. The renderer shuts that store down and frees it
//   right after this streamer's shutdown (ResidentInstanceContractPublisher's HLOD release), so a detached job would
//   use a freed store.
// - Jobs hold the snapshot Ref. Joining keeps its last reference, and the world resource it owns, from being dropped
//   on a worker thread.
// - WorkerThreadPool requires every native task to be waited for exactly once.
// The bound: cancel_outstanding_jobs() marks every token and cancels every store requester before the join (#1491).
// Queued reads are dropped. A running read stops at its next read slice (PayloadReadService::read_slice_bytes, 1 MiB).
// A worker past its read finishes at most its current decode window or pack_node() call. So the wait is at most one
// file open plus one 1 MiB slice per reader, plus one decode or pack step per worker. A file call that the OS itself
// blocks (a hung network share) cannot be interrupted from user space; that residue is measured below and reported.
void HlodNodeStreamer::drain_jobs_and_output() {
	const uint64_t drain_started_usec = OS::get_singleton() ? OS::get_singleton()->get_ticks_usec() : 0;
	const bool had_tasks = !tasks.is_empty();
	cancel_outstanding_jobs(); // Teardown only; source replacement still joins without cancelling old output.
#ifdef TESTS_ENABLED
	if (ledger.is_valid()) {
		MutexLock lock(ledger->mutex);
		ledger->control.hold_workers = false;
		ledger->worker_gate.post(ledger->held_workers);
	}
#endif
	// Jobs hold only the snapshot and the mailbox, never this object, but waiting here keeps the last
	// reference to the snapshot (and its world) from being dropped on a worker thread.
	collect_finished_tasks(true);
	if (had_tasks && OS::get_singleton()) {
		const uint64_t waited = OS::get_singleton()->get_ticks_usec() - drain_started_usec;
		last_drain_usec = waited;
		max_drain_usec = MAX(max_drain_usec, waited);
		if (waited >= DRAIN_STALL_WARN_USEC) {
			++slow_drains_total;
			WARN_PRINT(vformat("HLOD streaming teardown blocked the render thread for %d ms waiting for in-flight reads "
							   "or decodes to finish (expected: at most one 1 MiB read slice per reader). Slow or "
							   "network storage, or a blocked file call, is the usual cause.",
					int64_t(waited / 1000)));
		}
	}
	residency.cancel_edit();
	for (uint32_t node = 0; node < residency.node_count(); ++node) {
		residency.cancel(node); // Also releases bootstrap reservations whose tickets were not issued.
	}
	pending.clear();
	ready.clear();
	release_staged_edit_data();
	pending_metadata_clears.clear();
	if (mailbox.is_valid()) {
		MutexLock lock(ledger->mutex);
		mailbox->done.clear();
	}
#ifdef TESTS_ENABLED
	test_leaked_shadow_permits.clear();
#endif
}

void HlodNodeStreamer::run_job(void *p_userdata) {
	Job *job = static_cast<Job *>(p_userdata);
	PackResult result;
	result.ticket = job->ticket;
	result.cancellation = job->cancellation;
	result.reservation = std::move(job->reservation);
	const GaussianSplatHlodRuntimeData &d = *job->data.ptr();
	if (d.is_paged()) {
		result.source_instance_id = uint64_t(d.paged_source->get_instance_id());
		result.content_generation = d.paged_source->get_info().content_generation;
	}
#ifdef TESTS_ENABLED
	// Only this deliberate test hold can wait before I/O. Ordinary admission
	// never starts a worker which must wait for output capacity.
	if (result.reservation) {
		const Ref<ReservationLedger> &accounting = job->mailbox->ledger;
		for (;;) {
			{
				MutexLock lock(accounting->mutex);
				if (!accounting->control.hold_workers) { break; }
				++accounting->held_workers;
			}
			accounting->worker_gate.wait();
			{
				MutexLock lock(accounting->mutex);
				--accounting->held_workers;
			}
		}
	}
#endif
	const uint32_t count = job->ticket.node < uint32_t(d.nodes.size()) ? d.nodes[job->ticket.node].topology.payload_count : 0;
	gs_hlod_pack::Output out;
	SHCompressionMetrics metrics;
	out.meta = &result.meta;
	out.quant = &result.quant;
	out.metrics = &metrics;
	const auto allocate_output = [&]() -> bool {
		if (job->cancellation->cancelled.load()) { return false; }
		uint64_t output_bytes = 0;
		const uint64_t stride = job->params.quantized ? sizeof(PackedGaussianQuantized) : sizeof(PackedGaussian);
		if (gs_hlod_runtime::checked_allocation_bytes(count, stride, output_bytes) != OK) {
			return false; // Unrepresentable size keeps the default permanent class.
		}
		bool sized = count != 0;
		if (sized && job->params.quantized) {
			sized = gs_resize_or_fail(result.quantized, count, "HLOD node payload (quantized)");
			out.quantized = result.quantized.ptrw();
		} else if (sized) {
			sized = gs_resize_or_fail(result.raw, count, "HLOD node payload");
			out.raw = result.raw.ptrw();
		}
		if (!sized && count != 0) { result.failure_class = gs_hlod_runtime::FAILURE_RETRY_LATER; }
		if (result.reservation) {
			result.reservation->output_changed(vector_storage_bytes(result.raw) + vector_storage_bytes(result.quantized));
		}
		return sized;
	};
	bool read_ok = false;
	bool read_cancelled = false; // Accounting outcome, not a late sample of the cancellation token.
	const auto pack = [&](const gs_hlod_pack::PayloadView *p_view = nullptr) {
		if (job->cancellation->cancelled.load()) { return false; }
		const uint64_t started = payload_clock_nsec();
		const bool ok = gs_hlod_pack::pack_node(d, job->ticket.node, job->params, job->atlas_base, out, p_view);
		if (ok) { result.meta.page_table_ref = job->ticket.pt_base + 1u; }
		const uint64_t elapsed = payload_clock_nsec() - started;
		MutexLock lock(job->mailbox->ledger->mutex);
		++job->mailbox->ledger->pack_calls;
		job->mailbox->ledger->pack_nsec += elapsed;
		return ok;
	};
	const GaussianSplatHlodRuntimeData::EditedLeaf *edited_leaf = d.find_edited(job->ticket.node);
	if (job->cancellation->cancelled.load()) {
		read_cancelled = true;
		// Use the ordinary failed-job cleanup below, including read stats and
		// the reservation. No request, decode, pack or mailbox ownership begins.
		if (result.reservation) { result.reservation->finish_transport(); }
	} else if (edited_leaf) {
		// Package F1: an edited leaf is packed from its in-memory replacement payload, never from the file (a V4 package is
		// immutable) and never from the base snapshot's leaf.
		gs_hlod_pack::PayloadView view;
		view.gaussians = edited_leaf->gaussians.ptr();
		view.sh = edited_leaf->sh.is_empty() ? nullptr : edited_leaf->sh.ptr();
		result.ok = allocate_output() && uint64_t(edited_leaf->gaussians.size()) == count && pack(&view);
		if (uint64_t(edited_leaf->gaussians.size()) != count) { result.failure_class = gs_hlod_runtime::FAILURE_PERMANENT; }
	} else if (d.is_paged()) {
		// Defer packed allocation until read_node_payload_from_store frees its
		// stored record/decoder. The reservation covers the larger of stored +
		// decoded + workspace and decoded + packed output (#1466(b)).
		Vector<Gaussian> gaussians;
		Vector<Vector3> sh;
		String why;
		ReadObservation observation;
		observation.reservation = result.reservation.get();
		observation.cancellation = job->cancellation;
		const Error read_error = job->store ?
				d.paged_source->read_node_payload_from_store(*job->store, job->ticket.request_generation,
						job->ticket.request_generation, job->ticket.node, gaussians, sh, why, &observation, &read_cancelled) :
				d.paged_source->read_node_payload(job->ticket.node, gaussians, sh, why);
		if (result.reservation) { result.reservation->finish_transport(); }
		read_ok = read_error == OK;
		if (read_ok && !job->cancellation->cancelled.load()) {
			if (result.reservation) {
				result.reservation->storage_changed(0, vector_storage_bytes(gaussians) + vector_storage_bytes(sh));
			}
			gs_hlod_pack::PayloadView view;
			view.gaussians = gaussians.ptr();
			view.sh = sh.is_empty() ? nullptr : sh.ptr();
			result.ok = allocate_output() && pack(&view);
		} else {
			result.failure_class = gs_hlod_runtime::classify_load_error(read_error);
		}
	} else {
		result.ok = allocate_output() && pack();
	}
	// The scoped decoded arrays above have been destroyed before releasing work.
	if (job->counted) { job->stats->end_read(job->reserved_bytes, job->read_bytes, read_ok, read_cancelled); }
	{
		MutexLock lock(job->mailbox->ledger->mutex);
		if (result.reservation) {
			result.reservation->storage_changed(0, 0);
			result.reservation->finish_work();
#ifdef TESTS_ENABLED
			if (job->mailbox->ledger->control.fail_validation) {
				result.ok = false;
				result.failure_class = gs_hlod_runtime::FAILURE_PERMANENT;
			}
			if (!job->cancellation->cancelled.load() && job->mailbox->ledger->fault == TEST_FAULT_DROP_OUTPUT_CHARGE) {
				result.reservation->drop_output_charge();
				++job->mailbox->ledger->faults_triggered;
			}
#endif
			if (!job->cancellation->cancelled.load()) { result.reservation->move_output(OUTPUT_MAILBOX); }
			result.reservation->finish_worker();
		}
		// The canceller holds this same lock when setting the token. A result
		// already published before cancellation remains owned until the drain.
		if (!job->cancellation->cancelled.load()) {
			result.queue_enter_nsec = payload_clock_nsec();
			job->mailbox->done.push_back(std::move(result));
#ifdef TESTS_ENABLED
			++job->mailbox->ledger->mailbox_publications;
#endif
		}
	}
	memdelete(job);
}

void HlodNodeStreamer::start_jobs() {
	collect_finished_tasks(false);
	WorkerThreadPool *pool = WorkerThreadPool::get_singleton();
	// Task concurrency is independent of the unchanged B/J inputs used to
	// derive retained_byte_cap. IO reader_count belongs to the page store.
	const uint32_t slots = GSUploadSizing::worker_count(cfg.max_jobs_in_flight, cfg.logical_cpus, cfg.pool_threads, cfg.reserved_pool_threads);
	// Starts one worker job. `p_shadow` jobs pack an edited leaf of the STAGED snapshot into its reserved shadow run;
	// ordinary jobs pack from the served snapshot. Returns false when the in-flight read cap defers the job.
	auto start_one = [&](const NodeResidency::Ticket &p_ticket, bool p_shadow) {
		if (p_ticket.pages.is_empty()) {
			if (p_shadow) { residency.finish_shadow(p_ticket, false); } else { residency.fail_load(p_ticket); }
			return true;
		}
		const Ref<GaussianSplatHlodRuntimeData> &source = p_shadow ? staged_data : data;
		uint64_t read_bytes = 0;
		uint64_t reserved = 0;
		bool counted = false;
		const bool use_store = !p_shadow && page_store && source->is_paged();
		// Edited leaves need no file read, but their packed output takes the SAME reservation below.
		if (source->is_paged() && !source->find_edited(p_ticket.node) && p_ticket.node < uint32_t(source->paged_source->get_nodes().size())) {
			read_bytes = source->paged_source->get_nodes()[p_ticket.node].stored_bytes;
			if (!use_store) {
				// Preserve legacy non-store telemetry. The offline codec-none reader
				// reads straight into decoded outputs; GSQ keeps its conservative bound.
				const uint64_t read_working = source->paged_source->get_codec_id() == 0 ?
						read_bytes : source->paged_source->get_node_read_working_set_bytes(p_ticket.node);
				if (read_working > UINT64_MAX - uint64_t(source->nodes[p_ticket.node].topology.payload_count) * record_stride()) {
					if (p_shadow) { residency.finish_shadow(p_ticket, false); } else { residency.fail_load(p_ticket); }
					return true; // Invalid shape: consumed, with no task or allocation.
				}
				reserved = read_working +
						uint64_t(source->nodes[p_ticket.node].topology.payload_count) * record_stride();
			}
			counted = true;
		}
		std::unique_ptr<Reservation> permit;
		{
			uint64_t reservation_bytes = 0, output_bytes = 0;
			if (!node_reservation_bytes(*source.ptr(), p_ticket.node, use_store, reservation_bytes, output_bytes)) {
				if (p_shadow) { residency.finish_shadow(p_ticket, false); } else { residency.fail_load(p_ticket); }
				return true;
			}
			MutexLock lock(ledger->mutex);
			const bool oversized = reservation_bytes > cfg.max_inflight_read_bytes;
			const uint64_t transport = use_store ?
					(source->paged_source->get_codec_id() == 0u ? MIN(read_bytes, PayloadReadService::read_slice_bytes) : read_bytes) : 0;
			// The larger retained cap must not overbook the unchanged read service.
			// Promise one raw window or GSQ's whole record; finish_transport returns
			// it after read_node_payload_from_store releases its final stored page.
			// Oversized jobs bypass transport_full and still require ledger->live==0.
			// The runtime store's max(B, largest record) accepts that one record even
			// when it exceeds B (resident_instance_contract_publisher.cpp:2334).
			const bool transport_full = !oversized && transport != 0 &&
					(transport > cfg.max_inflight_read_bytes || ledger->transport_reserved > cfg.max_inflight_read_bytes - transport);
			if (ledger->oversized != 0 || transport_full ||
					(oversized ? ledger->live != 0 : ledger->charged > retained_byte_cap - reservation_bytes)) {
				// Observe inside the unchanged decision branch, under its existing
				// ledger lock. These values never participate in admission.
				frame_admission_refusing_gate = classify_admission_refusal(ledger->oversized != 0, transport_full,
						oversized && ledger->live != 0, !oversized && ledger->charged > retained_byte_cap - reservation_bytes);
				telemetry.oversized_wait_live = telemetry.oversized_wait_live || (oversized && ledger->live != 0);
				++ledger->admission_waits;
				return false; // Pending tickets own no payload storage.
			}
			permit = std::make_unique<Reservation>(ledger, reservation_bytes, oversized, transport, p_shadow);
			if (use_store) { reserved = reservation_bytes; } // Honest admitted charge for both store codecs.
		}
		if (counted) { read_stats->begin_read(reserved); }
		Job *job = memnew(Job);
		job->read_bytes = read_bytes;
		job->reserved_bytes = reserved;
		job->counted = counted;
		job->data = source;
		job->ticket = p_ticket;
		job->params.relative = true;
		job->params.quantized = cfg.quantized;
		job->params.position_bits = cfg.position_bits;
		job->params.scale_bits = cfg.scale_bits;
		job->atlas_base = p_ticket.pages[0] * cfg.page_splats;
		job->mailbox = mailbox;
		job->stats = read_stats;
		job->store = use_store ? page_store : nullptr;
		Ref<JobCancellation> cancellation;
		cancellation.instantiate();
		cancellation->store = job->store;
		cancellation->requester = p_ticket.request_generation;
		job->cancellation = cancellation;
		job->reservation = std::move(permit);
		const WorkerThreadPool::TaskID task = pool->add_native_task(&HlodNodeStreamer::run_job, job, false, "HlodNodePack");
		if (task == WorkerThreadPool::INVALID_TASK_ID) {
			frame_admission_refusing_gate = REFUSING_WORKER_PERMIT;
			if (counted) { read_stats->end_read(reserved, read_bytes, false); }
			memdelete(job); // Returns the permit exactly once, without a worker.
			return false;
		}
		Task tracked;
		tracked.id = task;
		tracked.cancellation = cancellation;
		tracked.ticket = p_ticket;
		tasks.push_back(tracked);
		return true;
	};
	if (residency.is_edit_staged()) {
		// Alternate admission while both queues have demand. A byte-blocked head
		// can defer without allocating; the other queue may still fit this ledger.
		auto take_one = [&](bool p_shadow) {
			auto &queue = p_shadow ? shadow_pending : pending;
			while (!queue.is_empty()) {
				const NodeResidency::Ticket ticket = queue[0];
				const bool current = p_shadow ? staged_data.is_valid() && residency.is_shadow_pending(ticket) : residency.is_pending(ticket);
				if (!current) { queue.remove_at(0); continue; }
				if (!start_one(ticket, p_shadow)) { return false; }
				if (!p_shadow) { observe_job_start(ticket, 1); }
				queue.remove_at(0);
				return true;
			}
			return false;
		};
		while (pool && tasks.size() < slots) {
			if (take_one(next_shadow_job)) { next_shadow_job = !next_shadow_job; }
			else if (!take_one(!next_shadow_job)) { break; }
		}
		if ((!shadow_pending.is_empty() || !pending.is_empty()) && (!pool || tasks.size() >= slots) && frame_admission_refusing_gate == REFUSING_NONE) {
			frame_admission_refusing_gate = REFUSING_WORKER_PERMIT;
		}
		return;
	}
	// Replacement payloads of a staged edit first: they gate the publication boundary.
	uint32_t shadow_consumed = 0;
	while (shadow_consumed < shadow_pending.size() && tasks.size() < slots && pool) {
		const NodeResidency::Ticket ticket = shadow_pending[shadow_consumed];
		if (staged_data.is_null() || !residency.is_shadow_pending(ticket)) {
			++shadow_consumed;
			continue; // Cancelled or superseded before it started.
		}
		if (!start_one(ticket, true)) {
			break;
		}
		++shadow_consumed;
	}
	if (shadow_consumed != 0) {
		for (uint32_t i = shadow_consumed; i < shadow_pending.size(); ++i) {
			shadow_pending[i - shadow_consumed] = shadow_pending[i];
		}
		shadow_pending.resize(shadow_pending.size() - shadow_consumed);
	}
	uint32_t consumed = 0;
	while (consumed < pending.size() && tasks.size() < slots && pool) {
		const NodeResidency::Ticket ticket = pending[consumed];
		if (!residency.is_pending(ticket)) {
			++consumed;
			continue; // Cancelled before it started: nothing to read.
		}
		if (!start_one(ticket, false)) {
			break;
		}
		observe_job_start(ticket, consumed + 1);
		++consumed;
	}
	if (consumed != 0) {
		for (uint32_t i = consumed; i < pending.size(); ++i) {
			pending[i - consumed] = pending[i];
		}
		pending.resize(pending.size() - consumed);
	}
	if ((!shadow_pending.is_empty() || !pending.is_empty()) && (!pool || tasks.size() >= slots) && frame_admission_refusing_gate == REFUSING_NONE) {
		frame_admission_refusing_gate = REFUSING_WORKER_PERMIT;
	}
}

void HlodNodeStreamer::drain_mailbox() {
	MutexLock lock(ledger->mutex);
	for (uint32_t i = 0; i < mailbox->done.size();) {
		PackResult &r = mailbox->done[i];
		if (!r.ticket.shadow && r.cancellation.is_valid() && r.cancellation->cancelled.load()) {
			residency.discard_known_cancelled(r.ticket);
			mailbox->done.remove_at(i);
			continue;
		}
#ifdef TESTS_ENABLED
		if (ledger->control.hold_mailbox) { ++i; continue; }
#endif
		if (r.ticket.shadow) {
			// A replacement payload of the staged edit. A ticket of a cancelled or superseded edit is dropped (counted).
			if (residency.finish_shadow(r.ticket, r.ok) && r.ok) {
				if (r.reservation) { r.reservation->move_output(OUTPUT_READY); }
#ifdef TESTS_ENABLED
				if (ledger->fault == TEST_FAULT_READY_ON_PACK && residency.finish_shadow_transfer(r.ticket)) {
					++ledger->faults_triggered; // Real premature residency transition, with CPU storage still held.
				}
#endif
				shadow_ready.push_back(std::move(r));
			}
		} else {
#ifdef TESTS_ENABLED
			if (ledger->control.hold_mailbox) { ++i; continue; }
#endif
			if (r.reservation) { r.reservation->move_output(OUTPUT_READY); }
			ready.push_back(std::move(r));
		}
		mailbox->done.remove_at(i);
	}
}

void HlodNodeStreamer::release_staged_edit_data() {
	shadow_pending.clear();
	shadow_ready.clear();
	shadow_transferred.clear();
	staged_stale_nodes.clear();
	staged_publication_bytes = 0;
	staged_data.unref();
	if (mailbox.is_valid()) {
		MutexLock lock(ledger->mutex);
		for (uint32_t i = 0; i < mailbox->done.size();) {
			if (mailbox->done[i].ticket.shadow) {
				residency.finish_shadow(mailbox->done[i].ticket, false); // Count a cancelled completion; never publish it.
				mailbox->done.remove_at(i);
			} else { ++i; }
		}
	}
}

HlodNodeStreamer::EditStageResult HlodNodeStreamer::stage_edit(const Ref<GaussianSplatHlodRuntimeData> &p_edited) {
	if (!active || residency.is_edit_staged()) {
		return EDIT_REJECTED_BUSY;
	}
	if (p_edited.is_valid() && data.is_valid() && p_edited->edit_parent_id != data->get_instance_id()) {
		return EDIT_REJECTED_LINEAGE; // Same revision number is not the same lineage.
	}
	// A direct derivative of the served snapshot: same world and content, same tree, the next edit revision.
	if (p_edited.is_null() || data.is_null() || p_edited->source_world != data->source_world || p_edited->source_epoch != data->source_epoch ||
			p_edited->source_revision != data->source_revision || p_edited->nodes.size() != data->nodes.size() ||
			p_edited->edit_revision != data->edit_revision + 1 || p_edited->is_paged() != data->is_paged() ||
			p_edited->high_order_count != data->high_order_count || (cfg.quantized && !p_edited->quantized_eligible)) {
		return EDIT_REJECTED_DATA;
	}
	LocalVector<uint32_t> edited_nodes;
	if (!gs_hlod_runtime::collect_edited_since(*data.ptr(), *p_edited.ptr(), edited_nodes)) {
		return EDIT_REJECTED_DATA;
	}
	if (edited_nodes.is_empty() || edited_nodes.size() > gs_hlod_runtime::kMaxEditedLeaves) { return EDIT_REJECTED_DATA; }
	LocalVector<NodeResidency::EditedLeaf> leaves;
	for (uint32_t i = 0; i < edited_nodes.size(); ++i) {
		NodeResidency::EditedLeaf leaf;
		leaf.node = edited_nodes[i];
		leaf.splat_count = p_edited->nodes[leaf.node].topology.payload_count;
		leaves.push_back(leaf);
	}
	if (views.is_empty()) {
		telemetry.edit_event = "rejected_no_view";
		return EDIT_REJECTED_NO_VIEW;
	}
	LocalVector<uint32_t> stale_nodes;
	for (uint32_t node = 0; node < uint32_t(p_edited->nodes.size()); ++node) {
		if (p_edited->is_stale(node) && !data->is_stale(node)) { stale_nodes.push_back(node); }
	}
	uint64_t publication_bytes = uint64_t(edited_nodes.size() + stale_nodes.size()) *
			(sizeof(ChunkMetaGPU) + (cfg.quantized ? sizeof(ChunkQuantizationGPU) : 0));
	for (const auto &leaf : leaves) {
		publication_bytes += uint64_t((leaf.splat_count + cfg.page_splats - 1u) / cfg.page_splats) * 2u * sizeof(uint32_t);
	}
	if (publication_bytes > upload_allowance() || !edit_feasible(p_edited)) {
		++telemetry.edits_rejected_infeasible_total;
		telemetry.edit_event = "rejected_infeasible";
		return EDIT_REJECTED_INFEASIBLE;
	}
	LocalVector<NodeResidency::Ticket> tickets;
	const NodeResidency::EditResult result = residency.stage_edit(p_edited->edit_revision, leaves.ptr(), leaves.size(), tickets);
	if (result != NodeResidency::EDIT_OK) {
		return result == NodeResidency::EDIT_NO_SPACE ? EDIT_REJECTED_NO_SPACE : (result == NodeResidency::EDIT_BUSY ? EDIT_REJECTED_BUSY : EDIT_REJECTED_DATA);
	}
	staged_data = p_edited;
	shadow_pending.clear();
	shadow_ready.clear();
	shadow_transferred.clear();
	staged_stale_nodes = std::move(stale_nodes);
	staged_publication_bytes = publication_bytes;
	shadow_transferred_bytes = shadow_transfer_count = 0;
	frame_edit_uploads = true;
	for (uint32_t i = 0; i < tickets.size(); ++i) {
		shadow_pending.push_back(tickets[i]);
	}
	telemetry.edit_shadow_total = leaves.size();
	telemetry.edit_event = "staged";
	return EDIT_STAGED;
}

bool HlodNodeStreamer::cancel_staged_edit() {
	if (!active || !residency.cancel_edit()) {
		return false;
	}
	release_staged_edit_data();
	telemetry.edit_shadow_total = 0;
	telemetry.edit_event = "cancelled";
	refresh_telemetry();
	return true;
}

HlodNodeStreamer::EditCommitResult HlodNodeStreamer::fail_commit() {
	in_edit_commit = false;
	++telemetry.edit_commit_failures_total;
	telemetry.edit_event = "commit_unusable";
	active = false;
	// Metadata may already name new runs: the owner must discard the bundle.
	// Join outside the ledger lock, releasing every queued/worker permit, while
	// keeping the last served snapshot for the owner's fail-closed rebuild.
	drain_jobs_and_output();
	refresh_telemetry();
	return COMMIT_UNUSABLE;
}

void HlodNodeStreamer::fail_shadow_upload() {
	cancel_staged_edit();
	++telemetry.edit_commit_failures_total;
	telemetry.edit_event = "upload_failed";
	pending_commit_result = COMMIT_UPLOAD_FAILED;
}

HlodNodeStreamer::EditCommitResult HlodNodeStreamer::commit_staged_edit(RenderingDevice *p_device, const Buffers &p_buffers) {
	if (pending_commit_result != COMMIT_NOTHING) {
		const EditCommitResult failure = pending_commit_result;
		pending_commit_result = COMMIT_NOTHING;
		return failure;
	}
	if (!active || !residency.is_edit_staged()) { return COMMIT_NOTHING; }
	if (residency.edit_blocked()) {
		cancel_staged_edit();
		telemetry.edit_event = "blocked";
		return COMMIT_NOTHING;
	}
	if (!data->is_current()) {
		shutdown(); // An obsolete source cannot publish even before this frame's update().
		return COMMIT_NOTHING;
	}
	if (!residency.edit_ready() || staged_data.is_null() || !upload_available(p_device) ||
			!pending_metadata_clears.is_empty() || staged_publication_bytes > upload_remaining()) { return COMMIT_NOTHING; }
	if (!shadow_ready.is_empty() || shadow_transferred.size() != telemetry.edit_shadow_total) { return fail_commit(); }
	// Validate every descriptor against the still-reserved run and edit epoch.
	for (const ShadowTransfer &r : shadow_transferred) {
		NodeResidency::Ticket current;
		if (!residency.shadow_ticket(r.ticket.node, current) || current.request_generation != r.ticket.request_generation ||
				r.ticket.world_generation != world_generation || r.ticket.device_generation != device_generation ||
				current.world_generation != r.ticket.world_generation || current.device_generation != r.ticket.device_generation ||
				current.pages != r.ticket.pages || current.pt_base != r.ticket.pt_base || current.pages.is_empty() ||
				r.meta.splat_count == 0 || !validate_page_table_publish(r.ticket, r.meta) ||
				r.bytes != uint64_t(r.meta.splat_count) * record_stride()) { return fail_commit(); }
	}
	in_edit_commit = true;
	// Payloads were transferred in update(). Only this bounded metadata batch
	// publishes their runs, in one begin_frame call before any selector observes it.
	for (uint32_t i = 0; i < shadow_transferred.size(); ++i) {
		ShadowTransfer &r = shadow_transferred[i];
#ifdef TESTS_ENABLED
		if (test_fail_commit_metadata) {
			test_fail_commit_metadata = false;
			return fail_commit();
		}
#endif
		if (write_page_tables(p_device, p_buffers, r.ticket, r.meta) != OK ||
				(cfg.quantized && write_quant(p_device, p_buffers, r.ticket.node, r.quant, true) != OK) ||
				write_meta(p_device, p_buffers, r.ticket.node, r.meta, true, &r.ticket) != OK) { return fail_commit(); }
#ifdef TESTS_ENABLED
		if (ledger->fault == TEST_FAULT_PARTIAL_COMMIT && i == 0 && shadow_transferred.size() > 1) {
			++ledger->faults_triggered; // Publish a real subset, then fail closed.
			return fail_commit();
		}
#endif
	}
	const ChunkMetaGPU empty_meta = {};
	const ChunkQuantizationGPU empty_quant = {};
	for (uint32_t node : staged_stale_nodes) {
		if (write_meta(p_device, p_buffers, node, empty_meta) != OK ||
				(cfg.quantized && write_quant(p_device, p_buffers, node, empty_quant) != OK)) { return fail_commit(); }
	}
	if (!residency.commit_edit()) { return fail_commit(); }
	// The new stale records were zeroed above. Retain any unrelated eviction
	// clears for update(); never clear a just-published leaf a second time.
	residency.take_evicted(evicted_scratch);
	for (uint32_t node : evicted_scratch) {
		bool cleared = false;
		for (uint32_t stale : staged_stale_nodes) { if (stale == node) { cleared = true; break; } }
		if (!cleared) { pending_metadata_clears.push_back(node); }
	}
	data = staged_data;
	telemetry.edit_payload_bytes_committed_total += shadow_transferred_bytes;
	release_staged_edit_data();
	in_edit_commit = false;
	telemetry.edit_revision = data->edit_revision;
	telemetry.edit_shadow_total = 0;
	++telemetry.edits_committed_total;
	telemetry.edit_event = "committed";
	refresh_telemetry();
	return COMMIT_DONE;
}

void HlodNodeStreamer::begin_frame(RenderingDevice *p_device, const Buffers *p_buffers) {
	telemetry.placement_reserve_state = gs_hlod_runtime::CutHistory::RESERVE_ABSENT;
	telemetry.placement_reserve_measured = false;
	telemetry.placement_reserve_pages = 0;
	last_commit_result = pending_commit_result;
	pending_commit_result = COMMIT_NOTHING;
	if (!active) { return; }
	frame_eviction_start_total = telemetry.evicted_total;
	frame_eviction_truncated = 0;
	residency.begin_frame(++frame);
	telemetry.abandoned_transitions_this_frame = 0;
	telemetry.page_table_publish_refusals_this_frame = 0;
	frame_written_bytes = 0;
	if (p_buffers && !clear_released_tables(p_device, *p_buffers)) { return; }
	frame_edit_uploads = residency.is_edit_staged() || !pending_metadata_clears.is_empty();
	if (last_commit_result == COMMIT_NOTHING && p_buffers && residency.is_edit_staged()) {
		last_commit_result = commit_staged_edit(p_device, *p_buffers);
	}
}

// The coarsest cut the views need (null: of the whole world), by the selector that will ask for it: nothing is too coarse, so it
// only replaces stale nodes, and only by the children a view sees. Returns the pages of a pool that can draw it: replacing a node
// keeps room free for the largest one (the selector's placement reserve), a fresh root alone does not.
uint64_t HlodNodeStreamer::collect_base(const LocalVector<RegisteredView> *p_views, LocalVector<uint32_t> &r_nodes) const {
	r_nodes.clear();
	uint64_t pages = 0;
	const auto add = [&](uint32_t p_node) {
		if (r_nodes.has(p_node)) { return; }
		r_nodes.push_back(p_node);
		pages += residency.pages_for(p_node);
	};
	if (!data->is_stale(0)) {
		add(0);
		return pages;
	}
	pages = (uint64_t(data->max_node_payload_count) + cfg.page_splats - 1u) / cfg.page_splats;
	if (!p_views) {
		for (uint32_t n = 1; n < residency.node_count(); ++n) {
			if (residency.is_base(n)) {
				r_nodes.push_back(n);
				pages += residency.pages_for(n);
			}
		}
	} else {
		gs_hlod_runtime::CutHistory history;
		if (!history.reserve(residency.node_count())) { return 0; }
		for (const RegisteredView &view : *p_views) {
			gs_hlod_runtime::CutRequest request = view.request;
			request.tau_pixels = 1.0e30;
			request.resolvable_pixels = 0.0;
			request.record_budget = 1.0e30;
			request.refinement_record_limit = request.ordinary_record_limit = 0;
			request.splat_budget = UINT32_MAX;
			request.node_budget = residency.node_count();
			request.page_splats = 0;
			request.crossfade = false;
			request.fade_frames = 0;
			const auto cut = history.select(*data.ptr(), request);
			for (uint32_t i = 0; cut.status == gs_hlod_runtime::CutHistory::COMPLETE && i < cut.selected_count; ++i) { add(history.selected_node(i)); }
			history.invalidate();
		}
	}
	return pages;
}

void HlodNodeStreamer::get_base_pages(uint64_t &r_views, uint64_t &r_world) const {
	LocalVector<uint32_t> nodes;
	r_views = active ? collect_base(&views, nodes) : 0u;
	r_world = active ? collect_base(nullptr, nodes) : 0u;
}

bool HlodNodeStreamer::follow_views(const HlodNodeStreamer &p_drawing) {
	if (!active || collect_base(nullptr, base_nodes) <= cfg.atlas_pages) { return active; }
	return collect_base(&p_drawing.views, base_nodes) <= cfg.atlas_pages;
}

bool HlodNodeStreamer::is_base_resident() const {
	if (!active || data.is_null() || data->nodes.is_empty()) { return false; }
	for (uint32_t node : base_nodes) {
		if (residency.state(node) != NodeResidency::RESIDENT) { return false; }
	}
	return !base_nodes.is_empty() || data->is_stale(0) || residency.state(0) == NodeResidency::RESIDENT; // Edited, and no view sees it: nothing to wait for.
}

bool HlodNodeStreamer::base_failed() const {
	for (uint32_t node : base_nodes) {
		if (residency.permanently_failed(node)) { return true; }
	}
	return base_nodes.is_empty() && residency.root_permanently_failed();
}

bool HlodNodeStreamer::poll_root(RenderingDevice *p_device, const Buffers &p_buffers, bool p_new_frame) {
	if (!active || data.is_null() || data->nodes.is_empty()) { return false; }
	if (is_base_resident()) { return true; }
	// The base alone, as a view's bootstrap demands it: nothing draws until it is resident, so it is served first.
	LocalVector<gs_hlod_runtime::DesiredRecord> base;
	for (uint32_t i = 0; i < MAX(base_nodes.size(), 1u); ++i) {
		const uint32_t n = base_nodes.is_empty() ? 0u : base_nodes[i];
		if (residency.state(n) == NodeResidency::RESIDENT) { continue; }
		gs_hlod_runtime::DesiredRecord record;
		record.instance_key = 1;
		record.node = n;
		record.transition = { UINT32_MAX, n, 0, 1, gs_hlod_runtime::TRANSITION_ROOT, std::numeric_limits<float>::infinity() };
		base.push_back(record);
	}
	if (p_new_frame) {
		begin_frame(p_device, &p_buffers);
	} else {
		frame_written_bytes = 0; // A continuation of the frame (prime_root_now): a fresh upload slice, the same frame and ages.
	}
	update(p_device, p_buffers, base.ptr(), base.size(), nullptr, 0u, 0u);
	collect_finished_tasks(false); // Reaps completed jobs only; never waits.
	return is_base_resident();
}

bool HlodNodeStreamer::prime_root_now(RenderingDevice *p_device, const Buffers &p_buffers, uint64_t p_max_usec) {
	const uint64_t start = OS::get_singleton()->get_ticks_usec();
	for (bool first = true;; first = false) {
		if (poll_root(p_device, p_buffers, first)) { return true; }
		if (!active || base_failed()) { return false; }
		if (OS::get_singleton()->get_ticks_usec() - start >= p_max_usec) { break; }
		collect_finished_tasks(true); // The root's job finishes before the next poll uploads it.
	}
	return is_base_resident();
}

bool HlodNodeStreamer::register_view(uint64_t p_view_key, const gs_hlod_runtime::CutRequest &p_request) {
	RegisteredView view;
	view.key = p_view_key;
	view.request = p_request;
	view.request.resident = nullptr;
	view.request.resident_count = 0;
	view.request.tie_rank = nullptr;
	view.request.tie_rank_count = 0;
	for (uint32_t i = 0; i < views.size(); ++i) {
		if (views[i].key == p_view_key) {
			views[i] = view;
			return true;
		}
	}
	uint32_t capacity = MAX_REGISTERED_VIEWS;
#ifdef TESTS_ENABLED
	// FORCING control (PR-5b review), a runtime switch: the capacity before the fix, 8 views. The nine-view registration
	// test (test_hlod_light_view_cut.cpp) must then turn red.
	if (OS::get_singleton() && OS::get_singleton()->get_environment("GODOTGS_TEST_HLOD_STREAMER_LEGACY_VIEW_CAPACITY") == "1") { capacity = 8; }
#endif
	if (views.size() >= capacity) { return false; }
	views.push_back(view);
	return true;
}

bool HlodNodeStreamer::unregister_view(uint64_t p_view_key) {
	for (uint32_t i = 0; i < views.size(); ++i) {
		if (views[i].key == p_view_key) {
			views.remove_at(i);
			return true;
		}
	}
	return false;
}

// ADR 14.5: the replacement cut must be reservable before the edit is accepted. Runs the selector on the staged snapshot
// for every registered view, treating every non-stale node as resident (residency is what staging then provides), so
// the answer is about the caps: a node, splat or record budget that cannot hold the cut yields no cut for that view.
bool HlodNodeStreamer::edit_feasible(const Ref<GaussianSplatHlodRuntimeData> &p_edited) const {
	const uint32_t node_total = p_edited->nodes.size();
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(node_total)) {
		return false;
	}
	Vector<uint8_t> all_resident;
	if (!gs_resize_or_fail(all_resident, int64_t(node_total), "HLOD edit feasibility mask")) {
		return false;
	}
	all_resident.fill(1);
	for (uint32_t i = 0; i < views.size(); ++i) {
		gs_hlod_runtime::CutRequest request = views[i].request;
		request.resident = all_resident.ptr();
		request.resident_count = node_total;
		const gs_hlod_runtime::CutHistory::Result result = history.select(*p_edited.ptr(), request);
		if (result.status != gs_hlod_runtime::CutHistory::COMPLETE && result.status != gs_hlod_runtime::CutHistory::EMPTY) {
			return false;
		}
		history.invalidate();
	}
	return true;
}

bool HlodNodeStreamer::upload_available(RenderingDevice *p_device) const {
#ifdef TESTS_ENABLED
	if (ledger.is_valid()) {
		MutexLock lock(ledger->mutex);
		if (ledger->control.cpu_upload_sink) { return true; }
	}
#endif
	return p_device && p_device->get_device_instance_id() == device_generation;
}

uint64_t HlodNodeStreamer::upload_allowance() const {
#ifdef TESTS_ENABLED
	if (ledger.is_valid()) {
		MutexLock lock(ledger->mutex);
		if (ledger->fault == TEST_FAULT_IGNORE_STAGING_CLAMP && cfg.staging_upload_clamp_bytes != 0 &&
				cfg.staging_upload_clamp_bytes < cfg.upload_bytes_per_frame) {
			++ledger->faults_triggered;
			return cfg.upload_bytes_per_frame; // Fault changes the REAL write allowance.
		}
	}
#endif
	return GSUploadSizing::frame_limit_bytes(cfg.upload_bytes_per_frame, cfg.staging_upload_clamp_bytes, false);
}

uint64_t HlodNodeStreamer::upload_remaining() const {
	const uint64_t allowance = upload_allowance();
	return frame_written_bytes < allowance ? allowance - frame_written_bytes : 0;
}

#ifdef TESTS_ENABLED
void HlodNodeStreamer::record_write(TestWrite::Kind p_kind, uint32_t p_node, uint64_t p_offset, uint64_t p_bytes,
		bool p_shadow, const ChunkMetaGPU *p_meta, const ChunkQuantizationGPU *p_quant, const void *p_payload) {
	MutexLock lock(ledger->mutex);
	if (!ledger->observe_shadows && !ledger->control.cpu_upload_sink) { return; }
	TestWrite write;
	write.kind = p_kind;
	write.node = p_node;
	write.offset = p_offset;
	write.bytes = p_bytes;
	write.frame = frame;
	write.shadow = p_shadow;
	write.during_commit = in_edit_commit;
	if (p_meta) { write.meta = *p_meta; }
	if (p_quant) { write.quant = *p_quant; }
	if (p_payload && ledger->control.cpu_upload_sink) {
		if (write.payload.resize(p_bytes) != OK) { return; } // Missing capture fails the test's observation check.
		memcpy(write.payload.ptrw(), p_payload, size_t(p_bytes));
	}
	ledger->writes.push_back(write);
}
#endif

Error HlodNodeStreamer::write_atlas(RenderingDevice *p_device, const Buffers &p_buffers, uint32_t p_node,
		uint64_t p_offset, uint64_t p_bytes, const void *p_payload, bool p_shadow) {
	const uint64_t stride = record_stride();
	if (!p_payload || p_bytes == 0 || p_offset > UINT32_MAX || p_bytes > UINT32_MAX ||
			p_offset > atlas_bytes_capacity() || p_bytes > atlas_bytes_capacity() - p_offset ||
			stride == 0 || p_offset % stride != 0 || p_bytes % stride != 0) { return ERR_INVALID_DATA; }
	bool cpu_sink = false;
#ifdef TESTS_ENABLED
	{
		MutexLock lock(ledger->mutex);
		cpu_sink = ledger->control.cpu_upload_sink;
		if (ledger->control.fail_upload) { return ERR_CANT_CREATE; }
	}
#endif
	if (!cpu_sink && !upload_available(p_device)) { return ERR_UNAVAILABLE; }
	// Invalidate exactly this payload slice, before recording its write or publishing metadata/readiness.
	// Keep the hook outside the device-only path so the CPU sink observes the same ordering.
	if (p_buffers.invalidate_content_range) {
		p_buffers.invalidate_content_range(p_buffers.invalidation_context, uint32_t(p_offset / stride), uint32_t(p_bytes / stride));
	}
	if (!cpu_sink) {
		const Error err = p_device->buffer_update(p_buffers.atlas, uint32_t(p_offset), uint32_t(p_bytes), p_payload);
		if (err != OK) { return err; }
	}
	frame_written_bytes += p_bytes;
#ifdef TESTS_ENABLED
	record_write(TestWrite::ATLAS, p_node, p_offset, p_bytes, p_shadow, nullptr, nullptr, p_payload);
#endif
	return OK;
}

void HlodNodeStreamer::record_upload_slice(PackResult &p_result, uint64_t p_started_nsec, uint64_t p_bytes) {
	MutexLock lock(ledger->mutex);
	if (p_result.upload_start_nsec == 0) {
		p_result.upload_start_nsec = p_started_nsec;
		ledger->queue_residence_nsec += p_started_nsec - p_result.queue_enter_nsec;
		++ledger->queue_residence_samples;
	}
	ledger->upload_bytes += p_bytes;
	++ledger->upload_slices;
}

void HlodNodeStreamer::record_upload_completion(const PackResult &p_result) {
	MutexLock lock(ledger->mutex);
	if (p_result.upload_start_nsec != 0) {
		ledger->upload_completion_nsec += payload_clock_nsec() - p_result.upload_start_nsec;
		++ledger->upload_completions;
	}
}

GSUploadSizing::Slice HlodNodeStreamer::page_slice(const NodeResidency::Ticket &p_ticket, uint64_t p_bytes,
		uint64_t p_uploaded, uint64_t p_allowance, uint64_t &r_offset) const {
	r_offset = 0;
	const uint64_t stride = record_stride();
	const uint64_t page_bytes = uint64_t(cfg.page_splats) * stride;
	if (page_bytes == 0 || p_uploaded > p_bytes || p_ticket.pages.is_empty()) { return {}; }
	if (p_uploaded == p_bytes) { return GSUploadSizing::slice(p_bytes, p_uploaded, p_allowance, stride); }
	const uint64_t page = p_uploaded / page_bytes;
	const uint64_t local = p_uploaded % page_bytes;
	if (page >= uint64_t(p_ticket.pages.size()) || p_ticket.pages[page] >= cfg.atlas_pages) { return {}; }
	r_offset = uint64_t(p_ticket.pages[page]) * page_bytes + local;
	return GSUploadSizing::slice(p_bytes, p_uploaded, MIN(p_allowance, page_bytes - local), stride);
}

bool HlodNodeStreamer::validate_page_table_publish(const NodeResidency::Ticket &p_ticket, const ChunkMetaGPU &p_meta) {
	bool valid = p_meta.page_table_ref != 0 && p_ticket.pt_base != UINT32_MAX &&
			p_meta.page_table_ref == p_ticket.pt_base + 1u && !p_ticket.pages.is_empty() &&
			p_meta.atlas_base == uint64_t(p_ticket.pages[0]) * cfg.page_splats && residency.allocation_matches(p_ticket);
	if (!valid) {
		++telemetry.page_table_publish_refusals_total;
		++telemetry.page_table_publish_refusals_this_frame;
	}
	return valid;
}

Error HlodNodeStreamer::write_table_range(RenderingDevice *p_device, RID p_buffer, bool p_forward, uint32_t p_node,
		uint32_t p_first, uint32_t p_count, const uint32_t *p_values, bool p_shadow) {
	Vector<uint32_t> &mirror = p_forward ? published_page_table : published_page_owner;
	const uint64_t offset = uint64_t(p_first) * sizeof(uint32_t);
	const uint64_t bytes = uint64_t(p_count) * sizeof(uint32_t);
	if (!p_values || p_count == 0 || uint64_t(p_first) + p_count > uint64_t(mirror.size()) ||
			offset > UINT32_MAX || bytes > UINT32_MAX) { return ERR_INVALID_DATA; }
	bool cpu_sink = false;
#ifdef TESTS_ENABLED
	{
		MutexLock lock(ledger->mutex);
		cpu_sink = ledger->control.cpu_upload_sink;
		if (ledger->control.fail_upload) { return ERR_CANT_CREATE; }
	}
#endif
	if (!cpu_sink) {
		if (!upload_available(p_device)) { return ERR_UNAVAILABLE; }
		const Error err = p_device->buffer_update(p_buffer, uint32_t(offset), uint32_t(bytes), p_values);
		if (err != OK) { return err; }
	}
	memcpy(mirror.ptrw() + p_first, p_values, size_t(bytes));
	frame_written_bytes += bytes;
#ifdef TESTS_ENABLED
	record_write(p_forward ? TestWrite::PAGE_TABLE : TestWrite::PAGE_OWNER, p_node, offset, bytes, p_shadow, nullptr, nullptr, p_values);
#endif
	return OK;
}

Error HlodNodeStreamer::write_page_tables(RenderingDevice *p_device, const Buffers &p_buffers,
		const NodeResidency::Ticket &p_ticket, ChunkMetaGPU &p_meta) {
#ifdef TESTS_ENABLED
	if (ledger->fault == TEST_FAULT_ZERO_PAGE_TABLE_REF) {
		p_meta.page_table_ref = 0;
		++ledger->faults_triggered;
	}
#endif
	if (!validate_page_table_publish(p_ticket, p_meta)) { return ERR_INVALID_DATA; }
	const Error err = write_table_range(p_device, p_buffers.page_table, true, p_ticket.node, p_ticket.pt_base,
			p_ticket.pages.size(), p_ticket.pages.ptr(), p_ticket.shadow);
	if (err != OK) { return err; }
	for (uint32_t i = 0; i < uint32_t(p_ticket.pages.size()); ++i) {
		const uint32_t page = p_ticket.pages[i];
		// The GPU must recover the node-local page even when physical pages are
		// scattered. CPU allocator owners keep node ids for lifetime accounting.
		const uint32_t forward_slot = p_ticket.pt_base + i;
		const Error owner_error = write_table_range(p_device, p_buffers.page_owner, false, p_ticket.node,
				page, 1, &forward_slot, p_ticket.shadow);
		if (owner_error != OK) { return owner_error; }
	}
	return OK;
}

bool HlodNodeStreamer::clear_released_tables(RenderingDevice *p_device, const Buffers &p_buffers) {
	LocalVector<uint32_t> pages, slots;
	residency.take_released_pages(pages);
	residency.take_released_slots(slots);
	for (uint32_t page : pages) { released_pages.push_back(page); }
	for (uint32_t base : slots) { released_slots.push_back(base); }
	const uint32_t free = NodeResidency::FREE_PAGE;
	while (!released_pages.is_empty()) {
		const uint32_t page = released_pages[released_pages.size() - 1u];
		if (page >= uint32_t(residency.page_owners().size())) { active = false; return false; }
		if (residency.page_owners()[page] == free && published_page_owner[page] != free) {
			if (!upload_available(p_device)) { return false; }
			if (upload_remaining() < sizeof(uint32_t)) { return false; }
			if (write_table_range(p_device, p_buffers.page_owner, false, UINT32_MAX, page, 1, &free, false) != OK) { active = false; return false; }
		}
		released_pages.resize(released_pages.size() - 1u);
	}
	while (!released_slots.is_empty()) {
		const uint32_t base = released_slots[released_slots.size() - 1u];
		if (uint64_t(base) + residency.max_pages_per_node() > uint64_t(residency.page_table().size())) { active = false; return false; }
		for (uint32_t i = base; i < base + residency.max_pages_per_node(); ++i) {
			if (residency.page_table()[i] == free && published_page_table[i] != free) {
				if (!upload_available(p_device)) { return false; }
				if (upload_remaining() < sizeof(uint32_t)) { return false; }
				if (write_table_range(p_device, p_buffers.page_table, true, UINT32_MAX, i, 1, &free, false) != OK) { active = false; return false; }
			}
		}
		released_slots.resize(released_slots.size() - 1u);
	}
	return true;
}

Error HlodNodeStreamer::write_meta(RenderingDevice *p_device, const Buffers &p_buffers, uint32_t p_node, const ChunkMetaGPU &p_meta,
		bool p_shadow, const NodeResidency::Ticket *p_ticket) {
	if (p_node >= residency.node_count()) { return ERR_INVALID_DATA; }
	if (p_meta.splat_count != 0) {
		if (!p_ticket) { ++telemetry.page_table_publish_refusals_total; ++telemetry.page_table_publish_refusals_this_frame; return ERR_INVALID_DATA; }
		if (!validate_page_table_publish(*p_ticket, p_meta)) { return ERR_INVALID_DATA; }
		for (uint32_t i = 0; i < uint32_t(p_ticket->pages.size()); ++i) {
			const uint32_t page = p_ticket->pages[i];
			if (uint64_t(p_ticket->pt_base) + i >= uint64_t(published_page_table.size()) ||
					page >= uint32_t(published_page_owner.size()) || published_page_table[p_ticket->pt_base + i] != page ||
					published_page_owner[page] != p_ticket->pt_base + i) {
				++telemetry.page_table_publish_refusals_total;
				++telemetry.page_table_publish_refusals_this_frame;
				return ERR_INVALID_DATA;
			}
		}
	}
	bool cpu_sink = false;
#ifdef TESTS_ENABLED
	{
		MutexLock lock(ledger->mutex);
		cpu_sink = ledger->control.cpu_upload_sink;
		if (cpu_sink) {
			if (p_node >= uint32_t(test_metadata.size())) { return ERR_INVALID_DATA; }
			test_metadata.write[p_node] = p_meta;
		}
	}
#endif
	if (!cpu_sink) {
		if (!upload_available(p_device)) { return ERR_UNAVAILABLE; }
		const Error err = p_device->buffer_update(p_buffers.chunk_meta, p_node * sizeof(ChunkMetaGPU), sizeof(ChunkMetaGPU), &p_meta);
		if (err != OK) { return err; }
	}
	frame_written_bytes += sizeof(ChunkMetaGPU);
#ifdef TESTS_ENABLED
	record_write(TestWrite::METADATA, p_node, uint64_t(p_node) * sizeof(ChunkMetaGPU), sizeof(ChunkMetaGPU), p_shadow, &p_meta);
#endif
	return OK;
}

Error HlodNodeStreamer::write_quant(RenderingDevice *p_device, const Buffers &p_buffers, uint32_t p_node, const ChunkQuantizationGPU &p_quant, bool p_shadow) {
	if (p_node >= residency.node_count()) { return ERR_INVALID_DATA; }
	bool cpu_sink = false;
#ifdef TESTS_ENABLED
	{
		MutexLock lock(ledger->mutex);
		cpu_sink = ledger->control.cpu_upload_sink;
		if (cpu_sink) {
			if (p_node >= uint32_t(test_quantization.size())) { return ERR_INVALID_DATA; }
			test_quantization.write[p_node] = p_quant;
		}
	}
#endif
	if (!cpu_sink) {
		if (!upload_available(p_device)) { return ERR_UNAVAILABLE; }
		const Error err = p_device->buffer_update(p_buffers.quantization, p_node * sizeof(ChunkQuantizationGPU), sizeof(ChunkQuantizationGPU), &p_quant);
		if (err != OK) { return err; }
	}
	frame_written_bytes += sizeof(ChunkQuantizationGPU);
#ifdef TESTS_ENABLED
	record_write(TestWrite::QUANTIZATION, p_node, uint64_t(p_node) * sizeof(ChunkQuantizationGPU), sizeof(ChunkQuantizationGPU), p_shadow, nullptr, &p_quant);
#endif
	return OK;
}

bool HlodNodeStreamer::upload_shadow_ready(RenderingDevice *p_device, const Buffers &p_buffers) {
	MutexLock lock(ledger->mutex);
	if (shadow_ready.is_empty()) { return false; }
	PackResult &r = shadow_ready[0];
	const bool source_current = staged_data.is_valid() && data->is_current() &&
			(!staged_data->is_paged() || (r.source_instance_id == uint64_t(staged_data->paged_source->get_instance_id()) &&
					r.content_generation == staged_data->paged_source->get_info().content_generation));
	if (!source_current || r.ticket.world_generation != world_generation || r.ticket.device_generation != device_generation || !residency.is_shadow_packed(r.ticket)) {
		residency.finish_shadow_transfer(r.ticket, false);
		shadow_ready.remove_at(0);
		return true; // Stale/cancelled outputs never reach a device write.
	}
#ifdef TESTS_ENABLED
	if (ledger->control.hold_uploads) { return false; }
#endif
	if (!upload_available(p_device)) { return false; }
	const uint64_t stride = record_stride();
	const uint32_t count = cfg.quantized ? uint32_t(r.quantized.size()) : uint32_t(r.raw.size());
	uint64_t bytes = 0;
	if (!r.ok || !GSUploadSizing::checked_byte_count(count, stride, bytes) || count == 0 || count != r.meta.splat_count ||
			count > uint64_t(r.ticket.pages.size()) * cfg.page_splats || !residency.allocation_matches(r.ticket) || r.uploaded_bytes > bytes) {
		fail_shadow_upload(); return true;
	}
	uint64_t offset = 0;
	const GSUploadSizing::Slice slice = page_slice(r.ticket, bytes, r.uploaded_bytes, upload_remaining(), offset);
	if (!slice.valid) { fail_shadow_upload(); return true; }
	if (slice.bytes == 0) { return false; }
	if (r.reservation) { r.reservation->move_output(OUTPUT_UPLOAD); }
	const uint8_t *payload = cfg.quantized ? reinterpret_cast<const uint8_t *>(r.quantized.ptr()) : reinterpret_cast<const uint8_t *>(r.raw.ptr());
	const uint64_t upload_started = payload_clock_nsec();
	// Shadow output is also render-thread owned; retain its entire allocation
	// and charge while the device call runs without the worker ledger mutex.
	lock.temp_unlock();
	const Error upload_error = write_atlas(p_device, p_buffers, r.ticket.node, offset, slice.bytes, payload + r.uploaded_bytes, true);
	lock.temp_relock();
	if (upload_error != OK) {
		fail_shadow_upload(); return true;
	}
	record_upload_slice(r, upload_started, slice.bytes);
	r.uploaded_bytes += slice.bytes;
	telemetry.uploaded_bytes_this_frame += slice.bytes;
	telemetry.uploaded_bytes_total += slice.bytes;
	if (slice.is_final) {
		if (!residency.finish_shadow_transfer(r.ticket)) { fail_shadow_upload(); return true; }
		record_upload_completion(r);
#ifdef TESTS_ENABLED
		if (ledger->fault == TEST_FAULT_EARLY_SHADOW_METADATA) {
			// Actually expose this invisible run before commit; the same revision
			// checker as the positive case must reject the device/CPU-sink write.
			lock.temp_unlock();
			const Error metadata_error = write_page_tables(p_device, p_buffers, r.ticket, r.meta) == OK ?
					write_meta(p_device, p_buffers, r.ticket.node, r.meta, true, &r.ticket) : ERR_INVALID_DATA;
			lock.temp_relock();
			if (metadata_error == OK) { ++ledger->faults_triggered; }
		}
#endif
		ShadowTransfer transfer;
		transfer.ticket = r.ticket;
		transfer.meta = r.meta;
		transfer.quant = r.quant;
		transfer.bytes = bytes;
		shadow_transferred.push_back(transfer);
		shadow_transferred_bytes += bytes;
		++shadow_transfer_count;
		++telemetry.uploaded_this_frame;
		// Release actual allocations BEFORE returning the output charge. A
		// transferred transaction keeps only the descriptor above.
		r.raw.clear();
		r.quantized.clear();
		if (r.reservation) { r.reservation->output_changed(0); }
#ifdef TESTS_ENABLED
		if (ledger->fault == TEST_FAULT_LEAK_SHADOW_PERMIT && r.reservation) {
			test_leaked_shadow_permits.push_back(std::move(r.reservation));
			++ledger->faults_triggered; // Retain the real charged permit after freeing the bytes.
		}
#endif
		shadow_ready.remove_at(0);
	}
	return true;
}

bool HlodNodeStreamer::upload_edit_ordinary(RenderingDevice *p_device, const Buffers &p_buffers) {
	return upload_ordinary_ready(p_device, p_buffers, !residency.is_edit_staged(), 0, false);
}

void HlodNodeStreamer::upload_edit_ready(RenderingDevice *p_device, const Buffers &p_buffers) {
	if (!pending_metadata_clears.is_empty()) { return; }
	// A slice can consume the remaining allowance; the other queue then gets
	// first service next frame. Empty or blocked queues cannot starve the other.
	while (upload_remaining() != 0) {
		const bool shadow_first = next_shadow_upload;
		const bool first_progress = shadow_first ? upload_shadow_ready(p_device, p_buffers) : upload_edit_ordinary(p_device, p_buffers);
		if (first_progress) { next_shadow_upload = !shadow_first; }
		else {
			const bool second_progress = shadow_first ? upload_edit_ordinary(p_device, p_buffers) : upload_shadow_ready(p_device, p_buffers);
			if (!second_progress) { break; }
			next_shadow_upload = shadow_first;
		}
	}
}

void HlodNodeStreamer::upload_ready(RenderingDevice *p_device, const Buffers &p_buffers) {
	// ready/pending/residency belong to the render thread. The helper locks
	// accounting handoffs, but must be able to fully unlock around device calls.
	if (!pending_metadata_clears.is_empty()) { return; }
	uint32_t i = 0;
	while (i < ready.size()) {
		if (!upload_ordinary_ready(p_device, p_buffers, true, i, true)) {
#ifdef TESTS_ENABLED
			// Base no-edit semantics: held live entries do not prevent later
			// stale/failed results from being discarded in this same update.
			MutexLock lock(ledger->mutex);
			if (ledger->control.hold_uploads) { ++i; continue; }
#endif
			break; // A deferred fitting node still stops the scan, as on base.
		}
		// Validation/discard must run even with no remaining allowance, so a
		// cancelled partial node returns its charged output immediately.
	}
}

bool HlodNodeStreamer::upload_ordinary_ready(RenderingDevice *p_device, const Buffers &p_buffers, bool p_preserve_whole_nodes,
		uint32_t p_ready_index, bool p_fail_without_device) {
	MutexLock lock(ledger->mutex);
	if (p_ready_index >= ready.size()) { return false; }
	const uint64_t stride = record_stride();
	PackResult &r = ready[p_ready_index];
	if (r.cancellation.is_valid() && r.cancellation->cancelled.load()) {
		residency.discard_known_cancelled(r.ticket);
		ready.remove_at(p_ready_index);
		return true;
	}
	if (!r.ok) {
		residency.fail_load(r.ticket, r.failure_class); // A stale ticket is only counted as dropped.
		ready.remove_at(p_ready_index);
		return true;
	}
	NodeResidency::Ticket publication_ticket = r.ticket;
	const bool source_current = !page_store || (data->is_current() && data->is_paged() &&
			r.source_instance_id == uint64_t(data->paged_source->get_instance_id()) &&
			r.content_generation == data->paged_source->get_info().content_generation);
	bool current = source_current && r.ticket.world_generation == world_generation &&
			r.ticket.device_generation == device_generation && residency.is_pending(r.ticket);
#ifdef TESTS_ENABLED
	if (!current && ledger->fault == TEST_FAULT_SKIP_PUBLICATION_GENERATION && r.ticket.node < residency.node_count()) {
		// Accepting stale output also has to bypass the model's independent
		// ticket gates. Reticket the REAL old payload onto a current run, without
		// altering its recorded source/world/device provenance or observations.
		LocalVector<NodeResidency::Ticket> current_tickets;
		const uint32_t node = r.ticket.node;
		residency.request(&node, 1, current_tickets);
		for (const NodeResidency::Ticket &ticket : current_tickets) {
			if (ticket.node == node) {
				publication_ticket = ticket;
				current = true;
				if (ticket.pages.is_empty()) { continue; }
				r.meta.atlas_base = ticket.pages[0] * cfg.page_splats;
				r.meta.page_table_ref = ticket.pt_base + 1u;
				r.quant.start_index = r.meta.atlas_base;
				++ledger->faults_triggered;
				break;
			}
		}
	}
#endif
	if (!current) {
		if (residency.is_pending(r.ticket)) {
			// Source freshness can fail even while the model's own ticket is
			// current. Cancel it; begin_upload would incorrectly accept it.
			residency.cancel(r.ticket.node);
		} else {
			residency.begin_upload(r.ticket); // Rejected and counted: cancelled or another epoch.
		}
		ready.remove_at(p_ready_index);
		return true;
	}
#ifdef TESTS_ENABLED
	if (ledger->control.hold_uploads) { return false; }
#endif
	const bool device_available = upload_available(p_device);
	if (!device_available && !p_fail_without_device) { return false; } // Edit-era uploads keep holding.
	const uint64_t count = cfg.quantized ? uint64_t(r.quantized.size()) : uint64_t(r.raw.size());
	uint64_t bytes = 0, offset = 0;
	const uint64_t metadata_bytes = sizeof(ChunkMetaGPU) + (cfg.quantized ? sizeof(ChunkQuantizationGPU) : 0) +
			uint64_t(publication_ticket.pages.size()) * 2u * sizeof(uint32_t);
	bool ok = count != 0 && count == r.meta.splat_count && GSUploadSizing::checked_byte_count(count, stride, bytes) &&
			residency.allocation_matches(publication_ticket) &&
			count <= uint64_t(publication_ticket.pages.size()) * cfg.page_splats;
	const uint64_t remaining = upload_remaining();
	if (ok && p_preserve_whole_nodes && r.uploaded_bytes == 0 && bytes <= upload_allowance() && bytes > remaining) {
		return false; // A fitting node waits for a fresh frame, retaining whole-node admission.
	}
	if (!device_available) {
		// Base no-edit uploads fail without a device. Drop even a partial node's
		// charged output exactly once, with no quantization or metadata write.
		if (residency.begin_upload(publication_ticket)) {
			if (r.reservation) { r.reservation->move_output(OUTPUT_UPLOAD); }
			residency.finish_upload(publication_ticket, false);
		}
		ready.remove_at(p_ready_index);
		return true;
	}
	uint64_t slice_allowance = remaining;
#ifdef TESTS_ENABLED
	if (ledger->fault == TEST_FAULT_EARLY_FINAL_SLICE) {
		// Leave room for the real publication batch, including both page tables.
		slice_allowance = remaining > metadata_bytes ? remaining - metadata_bytes : 0;
	}
#endif
	const GSUploadSizing::Slice slice = page_slice(publication_ticket, bytes, r.uploaded_bytes, slice_allowance, offset);
	ok = ok && slice.valid;
	bool progressed = false;
#ifdef TESTS_ENABLED
	if (r.test_first_write == UINT32_MAX) { r.test_first_write = ledger->writes.size(); }
#endif
	if (ok && slice.bytes != 0) {
		if (r.reservation) { r.reservation->move_output(OUTPUT_UPLOAD); }
		const uint8_t *payload = cfg.quantized ? reinterpret_cast<const uint8_t *>(r.quantized.ptr()) : reinterpret_cast<const uint8_t *>(r.raw.ptr());
		const uint64_t upload_started = payload_clock_nsec();
		// The queue and vectors are confined to this render thread. Workers only
		// mutate mailbox/accounting: keep the full OUTPUT_UPLOAD allocation and
		// permit charged across the unlocked call, then commit cursor/counters
		// under the lock. Every worker invariant observation sees a complete owner.
		lock.temp_unlock();
		ok = write_atlas(p_device, p_buffers, publication_ticket.node, offset, slice.bytes, payload + r.uploaded_bytes, false) == OK;
		lock.temp_relock();
		if (ok) {
			record_upload_slice(r, upload_started, slice.bytes);
			r.uploaded_bytes += slice.bytes;
			telemetry.uploaded_bytes_this_frame += slice.bytes;
			telemetry.uploaded_bytes_total += slice.bytes;
			progressed = true;
		}
	}
	bool final_slice = slice.is_final;
#ifdef TESTS_ENABLED
	if (ok && progressed && !final_slice && ledger->fault == TEST_FAULT_EARLY_FINAL_SLICE) {
		final_slice = true; // Deliberately publish a REAL incomplete payload.
		++ledger->faults_triggered;
	}
#endif
	if (ok && (!final_slice || metadata_bytes > upload_remaining())) { return progressed; }
	// Partial nodes remain LOADING: validate the full ticket on every slice,
	// then transition through UPLOADING only at the metadata-last boundary.
	if (!residency.begin_upload(publication_ticket)) { ready.remove_at(p_ready_index); return true; }
	if (ok) {
		lock.temp_unlock();
		ok = write_page_tables(p_device, p_buffers, publication_ticket, r.meta) == OK &&
				(!cfg.quantized || write_quant(p_device, p_buffers, publication_ticket.node, r.quant) == OK) &&
				write_meta(p_device, p_buffers, publication_ticket.node, r.meta, false, &publication_ticket) == OK;
		lock.temp_relock();
	}
	const bool finished = residency.finish_upload(publication_ticket, ok);
	ok = ok && finished;
	if (ok && (r.ticket.world_generation != world_generation || r.ticket.device_generation != device_generation ||
			r.ticket.request_generation != publication_ticket.request_generation ||
			(data->is_paged() && (r.source_instance_id != uint64_t(data->paged_source->get_instance_id()) ||
					r.content_generation != data->paged_source->get_info().content_generation)))) {
		// Count at successful metadata publication, independently of the rejection guards.
		MutexLock lock(ledger->mutex);
		++ledger->stale_generation_publications;
	}
	if (ok) { record_upload_completion(r); }
#ifdef TESTS_ENABLED
	// F10: opt-in and bounded; a full history counts the drop instead of growing.
	if (ok && ledger->observe_publications && uint32_t(ledger->publications.size()) >= ledger->publication_capacity) {
		++ledger->publications_dropped;
	} else if (ok && ledger->observe_publications) {
		TestPublication publication;
		publication.node = r.ticket.node;
		publication.source_instance_id = r.source_instance_id;
		publication.content_generation = r.content_generation;
		publication.world_generation = r.ticket.world_generation;
		publication.device_generation = r.ticket.device_generation;
		publication.request_generation = r.ticket.request_generation;
		publication.metadata_splat_count = ledger->control.cpu_upload_sink ? test_metadata[publication_ticket.node].splat_count : r.meta.splat_count;
		for (uint32_t w = r.test_first_write; w < uint32_t(ledger->writes.size()); ++w) {
			const TestWrite &write = ledger->writes[w];
			if (write.node == publication_ticket.node && !write.shadow) { publication.writes.push_back(write); }
		}
		ledger->publications.push_back(publication);
	}
#endif
	if (ok) {
		++telemetry.uploaded_this_frame;
		observe_upload_service(publication_ticket.node, p_ready_index);
	}
	ready.remove_at(p_ready_index);
	return true;
}

void HlodNodeStreamer::clear_evicted(RenderingDevice *p_device, const Buffers &p_buffers) {
	residency.take_evicted(evicted_scratch);
	const ChunkMetaGPU empty_meta = {};
	const ChunkQuantizationGPU empty_quant = {};
	for (uint32_t node : evicted_scratch) { pending_metadata_clears.push_back(node); }
	const uint64_t bytes = sizeof(ChunkMetaGPU) + (cfg.quantized ? sizeof(ChunkQuantizationGPU) : 0);
	while (!pending_metadata_clears.is_empty() && bytes <= upload_remaining() && upload_available(p_device)) {
		const uint32_t node = pending_metadata_clears[0];
		if (write_meta(p_device, p_buffers, node, empty_meta) != OK ||
				(cfg.quantized && write_quant(p_device, p_buffers, node, empty_quant) != OK)) {
			fail_commit(); return;
		}
		pending_metadata_clears.remove_at(0);
		++telemetry.evicted_this_frame;
	}
	// Pending clears block all run uploads and new evictions. Even if the CPU
	// allocator retires a run first, its reused payload cannot land before the
	// old metadata has been zeroed in the same device command stream.
}

void HlodNodeStreamer::update(RenderingDevice *p_device, const Buffers &p_buffers, const gs_hlod_runtime::DesiredRecord *p_desired,
		uint32_t p_desired_count, const gs_hlod_runtime::DrawRecord *p_drawn, uint32_t p_drawn_count, uint64_t p_owner) {
	if (!active) {
		return;
	}
	if (p_device && p_device->get_device_instance_id() != device_generation) {
		shutdown(); // Never submit old payloads to a different device's buffers.
		return;
	}
	if ((page_store || residency.is_edit_staged()) && !data->is_current()) {
		shutdown(); // The owner must install a fresh snapshot/bundle before work resumes.
		return;
	}
	telemetry.requested_this_frame = telemetry.uploaded_this_frame = telemetry.skipped_groups_this_frame = telemetry.evicted_this_frame = 0;
	telemetry.uploaded_bytes_this_frame = 0;
	frame_admission_refusing_gate = REFUSING_NONE;
	telemetry.oversized_wait_live = false;
	split_protection_and_demand(p_desired, p_desired_count, p_drawn, p_drawn_count, drawn_scratch, demand_scratch,
			&kept_scratch, &transition_scratch);
	const bool wants_content = !demand_scratch.is_empty() || !kept_scratch.is_empty(); // Not the booked records (#1654).
	telemetry.desired = 0;
	for (uint32_t node : demand_scratch) { if (residency.state(node) != NodeResidency::RESIDENT) { ++telemetry.desired; } }
	telemetry.drawn = p_drawn_count;
	// ADR A7a: every registered view, and every instance of the tree within one view, is an owner of this residency.
	uint64_t instance = 0;
	bool instance_seen = false;
	owner_instances_scratch.clear();
	auto observe_instance = [&](uint64_t key) {
		instance = key; instance_seen = true;
		for (uint64_t seen : owner_instances_scratch) { if (seen == key) { return; } }
		owner_instances_scratch.push_back(key);
	};
	for (uint32_t i = 0; i < p_desired_count; ++i) { observe_instance(p_desired[i].instance_key); }
	for (uint32_t i = 0; i < p_drawn_count; ++i) { observe_instance(p_drawn[i].instance_key); }
	const uint32_t instance_count = owner_instances_scratch.size();
	const bool multiple_owners = views.size() > 1 || instance_count > 1;
	// One instance: the owner is the view itself. Several: each instance of the view is its own owner.
	auto owner_key = [&](uint32_t p_instance) {
		return instance_count > 1 ? p_owner ^ (owner_instances_scratch[p_instance] * 0x9E3779B97F4A7C15ULL + 0x632BE59BD9B4E019ULL) : p_owner;
	};
	demand_instance_scratch.clear();
	if (instance_count > 1) {
		for (uint32_t i = 0; i < p_desired_count; ++i) {
			if (!p_desired[i].keep) { demand_instance_scratch.push_back(p_desired[i].instance_key); }
		}
	}
	if (multiple_owners) {
		// Shared owners keep the single-owner transition semantics, each with its own leases (NodeResidency::begin_owner).
		// The single-owner state served so far stays with its owner.
		if (residency.owner_count() == 0 && transition_owner_bound) { residency.adopt_single_owner(transition_owner); }
		transition_owner_bound = false;
#ifdef TESTS_ENABLED
		// FORCING control: the pre-A7a path released B's soft protection here, before edit allocation.
		if (residency.test_legacy_shared_owners()) { residency.release_transition_leases(); }
#endif
	} else {
		if (residency.owner_count() != 0 && residency.end_owners(p_owner)) {
			// Back to one owner: it keeps its own transition state; every other owner's leases and holds were dropped
			// without cancelling work. An owner the shared service never saw starts unbound, as after legacy service.
			transition_owner = p_owner;
			if (instance_seen) { transition_instance = instance; }
			transition_owner_bound = true;
		}
		if (transition_owner_bound && (transition_owner != p_owner || (instance_seen && transition_instance != instance))) {
			residency.withdraw_transitions(); cancel_withdrawn_jobs();
		}
		transition_owner = p_owner;
		if (instance_seen) { transition_instance = instance; }
		transition_owner_bound = true;
	}
	if (residency.is_edit_staged()) {
		// The replacement cut of a staged edit is ordinary demand (whole transitions, same admission), ahead of the view's.
		prefetch_scratch.clear();
		residency.edit_prefetch(prefetch_scratch);
		const uint32_t edit_count = prefetch_scratch.size();
		const uint32_t view_count = transition_scratch.size();
		transition_scratch.resize(edit_count + view_count);
		for (uint32_t i = view_count; i-- > 0;) { transition_scratch[edit_count + i] = transition_scratch[i]; }
		for (uint32_t i = 0; i < edit_count; ++i) {
			transition_scratch[i] = gs_hlod_runtime::TransitionGroup();
			transition_scratch[i].priority = std::numeric_limits<float>::infinity(); // Gates the edit's publication.
		}
		for (uint32_t i = 0; i < demand_scratch.size(); ++i) {
			prefetch_scratch.push_back(demand_scratch[i]);
		}
		demand_scratch = prefetch_scratch;
		if (instance_count > 1) {
			// The edit's prefetch is served by the update's first owner.
			const uint32_t instance_entries = demand_instance_scratch.size();
			demand_instance_scratch.resize(edit_count + instance_entries);
			for (uint32_t i = instance_entries; i-- > 0;) { demand_instance_scratch[edit_count + i] = demand_instance_scratch[i]; }
			for (uint32_t i = 0; i < edit_count; ++i) { demand_instance_scratch[i] = owner_instances_scratch[0]; }
		}
		// Keep view descriptors intact behind the edit's existing higher-priority prefetch ordering.
		telemetry.desired = 0;
		for (uint32_t node : demand_scratch) { if (residency.state(node) != NodeResidency::RESIDENT) { ++telemetry.desired; } }
		if (residency.edit_blocked()) {
			cancel_staged_edit();
			telemetry.edit_event = "blocked";
		}
	}
	// Service order (ADR 6.6): this frame's demand, highest priority first, decides what is requested (the per-frame
	// request cap applies after this sort) and the order of both queues below.
	if (!fifo_service) { prioritize_demand(); }
	stamp_demand_priority();
	telemetry.priority_measured = true;
	// Protection first (ADR 14.1): drawn versions and their ancestors cannot be evicted by this frame's requests.
	// Several owners: each owner protects (and holds, ADR A7a) its own drawn cut.
	const uint32_t owner_passes = multiple_owners ? MAX(instance_count, 1u) : 0u;
	if (!multiple_owners) {
		residency.protect_drawn(drawn_scratch.ptr(), drawn_scratch.size());
	} else {
		for (uint32_t o = 0; o < owner_passes; ++o) {
			if (!residency.begin_owner(owner_key(o))) { continue; } // Refused: counted; this owner admits nothing.
			if (instance_count <= 1) {
				residency.protect_drawn(drawn_scratch.ptr(), drawn_scratch.size());
				continue;
			}
			owner_drawn_scratch.clear();
			for (uint32_t i = 0; i < p_drawn_count; ++i) {
				if (p_drawn[i].instance_key == owner_instances_scratch[o]) { owner_drawn_scratch.push_back(p_drawn[i].node); }
			}
			for (uint32_t i = 0; i < p_desired_count; ++i) {
				if (p_desired[i].booked && p_desired[i].instance_key == owner_instances_scratch[o]) { owner_drawn_scratch.push_back(p_desired[i].node); }
			}
			residency.protect_drawn(owner_drawn_scratch.ptr(), owner_drawn_scratch.size());
		}
	}
	residency.observe_demand(demand_scratch.ptr(), demand_scratch.size()); // Victim classification only, before edit-era eviction too.
	tickets_scratch.clear();
	const bool draining_metadata = !pending_metadata_clears.is_empty();
	if (residency.is_edit_staged()) {
		// After the frame's protection is known: allocate (evicting if needed) the shadow runs of a waiting edit.
		LocalVector<NodeResidency::Ticket> shadow_tickets;
		if (!draining_metadata) { residency.advance_edit(shadow_tickets); }
		for (uint32_t i = 0; i < shadow_tickets.size(); ++i) {
			shadow_pending.push_back(shadow_tickets[i]);
		}
		if (residency.staged_edit_age_frames() > cfg.edit_timeout_frames) {
			cancel_staged_edit();
			++telemetry.edit_timeouts_total;
			telemetry.edit_event = "timeout";
		}
	}
	NodeResidency::RequestResult requested;
	if (draining_metadata) {
		// Metadata clears defer this update's requests.
	} else if (!multiple_owners || instance_count <= 1) {
		if (!multiple_owners || residency.begin_owner(owner_key(0))) {
			requested = residency.request(demand_scratch.ptr(), demand_scratch.size(), tickets_scratch, transition_scratch.ptr(), kept_scratch.ptr(), kept_scratch.size());
		}
	} else {
		// One reconciliation per instance owner, each over its own share of the (already prioritized) demand.
		for (uint32_t o = 0; o < owner_passes; ++o) {
			const uint64_t key = owner_instances_scratch[o];
			owner_demand_scratch.clear();
			owner_transition_scratch.clear();
			owner_kept_scratch.clear();
			for (uint32_t i = 0; i < demand_scratch.size(); ++i) {
				if (i < demand_instance_scratch.size() && demand_instance_scratch[i] == key) {
					owner_demand_scratch.push_back(demand_scratch[i]);
					if (i < transition_scratch.size()) { owner_transition_scratch.push_back(transition_scratch[i]); }
				}
			}
			for (uint32_t i = 0; i < p_desired_count; ++i) {
				if (p_desired[i].keep && !p_desired[i].booked && p_desired[i].instance_key == key) { owner_kept_scratch.push_back(p_desired[i].node); }
			}
			if (!residency.begin_owner(owner_key(o))) { continue; }
			const NodeResidency::RequestResult part = residency.request(owner_demand_scratch.ptr(), owner_demand_scratch.size(), tickets_scratch,
					owner_transition_scratch.size() == owner_demand_scratch.size() ? owner_transition_scratch.ptr() : nullptr,
					owner_kept_scratch.ptr(), owner_kept_scratch.size());
			requested.requested += part.requested;
			requested.satisfied += part.satisfied;
			requested.skipped_groups += part.skipped_groups;
			requested.evicted += part.evicted;
			requested.capped = requested.capped || part.capped;
			requested.blocked_groups += part.blocked_groups;
			requested.fragmented_groups += part.fragmented_groups;
			requested.pending_retire_groups += part.pending_retire_groups;
			requested.held_groups += part.held_groups;
		}
	}
	for (const auto &ticket : tickets_scratch) {
		pending.push_back(ticket);
		if (ticket.node < uint32_t(service.size())) { service.write[ticket.node].requested_frame = frame; }
	}
	telemetry.requested_this_frame = requested.requested;
	telemetry.skipped_groups_this_frame = requested.skipped_groups;
	telemetry.blocked_groups_this_frame = requested.blocked_groups;
	telemetry.fragmented_groups_this_frame = requested.fragmented_groups;
	cancel_withdrawn_jobs();
	// Metadata of nodes evicted by this request is cleared before any upload of this update: a node evicted and
	// requested again is not in the log (NodeResidency), and a payload that lands below is never zeroed after.
	clear_evicted(p_device, p_buffers);
	if (!active) { return; }
	if (!clear_released_tables(p_device, p_buffers)) { refresh_telemetry(); return; }
	// Ordinary upload_ready now resumes partial cursors itself, with whole-node
	// admission preserved for fitting nodes. An unfinished node does not enable
	// the edit scheduler or bypass ticket validation after cancellation.
	if (residency.is_edit_staged() || frame_edit_uploads) {
		// Drain before admission: transferred output returns capacity for the
		// next pending job in this update, so a transaction can exceed the window.
		drain_mailbox();
		prioritize_queues();
		upload_edit_ready(p_device, p_buffers);
		start_jobs();
	} else {
		drain_mailbox();
		prioritize_queues();
		upload_ready(p_device, p_buffers);
		// Completed output keeps its permit through upload/discard. Reuse the
		// capacity returned above for pending jobs in this update, not next frame.
		start_jobs();
	}
	const NodeResidency::Stats stats = residency.stats();
#ifdef TESTS_ENABLED
	{
		MutexLock lock(ledger->mutex);
		if (ledger->control.hold_uploads && (!ready.is_empty() || !shadow_ready.is_empty())) { ++ledger->upload_hold_frames; }
	}
#endif
	const bool nothing_moving = stats.loading + stats.uploading == 0 && pending.is_empty() && ready.is_empty();
	{
		// Per owner (one-route PR-5b): a light view's update must neither reset nor advance a render view's stall count.
		// The telemetry reports the count of the owner that updated last.
		OwnerStall *stall = nullptr;
		for (OwnerStall &entry : owner_stalls) {
			if (entry.owner == p_owner) { stall = &entry; }
		}
		if (!stall) {
			if (owner_stalls.size() >= 2 * gs_hlod_runtime::NodeResidency::MAX_OWNERS) { owner_stalls.clear(); }
			owner_stalls.push_back(OwnerStall{ p_owner, 0u });
			stall = &owner_stalls[owner_stalls.size() - 1];
		}
		stall->frames = (wants_content && nothing_moving && requested.requested == 0) ? stall->frames + 1 : 0;
		telemetry.stall_frames = stall->frames;
	}
	const RefusingGate previous_gate = telemetry.refusing_gate;
	telemetry.refusing_gate = REFUSING_NONE;
	if (!pending.is_empty() || !shadow_pending.is_empty()) {
		telemetry.refusing_gate = frame_admission_refusing_gate;
	} else if (!demand_scratch.is_empty()) {
		if (requested.skipped_groups != 0) { telemetry.refusing_gate = REFUSING_ALLOCATION; }
		else if (draining_metadata) { telemetry.refusing_gate = REFUSING_METADATA_CLEAR; }
		else if (requested.capped) { telemetry.refusing_gate = REFUSING_REQUEST_BUDGET; }
		else if (requested.blocked_groups != 0) { telemetry.refusing_gate = REFUSING_FAILED_DEPENDENCY; }
	}
	// A bundle may be updated more than once in a frame. Replace that frame's
	// observation rather than counting its views as separate frames.
	if (gate_counted_frame == frame) { --telemetry.gate_frames_total[previous_gate]; }
	++telemetry.gate_frames_total[telemetry.refusing_gate];
	gate_counted_frame = frame;
	telemetry.gate_measured = true;
	refresh_telemetry();
}

void HlodNodeStreamer::split_protection_and_demand(const gs_hlod_runtime::DesiredRecord *p_desired, uint32_t p_desired_count,
		const gs_hlod_runtime::DrawRecord *p_drawn, uint32_t p_drawn_count, LocalVector<uint32_t> &r_protected, LocalVector<uint32_t> &r_demand,
		LocalVector<uint32_t> *r_kept, LocalVector<gs_hlod_runtime::TransitionGroup> *r_groups) {
	r_protected.clear();
	r_demand.clear();
	if (r_kept) { r_kept->clear(); }
	if (r_groups) { r_groups->clear(); }
	for (uint32_t i = 0; i < p_drawn_count; ++i) {
		r_protected.push_back(p_drawn[i].node);
	}
	for (uint32_t i = 0; i < p_desired_count; ++i) {
		if (p_desired[i].booked) { r_protected.push_back(p_desired[i].node); } // #1654: booked by the current cut, like a drawn node.
		else if (p_desired[i].keep) { (r_kept ? *r_kept : r_protected).push_back(p_desired[i].node); }
		else {
			r_demand.push_back(p_desired[i].node);
			if (r_groups) { r_groups->push_back(p_desired[i].transition); }
		}
	}
}

uint64_t HlodNodeStreamer::transition_workspace_bytes() const {
	// Residency (owner slots included) plus every render-thread reconciliation scratch, the ADR A7a owner buffers too.
	return residency.transition_workspace_bytes() +
			(uint64_t(kept_scratch.get_capacity()) + demand_scratch.get_capacity() + prefetch_scratch.get_capacity() + drawn_scratch.get_capacity() +
					owner_demand_scratch.get_capacity() + owner_kept_scratch.get_capacity() + owner_drawn_scratch.get_capacity()) * sizeof(uint32_t) +
			(uint64_t(transition_scratch.get_capacity()) + owner_transition_scratch.get_capacity()) * sizeof(gs_hlod_runtime::TransitionGroup) +
			(uint64_t(demand_instance_scratch.get_capacity()) + owner_instances_scratch.get_capacity()) * sizeof(uint64_t);
}

uint64_t HlodNodeStreamer::admission_workspace_bytes(uint32_t p_incoming_views) const {
	// update(): more than one registered view makes every view an owner, each with its own slot (one instance per view).
	const uint32_t registered = views.size() + p_incoming_views;
	uint32_t owners = registered > 1 ? registered : 0u;
#ifdef TESTS_ENABLED
	// #1598 FORCING control, a runtime switch: the owner slots are charged only once update() made them, after the view
	// was admitted (as before #1598). The admission gate (test_hlod_page_store_streamer.cpp) must then turn red.
	if (OS::get_singleton() && OS::get_singleton()->get_environment("GODOTGS_TEST_HLOD_OWNER_RESERVE_AFTER_ADMISSION") == "1") {
		owners = 0;
	}
#endif
	const uint64_t current = transition_workspace_bytes();
	const uint64_t residency_now = residency.transition_workspace_bytes();
	const uint64_t residency_owned = residency.transition_workspace_bytes_for_owners(owners);
	if (current == UINT64_MAX || residency_now == UINT64_MAX || residency_owned == UINT64_MAX ||
			residency_owned - residency_now > UINT64_MAX - current) {
		return UINT64_MAX; // Cannot be represented: the admission refuses (ViewSet treats it as over budget).
	}
	return current + (residency_owned - residency_now);
}

void HlodNodeStreamer::capture_placement_reserve(const gs_hlod_runtime::CutHistory::Result &p_cut) {
	telemetry.placement_reserve_state = active && p_cut.status != gs_hlod_runtime::CutHistory::INVALID ?
			p_cut.placement_reserve_state : gs_hlod_runtime::CutHistory::RESERVE_ABSENT;
	telemetry.placement_reserve_measured = telemetry.placement_reserve_state == gs_hlod_runtime::CutHistory::RESERVE_MEASURED;
	telemetry.placement_reserve_pages = telemetry.placement_reserve_measured ? p_cut.placement_reserve_pages : 0;
}

void HlodNodeStreamer::refresh_telemetry() {
	const NodeResidency::Stats s = residency.stats();
	telemetry.transitions_measured = active && s.transitions_measured;
	telemetry.protected_sibling_nodes = s.protected_sibling_nodes;
	telemetry.abandoned_transitions_total = s.abandoned_transitions_total;
	telemetry.abandoned_transitions_this_frame = s.abandoned_transitions_this_frame;
	telemetry.transition_state = active ? s.transition_state : NodeResidency::TRANSITIONS_ABSENT;
	telemetry.owners = s.owners;
	telemetry.owner_starve_streak_max = s.owner_starve_streak_max;
	telemetry.owner_starved_passes_total = s.owner_starved_passes_total;
	telemetry.owner_refused_total = s.owner_refused_total;
	telemetry.owners_expired_total = s.owners_expired_total;
	telemetry.evicted_owner_drawn_total = s.evicted_owner_drawn_total;
	telemetry.resident = s.resident;
	telemetry.edit_staged = s.edit_staged;
	telemetry.edit_waiting_for_space = s.edit_waiting_for_space;
	telemetry.edit_shadow_ready = shadow_ready.size();
	telemetry.edit_shadow_transferred = shadow_transferred.size();
	telemetry.edits_cancelled_total = s.edits_cancelled_total;
	telemetry.edits_rejected_total = s.edits_rejected_total;
	telemetry.stale_nodes = s.stale_nodes;
	telemetry.loading = s.loading + s.uploading;
	telemetry.failed = s.failed;
	telemetry.permanently_failed = s.permanently_failed;
	telemetry.retry_later_waiting = s.retry_later_waiting;
	telemetry.pages_resident = s.pages_resident;
	telemetry.pages_in_flight = s.pages_in_flight;
	telemetry.pages_retiring = s.pages_retiring;
	telemetry.late_dropped_total = s.late_dropped_total;
	telemetry.late_dropped_cancelled_total = s.late_dropped_cancelled_total;
	telemetry.cancelled_total = s.cancelled_total;
	telemetry.evicted_total = s.evicted_total;
	telemetry.failed_total = s.failed_total;
	telemetry.failed_permanent_total = s.failed_permanent_total;
	telemetry.failed_retry_later_total = s.failed_retry_later_total;
	telemetry.nodes_failed_permanently_total = s.nodes_failed_permanently_total;
	telemetry.retry_later_exhausted_total = s.retry_later_exhausted_total;
	telemetry.last_permanent_failure_node = s.last_permanent_failure_node;
	if (s.nodes_failed_permanently_total > 0 && !permanent_failure_reported) {
		// MF-5: the parent stays drawn, so without this the world just looks coarse forever. One warning per world
		// load (WARN_PRINT_ONCE would be once per process); the counts stay queryable in get_render_stats().
		permanent_failure_reported = true;
		WARN_PRINT(vformat("HLOD streaming: node %d permanently failed to load (%s) and will not be retried until the world "
						   "is reloaded; its parent stays drawn at coarser detail. See get_render_stats() "
						   "hlod_stream_permanently_failed_nodes and hlod_stream_nodes_failed_permanently_total.",
				int64_t(s.last_permanent_failure_node),
				s.last_permanent_failure_retry_exhausted ? "a transient error such as out-of-memory or busy IO did not clear" :
														   "read, validation or upload failed repeatedly"));
	}
	telemetry.skipped_groups_total = s.skipped_groups_total;
	telemetry.held_groups_total = s.held_groups_total;
	telemetry.pressure_measured = s.pressure_measured;
	telemetry.pages_free = s.pages_free;
	telemetry.largest_free_run = s.largest_free_run;
	telemetry.allocation_refused_total = s.allocation_refused_total;
	telemetry.allocation_no_contiguous_run_total = s.allocation_no_contiguous_run_total;
	telemetry.allocation_protected_capacity_total = s.allocation_protected_capacity_total;
	telemetry.allocation_over_page_budget_total = s.allocation_over_page_budget_total;
	telemetry.allocation_pending_retire_total = s.allocation_pending_retire_total;
	telemetry.allocation_eviction_limit_total = s.allocation_eviction_limit_total;
	telemetry.allocation_other_total = s.allocation_other_total;
	telemetry.evicted_in_cut_total = s.evicted_in_cut_total;
	telemetry.evicted_in_transition_total = s.evicted_in_transition_total;
	telemetry.evicted_neither_total = s.evicted_neither_total;
	telemetry.eviction_events_dropped_total = s.eviction_events_dropped_total;
	// More than a ring's worth of evictions in one frame is explicitly lossy.
	// The cumulative sequence also lets the probe detect any unsampled frames.
	const uint64_t frame_evictions = s.evicted_total - frame_eviction_start_total;
	const uint64_t truncated = frame_evictions > NodeResidency::EVICTION_EVENT_CAPACITY ?
			frame_evictions - NodeResidency::EVICTION_EVENT_CAPACITY : 0;
	telemetry.eviction_events_truncated_total += truncated - frame_eviction_truncated;
	frame_eviction_truncated = truncated;
	telemetry.pending_count = pending.size() + shadow_pending.size();
	telemetry.ready_count = ready.size() + shadow_ready.size();
	if (ledger.is_valid()) {
		MutexLock lock(ledger->mutex);
		telemetry.live_reservations = ledger->live;
		telemetry.oversized_reservation_bytes = ledger->oversized;
		telemetry.oversized_latch = ledger->oversized != 0;
	}
	uint64_t ready_bytes = 0;
	for (uint32_t i = 0; i < ready.size(); ++i) {
		ready_bytes += uint64_t(ready[i].raw.size()) * sizeof(PackedGaussian) + uint64_t(ready[i].quantized.size()) * sizeof(PackedGaussianQuantized);
	}
	telemetry.payload_ready_bytes_peak = MAX(telemetry.payload_ready_bytes_peak, ready_bytes);
	if (read_stats.is_valid()) {
		telemetry.payload_reads_total = read_stats->reads.load();
		telemetry.payload_bytes_read_total = read_stats->bytes.load();
		telemetry.payload_read_failures_total = read_stats->failures.load();
		telemetry.payload_reads_in_flight = read_stats->in_flight.load();
		telemetry.payload_in_flight_bytes_peak = read_stats->in_flight_bytes_peak.load();
		telemetry.payload_largest_read_bytes = read_stats->largest.load();
	}
}
