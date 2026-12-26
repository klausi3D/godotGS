#ifndef GS_DEVICE_VRAM_LEDGER_H
#define GS_DEVICE_VRAM_LEDGER_H

// The one device VRAM ledger (ADR adr-beyond-vram-worlds.md D-11, BV-11). It owns the GS share of the device heap, the
// atlas limit derived from it, the device-wide byte measurement the HLOD route is admitted against, and the split of
// that measurement by category. Everything else reports through it. The class is pure (no RenderingDevice, no project
// settings) so that the admission math is testable on the host; renderer/resident_instance_contract_publisher.cpp feeds it.
//
// How bytes are counted, so that nothing is counted twice:
//  - observe_device_bytes() is the measured device-wide upper bound (every RD buffer plus the tracked textures). It is
//    the admission basis. The categories only EXPLAIN it: report() replaces a category's live bytes, it never adds, and
//    live bytes are never summed on top of the measurement. What no category explains is `unattributed_bytes`.
//  - Without a measurement (nothing observed yet) the sum of the live categories is the basis.
//  - reserve() pre-flights bytes that are not allocated yet. It replaces the category's own reservation. The caller
//    releases it once the allocation exists or failed, and the next measurement carries the allocated bytes. While the
//    old allocation of a resize is still alive it stays in the measurement, so a reservation of the whole new size
//    pre-flights old + new (I-6).
//
// D-11: enforced on the HLOD route, report-only on the chunk route until Step C. CHUNK_POOL never refuses; going over the
// limit there only counts report_only_overruns. The engine and driver reserves are the rest of the heap (1 - 0.60): the
// repo has no measurement that splits them, so they are published as one number.
//
// Threads: the render thread is the only writer (I-11). The fields are relaxed atomics so that the diagnostics may read a
// snapshot from any thread; a snapshot is therefore per-field, not a consistent cut of one frame.

#include "hlod_route_clock.h"

#include <atomic>
#include <cstdint>

class DeviceVramLedger {
public:
	enum Category : uint8_t {
		POOL = 0, // The world's atlas in the HLOD bundles (streamed pool or whole tree).
		SORT, // The shared sort keys and indices, with the sorter's internal buffers.
		OVERLAP, // The tile overlap sort storage, with the tile grid's buffers.
		VIEW, // Per-visible and per-view buffers of the HLOD bundles (refs, draw records, rows, metadata).
		HLOD_SCRATCH, // Projection, subpixel history and visibility, SH colour cache.
		TARGET_TEXTURES, // Tile and compositor textures.
		OBJECT_ATLAS, // The resident object atlas.
		INSTANCE_REGION, // The node instances' region at the HLOD atlas tail.
		SHADOW_CASTER, // The shadow caster's own buffers.
		CHUNK_POOL, // The chunk route's streaming footprint. Report-only (D-11).
		CATEGORY_COUNT,
	};

	// The GS-owned share of the device heap (D-11). The remainder is the engine and driver reserve:
	// get_device_memory_budget() is the device heap, not net of anything.
	static constexpr double kGsDeviceShare = 0.60;
	// Below this floor a reported device heap is treated as unknown: a degenerate small-positive value would otherwise
	// clamp every budget to nonsense.
	static constexpr uint64_t kMinTrustedDeviceBytes = uint64_t(256) * 1024 * 1024;
	// Absolute single-upload staging ceiling of the resident atlas; a budget only ever tightens beneath it. It bounds the
	// resident route and the whole-tree HLOD bundle (one-shot uploads). A STREAMED HLOD atlas is not bound by it: it
	// uploads page runs under the per-frame byte cap (ADR adr-beyond-vram-worlds.md D-3, BV-17); see streamed_atlas_limit_for_device.
	static constexpr uint64_t kResidentStagingCeilingBytes = uint64_t(2) * 1024 * 1024 * 1024;
	// The byte ceiling of one storage buffer: every HLOD bundle buffer is created with a 32-bit size (hlod_create_buffer).
	// The device's own binding limit can be lower; see binding_limit_for_device. The shaders bound the atlas with the host's
	// record count (InstanceDepthParamsGPU::atlas_info, ShadowCasterPushConstant::atlas), never with gaussians.length(): on
	// the RTX 3090 (Windows, Vulkan) the array length of an atlas binding above 2^31 bytes is wrong, and a streamed atlas of
	// 2,148,450,304 B drew nothing (ADR K8, BV-17).
	static constexpr uint64_t kMaxAtlasBufferBytes = UINT32_MAX;

	// The largest storage buffer the GS may create and bind whole (Codex F7, ADR BV-33): the device's storage-buffer binding
	// range (RenderingDevice::LIMIT_MAX_STORAGE_BUFFER_RANGE; Vulkan maxStorageBufferRange, which the RTX 3090 reports as
	// 4294967295), never above the 32-bit creation size. A device reporting 0 can bind nothing: every binding is refused.
	static uint64_t binding_limit_for_device(uint64_t p_storage_buffer_range) {
		return p_storage_buffer_range < kMaxAtlasBufferBytes ? p_storage_buffer_range : kMaxAtlasBufferBytes;
	}
	// Whether one storage buffer of `p_bytes` can be created and bound whole under `p_binding_limit`.
	static bool binding_fits(uint64_t p_bytes, uint64_t p_binding_limit) { return p_bytes <= p_binding_limit; }

	// What bounds the atlas of a streamed HLOD world. Published as hlod_stream_atlas_limit_bound.
	enum class StreamedAtlasBound : uint8_t {
		NONE = 0, // No streamed bundle.
		LEDGER_SHARE, // The GS ledger limit minus the route's frame reserve: the default on a trusted heap.
		UNKNOWN_HEAP, // Unknown or untrusted heap: the staging ceiling, as before (fail closed).
		OVERRIDE, // resident/atlas_vram_budget_override_mb, in either direction.
		BUFFER_LIMIT, // Clamped to one bindable storage buffer (max_buffer_bytes(), at most kMaxAtlasBufferBytes).
		NO_LEDGER_SHARE, // The frame reserve alone fills the ledger limit: no page is admissible, the publication refuses.
	};
	static const char *streamed_atlas_bound_name(StreamedAtlasBound p_bound) {
		switch (p_bound) {
			case StreamedAtlasBound::NONE: return "none";
			case StreamedAtlasBound::LEDGER_SHARE: return "ledger_share";
			case StreamedAtlasBound::UNKNOWN_HEAP: return "unknown_heap_staging_ceiling";
			case StreamedAtlasBound::OVERRIDE: return "override";
			case StreamedAtlasBound::BUFFER_LIMIT: return "buffer_limit";
			case StreamedAtlasBound::NO_LEDGER_SHARE: return "no_ledger_share";
		}
		return "invalid";
	}
	struct StreamedAtlasLimit {
		uint64_t bytes = 0;
		StreamedAtlasBound bound = StreamedAtlasBound::NONE;
	};

	// Byte cap of the atlas of a STREAMED HLOD world (BV-17), a share of the GS ledger limit:
	//  - The engine and the driver keep the 1 - kGsDeviceShare reserve outside the ledger (D-11).
	//  - Inside the ledger, `p_frame_reserve_bytes` is what the route's frame buffers can claim next to the pool: the overlap
	//    storage at its configured cap and the sort at the route's capacity (the publisher derives it from the same charges
	//    the ledger admits them with). The pool gets the rest. Per-record frame scratch (SH colour cache, subpixel history)
	//    and the live bytes stay with the page budget's ledger term (ResidentAtlasBudget::hlod_stream_page_budget).
	//  - An unknown or untrusted heap keeps the staging ceiling (fail closed, as before).
	//  - override_mb > 0 pins the cap in either direction; the page budget's ledger term still bounds the pool.
	//  - Never above one storage buffer (`p_max_buffer_bytes`).
	// The result depends only on the heap, the settings and the reserve, so a prepared bundle sees the same value.
	static StreamedAtlasLimit streamed_atlas_limit_for_device(uint64_t p_device_heap_bytes, uint64_t p_ledger_limit_bytes,
			uint32_t p_override_mb, uint64_t p_frame_reserve_bytes, uint64_t p_max_buffer_bytes = kMaxAtlasBufferBytes,
			uint64_t p_staging_ceiling_bytes = kResidentStagingCeilingBytes, uint64_t p_min_trusted_bytes = kMinTrustedDeviceBytes) {
		StreamedAtlasLimit out;
		if (p_override_mb > 0) {
			out = { uint64_t(p_override_mb) * 1024u * 1024u, StreamedAtlasBound::OVERRIDE };
		} else if (p_device_heap_bytes >= p_min_trusted_bytes) {
			if (p_ledger_limit_bytes <= p_frame_reserve_bytes) { return { 0, StreamedAtlasBound::NO_LEDGER_SHARE }; }
			out = { p_ledger_limit_bytes - p_frame_reserve_bytes, StreamedAtlasBound::LEDGER_SHARE };
		} else {
			out = { p_staging_ceiling_bytes, StreamedAtlasBound::UNKNOWN_HEAP };
		}
		if (out.bytes > p_max_buffer_bytes) { out = { p_max_buffer_bytes, StreamedAtlasBound::BUFFER_LIMIT }; }
		return out;
	}

	// Byte cap of a packed resident atlas.
	//  - An unknown or untrusted heap keeps the staging ceiling (do-no-harm on UMA/iGPU/software/non-Vulkan).
	//  - override_mb > 0 pins an explicit cap (low-end clamp + on-capable-GPU validation).
	// The 0.60 term only binds below ~3.3 GB of device VRAM; above that the staging ceiling dominates.
	static uint64_t atlas_limit_for_device(uint64_t p_device_bytes, uint32_t p_override_mb,
			uint64_t p_staging_ceiling_bytes = kResidentStagingCeilingBytes, double p_share = kGsDeviceShare,
			uint64_t p_min_trusted_bytes = kMinTrustedDeviceBytes) {
		uint64_t cap = p_staging_ceiling_bytes;
		if (p_device_bytes >= p_min_trusted_bytes) {
			const uint64_t share_cap = uint64_t(double(p_device_bytes) * p_share);
			cap = share_cap < cap ? share_cap : cap;
		}
		if (p_override_mb > 0) {
			const uint64_t override_bytes = uint64_t(p_override_mb) * 1024u * 1024u;
			cap = override_bytes < cap ? override_bytes : cap;
		}
		return cap;
	}

	// The GS limit. It holds the canonical route's own sort, tile and atlas buffers too, so it cannot be bounded by the
	// HLOD-owned byte cap; that cap bounds the HLOD bundle on its own. An unknown or untrusted heap size keeps the fixed
	// cap (fail closed).
	static uint64_t gs_limit_for_device(uint64_t p_device_bytes, uint64_t p_fixed_cap_bytes, double p_share = kGsDeviceShare,
			uint64_t p_min_trusted_bytes = kMinTrustedDeviceBytes) {
		if (p_device_bytes >= p_min_trusted_bytes) {
			return uint64_t(double(p_device_bytes) * p_share);
		}
		if (p_device_bytes == 0) { return p_fixed_cap_bytes; }
		return p_device_bytes < p_fixed_cap_bytes ? p_device_bytes : p_fixed_cap_bytes;
	}

	static const char *category_name(Category p_category) {
		static const char *names[CATEGORY_COUNT] = { "pool", "sort", "overlap", "view", "hlod_scratch", "target_textures",
			"object_atlas", "instance_region", "shadow_caster", "chunk_pool" };
		return p_category < CATEGORY_COUNT ? names[p_category] : "invalid";
	}
	static bool is_enforced(Category p_category) { return p_category != CHUNK_POOL; }

	struct Snapshot {
		uint64_t device_heap_bytes = 0;
		uint64_t limit_bytes = 0; // The GS share (or the fallback cap on an unknown heap, or a test clamp).
		uint64_t engine_driver_reserve_bytes = 0; // device_heap_bytes - limit_bytes.
		uint64_t max_buffer_bytes = 0; // The largest bindable storage buffer (binding_limit_for_device).
		bool device_observed = false;
		uint64_t device_bytes = 0; // The latest measurement.
		uint64_t admitted_device_bytes = 0; // The measurement of the last admitted HLOD frame.
		uint64_t attributed_bytes = 0; // Sum of live[].
		uint64_t unattributed_bytes = 0; // device_bytes the categories do not explain.
		uint64_t pending_bytes = 0; // Sum of pending[].
		uint64_t headroom_bytes = 0;
		uint64_t live[CATEGORY_COUNT] = {};
		uint64_t pending[CATEGORY_COUNT] = {};
		uint64_t refused_reservations = 0;
		uint64_t report_only_overruns = 0;
	};

	// Releases its reservation when it goes out of scope, so that no failure path can leak one.
	class ScopedReservation {
		DeviceVramLedger &ledger;
		Category category;
		bool held = false;

	public:
		ScopedReservation(DeviceVramLedger &p_ledger, Category p_category) :
				ledger(p_ledger), category(p_category) {}
		ScopedReservation(const ScopedReservation &) = delete;
		ScopedReservation &operator=(const ScopedReservation &) = delete;
		~ScopedReservation() {
			if (held) { ledger.release(category); }
		}
		bool acquire(uint64_t p_bytes) {
			const bool ok = ledger.reserve(category, p_bytes);
			held = held || ok;
			return ok;
		}
		// Releases early (PR-11a-3b-2: before the emergency brake prices an objects-only candidate in the same category).
		void release() {
			if (held) {
				ledger.release(category);
				held = false;
			}
		}
	};

	// `p_limit_clamp` != 0 lowers the limit (the test hook of the HLOD frame route). `p_storage_buffer_range` is the
	// device's storage-buffer binding range (binding_limit_for_device); the publisher passes the queried value.
	void configure(uint64_t p_device_heap_bytes, uint64_t p_fixed_cap_bytes, uint64_t p_limit_clamp = 0,
			uint64_t p_storage_buffer_range = kMaxAtlasBufferBytes) {
		uint64_t limit = gs_limit_for_device(p_device_heap_bytes, p_fixed_cap_bytes);
		if (p_limit_clamp != 0 && p_limit_clamp < limit) { limit = p_limit_clamp; }
		device_heap_bytes.store(p_device_heap_bytes, std::memory_order_relaxed);
		limit_bytes.store(limit, std::memory_order_relaxed);
		max_binding_bytes.store(binding_limit_for_device(p_storage_buffer_range), std::memory_order_relaxed);
		configured.store(true, std::memory_order_relaxed);
	}
	uint64_t limit() const { return limit_bytes.load(std::memory_order_relaxed); }
	// The largest storage buffer that may be created and bound whole on the configured device.
	uint64_t max_buffer_bytes() const { return max_binding_bytes.load(std::memory_order_relaxed); }
	// The atlas limit of the configured heap, never above one bindable storage buffer. The override setting is read by the
	// caller; this class reads no settings.
	uint64_t atlas_limit(uint32_t p_override_mb) const {
		const uint64_t cap = atlas_limit_for_device(device_heap_bytes.load(std::memory_order_relaxed), p_override_mb);
		const uint64_t binding = max_buffer_bytes();
		return cap < binding ? cap : binding;
	}
	void observe_device_bytes(uint64_t p_bytes) {
		device_bytes.store(p_bytes, std::memory_order_relaxed);
		device_observed.store(true, std::memory_order_relaxed);
	}
	// A measurement an HLOD frame was admitted with; published as hlod_owned_byte_upper_bound.
	void admit_device_bytes(uint64_t p_bytes) {
		observe_device_bytes(p_bytes);
		admitted_device_bytes.store(p_bytes, std::memory_order_relaxed);
	}

	// The bytes the category holds now. Replaces the previous report: the same memory reported again is counted once.
	void report(Category p_category, uint64_t p_bytes) {
		live[p_category].store(p_bytes, std::memory_order_relaxed);
		if (!is_enforced(p_category) && configured.load(std::memory_order_relaxed) && _used() > limit()) {
			report_only_overruns.fetch_add(1, std::memory_order_relaxed);
		}
	}

	// The HLOD bundles were released: their categories explain nothing any more. The chunk route keeps its own report.
	void clear_hlod_reports() {
		for (uint32_t i = 0; i < CATEGORY_COUNT; ++i) {
			if (is_enforced(Category(i))) { live[i].store(0, std::memory_order_relaxed); }
		}
	}

	// Pre-flight `p_bytes` not yet allocated. Replaces the category's own reservation, so a retry never stacks. True when
	// it fits next to the measurement and the other categories' reservations. A refused reservation changes nothing but
	// the refusal counter. An unconfigured ledger has limit 0 and refuses (fail closed). A report-only category always
	// succeeds and counts the overrun.
	bool reserve(Category p_category, uint64_t p_bytes) {
		const uint64_t used = _saturating_add(_basis(), _pending_total(p_category));
		const uint64_t max_bytes = limit();
		const bool fits = used <= max_bytes && p_bytes <= max_bytes - used;
		if (!fits && is_enforced(p_category)) {
			refused_reservations.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		if (!fits && configured.load(std::memory_order_relaxed)) {
			report_only_overruns.fetch_add(1, std::memory_order_relaxed);
		}
		pending[p_category].store(p_bytes, std::memory_order_relaxed);
		return true;
	}
	void release(Category p_category) { pending[p_category].store(0, std::memory_order_relaxed); }

	// What can still be reserved. 0 when the limit is already exceeded.
	uint64_t headroom() const {
		const uint64_t used = _used();
		const uint64_t max_bytes = limit();
		return used < max_bytes ? max_bytes - used : 0;
	}

	Snapshot snapshot() const {
		Snapshot out;
		out.device_heap_bytes = device_heap_bytes.load(std::memory_order_relaxed);
		out.limit_bytes = limit();
		out.engine_driver_reserve_bytes = out.device_heap_bytes > out.limit_bytes ? out.device_heap_bytes - out.limit_bytes : 0;
		out.max_buffer_bytes = max_buffer_bytes();
		out.device_observed = device_observed.load(std::memory_order_relaxed);
		out.device_bytes = device_bytes.load(std::memory_order_relaxed);
		out.admitted_device_bytes = admitted_device_bytes.load(std::memory_order_relaxed);
		for (uint32_t i = 0; i < CATEGORY_COUNT; ++i) {
			out.live[i] = live[i].load(std::memory_order_relaxed);
			out.pending[i] = pending[i].load(std::memory_order_relaxed);
			out.attributed_bytes = _saturating_add(out.attributed_bytes, out.live[i]);
			out.pending_bytes = _saturating_add(out.pending_bytes, out.pending[i]);
		}
		out.unattributed_bytes = out.device_bytes > out.attributed_bytes ? out.device_bytes - out.attributed_bytes : 0;
		out.headroom_bytes = headroom();
		out.refused_reservations = refused_reservations.load(std::memory_order_relaxed);
		out.report_only_overruns = report_only_overruns.load(std::memory_order_relaxed);
		return out;
	}

private:
	static uint64_t _saturating_add(uint64_t p_a, uint64_t p_b) { return p_b > UINT64_MAX - p_a ? UINT64_MAX : p_a + p_b; }

	uint64_t _basis() const {
		if (device_observed.load(std::memory_order_relaxed)) { return device_bytes.load(std::memory_order_relaxed); }
		uint64_t sum = 0;
		for (uint32_t i = 0; i < CATEGORY_COUNT; ++i) {
			sum = _saturating_add(sum, live[i].load(std::memory_order_relaxed));
		}
		return sum;
	}
	uint64_t _pending_total(int p_except = -1) const {
		uint64_t sum = 0;
		for (int i = 0; i < CATEGORY_COUNT; ++i) {
			if (i != p_except) { sum = _saturating_add(sum, pending[i].load(std::memory_order_relaxed)); }
		}
		return sum;
	}
	uint64_t _used() const { return _saturating_add(_basis(), _pending_total()); }

	std::atomic<uint64_t> device_heap_bytes{ 0 };
	std::atomic<uint64_t> limit_bytes{ 0 };
	std::atomic<uint64_t> max_binding_bytes{ kMaxAtlasBufferBytes };
	std::atomic<bool> configured{ false };
	std::atomic<bool> device_observed{ false };
	std::atomic<uint64_t> device_bytes{ 0 };
	std::atomic<uint64_t> admitted_device_bytes{ 0 };
	std::atomic<uint64_t> live[CATEGORY_COUNT] = {};
	std::atomic<uint64_t> pending[CATEGORY_COUNT] = {};
	std::atomic<uint64_t> refused_reservations{ 0 };
	std::atomic<uint64_t> report_only_overruns{ 0 };
};

// PR-11a-3c3 (docs/architecture/adr-one-route-many-producers.md section 13.2, plan section 4, K2): the bytes the HLOD route
// itself owns, the admission basis of the route budget G. The device-wide measurement above (DeviceVramLedger) holds foreign
// Godot buffers too; it stays as the guard against the device limit L, never as the basis of G.
//
// Each source is one owner of route resources (the bundles, the sort, the tile grid and overlap storage, the frame scratch,
// the targets, the compositor scratch, the shadow caster, the textures of the transparent order). An observation reports its live bytes and, where the owner counts
// them, the bytes it freed so far (monotonic). Freed bytes are not gone: RenderingDevice destroys a freed resource only when
// the frame slot that freed it comes round again (rendering_device.cpp, _free_pending_resources at the slot's begin), so the
// route still holds them for get_frame_delay() frames. They retire with the RenderingDevice's own frame index
// (get_captured_timestamps_frame(), the engine frame the current slot began with) and expire once that index has advanced by
// the frame delay. The route's total is live + retiring; its peak is sampled after every observation.
//
// What an observation counts as freed: the larger of the owner's own freed counter and the drop of its live bytes. A
// reallocation of equal size between two observations is only seen through the owner's counter, so owners that reallocate
// (bundle, sort, overlap storage) count. An index that does not advance (a harness that draws without the engine's frame
// counter) never expires anything: the ledger then over-counts, it never under-counts.
//
// Threads: the render thread is the only writer. Pure: no RenderingDevice, so the retire predicate is a CPU doctest.
class RouteOwnedLedger {
public:
	enum Source : uint8_t {
		BUNDLE = 0, // The HLOD bundles: atlas, page tables, region, rows, refs, draw records (hlod_create_buffer).
		SORT, // The shared sort keys and indices and the sorter's internals (GPUSortingPipeline).
		TILE_BUFFERS, // The tile grid's buffers and the overlap sort storage (TileGlobalSortResources).
		HLOD_SCRATCH, // Projection, subpixel history and visibility, SH colour cache.
		TARGET_TEXTURES, // The tile renderer's HLOD textures (its texture ledger).
		COMPOSITOR, // The output compositor's HLOD scratch, with the older sizes its pool keeps.
		SHADOW_CASTER, // The splat shadow caster's own buffers.
		TRANSPARENT_ORDER, // The textures that sort the splats against transparent objects (#1859), of all views.
		SOURCE_COUNT,
	};
	static const char *source_name(Source p_source) {
		static const char *names[SOURCE_COUNT] = { "bundle", "sort", "tile_buffers", "hlod_scratch", "target_textures", "compositor",
			"shadow_caster", "transparent_order" };
		return p_source < SOURCE_COUNT ? names[p_source] : "invalid";
	}
	// Retire entries are merged per frame index; more distinct indices than this fold into the newest (conservative: an older
	// free stamped later expires later).
	static constexpr uint32_t kMaxRetireEntries = 16;

	// The retire predicate (plan B11): a resource freed while the RenderingDevice's frame index was `p_stamp` is destroyed
	// when its slot begins again, which is the case once the index has advanced by the frame delay.
	using DeviceFrame = gs_hlod_route_clock::DeviceFrame; // The only clock this ledger takes (hlod_route_clock.h).
	static bool retire_expired(DeviceFrame p_stamp, DeviceFrame p_now, uint32_t p_frame_delay) {
		return p_now >= p_stamp && p_now.since(p_stamp) >= uint64_t(p_frame_delay);
	}

	// One owner's state now. p_freed_total is the owner's cumulative freed bytes (0 for an owner that does not count them);
	// a value below the last one is a reset of that counter (an owner recreated), never a negative free.
	void observe(Source p_source, uint64_t p_live, uint64_t p_freed_total, DeviceFrame p_frame_index) {
		if (p_source >= SOURCE_COUNT) { return; }
		SourceState &s = sources[p_source];
		uint64_t freed = 0;
		if (s.observed && p_freed_total >= s.freed_total) { freed = p_freed_total - s.freed_total; }
		if (s.observed && s.live > p_live && s.live - p_live > freed) { freed = s.live - p_live; }
		s.live = p_live;
		s.freed_total = p_freed_total;
		s.observed = true;
		if (p_live > s.peak_live) { s.peak_live = p_live; }
		if (freed != 0) {
			s.freed_bytes = _sat_add(s.freed_bytes, freed);
			_retire(p_source, freed, p_frame_index);
		}
	}
	// Retires bytes no source reports any more (a whole owner released at once, e.g. at a device change): no source names them.
	void retire_bytes(uint64_t p_bytes, DeviceFrame p_frame_index) {
		if (p_bytes != 0) { _retire(SOURCE_COUNT, p_bytes, p_frame_index); }
	}
	void expire(DeviceFrame p_frame_index, uint32_t p_frame_delay) {
		uint32_t kept = 0;
		for (uint32_t i = 0; i < retire_count; ++i) {
			if (!retire_expired(retire[i].stamp, p_frame_index, p_frame_delay)) { retire[kept++] = retire[i]; }
		}
		retire_count = kept;
	}
	uint64_t live_bytes() const {
		uint64_t sum = 0;
		for (uint32_t i = 0; i < SOURCE_COUNT; ++i) { sum = _sat_add(sum, sources[i].live); }
		return sum;
	}
	uint64_t live_bytes(Source p_source) const { return p_source < SOURCE_COUNT ? sources[p_source].live : 0u; }
	// The most one source held live since the last reset_peak() (per-term evidence for the frame class F, PR-11a-3c3).
	uint64_t peak_live_bytes(Source p_source) const { return p_source < SOURCE_COUNT ? sources[p_source].peak_live : 0u; }
	uint64_t retiring_bytes() const {
		uint64_t sum = 0;
		for (uint32_t i = 0; i <= SOURCE_COUNT; ++i) { sum = _sat_add(sum, retiring_bytes(Source(i))); }
		return sum;
	}
	// The share of retiring_bytes() one source freed (#1709); SOURCE_COUNT: the bytes retire_bytes() took, which no source names.
	uint64_t retiring_bytes(Source p_source) const {
		uint64_t sum = 0;
		if (p_source <= SOURCE_COUNT) {
			for (uint32_t i = 0; i < retire_count; ++i) { sum = _sat_add(sum, retire[i].bytes[p_source]); }
		}
		return sum;
	}
	// Every byte one source freed since the device was set (monotonic, never expires). A reader that samples less often than
	// the retire window still sees the free: it compares two samples of this.
	uint64_t freed_bytes(Source p_source) const { return p_source < SOURCE_COUNT ? sources[p_source].freed_bytes : 0u; }
	uint64_t total() const { return _sat_add(live_bytes(), retiring_bytes()); }

	// Samples the peak after an observation. p_device_bytes is the device-wide measurement of the same moment (0 when not
	// measured): what it holds beyond the route's own bytes is foreign and reported next to the peak, never charged to G.
	void sample(uint64_t p_device_bytes) {
		const uint64_t now = total();
		++samples;
		if (now >= peak) {
			peak = now;
			peak_foreign = p_device_bytes > now ? p_device_bytes - now : 0u;
		}
	}
	uint64_t peak_bytes() const { return peak; }
	uint64_t peak_foreign_bytes() const { return peak_foreign; }
	uint64_t peak_samples() const { return samples; }
	void reset_peak() {
		peak = peak_foreign = 0;
		samples = 0;
		for (uint32_t i = 0; i < SOURCE_COUNT; ++i) { sources[i].peak_live = sources[i].live; }
	}
	// The device was replaced: every source and every retire entry belonged to the old one.
	void clear() {
		for (uint32_t i = 0; i < SOURCE_COUNT; ++i) { sources[i] = SourceState(); }
		retire_count = 0;
	}

private:
	struct SourceState {
		uint64_t live = 0;
		uint64_t freed_total = 0;
		uint64_t peak_live = 0;
		uint64_t freed_bytes = 0;
		bool observed = false;
	};
	struct RetireEntry {
		uint64_t bytes[SOURCE_COUNT + 1] = {}; // Per source; the last one holds the bytes no source names.
		DeviceFrame stamp;
	};
	static uint64_t _sat_add(uint64_t p_a, uint64_t p_b) { return p_b > UINT64_MAX - p_a ? UINT64_MAX : p_a + p_b; }
	void _retire(Source p_source, uint64_t p_bytes, DeviceFrame p_stamp) {
		for (uint32_t i = 0; i < retire_count; ++i) {
			if (retire[i].stamp == p_stamp) {
				retire[i].bytes[p_source] = _sat_add(retire[i].bytes[p_source], p_bytes);
				return;
			}
		}
		RetireEntry entry;
		entry.bytes[p_source] = p_bytes;
		entry.stamp = p_stamp;
		if (retire_count < kMaxRetireEntries) {
			retire[retire_count++] = entry;
			return;
		}
		// Full: fold the oldest entry into the next one, stamped with the later index (expires later, never earlier).
		for (uint32_t i = 0; i <= SOURCE_COUNT; ++i) { retire[1].bytes[i] = _sat_add(retire[1].bytes[i], retire[0].bytes[i]); }
		for (uint32_t i = 1; i < retire_count; ++i) { retire[i - 1] = retire[i]; }
		retire[retire_count - 1] = entry;
	}

	SourceState sources[SOURCE_COUNT];
	RetireEntry retire[kMaxRetireEntries];
	uint32_t retire_count = 0;
	uint64_t peak = 0;
	uint64_t peak_foreign = 0;
	uint64_t samples = 0;
};

#endif // GS_DEVICE_VRAM_LEDGER_H
