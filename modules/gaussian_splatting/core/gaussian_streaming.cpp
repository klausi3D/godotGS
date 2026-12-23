#include "../renderer/sh_config.h"
#include "../renderer/splat_ref_encoding.h"
#include "gaussian_streaming.h"
#include "streaming_gsq_chunk_payload_source.h"
#include "../io/streaming_chunk_bake.h"
#include "gs_project_settings.h"
#include "gs_vector_alloc.h"
#include "residency_budget_controller.h"
#include "streaming_chunk_invariants.h"
#include "streaming_layout_hint.h"
#include "streaming_pool_growth_policy.h"
#include "streaming_queue_pressure_controller.h"
#include "streaming_telemetry_adapter.h"
#include "core/config/project_settings.h"
#include "core/math/math_funcs.h"
#include "core/object/callable_method_pointer.h"
#include "core/os/os.h"
#include "core/templates/span.h"
#include "core/templates/hashfuncs.h"
#include "gaussian_splat_manager.h"
#include "../renderer/gaussian_gpu_layout.h"
#include "../logger/gs_debug_trace.h"
#include "../renderer/gpu_debug_utils.h"
#include "../renderer/quantization_config.h"
#include "../logger/gs_logger.h"
#include "../logger/startup_trace.h"
#include "../interfaces/sync_policy.h"
#include "../lod/lod_config.h"
#include <cfloat>  // For FLT_MAX
#include <cstdint>
#include <algorithm>
#include <utility>

// Layout-hint validation/diagnostics subsystem extracted to streaming_layout_hint.{h,cpp}.
// The using-directive keeps the existing call sites below unqualified.
using namespace gs_layout_hint;
// Chunk slot/upload-lifecycle invariant validators extracted to
// streaming_chunk_invariants.{h,cpp} (decomposition slice 2).
using namespace gs_chunk_invariants;

namespace {

static constexpr uint32_t STREAMING_DEFAULT_MAX_UPLOAD_MB_PER_FRAME = 128;
static constexpr uint32_t STREAMING_DEFAULT_MAX_UPLOAD_MB_PER_SLICE = 16;
static constexpr uint32_t STREAMING_DEFAULT_MAX_UPLOAD_MB_PER_SECOND = 0;
static constexpr uint32_t STREAMING_DEFAULT_VRAM_BUDGET_MB = STREAMING_UNKNOWN_CAPACITY_FALLBACK_VRAM_BUDGET_MB;
static constexpr uint32_t STREAMING_MAIN_RD_UPLOAD_FRAME_DELAY_SAFETY = 1;

static uint32_t _packed_gaussian_payload_checksum(const Vector<PackedGaussian> &p_data) {
    const int byte_count = int(p_data.size() * sizeof(PackedGaussian));
    const uint8_t empty_byte = 0;
    const void *payload = byte_count > 0 ? static_cast<const void *>(p_data.ptr()) : static_cast<const void *>(&empty_byte);
    return hash_murmur3_buffer(payload, byte_count);
}
static constexpr uint32_t STREAMING_DEFAULT_MIN_CHUNKS_IN_VRAM = 4;
static constexpr uint32_t STREAMING_DEFAULT_MAX_CHUNKS_IN_VRAM = 128;

// Slot stride is parameterized by the per-splat gaussian byte size so the quantized
// (80 B) atlas can share the exact same slot arithmetic as the default (144 B) one.
// Defaults to the full-precision size to keep any non-quantization caller unchanged.
uint64_t _streaming_chunk_slot_bytes(uint64_t p_gaussian_stride_bytes = sizeof(PackedGaussian)) {
    return uint64_t(GaussianStreamingSystem::CHUNK_SIZE) * p_gaussian_stride_bytes;
}

uint32_t _streaming_addressable_chunk_limit(uint64_t p_gaussian_stride_bytes = sizeof(PackedGaussian)) {
    const uint64_t slot_bytes = _streaming_chunk_slot_bytes(p_gaussian_stride_bytes);
    if (slot_bytes == 0) {
        return 0;
    }
    return static_cast<uint32_t>(MIN<uint64_t>(uint64_t(UINT32_MAX) / slot_bytes, uint64_t(UINT32_MAX)));
}

uint32_t _streaming_upload_frame_delay(RenderingDevice *p_device) {
    if (!p_device) {
        return 1 + STREAMING_MAIN_RD_UPLOAD_FRAME_DELAY_SAFETY;
    }
    const uint32_t frame_delay = p_device->get_frame_delay();
    return (frame_delay > 0 ? frame_delay : 1) + STREAMING_MAIN_RD_UPLOAD_FRAME_DELAY_SAFETY;
}

const char *_streaming_upload_completion_mode_name(uint8_t p_mode) {
    switch (p_mode) {
        case GaussianStreamingTypes::STREAMING_UPLOAD_COMPLETION_LOCAL_RD_SUBMIT_SYNC:
            return "local_rd_submit_sync";
        case GaussianStreamingTypes::STREAMING_UPLOAD_COMPLETION_MAIN_RD_FRAME_DELAY_BARRIER:
            return "main_rd_frame_delay_barrier";
        case GaussianStreamingTypes::STREAMING_UPLOAD_COMPLETION_TIMELINE_UNAVAILABLE_FRAME_DELAY:
            return "timeline_unavailable_frame_delay";
        case GaussianStreamingTypes::STREAMING_UPLOAD_COMPLETION_TEST_MANUAL:
            return "test_manual";
        default:
            return "none";
    }
}

bool _data_has_uniform_dc_encoding(const Ref<GaussianData> &p_data) {
    if (p_data.is_null() || p_data->get_count() <= 1) {
        return true;
    }

    const GaussianDCEncoding first_encoding = gaussian_get_dc_encoding(p_data->get_gaussian(0).render_meta);
    for (int i = 1; i < p_data->get_count(); i++) {
        if (gaussian_get_dc_encoding(p_data->get_gaussian(i).render_meta) != first_encoding) {
            return false;
        }
    }
    return true;
}

struct StreamingTierCapPolicy {
    String tier_preset = "custom";
    bool active = false;
    uint32_t upload_mb_per_frame = 0;
    uint32_t upload_mb_per_slice = 0;
    uint32_t upload_mb_per_second = 0;
    uint32_t vram_budget_mb = 0;
    uint32_t min_chunks_in_vram = 0;
    uint32_t max_chunks_in_vram = 0;
};

uint32_t _compute_async_enqueue_headroom(
        uint32_t p_queued_chunk_loads_this_frame,
        uint32_t p_max_chunk_loads_per_frame,
        uint32_t p_pack_jobs_in_flight,
        uint32_t p_max_pack_jobs_in_flight) {
    uint32_t frame_enqueue_headroom = UINT32_MAX;
    if (p_max_chunk_loads_per_frame > 0) {
        frame_enqueue_headroom = p_queued_chunk_loads_this_frame >= p_max_chunk_loads_per_frame
                ? 0
                : (p_max_chunk_loads_per_frame - p_queued_chunk_loads_this_frame);
    }

    uint32_t pack_enqueue_headroom = UINT32_MAX;
    if (p_max_pack_jobs_in_flight > 0) {
        pack_enqueue_headroom = p_pack_jobs_in_flight >= p_max_pack_jobs_in_flight
                ? 0
                : (p_max_pack_jobs_in_flight - p_pack_jobs_in_flight);
    }

    return MIN(frame_enqueue_headroom, pack_enqueue_headroom);
}

void _subtract_pending_upload_bytes(GaussianStreamingTypes::BudgetState &r_budget, uint64_t p_bytes) {
    r_budget.pending_upload_bytes = r_budget.pending_upload_bytes > p_bytes
            ? (r_budget.pending_upload_bytes - p_bytes)
            : 0;
}

void _release_pending_upload_slot(GaussianStreamingTypes::BudgetState &r_budget) {
    if (r_budget.pending_upload_slots > 0) {
        r_budget.pending_upload_slots--;
    }
}

template <typename UploadRetirementTicket>
void _release_failed_upload_retirement(GaussianAtlasAllocator &r_allocator,
        GaussianStreamingTypes::BudgetState &r_budget,
        uint64_t &r_last_completed_upload_ticket_id,
        const UploadRetirementTicket &p_ticket,
        uint64_t p_chunk_key) {
    _release_chunk_slot_if_matches(r_allocator, p_chunk_key, p_ticket.buffer_slot);
    _subtract_pending_upload_bytes(r_budget, p_ticket.bytes);
    _release_pending_upload_slot(r_budget);
    r_budget.failed_upload_retirements++;
    r_last_completed_upload_ticket_id = p_ticket.ticket_id;
}

template <typename UploadRetirementTicket>
void _release_cancelled_upload_retirement(GaussianAtlasAllocator &r_allocator,
        GaussianStreamingTypes::BudgetState &r_budget,
        uint64_t &r_last_completed_upload_ticket_id,
        const UploadRetirementTicket &p_ticket,
        uint64_t p_chunk_key) {
    _release_chunk_slot_if_matches(r_allocator, p_chunk_key, p_ticket.buffer_slot);
    _subtract_pending_upload_bytes(r_budget, p_ticket.bytes);
    _release_pending_upload_slot(r_budget);
    r_last_completed_upload_ticket_id = p_ticket.ticket_id;
}

template <typename UploadRetirementTicket>
bool _retirement_ticket_matches_chunk(const UploadRetirementTicket &p_ticket,
        const GaussianStreamingTypes::StreamingChunk &p_chunk) {
    return p_chunk.upload_pending && !p_chunk.is_loaded &&
            p_chunk.buffer_slot == p_ticket.buffer_slot &&
            p_chunk.upload_ticket_id == p_ticket.ticket_id;
}

template <typename UploadRetirementTicket>
bool _retirement_state_mismatch_can_rollback(const UploadRetirementTicket &p_ticket,
        const GaussianStreamingTypes::StreamingChunk &p_chunk) {
    return !p_chunk.is_loaded && p_chunk.buffer_slot == p_ticket.buffer_slot;
}

template <typename UploadRetirementTicket>
void _mark_upload_ticket_gpu_retired(GaussianStreamingTypes::StreamingChunk &r_chunk,
        const UploadRetirementTicket &p_ticket) {
    r_chunk.upload_lifecycle_state = GaussianStreamingTypes::STREAMING_UPLOAD_STATE_GPU_RETIRED;
    r_chunk.upload_completion_mode = p_ticket.completion_mode;
}

template <typename UploadRetirementTicket>
void _record_successful_upload_retirement(GaussianStreamingTypes::BudgetState &r_budget,
        SHCompressionMetrics &r_total_metrics,
        uint64_t &r_last_completed_upload_ticket_id,
        String &r_last_upload_completion_mode,
        const UploadRetirementTicket &p_ticket) {
    r_budget.chunks_loaded_this_frame++;
    r_budget.retired_upload_bytes_this_frame += p_ticket.bytes;
    r_budget.retired_upload_slots_this_frame++;
    r_total_metrics.raw_bytes += p_ticket.metrics.raw_bytes;
    r_total_metrics.compressed_bytes += p_ticket.metrics.compressed_bytes;
    r_total_metrics.coefficient_count += p_ticket.metrics.coefficient_count;
    r_total_metrics.non_finite_rejected += p_ticket.metrics.non_finite_rejected;
    r_total_metrics.dropped_coefficient_count += p_ticket.metrics.dropped_coefficient_count;
    r_last_completed_upload_ticket_id = p_ticket.ticket_id;
    r_last_upload_completion_mode = _streaming_upload_completion_mode_name(p_ticket.completion_mode);
}

bool _is_finite_transform3d(const Transform3D &p_transform) {
    if (!Math::is_finite(p_transform.origin.x) ||
            !Math::is_finite(p_transform.origin.y) ||
            !Math::is_finite(p_transform.origin.z)) {
        return false;
    }
    for (int i = 0; i < 3; i++) {
        if (!Math::is_finite(p_transform.basis[i][0]) ||
                !Math::is_finite(p_transform.basis[i][1]) ||
                !Math::is_finite(p_transform.basis[i][2])) {
            return false;
        }
    }
    return true;
}

bool _is_finite_projection(const Projection &p_projection) {
    for (int col = 0; col < 4; col++) {
        for (int row = 0; row < 4; row++) {
            if (!Math::is_finite(p_projection.columns[col][row])) {
                return false;
            }
        }
    }
    return true;
}

uint32_t _expand_morton_bits_10(uint32_t p_value) {
    uint32_t v = p_value & 1023u;
    v = (v | (v << 16)) & 0x030000FFu;
    v = (v | (v << 8)) & 0x0300F00Fu;
    v = (v | (v << 4)) & 0x030C30C3u;
    v = (v | (v << 2)) & 0x09249249u;
    return v;
}

uint32_t _compute_morton_code_10(const Vector3 &p_position, const AABB &p_bounds) {
    const Vector3 bounds_min = p_bounds.position;
    const Vector3 bounds_size = p_bounds.size;
    const float norm_x = bounds_size.x > 1e-6f ? (p_position.x - bounds_min.x) / bounds_size.x : 0.5f;
    const float norm_y = bounds_size.y > 1e-6f ? (p_position.y - bounds_min.y) / bounds_size.y : 0.5f;
    const float norm_z = bounds_size.z > 1e-6f ? (p_position.z - bounds_min.z) / bounds_size.z : 0.5f;

    const float clamped_x = CLAMP(Math::is_finite(norm_x) ? norm_x : 0.5f, 0.0f, 1.0f);
    const float clamped_y = CLAMP(Math::is_finite(norm_y) ? norm_y : 0.5f, 0.0f, 1.0f);
    const float clamped_z = CLAMP(Math::is_finite(norm_z) ? norm_z : 0.5f, 0.0f, 1.0f);

    const uint32_t qx = uint32_t(clamped_x * 1023.0f);
    const uint32_t qy = uint32_t(clamped_y * 1023.0f);
    const uint32_t qz = uint32_t(clamped_z * 1023.0f);
    return (_expand_morton_bits_10(qz) << 2) | (_expand_morton_bits_10(qy) << 1) | _expand_morton_bits_10(qx);
}

} // namespace

GaussianStreamingSystem::GaussianStreamingSystem() {
    // Initialize frame data
    for (int i = 0; i < RING_BUFFER_FRAMES; i++) {
        frame_data[i].frame_number = 0;
    }
    _layout_hint_reset_state(this);
    _connect_project_settings();
}

void GaussianStreamingSystem::_connect_project_settings() {
    if (project_settings_connected) {
        return;
    }
    ProjectSettings *ps = ProjectSettings::get_singleton();
    if (!ps) {
        return;
    }
    Callable callback = callable_mp(this, &GaussianStreamingSystem::_on_project_settings_changed);
    if (!ps->is_connected("settings_changed", callback)) {
        ps->connect("settings_changed", callback);
    }
    project_settings_connected = true;
}

void GaussianStreamingSystem::_on_project_settings_changed() {
    config_dirty = true;
}

GaussianStreamingSystem::~GaussianStreamingSystem() {
    _layout_hint_reset_state(this);
    _stop_pack_threads();
    _clear_pending_uploads();

    // Clean up GPU resources
    GaussianSplatManager *manager = GaussianSplatManager::get_singleton();
    RenderingDevice *rd = primary_device_override ? primary_device_override
            : (last_upload_device ? last_upload_device
                    : (manager ? manager->get_primary_rendering_device() : nullptr));
    _release_persistent_buffer(rd, "destructor");
    global_atlas_registry.cleanup(rd);

    // Clean up quantization buffer
    _release_quantization_buffer(rd, "destructor", false);
}

void GaussianStreamingSystem::_release_persistent_buffer(RenderingDevice *p_rd, const char *p_context) {
    if (!persistent_buffer.is_valid()) {
        if (persistent_buffer_size != 0) {
            WARN_PRINT(vformat("[Streaming] %s: persistent buffer size (%d) was non-zero with invalid RID; resetting state.",
                    p_context ? p_context : "persistent_buffer_release",
                    persistent_buffer_size));
        }
        persistent_buffer_size = 0;
        return;
    }

    if (p_rd) {
        p_rd->free(persistent_buffer);
    } else {
        WARN_PRINT(vformat("[Streaming] %s: persistent buffer RID %s exists but RenderingDevice is null; dropping stale RID handle.",
                p_context ? p_context : "persistent_buffer_release",
                String::num_uint64(static_cast<uint64_t>(persistent_buffer.get_id()))));
    }

    persistent_buffer = RID();
    persistent_buffer_size = 0;
}

RenderingDeviceDriver::BufferMemoryPlacement GaussianStreamingSystem::_record_persistent_buffer_placement(RenderingDevice *p_rd,
        RID p_buffer, uint64_t p_bytes, const char *p_context) {
    RenderingDeviceDriver::BufferMemoryPlacement placement;
    if (!p_rd || !p_buffer.is_valid()) {
        return placement;
    }
    placement = p_rd->buffer_get_memory_placement(p_buffer);
    pool_placement.allocations++;
    if (placement.known && !placement.device_local) {
        pool_placement.non_device_local_allocations++;
        // Never silent: every atlas-reading pass would read this pool over the bus.
        ERR_PRINT(vformat("[Streaming][BV-POOL] %s: the persistent buffer (%s bytes) was placed OUTSIDE device-local memory "
                          "(memory type %d, heap %d, flags 0x%x). Device-local VRAM is short; atlas-reading passes will be bus-bound.",
                p_context ? p_context : "persistent_buffer", String::num_uint64(p_bytes),
                int(placement.memory_type_index), int(placement.memory_heap_index), int(placement.memory_property_flags)));
    }
    return placement;
}

bool GaussianStreamingSystem::_grow_persistent_buffer(uint32_t p_new_capacity) {
    if (!streaming_initialized) {
        return false;
    }
    if (streaming_current_capacity == 0 || streaming_max_capacity == 0) {
        return false;
    }
    if (streaming_current_capacity >= streaming_max_capacity) {
        return false;
    }

    // Clamp to [current+1, streaming_max_capacity].
    const uint32_t min_target = streaming_current_capacity + 1u;
    uint32_t new_capacity = MAX(p_new_capacity, min_target);
    new_capacity = MIN(new_capacity, streaming_max_capacity);
    if (new_capacity <= streaming_current_capacity) {
        return false;
    }

    GaussianSplatManager *manager = GaussianSplatManager::get_singleton();
    RenderingDevice *rd = primary_device_override ? primary_device_override
            : (last_upload_device ? last_upload_device
                    : (manager ? manager->get_primary_rendering_device() : nullptr));
    if (!rd) {
        ERR_PRINT("[Streaming] _grow_persistent_buffer failed: no RenderingDevice available.");
        return false;
    }

    const uint64_t page_bytes = _atlas_page_bytes();
    const uint64_t new_bytes64 = uint64_t(new_capacity) * page_bytes;
    if (page_bytes == 0 || new_bytes64 == 0 || new_bytes64 > uint64_t(UINT32_MAX)) {
        ERR_PRINT(vformat("[Streaming] _grow_persistent_buffer failed: new buffer size overflow (%s bytes, max=%u).",
                String::num_uint64(new_bytes64), UINT32_MAX));
        return false;
    }

    const uint32_t new_buffer_size = static_cast<uint32_t>(new_bytes64);
    const uint64_t grow_start_usec = OS::get_singleton()->get_ticks_usec();
    const RenderingDeviceDriver::DeviceLocalHeapUsage heap_before = rd->get_device_local_heap_usage();
    RID new_buffer = rd->storage_buffer_create(new_buffer_size);
    if (!new_buffer.is_valid()) {
        ERR_PRINT(vformat("[Streaming] _grow_persistent_buffer failed: storage_buffer_create returned invalid RID (size=%u bytes).",
                new_buffer_size));
        return false;
    }
    rd->set_resource_name(new_buffer, "GS_Streaming_PersistentBuffer");
    const RenderingDeviceDriver::BufferMemoryPlacement new_placement =
            _record_persistent_buffer_placement(rd, new_buffer, new_buffer_size, "_grow_persistent_buffer");
    const RenderingDeviceDriver::DeviceLocalHeapUsage heap_after = rd->get_device_local_heap_usage();
    if (!gs_streaming_pool_growth::grow_keeps_allocation(new_placement.known, new_placement.device_local)) {
        // BV-POOL: a pool outside VRAM makes every atlas-reading pass bus-bound (run 42644237192:
        // 9.4 -> 100 ms). Keep the device-local pool and stop growing; the streamer evicts instead.
        rd->free(new_buffer);
        pool_placement.grow_refusals_non_device_local++;
        ERR_PRINT(vformat("[Streaming][BV-POOL] Persistent buffer grow %d -> %d pages refused: the new buffer was not device-local. "
                          "Growth stops at %d pages (%s bytes); the streamer evicts instead.",
                streaming_current_capacity, new_capacity, streaming_current_capacity,
                String::num_uint64(uint64_t(persistent_buffer_size))));
        streaming_max_capacity = streaming_current_capacity;
        return false;
    }

    // Copy currently resident page contents from old buffer to new buffer. The
    // page layout (page index -> byte offset) is identical for old and new
    // buffers (only the trailing capacity differs), so this is a flat copy of
    // the old buffer bytes; trailing pages stay zero-initialized.
    const uint32_t copy_size = persistent_buffer_size;
    if (copy_size > 0 && persistent_buffer.is_valid()) {
        if (copy_size > new_buffer_size) {
            ERR_PRINT(vformat("[Streaming] _grow_persistent_buffer failed: invariant violation old=%u > new=%u.",
                    copy_size, new_buffer_size));
            rd->free(new_buffer);
            return false;
        }
        const Error copy_err = rd->buffer_copy(persistent_buffer, new_buffer, 0, 0, copy_size);
        if (copy_err != OK) {
            ERR_PRINT(vformat("[Streaming] _grow_persistent_buffer failed: buffer_copy err=%d.", int(copy_err)));
            rd->free(new_buffer);
            return false;
        }
        gs_device_utils::safe_submit_and_sync(rd);
    }

    // Preserve allocator slot assignments before swapping RIDs so any caller
    // reading state mid-rollback sees a consistent view.
    if (!atlas_allocator.resize_preserve(new_capacity)) {
        ERR_PRINT(vformat("[Streaming] _grow_persistent_buffer failed: atlas_allocator.resize_preserve refused %u (current=%u).",
                new_capacity, streaming_current_capacity));
        rd->free(new_buffer);
        return false;
    }

    // Swap buffers; release the old one via the existing pattern.
    const uint32_t prev_capacity = streaming_current_capacity;
    const uint32_t old_buffer_size = persistent_buffer_size;
    _release_persistent_buffer(rd, "_grow_persistent_buffer");
    persistent_buffer = new_buffer;
    persistent_buffer_size = new_buffer_size;
    streaming_current_capacity = new_capacity;
    streaming_grow_count++;
    pool_placement.placement = new_placement;
    pool_placement.last_grow_pre = heap_before;
    pool_placement.last_grow_post = heap_after;
    pool_placement.last_grow_old_bytes = old_buffer_size;
    pool_placement.last_grow_new_bytes = new_buffer_size;
    pool_placement.last_grow_usec = OS::get_singleton()->get_ticks_usec() - grow_start_usec;

    // Force a global atlas resync at end-of-frame so downstream descriptor
    // caches (which key on atlas_generation / asset_registry_dirty) rebind to
    // the new buffer RID before the next frame's binding. The existing
    // end-of-update sync_to_gpu() picks this up — calling sync_to_gpu()
    // directly here would re-enter atlas bookkeeping mid-frame.
    global_atlas_registry.mark_asset_registry_dirty();

    GS_LOG_STREAMING_INFO(vformat("[Streaming] Persistent buffer grew %d -> %d atlas pages (max=%d, grow_count=%d, device_local=%s, %d ms).",
            prev_capacity, streaming_current_capacity,
            streaming_max_capacity, streaming_grow_count,
            new_placement.known ? (new_placement.device_local ? "yes" : "NO") : "unknown",
            int(pool_placement.last_grow_usec / 1000u)));
    return true;
}

bool GaussianStreamingSystem::_try_grow_persistent_buffer_for_atlas_pressure(uint32_t p_required_pages, uint32_t p_loaded_chunks,
        uint32_t p_effective_max,
        bool p_enforce_vram_regulator_gate,
        bool p_vram_regulator_allows_load) {
    // #1088: grow only when the chunk being admitted has no contiguous page run.
    if (p_required_pages == 0 || atlas_allocator.can_allocate(p_required_pages)) {
        return false;
    }
    if (streaming_current_capacity == 0 || streaming_current_capacity >= streaming_max_capacity) {
        return false;
    }
    if (p_effective_max == 0 || p_loaded_chunks >= p_effective_max) {
        return false;
    }
    if (p_enforce_vram_regulator_gate && !p_vram_regulator_allows_load) {
        return false;
    }

    // p_effective_max is a chunk count (max_chunks_in_vram backstop); in pages it allows at most
    // that many full-size chunks.
    const uint32_t growth_ceiling = uint32_t(MIN<uint64_t>(uint64_t(streaming_max_capacity),
            uint64_t(p_effective_max) * ATLAS_PAGES_PER_MAX_CHUNK));
    if (streaming_current_capacity >= growth_ceiling) {
        return false;
    }

    // BV-POOL: a device clamp that left no room is not re-queried on every admission attempt.
    if (pool_placement.device_refusal_backoff > 0) {
        pool_placement.device_refusal_backoff--;
        return false;
    }

    gs_streaming_pool_growth::GrowInputs grow;
    grow.current_pages = streaming_current_capacity;
    grow.ceiling_pages = growth_ceiling;
    grow.page_bytes = _atlas_page_bytes();
    // Size for what the registered assets need, as initialize() does, never less than doubling:
    // a world larger than the pool reaches its final size while the old buffer is still small,
    // instead of doubling into the ceiling with a large old buffer alive (the BV-POOL cliff).
    {
        uint64_t asset_pages = 0;
        for (uint32_t asset_id : asset_registry.atlas_asset_order) {
            const AtlasAssetState *asset = _get_asset_state(asset_id);
            if (!asset) {
                continue;
            }
            for (const StreamingChunk &chunk : _get_asset_chunks(*asset)) {
                asset_pages += atlas_pages_for_splats(chunk.count);
            }
        }
        grow.needed_pages = gs_streaming_pool_growth::needed_pages_with_headroom(asset_pages, ATLAS_PAGES_PER_MAX_CHUNK);
    }

    // Allocation-inclusive growth gate. The regulator is fed the *evictable* usage so
    // eviction/admission-into-existing-slots ignore the non-reclaimable persistent buffer
    // (see _update_vram_regulator). Growth is different: it ENLARGES that allocation, so
    // p_vram_regulator_allows_load (derived from can_load_more_chunks on reclaimable usage)
    // would stay under threshold and let the buffer grow past budget while get_vram_usage()
    // is already over. Bound the growth target by the budget instead, so we never grow the
    // persistent buffer beyond the configured VRAM budget. CLAMP the target down to the
    // largest in-budget slot count rather than refusing growth outright: with room for some
    // (but not the doubled) slots we should still grow as far as the budget allows, or a
    // low-budget config would plateau the atlas below its usable capacity. (Codex #411)
    if (p_enforce_vram_regulator_gate && budget.vram_regulator.is_valid()) {
        const uint64_t budget_bytes = budget.vram_regulator->get_debug_stats().budget_bytes;
        if (budget_bytes > 0) {
            const uint64_t page_bytes = _atlas_page_bytes();
            const uint64_t aux_bytes = _get_auxiliary_vram_overhead_bytes();
            // Largest persistent-buffer page count whose allocation-inclusive total
            // (pages*page_bytes + aux; the grown buffer dominates the payload) fits the budget.
            const uint64_t budget_for_persistent = budget_bytes > aux_bytes ? (budget_bytes - aux_bytes) : 0;
            const uint64_t budget_max_pages = page_bytes > 0 ? budget_for_persistent / page_bytes : 0;
            if (budget_max_pages <= uint64_t(streaming_current_capacity)) {
                return false; // no in-budget headroom to grow into
            }
            grow.budget_max_pages = budget_max_pages;
        }
    }

    // The configured budget is only checked against the static heap size; the new buffer must
    // fit the device-local memory that is free now, next to the old buffer it is copied from.
    GaussianSplatManager *manager = GaussianSplatManager::get_singleton();
    RenderingDevice *rd = primary_device_override ? primary_device_override
            : (last_upload_device ? last_upload_device
                    : (manager ? manager->get_primary_rendering_device() : nullptr));
    bool device_free_from_ext = false;
    if (rd) {
        const RenderingDeviceDriver::DeviceLocalHeapUsage heap = rd->get_device_local_heap_usage();
        device_free_from_ext = heap.ext_known;
        grow.device_free_known = gs_streaming_pool_growth::device_free_bytes(heap.known, heap.heap_size_bytes,
                heap.allocator_block_bytes, heap.ext_known, heap.ext_budget_bytes, heap.ext_usage_bytes, grow.device_free_bytes);
    }
    gs_streaming_pool_growth::GrowInputs unclamped = grow;
    unclamped.device_free_known = false;
    const uint32_t unclamped_target = gs_streaming_pool_growth::compute_grow_target(unclamped);
    const uint32_t target = gs_streaming_pool_growth::compute_grow_target(grow);
    const bool device_clamped = target < unclamped_target;
    if (device_clamped) {
        pool_placement.grow_device_clamps++;
    }
    // A clamped grow is the last one; a refusal backs off, so the warning stays rare.
    if (device_clamped && (target > 0 || pool_placement.grow_device_clamps == 1)) {
        WARN_PRINT(vformat("[Streaming][BV-POOL] Persistent buffer grow clamped from %d to %d pages: %s MiB of device-local memory free (%s).",
                unclamped_target, target, String::num_uint64(grow.device_free_bytes / (1024u * 1024u)),
                device_free_from_ext ? "VK_EXT_memory_budget" : "estimated"));
    }
    if (target == 0) {
        if (unclamped_target != 0) {
            pool_placement.device_refusal_backoff = uint32_t(kPoolHeapSampleFrames);
        }
        return false;
    }
    const bool grew = _grow_persistent_buffer(target);
    if (grew && device_clamped) {
        // The device is close to full: one clamped grow, then no more copies of a large pool.
        streaming_max_capacity = streaming_current_capacity;
    }
    return grew;
}

void GaussianStreamingSystem::_bind_methods() {
    ClassDB::bind_method(D_METHOD("initialize", "data"), &GaussianStreamingSystem::initialize);
    ClassDB::bind_method(D_METHOD("update_streaming", "camera_pos", "projection", "frame_delta_seconds"),
            &GaussianStreamingSystem::update_streaming, DEFVAL(-1.0f));
    ClassDB::bind_method(D_METHOD("begin_residency_requests"), &GaussianStreamingSystem::begin_residency_requests);
    ClassDB::bind_method(D_METHOD("request_chunk_residency", "asset_id", "chunk_id", "lod_level"),
            &GaussianStreamingSystem::request_chunk_residency);
    ClassDB::bind_method(D_METHOD("request_asset_residency", "asset_id", "lod_level"),
            &GaussianStreamingSystem::request_asset_residency);
    ClassDB::bind_method(D_METHOD("finalize_residency_requests"), &GaussianStreamingSystem::finalize_residency_requests);
    ClassDB::bind_method(D_METHOD("get_residency_request_status", "asset_id", "chunk_id"),
            &GaussianStreamingSystem::get_residency_request_status);
    ClassDB::bind_method(D_METHOD("get_visible_count"), &GaussianStreamingSystem::get_visible_count);
    ClassDB::bind_method(D_METHOD("begin_frame"), &GaussianStreamingSystem::begin_frame);
    ClassDB::bind_method(D_METHOD("end_frame"), &GaussianStreamingSystem::end_frame);
    ClassDB::bind_method(D_METHOD("get_vram_usage"), &GaussianStreamingSystem::get_vram_usage);
    ClassDB::bind_method(D_METHOD("get_loaded_chunks"), &GaussianStreamingSystem::get_loaded_chunks);
    // LocalVector is an internal container and not exposed to the scripting API,
    // so we intentionally avoid binding get_visible_indices() here.
    ClassDB::bind_method(D_METHOD("get_streaming_analytics"), &GaussianStreamingSystem::get_streaming_analytics);

    // Chunk frustum culling configuration
    ClassDB::bind_method(D_METHOD("set_chunk_frustum_culling_enabled", "enabled"), &GaussianStreamingSystem::set_chunk_frustum_culling_enabled);
    ClassDB::bind_method(D_METHOD("is_chunk_frustum_culling_enabled"), &GaussianStreamingSystem::is_chunk_frustum_culling_enabled);
    ClassDB::bind_method(D_METHOD("set_chunk_frustum_padding", "padding"), &GaussianStreamingSystem::set_chunk_frustum_padding);
    ClassDB::bind_method(D_METHOD("get_chunk_frustum_padding"), &GaussianStreamingSystem::get_chunk_frustum_padding);
    ClassDB::bind_method(D_METHOD("get_chunk_culling_stats"), &GaussianStreamingSystem::get_chunk_culling_stats);

    // VRAM budget regulation
    ClassDB::bind_method(D_METHOD("get_vram_debug_stats"), &GaussianStreamingSystem::get_vram_debug_stats);
    ClassDB::bind_method(D_METHOD("is_vram_budget_warning_active"), &GaussianStreamingSystem::is_vram_budget_warning_active);
    ClassDB::bind_method(D_METHOD("get_effective_max_chunks"), &GaussianStreamingSystem::get_effective_max_chunks);
    ClassDB::bind_method(D_METHOD("get_pending_upload_retirement_slots"), &GaussianStreamingSystem::get_pending_upload_retirement_slots);
    ClassDB::bind_method(D_METHOD("get_pending_upload_retirement_bytes"), &GaussianStreamingSystem::get_pending_upload_retirement_bytes);

    // Distance-based LOD (Octree-GS)
    ClassDB::bind_method(D_METHOD("get_lod_debug_stats"), &GaussianStreamingSystem::get_lod_debug_stats);
    ClassDB::bind_method(D_METHOD("get_effective_splat_count"), &GaussianStreamingSystem::get_effective_splat_count);
}

// Zero all per-(re)initialize runtime state shared by both init entry
// points (issue #222). initialize() and initialize_empty() call this first,
// then diverge on data-dependent vs. empty-state setup. Centralizing the
// reset removes the "must-zero-a-new-field-in-both-sites" hazard.
void GaussianStreamingSystem::_reset_runtime_state() {
    _connect_project_settings();
    _layout_hint_reset_state(this);
    // Re-init must quiesce the async upload path BEFORE touching any state. A
    // prior init may have left pack/upload worker threads running and
    // uploads pending; tearing down chunks/atlas and freeing persistent_buffer
    // in the caller while a worker is mid-flight is a use-after-free. Mirror the
    // destructor ordering (_stop_pack_threads -> _clear_pending_uploads). Both
    // are idempotent and device-independent, so this is a no-op on first init.
    // _clear_pending_uploads() rolls back against the still-valid prior
    // chunk/atlas state, so it must run before the chunks/pending resets the
    // caller performs after this method returns.
    _stop_pack_threads();
    _clear_pending_uploads();
    upload_pipeline.reset_queue_observations();
    streaming_initialized = false;
    last_streaming_update_usec = 0;
    last_streaming_frame_delta_seconds = ESTIMATED_FRAME_DELTA_60FPS;
    effective_max_guard_warning_emitted = false;
    effective_max_guard_warning_regulated = 0;
    effective_max_guard_warning_capacity = 0;
    runtime_capacity_guard_logged = false;
    runtime_capacity_guard_effective_max = UINT32_MAX;
    runtime_capacity_guard_runtime_capacity = UINT32_MAX;
    runtime_capacity_guard_buffer_valid = true;
    runtime_capacity_guard_initialized = true;
    // PR #352: clear the warned-once latch on every (re-)initialize so a
    // subsequent failure can re-arm the one-shot ERR. Successful init naturally
    // leaves the flag false; a failed init in the caller will set it to true.
    failed_init_warning_emitted = false;
    invalid_camera_input_events = 0;
    last_invalid_camera_log_frame = UINT64_MAX;
    visibility.restore_draw_cap_lod_parameters(*this, true);
    visibility.reset_runtime_state();
    diagnostics = DiagnosticsState();
    budget.pending_upload_bytes = 0;
    budget.pending_upload_slots = 0;
    budget.retired_upload_bytes_this_frame = 0;
    budget.retired_upload_slots_this_frame = 0;
    budget.failed_upload_retirements = 0;
    budget.stride_flip_dropped_upload_retirements = 0;
    budget.stride_flip_dropped_prewrite_uploads = 0;
    budget.stale_sequence_dropped_uploads = 0;
    budget.stale_sequence_dropped_upload_retirements = 0;
    budget.stale_generation_publications = 0;
    pending_upload_retirements.clear();
    next_upload_ticket_id = 1;
    last_completed_upload_ticket_id = 0;
    last_upload_completion_mode = "none";
    {
        MutexLock analytics_lock(analytics_frame_mutex);
        analytics_frame.reset();
    }
    scheduler.visible_scan_cursor = 0;
    scheduler.prefetch_scan_cursor = 0;
    scheduler.last_visible_scan_count = 0;
    scheduler.last_visible_scan_budget_effective = 0;
    scheduler.last_load_candidate_count = 0;
    scheduler.last_primary_eviction_scan_count = 0;
    scheduler.last_primary_eviction_candidate_count = 0;
    scheduler.last_non_primary_scan_count = 0;
    scheduler.last_non_primary_eviction_candidate_count = 0;
    scheduler.last_prefetch_scan_count = 0;
    scheduler.last_prefetch_scan_budget_effective = 0;
    scheduler.last_prefetch_candidate_count = 0;
    scheduler.last_prefetch_upload_pending_skip_count = 0;
    scheduler.last_prefetch_enqueued_count = 0;
    scheduler.last_prefetch_enqueue_headroom_stall_count = 0;
    scheduler.last_needed_chunk_count = 0;
    scheduler.last_needed_resident_chunk_count = 0;
    scheduler.last_needed_unserved_chunk_count = 0;
    scheduler.last_needed_not_resident_chunk_count = 0;
    scheduler.last_needed_upload_pending_chunk_count = 0;
    scheduler.last_padding_chunk_count = 0;
    scheduler.last_padding_resident_chunk_count = 0;
    scheduler.last_visible_scan_had_capacity = false;
    scheduler.last_visible_scan_starvation_eligible = false;
    scheduler.last_visible_scan_starved = false;
    scheduler.last_needed_set_measured = false;
    scheduler.last_needed_chunks_completed = 0;
    scheduler.last_needed_set_net_progress = 0;
    scheduler.needed_set_stall_seconds = 0.0f;
    scheduler.needed_set_displacement_debt = 0;
    scheduler.last_sync_fallback_queue_depth = 0;
    scheduler.last_sync_fallback_enqueued_count = 0;
    scheduler.last_sync_fallback_drained_count = 0;
    scheduler.last_sync_fallback_dropped_count = 0;
    scheduler.last_sync_fallback_attempted_count = 0;
    scheduler.last_sync_fallback_stalled_count = 0;
    scheduler.queue_pressure_candidate_scan_throttle_active = false;
    scheduler.queue_pressure_candidate_scan_throttle_queue_depth = 0;
    scheduler.force_sync_fallback_due_to_async_stall = false;
    scheduler.sync_fallback_chunk_load_queue.clear();
    scheduler.sync_fallback_chunk_load_set.clear();
    scheduler.sync_fallback_chunk_load_queue_read_idx = 0;
    scheduler.last_update_cpu_ms = 0.0;
    scheduler.last_visibility_cpu_ms = 0.0;
    scheduler.last_load_cpu_ms = 0.0;
    scheduler.last_build_visible_cpu_ms = 0.0;
    scheduler.last_prefetch_cpu_ms = 0.0;
    scheduler.last_sync_fallback_cpu_ms = 0.0;
    scheduler.last_cpu_total_attributed_ms = 0.0;
    scheduler.last_cpu_unattributed_ms = 0.0;
}

void GaussianStreamingSystem::initialize(Ref<::GaussianData> p_data) {
    _reset_runtime_state();
    source_data = p_data;
    if (source_data.is_null()) {
        per_chunk_quantization_dc_compatible = true;
        GaussianSplatManager *manager = GaussianSplatManager::get_singleton();
        RenderingDevice *rd = primary_device_override ? primary_device_override
                : (last_upload_device ? last_upload_device
                        : (manager ? manager->get_primary_rendering_device() : nullptr));
        // Clear-to-empty re-init path: drain local-upload-device in-flight work
        // before freeing the registry meta buffers (no-op on the main device,
        // where free() defers disposal safely — see the main path below).
        gs_device_utils::safe_submit_and_sync(rd);
        global_atlas_registry.cleanup(rd);
        atlas_allocator.clear();
        chunks.clear();
        eviction_controller.invalidate_resident_tracking();
        asset_registry.primary_chunk_source_indices.clear();
        primary_chunk_layout_metrics.reset();
        streaming_initial_capacity = 0;
        streaming_current_capacity = 0;
        streaming_max_capacity = 0;
        streaming_grow_count = 0;
        return;
    }

    total_splat_count = source_data->get_count();
    total_sh_metrics = SHCompressionMetrics();
    budget.evicted_bytes_total = 0;
    _load_quantization_config_from_project_settings();
    if (!_create_chunks()) {
        if (!failed_init_warning_emitted) {
            ERR_PRINT("[Streaming] Initialization failed: strict primary layout validation rejected chunk layout hints.");
            failed_init_warning_emitted = true;
        }
        streaming_initialized = false;
        return;
    }
    _register_primary_asset();
    _refresh_quantization_dc_compatibility();

    // Allocate persistent GPU buffer for maximum loaded chunks
    GaussianSplatManager *manager = GaussianSplatManager::get_singleton();
    RenderingDevice *rd = primary_device_override ? primary_device_override
            : (last_upload_device ? last_upload_device
                    : (manager ? manager->get_primary_rendering_device() : nullptr));
    last_upload_device = rd;
    // Re-init buffer-teardown safety has two parts:
    //   (1) Worker race: _stop_pack_threads() + _clear_pending_uploads() above
    //       prevent any NEW upload from being issued against persistent_buffer.
    //   (2) In-flight uploads: safe_submit_and_sync(rd) drains submitted work on
    //       a LOCAL upload device before the free (it is a deliberate no-op on the
    //       main device, per interfaces/sync_policy.h). On the MAIN device no
    //       explicit wait is needed or wanted: RenderingDevice::free() is
    //       render-thread-only and DEFERS disposal until the frame index recycles
    //       after the GPU completes (servers/rendering/rendering_device.cpp:6071,
    //       "disposed next time this frame index is processed ... safe to do it"),
    //       and the already-queued buffer_update runs against the still-live
    //       resource. Forcing a main-device sync here would violate the
    //       "never stall the main thread on the GPU" rule (renderer/AGENTS.md).
    gs_device_utils::safe_submit_and_sync(rd);
    global_atlas_registry.cleanup(rd);
    _release_persistent_buffer(rd, "initialize");
    pool_placement = PoolPlacementTelemetry();

    // Initialize VRAM budget regulator
    budget.vram_regulator.instantiate();
    budget.vram_regulator->initialize(rd);
    _apply_config_overrides();

    // Use regulated max chunks for buffer allocation.
    uint32_t effective_max_chunks = get_effective_max_chunks();
    const uint32_t addressable_max_chunks = _streaming_addressable_chunk_limit(_atlas_gaussian_stride_bytes());
    if (addressable_max_chunks == 0) {
        if (!failed_init_warning_emitted) {
            ERR_PRINT("[Streaming] Initialization failed: chunk slot byte size is invalid for 32-bit RenderingDevice buffer addressing.");
            failed_init_warning_emitted = true;
        }
        streaming_initialized = false;
        return;
    }
    if (effective_max_chunks > addressable_max_chunks) {
        WARN_PRINT(vformat("[Streaming] Capping effective_max_chunks from %d to %d due to 32-bit buffer addressing limit.",
                effective_max_chunks, addressable_max_chunks));
        effective_max_chunks = addressable_max_chunks;
    }

    // Phase 3: size the persistent buffer to the actual asset plus a growth headroom,
    // instead of the regulated maximum. Keeps startup VRAM proportional to the loaded
    // scene; growth is wired into the eviction pressure path via _grow_persistent_buffer().
    // #1088: sized in atlas pages (each chunk needs only ceil(count / ATLAS_PAGE_SPLATS)),
    // and clamped to the VRAM budget in bytes (_compute_atlas_page_ceiling) — before #1088
    // the startup allocation ignored the budget entirely.
    uint64_t asset_pages = 0;
    for (const StreamingChunk &chunk : chunks) {
        asset_pages += atlas_pages_for_splats(chunk.count);
    }
    const uint64_t headroom_pages = MAX<uint64_t>(2u * ATLAS_PAGES_PER_MAX_CHUNK, asset_pages / 4u);
    const uint64_t min_floor_pages = uint64_t(STREAMING_DEFAULT_MIN_CHUNKS_IN_VRAM) * ATLAS_PAGES_PER_MAX_CHUNK;
    const uint32_t page_ceiling = _compute_atlas_page_ceiling(effective_max_chunks);
    const uint32_t initial_capacity = uint32_t(MIN<uint64_t>(
            MAX<uint64_t>(asset_pages + headroom_pages, min_floor_pages), uint64_t(page_ceiling)));

    if (rd) {
        GS_STARTUP_SCOPE("streaming_persistent_buffer_alloc");
        const uint64_t persistent_bytes64 = uint64_t(initial_capacity) * _atlas_page_bytes();
        if (persistent_bytes64 == 0 || persistent_bytes64 > uint64_t(UINT32_MAX)) {
            if (!failed_init_warning_emitted) {
                ERR_PRINT(vformat("[Streaming] Initialization failed: persistent buffer size overflow (%s bytes, max=%u).",
                        String::num_uint64(persistent_bytes64), UINT32_MAX));
                failed_init_warning_emitted = true;
            }
            persistent_buffer = RID();
            persistent_buffer_size = 0;
        } else {
            persistent_buffer_size = static_cast<uint32_t>(persistent_bytes64);
            persistent_buffer = rd->storage_buffer_create(persistent_buffer_size);
            rd->set_resource_name(persistent_buffer, "GS_Streaming_PersistentBuffer");
            pool_placement.placement = _record_persistent_buffer_placement(rd, persistent_buffer, persistent_buffer_size, "initialize");
        }
    }

    // Initialize atlas allocator pages to the right-sized initial capacity.
    atlas_allocator.reset(initial_capacity);
    streaming_initial_capacity = initial_capacity;
    streaming_current_capacity = initial_capacity;
    streaming_max_capacity = page_ceiling;
    streaming_grow_count = 0;
    const uint32_t runtime_capacity_max = _compute_runtime_chunk_capacity_limit();
    const bool persistent_buffer_valid = persistent_buffer.is_valid() && persistent_buffer_size > 0;
    if (effective_max_chunks == 0 || runtime_capacity_max == 0 || !persistent_buffer_valid) {
        if (!failed_init_warning_emitted) {
            ERR_PRINT(vformat("[Streaming] Initialization failed: runtime not loadable (effective_max=%d, runtime_capacity=%d, persistent_buffer_valid=%s, device_present=%s).",
                    effective_max_chunks,
                    runtime_capacity_max,
                    persistent_buffer_valid ? "yes" : "no",
                    rd ? "yes" : "no"));
            failed_init_warning_emitted = true;
        }
        streaming_initialized = false;
        return;
    }
    streaming_initialized = true;

    _load_streaming_tuning_config_from_project_settings();
    _reload_debug_logging_config();

    if (is_per_chunk_quantization_enabled()) {
        // Upload quantization buffer to GPU
        if (rd) {
            _upload_quantization_buffer(rd);
        }

        GS_LOG_STREAMING_INFO(vformat("[Streaming] Per-chunk quantization enabled: %d bits position, %s",
                quantization_position_bits,
                quantization_scales_enabled ? vformat("%d bits scale", quantization_scale_bits) : "scale unquantized"));
    }

    {
        GS_STARTUP_SCOPE("streaming_atlas_build_cpu");
        global_atlas_registry.build_cpu_state(*this);
    }
    {
        GS_STARTUP_SCOPE("streaming_atlas_sync_gpu");
        global_atlas_registry.sync_to_gpu(*this, rd);
    }

    GS_LOG_STREAMING_INFO(vformat("[Streaming] Initialized with %d chunks for %d splats (VRAM budget: %d MB, initial atlas pages: %d, max pages: %d)",
            chunks.size(), total_splat_count,
            budget.vram_regulator->get_config().budget_mb,
            streaming_initial_capacity, streaming_max_capacity));
}
void GaussianStreamingSystem::initialize_with_device(Ref<::GaussianData> p_data, RenderingDevice *p_device) {
    // Temporarily override the device used during initialization
    // This ensures persistent_buffer is created on the same device as the renderer
    primary_device_override = p_device;
    initialize(p_data);
    primary_device_override = nullptr;
}

void GaussianStreamingSystem::initialize_empty(RenderingDevice *p_device) {
    _reset_runtime_state();
    source_data.unref();
    per_chunk_quantization_dc_compatible = true;
    total_splat_count = 0;
    chunks.clear();
    eviction_controller.invalidate_resident_tracking();
    asset_registry.primary_chunk_source_indices.clear();
    primary_chunk_layout_metrics.reset();
    budget.evicted_bytes_total = 0;
    _register_primary_asset();

    GaussianSplatManager *manager = GaussianSplatManager::get_singleton();
    RenderingDevice *rd = p_device ? p_device
            : (last_upload_device ? last_upload_device
                    : (manager ? manager->get_primary_rendering_device() : nullptr));
    last_upload_device = rd;
    // See initialize() for the two-part rationale: drain local-upload-device
    // in-flight work (no-op on the main device, where free() defers disposal).
    gs_device_utils::safe_submit_and_sync(rd);
    global_atlas_registry.cleanup(rd);
    _release_persistent_buffer(rd, "initialize_empty");
    pool_placement = PoolPlacementTelemetry();

    budget.vram_regulator.instantiate();
    budget.vram_regulator->initialize(rd);
    _apply_config_overrides();

    uint32_t effective_max_chunks = get_effective_max_chunks();
    const uint32_t addressable_max_chunks = _streaming_addressable_chunk_limit(_atlas_gaussian_stride_bytes());
    if (addressable_max_chunks == 0) {
        if (!failed_init_warning_emitted) {
            ERR_PRINT("[Streaming] Empty initialization failed: chunk slot byte size is invalid for 32-bit RenderingDevice buffer addressing.");
            failed_init_warning_emitted = true;
        }
        streaming_initialized = false;
        return;
    }
    if (effective_max_chunks > addressable_max_chunks) {
        WARN_PRINT(vformat("[Streaming] Capping effective_max_chunks from %d to %d due to 32-bit buffer addressing limit.",
                effective_max_chunks, addressable_max_chunks));
        effective_max_chunks = addressable_max_chunks;
    }
    // Phase 3: empty system has no asset chunks yet; right-size to the minimum
    // floor so we don't reserve ~288 MiB before any data has been loaded.
    // #1088: in atlas pages, budget-clamped like initialize().
    const uint32_t page_ceiling = _compute_atlas_page_ceiling(effective_max_chunks);
    const uint32_t initial_capacity = uint32_t(MIN<uint64_t>(
            uint64_t(STREAMING_DEFAULT_MIN_CHUNKS_IN_VRAM) * ATLAS_PAGES_PER_MAX_CHUNK, uint64_t(page_ceiling)));
    if (rd) {
        const uint64_t persistent_bytes64 = uint64_t(initial_capacity) * _atlas_page_bytes();
        if (persistent_bytes64 == 0 || persistent_bytes64 > uint64_t(UINT32_MAX)) {
            if (!failed_init_warning_emitted) {
                ERR_PRINT(vformat("[Streaming] Empty initialization failed: persistent buffer size overflow (%s bytes, max=%u).",
                        String::num_uint64(persistent_bytes64), UINT32_MAX));
                failed_init_warning_emitted = true;
            }
            persistent_buffer = RID();
            persistent_buffer_size = 0;
        } else {
            persistent_buffer_size = static_cast<uint32_t>(persistent_bytes64);
            persistent_buffer = rd->storage_buffer_create(persistent_buffer_size);
            rd->set_resource_name(persistent_buffer, "GS_Streaming_PersistentBuffer");
            pool_placement.placement = _record_persistent_buffer_placement(rd, persistent_buffer, persistent_buffer_size, "initialize_empty");
        }
    }

    atlas_allocator.reset(initial_capacity);
    streaming_initial_capacity = initial_capacity;
    streaming_current_capacity = initial_capacity;
    streaming_max_capacity = page_ceiling;
    streaming_grow_count = 0;
    const uint32_t runtime_capacity_max = _compute_runtime_chunk_capacity_limit();
    const bool persistent_buffer_valid = persistent_buffer.is_valid() && persistent_buffer_size > 0;
    if (effective_max_chunks == 0 || runtime_capacity_max == 0 || !persistent_buffer_valid) {
        if (!failed_init_warning_emitted) {
            ERR_PRINT(vformat("[Streaming] Empty initialization failed: runtime not loadable (effective_max=%d, runtime_capacity=%d, persistent_buffer_valid=%s, device_present=%s).",
                    effective_max_chunks,
                    runtime_capacity_max,
                    persistent_buffer_valid ? "yes" : "no",
                    rd ? "yes" : "no"));
            failed_init_warning_emitted = true;
        }
        streaming_initialized = false;
        return;
    }
    streaming_initialized = true;

    _load_quantization_config_from_project_settings();
    _refresh_quantization_dc_compatibility();
    _load_streaming_tuning_config_from_project_settings();
    _reload_debug_logging_config();

    quantization_dirty = true;
    global_atlas_registry.build_cpu_state(*this);
    global_atlas_registry.sync_to_gpu(*this, rd);

    GS_LOG_STREAMING_INFO(vformat("[Streaming] Initialized empty system (VRAM budget: %d MB, initial atlas pages: %d, max pages: %d)",
            budget.vram_regulator->get_config().budget_mb,
            streaming_initial_capacity, streaming_max_capacity));
}

void GaussianStreamingSystem::update_primary_asset_data(Ref<::GaussianData> p_data) {
    if (p_data.is_null()) {
        GS_LOG_STREAMING_WARN("[Streaming] update_primary_asset_data called with null data");
        return;
    }

    if (!streaming_initialized) {
        GS_LOG_STREAMING_WARN("[Streaming] update_primary_asset_data called before system initialized");
        return;
    }

    upload_pipeline.cancel_asset_jobs(*this, PRIMARY_ASSET_ID);
    for (uint32_t i = 0; i < chunks.size(); i++) {
        StreamingChunk &chunk = chunks[i];
        const uint64_t chunk_bytes = _chunk_atlas_bytes(PRIMARY_ASSET_ID, i, chunk); // before the run is released
        if (chunk.buffer_slot != UINT32_MAX &&
                !(chunk.upload_pending && _has_pending_upload_retirement(PRIMARY_ASSET_ID, i, chunk.buffer_slot))) {
            atlas_allocator.release_slot(_make_chunk_key(PRIMARY_ASSET_ID, i));
            chunk.buffer_slot = UINT32_MAX;
        }
        if (chunk.is_loaded) {
            if (budget.loaded_chunks_count > 0) {
                budget.loaded_chunks_count--;
            }
            const uint64_t evicted_bytes = budget.vram_usage > chunk_bytes ? chunk_bytes : budget.vram_usage;
            budget.vram_usage = budget.vram_usage > chunk_bytes ? (budget.vram_usage - chunk_bytes) : 0;
            budget.evicted_bytes_total += evicted_bytes;
        }
        chunk.is_loaded = false;
        chunk.upload_pending = false;
    }

    source_data = p_data;
    total_splat_count = source_data->get_count();
    _load_quantization_config_from_project_settings();
    if (!_create_chunks()) {
        ERR_PRINT("[Streaming] update_primary_asset_data failed: strict primary layout validation rejected chunk layout hints; disabling streaming runtime.");
        streaming_initialized = false;
        return;
    }

    // Update PRIMARY_ASSET_ID state in asset_registry.atlas_assets
    AtlasAssetState *asset = _get_asset_state(PRIMARY_ASSET_ID);
    if (asset) {
        asset->data = p_data;
        asset->sh_degree = p_data->get_sh_degree();
        asset->bounds = p_data->get_aabb();
        asset->metadata_dirty = true;
        asset->generation = _advance_asset_generation(PRIMARY_ASSET_ID);
    }
    _refresh_quantization_dc_compatibility();

    visibility.clear_visible_state();
    scheduler.visible_scan_cursor = 0;
    scheduler.prefetch_scan_cursor = 0;
    scheduler.sync_fallback_chunk_load_queue.clear();
    scheduler.sync_fallback_chunk_load_set.clear();
    scheduler.sync_fallback_chunk_load_queue_read_idx = 0;
    scheduler.last_sync_fallback_queue_depth = 0;
    scheduler.force_sync_fallback_due_to_async_stall = false;
    frame_data[current_frame_idx].visible_chunks.clear();

    if (is_per_chunk_quantization_enabled()) {
        quantization_dirty = true;
    }
    quantization_cpu_cache_valid = false;
    global_atlas_registry.mark_asset_registry_dirty();
}


void GaussianStreamingSystem::set_config_overrides(const ConfigOverrides &p_overrides) {
    config_overrides = p_overrides;
    config_overrides_active = p_overrides.has_any_override();
    config_dirty = true;
    eviction_controller.invalidate_candidate_cache();
}

void GaussianStreamingSystem::clear_config_overrides() {
    config_overrides = ConfigOverrides();
    config_overrides_active = false;
    config_dirty = true;
    eviction_controller.invalidate_candidate_cache();
}

void GaussianStreamingSystem::set_io_chunk_layout_hints(const Vector<ChunkLayoutHint> &p_hints, uint32_t p_asset_id) {
    asset_registry.io_chunk_layout_hints = p_hints;
    eviction_controller.invalidate_resident_tracking();
    if (asset_registry.io_chunk_layout_hints.is_empty()) {
        asset_registry.io_chunk_layout_asset_id = INVALID_ASSET_ID;
        return;
    }

    // Keep hints bound to a deterministic asset across frames to avoid
    // nondeterministic consumption in multi-asset registration order.
    asset_registry.io_chunk_layout_asset_id = p_asset_id;
}

void GaussianStreamingSystem::set_primary_chunk_layout(const Vector<ChunkLayoutHint> &p_hints, const Vector<uint32_t> &p_source_indices) {
    bool hints_changed = asset_registry.primary_chunk_layout_hints.size() != p_hints.size();
    if (!hints_changed) {
        for (int i = 0; i < p_hints.size(); i++) {
            const ChunkLayoutHint &prev = asset_registry.primary_chunk_layout_hints[i];
            const ChunkLayoutHint &next = p_hints[i];
            if (prev.start_idx != next.start_idx ||
                    prev.count != next.count ||
                    prev.source_index_offset != next.source_index_offset ||
                    prev.source_indices_remapped != next.source_indices_remapped ||
                    prev.bounds.position != next.bounds.position ||
                    prev.bounds.size != next.bounds.size ||
                    prev.center != next.center ||
                    !Math::is_equal_approx(prev.radius, next.radius)) {
                hints_changed = true;
                break;
            }
        }
    }

    bool indices_changed = asset_registry.primary_chunk_layout_source_indices.size() != static_cast<uint32_t>(p_source_indices.size());
    if (!indices_changed) {
        for (uint32_t i = 0; i < p_source_indices.size(); i++) {
            if (asset_registry.primary_chunk_layout_source_indices[i] != p_source_indices[i]) {
                indices_changed = true;
                break;
            }
        }
    }

    if (!hints_changed && !indices_changed) {
        return;
    }
    eviction_controller.invalidate_resident_tracking();

    asset_registry.primary_chunk_layout_hints = p_hints;
    asset_registry.primary_chunk_layout_source_indices.clear();
    asset_registry.primary_chunk_layout_source_indices.resize(p_source_indices.size());
    for (uint32_t i = 0; i < p_source_indices.size(); i++) {
        asset_registry.primary_chunk_layout_source_indices[i] = p_source_indices[i];
    }

    if (streaming_initialized) {
        if (source_data.is_valid()) {
            update_primary_asset_data(source_data);
        } else {
            AtlasAssetState *primary_asset = _get_asset_state(PRIMARY_ASSET_ID);
            if (primary_asset && primary_asset->payload_source.is_valid() && primary_asset->payload_source->is_valid()) {
                _create_chunks();
                visibility.clear_visible_state();
                primary_asset = _get_asset_state(PRIMARY_ASSET_ID);
                if (primary_asset) {
                    primary_asset->uses_primary_chunks = true;
                    primary_asset->metadata_dirty = true;
                    primary_asset->generation = _advance_asset_generation(PRIMARY_ASSET_ID);
                }
                quantization_dirty = true;
                quantization_cpu_cache_valid = false;
                global_atlas_registry.mark_asset_registry_dirty();
            }
        }
    }
}

void GaussianStreamingSystem::begin_residency_requests() {
    asset_registry.request_generation++;
    if (asset_registry.request_generation == 0) {
        asset_registry.request_generation = 1;
    }
    for (uint32_t asset_id : asset_registry.atlas_asset_order) {
        AtlasAssetState *asset = _get_asset_state(asset_id);
        if (!asset) {
            continue;
        }
        asset->requested_chunks.clear();
    }
    asset_registry.request_collection_active = true;
    asset_registry.request_pending = false;
}

Error GaussianStreamingSystem::request_chunk_residency(uint32_t asset_id, uint32_t chunk_id, uint32_t lod_level) {
    AtlasAssetState *asset = _get_asset_state(asset_id);
    if (!asset) {
        ERR_PRINT(vformat("[Streaming] request_chunk_residency ignored: asset %d is not registered.", asset_id));
        return ERR_DOES_NOT_EXIST;
    }
    LocalVector<StreamingChunk> &asset_chunks = _get_asset_chunks(*asset);
    if (chunk_id >= asset_chunks.size()) {
        ERR_PRINT(vformat("[Streaming] request_chunk_residency ignored: asset %d chunk %d is out of range (chunk_count=%d).",
                asset_id, chunk_id, asset_chunks.size()));
        return ERR_INVALID_PARAMETER;
    }
    if (!asset_registry.request_collection_active) {
        begin_residency_requests();
    }
    const uint32_t safe_lod = MIN(lod_level, MAX_REQUESTED_LOD);
    RequestedChunkState &state = asset->requested_chunk_state[chunk_id];
    if (state.stamp != asset_registry.request_generation) {
        state.stamp = asset_registry.request_generation;
        state.lod_mask = 0;
        asset->requested_chunks.push_back(chunk_id);
    }
    state.request_generation = asset_registry.request_generation;
    state.request_state = GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_COLLECTED;
    state.request_result = GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_COLLECTED;
    state.request_error = OK;
    state.lod_mask |= (1u << safe_lod);
    asset_registry.request_pending = true;
    return OK;
}

Error GaussianStreamingSystem::request_asset_residency(uint32_t asset_id, uint32_t lod_level) {
    AtlasAssetState *asset = _get_asset_state(asset_id);
    if (!asset) {
        ERR_PRINT(vformat("[Streaming] request_asset_residency ignored: asset %d is not registered.", asset_id));
        return ERR_DOES_NOT_EXIST;
    }
    if (!asset->data.is_valid() && !asset->payload_source.is_valid()) {
        ERR_PRINT(vformat("[Streaming] request_asset_residency ignored: asset %d has no data or payload source.", asset_id));
        return ERR_DOES_NOT_EXIST;
    }
    LocalVector<StreamingChunk> &asset_chunks = _get_asset_chunks(*asset);
    if (asset_chunks.is_empty()) {
        ERR_PRINT(vformat("[Streaming] request_asset_residency ignored: asset %d has zero chunks.", asset_id));
        return ERR_DOES_NOT_EXIST;
    }
    const uint32_t safe_lod = MIN(lod_level, MAX_REQUESTED_LOD);
    Error last_error = OK;
    for (uint32_t i = 0; i < asset_chunks.size(); i++) {
        const Error err = request_chunk_residency(asset_id, i, safe_lod);
        if (err != OK && last_error == OK) {
            last_error = err;
        }
    }
    return last_error;
}

void GaussianStreamingSystem::finalize_residency_requests() {
    asset_registry.request_collection_active = false;
}

Dictionary GaussianStreamingSystem::get_residency_request_status(uint32_t asset_id, uint32_t chunk_id) const {
    return _build_residency_request_status(asset_id, chunk_id);
}

bool GaussianStreamingSystem::_is_requested_chunk_in_current_generation(const AtlasAssetState &asset, uint32_t chunk_id) const {
    const RequestedChunkState *state = asset.requested_chunk_state.getptr(chunk_id);
    return state && state->stamp == asset_registry.request_generation;
}

void GaussianStreamingSystem::_update_requested_chunk_state(
        AtlasAssetState &asset, uint32_t chunk_id, uint8_t request_state, uint8_t request_result, Error request_error) {
    const RequestedChunkState *state = asset.requested_chunk_state.getptr(chunk_id);
    if (!state || state->stamp == 0) {
        return;
    }
    _update_requested_chunk_state_for_generation(
            asset,
            chunk_id,
            state->stamp,
            request_state,
            request_result,
            request_error);
}

void GaussianStreamingSystem::_update_requested_chunk_state_for_generation(
        AtlasAssetState &asset, uint32_t chunk_id, uint64_t request_generation,
        uint8_t request_state, uint8_t request_result, Error request_error) {
    RequestedChunkState *state = asset.requested_chunk_state.getptr(chunk_id);
    if (!state || state->stamp == 0 || state->stamp != request_generation) {
        return;
    }
    state->request_state = request_state;
    state->request_result = request_result;
    state->request_generation = request_generation;
    state->request_error = request_error;
}

StringName GaussianStreamingSystem::_residency_request_state_name(uint8_t request_state) {
    switch (request_state) {
        case GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_COLLECTED:
            return StringName("collected");
        case GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_QUEUED:
            return StringName("queued");
        case GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_DEFERRED:
            return StringName("deferred");
        case GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_SATISFIED:
            return StringName("satisfied");
        case GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_FAILED:
            return StringName("failed");
        case GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_IDLE:
        default:
            return StringName("idle");
    }
}

StringName GaussianStreamingSystem::_residency_request_error_name(Error request_error) {
    switch (request_error) {
        case OK:
            return StringName("ok");
        case ERR_BUSY:
            return StringName("busy");
        case ERR_UNAVAILABLE:
            return StringName("unavailable");
        case ERR_DOES_NOT_EXIST:
            return StringName("does_not_exist");
        case ERR_INVALID_PARAMETER:
            return StringName("invalid_parameter");
        case FAILED:
            return StringName("failed");
        default:
            return StringName("unknown");
    }
}

bool GaussianStreamingSystem::_is_terminal_residency_request_error(Error request_error) {
    switch (request_error) {
        case ERR_BUSY:
        case OK:
            return false;
        case ERR_UNAVAILABLE:
        case ERR_DOES_NOT_EXIST:
        case ERR_INVALID_PARAMETER:
        case FAILED:
        default:
            return true;
    }
}

Dictionary GaussianStreamingSystem::_build_residency_request_status(uint32_t asset_id, uint32_t chunk_id) const {
    Dictionary status;
    status["asset_id"] = static_cast<int64_t>(asset_id);
    status["chunk_id"] = static_cast<int64_t>(chunk_id);
    status["request_generation"] = static_cast<int64_t>(asset_registry.request_generation);
    status["request_collection_active"] = asset_registry.request_collection_active;
    status["request_pending"] = asset_registry.request_pending;
    status["request_generation_current"] = int64_t(0);
    status["request_status_generation"] = int64_t(0);
    status["request_status_current_generation"] = false;
    status["request_error"] = int64_t(OK);
    status["request_error_name"] = _residency_request_error_name(OK);
    status["lod_mask"] = int64_t(0);
    status["stale_request_generation"] = int64_t(0);
    status["stale_request_state"] = static_cast<int64_t>(GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_IDLE);
    status["stale_request_state_name"] = _residency_request_state_name(GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_IDLE);
    status["stale_request_result"] = static_cast<int64_t>(GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_IDLE);
    status["stale_request_result_name"] = _residency_request_state_name(GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_IDLE);
    status["stale_request_error"] = int64_t(OK);
    status["stale_request_error_name"] = _residency_request_error_name(OK);

    const AtlasAssetState *asset = _get_asset_state(asset_id);
    if (!asset) {
        status["requested"] = false;
        status["request_state"] = static_cast<int64_t>(GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_FAILED);
        status["request_state_name"] = _residency_request_state_name(GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_FAILED);
        status["request_result"] = static_cast<int64_t>(GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_FAILED);
        status["request_result_name"] = _residency_request_state_name(GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_FAILED);
        return status;
    }

    const LocalVector<StreamingChunk> &asset_chunks = _get_asset_chunks(*asset);
    if (chunk_id >= asset_chunks.size()) {
        status["requested"] = false;
        status["request_state"] = static_cast<int64_t>(GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_FAILED);
        status["request_state_name"] = _residency_request_state_name(GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_FAILED);
        status["request_result"] = static_cast<int64_t>(GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_FAILED);
        status["request_result_name"] = _residency_request_state_name(GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_FAILED);
        return status;
    }

    const RequestedChunkState *state = asset->requested_chunk_state.getptr(chunk_id);
    const bool requested = _is_requested_chunk_in_current_generation(*asset, chunk_id);
    const bool has_recorded_status = state && state->request_generation != 0;
    const uint8_t request_state = has_recorded_status ? state->request_state : GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_IDLE;
    const uint8_t request_result = has_recorded_status ? state->request_result : GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_IDLE;
    const Error request_error = has_recorded_status ? static_cast<Error>(state->request_error) : OK;
    const bool stale_request = has_recorded_status && state->request_generation != asset_registry.request_generation;
    status["requested"] = requested;
    if (requested) {
        status["request_generation_current"] = static_cast<int64_t>(state->stamp);
        status["lod_mask"] = static_cast<int64_t>(state->lod_mask);
    }
    if (has_recorded_status) {
        status["request_status_generation"] = static_cast<int64_t>(state->request_generation);
        status["request_status_current_generation"] = state->request_generation == asset_registry.request_generation;
    }
    status["request_state"] = static_cast<int64_t>(request_state);
    status["request_state_name"] = _residency_request_state_name(request_state);
    status["request_result"] = static_cast<int64_t>(request_result);
    status["request_result_name"] = _residency_request_state_name(request_result);
    status["request_error"] = static_cast<int64_t>(request_error);
    status["request_error_name"] = _residency_request_error_name(request_error);
    if (stale_request) {
        status["stale_request_generation"] = static_cast<int64_t>(state->request_generation);
        status["stale_request_state"] = static_cast<int64_t>(request_state);
        status["stale_request_state_name"] = _residency_request_state_name(request_state);
        status["stale_request_result"] = static_cast<int64_t>(request_result);
        status["stale_request_result_name"] = _residency_request_state_name(request_result);
        status["stale_request_error"] = static_cast<int64_t>(request_error);
        status["stale_request_error_name"] = _residency_request_error_name(request_error);
    }
    return status;
}

void GaussianStreamingSystem::register_asset(uint32_t asset_id, const Ref<GaussianData> &p_data) {
    if (asset_id == PRIMARY_ASSET_ID || p_data.is_null()) {
        return;
    }

    const bool strict_layout_validation = _layout_hint_strict_validation_enabled();

    auto build_asset_chunks = [&](LocalVector<StreamingChunk> &out_chunks) -> bool {
        bool used_io_layout = false;
        const bool can_try_io_layout = config_overrides.override_io_source &&
                !asset_registry.io_chunk_layout_hints.is_empty() &&
                (asset_registry.io_chunk_layout_asset_id == INVALID_ASSET_ID || asset_registry.io_chunk_layout_asset_id == asset_id);
        if (can_try_io_layout) {
            used_io_layout = _build_chunks_from_layout_hints(p_data, asset_registry.io_chunk_layout_hints, out_chunks);
            if (used_io_layout) {
                asset_registry.io_chunk_layout_asset_id = asset_id;
            } else {
                const String fallback_message = _layout_hint_record_failure(
                        this,
                        LayoutHintUsage::IO,
                        vformat("io_asset_%d", asset_id),
                        strict_layout_validation);
                if (strict_layout_validation) {
                    ERR_PRINT(vformat("%s [strict_mode=enabled]", fallback_message));
                    return false;
                }
                WARN_PRINT(vformat("%s; falling back to contiguous chunk partitioning.", fallback_message));
            }
        }
        if (!used_io_layout) {
            _build_chunks_for_data(p_data, out_chunks);
        }
        return true;
    };

    AtlasAssetState *existing = _get_asset_state(asset_id);
    if (!existing) {
        LocalVector<StreamingChunk> initial_chunks;
        if (!build_asset_chunks(initial_chunks)) {
            ERR_FAIL_MSG(vformat("[Streaming] Strict layout hint validation rejected IO chunk layout for asset %d.", asset_id));
        }

        const uint32_t next_generation = _advance_asset_generation(asset_id);
        AtlasAssetState asset;
        asset.asset_id = asset_id;
        asset.data = p_data;
        asset.uses_primary_chunks = false;
        asset.lod_count = 1;
        asset.sh_degree = p_data->get_sh_degree();
        asset.bounds = p_data->get_aabb();
        asset.metadata_dirty = true;
        asset.generation = next_generation;
        asset.asset_chunks = std::move(initial_chunks);
        asset.dense_id = _alloc_dense_id(asset_id);
        asset_registry.atlas_assets.insert(asset_id, asset);
        asset_registry.atlas_asset_order.push_back(asset_id);
    } else {
        LocalVector<StreamingChunk> rebuilt_chunks;
        if (!build_asset_chunks(rebuilt_chunks)) {
            ERR_FAIL_MSG(vformat("[Streaming] Strict layout hint validation rejected IO chunk layout for asset %d.", asset_id));
        }
        const uint32_t next_generation = _advance_asset_generation(asset_id);
        upload_pipeline.cancel_asset_jobs(*this, asset_id);
        LocalVector<StreamingChunk> &existing_chunks = _get_asset_chunks(*existing);
        for (uint32_t i = 0; i < existing_chunks.size(); i++) {
            StreamingChunk &chunk = existing_chunks[i];
            const uint64_t chunk_bytes = _chunk_atlas_bytes(asset_id, i, chunk); // before the run is released
            if (chunk.buffer_slot != UINT32_MAX &&
                    !(chunk.upload_pending && _has_pending_upload_retirement(asset_id, i, chunk.buffer_slot))) {
                atlas_allocator.release_slot(_make_chunk_key(asset_id, i));
                chunk.buffer_slot = UINT32_MAX;
            }
            if (chunk.is_loaded) {
                if (budget.loaded_chunks_count > 0) {
                    budget.loaded_chunks_count--;
                }
                const uint64_t evicted_bytes = budget.vram_usage > chunk_bytes ? chunk_bytes : budget.vram_usage;
                budget.vram_usage = budget.vram_usage > chunk_bytes ? (budget.vram_usage - chunk_bytes) : 0;
                budget.evicted_bytes_total += evicted_bytes;
            }
            chunk.is_loaded = false;
            chunk.upload_pending = false;
        }
        if (existing->dense_id == INVALID_ASSET_ID) {
            existing->dense_id = _alloc_dense_id(asset_id);
        }
        asset_registry.asset_id_to_dense[asset_id] = existing->dense_id;
        existing->data = p_data;
        existing->uses_primary_chunks = false;
        existing->lod_count = 1;
        existing->sh_degree = p_data->get_sh_degree();
        existing->bounds = p_data->get_aabb();
        existing->requested_chunks.clear();
        existing->requested_chunk_state.clear();
        existing->metadata_dirty = true;
        existing->asset_chunks = std::move(rebuilt_chunks);
        existing->generation = next_generation;
    }

    if (per_chunk_quantization_enabled) {
        quantization_dirty = true;
    }
    quantization_cpu_cache_valid = false;
    _refresh_quantization_dc_compatibility();
    eviction_controller.invalidate_resident_tracking();

    global_atlas_registry.mark_asset_registry_dirty();
}

void GaussianStreamingSystem::unregister_asset(uint32_t asset_id) {
    if (asset_id == PRIMARY_ASSET_ID) {
        return;
    }

    AtlasAssetState *asset = _get_asset_state(asset_id);
    if (!asset) {
        return;
    }

    asset->generation = _advance_asset_generation(asset_id);
    upload_pipeline.cancel_asset_jobs(*this, asset_id);

    LocalVector<StreamingChunk> &asset_chunks = _get_asset_chunks(*asset);
    for (uint32_t i = 0; i < asset_chunks.size(); i++) {
        StreamingChunk &chunk = asset_chunks[i];
        const uint64_t chunk_bytes = _chunk_atlas_bytes(asset_id, i, chunk); // before the run is released
        if (chunk.buffer_slot != UINT32_MAX &&
                !(chunk.upload_pending && _has_pending_upload_retirement(asset_id, i, chunk.buffer_slot))) {
            atlas_allocator.release_slot(_make_chunk_key(asset_id, i));
            chunk.buffer_slot = UINT32_MAX;
        }
        if (chunk.is_loaded) {
            if (budget.loaded_chunks_count > 0) {
                budget.loaded_chunks_count--;
            }
            const uint64_t evicted_bytes = budget.vram_usage > chunk_bytes ? chunk_bytes : budget.vram_usage;
            budget.vram_usage = budget.vram_usage > chunk_bytes ? (budget.vram_usage - chunk_bytes) : 0;
            budget.evicted_bytes_total += evicted_bytes;
        }
        chunk.is_loaded = false;
        chunk.upload_pending = false;
    }

    const uint32_t dense_id = asset->dense_id;
    asset_registry.atlas_assets.erase(asset_id);
    for (uint32_t i = 0; i < asset_registry.atlas_asset_order.size(); i++) {
        if (asset_registry.atlas_asset_order[i] == asset_id) {
            asset_registry.atlas_asset_order.remove_at(i);
            break;
        }
    }
    asset_registry.asset_id_to_dense.erase(asset_id);
    _release_dense_id(dense_id);
    if (asset_registry.io_chunk_layout_asset_id == asset_id) {
        asset_registry.io_chunk_layout_asset_id = INVALID_ASSET_ID;
    }

    global_atlas_registry.mark_asset_registry_dirty();
    quantization_dirty = true;
    quantization_cpu_cache_valid = false;
    _refresh_quantization_dc_compatibility();
    eviction_controller.invalidate_resident_tracking();
}

void GaussianStreamingSystem::set_chunk_payload_source(uint32_t asset_id, const Ref<ChunkPayloadSource> &p_source) {
    AtlasAssetState *asset = _get_asset_state(asset_id);
    ERR_FAIL_NULL_MSG(asset, vformat("[Streaming] set_chunk_payload_source: asset %d not registered.", asset_id));
    if (asset_id == PRIMARY_ASSET_ID && asset->payload_source != p_source) {
        upload_pipeline.reset_queue_observations();
        budget.stale_generation_publications = 0;
    }
    asset->payload_source = p_source;
    if (asset_id == PRIMARY_ASSET_ID && p_source.is_valid() && p_source->is_valid()) {
        if (source_data.is_null()) {
            total_splat_count = p_source->get_count();
        }
        asset->uses_primary_chunks = true;
        asset->sh_degree = p_source->get_sh_degree();
        asset->bounds = p_source->get_bounds();
        asset->metadata_dirty = true;
        asset->generation = _advance_asset_generation(PRIMARY_ASSET_ID);
        if (source_data.is_null()) {
            _create_chunks();
            visibility.clear_visible_state();
            asset = _get_asset_state(asset_id);
            if (asset) {
                asset->payload_source = p_source;
                asset->uses_primary_chunks = true;
                asset->sh_degree = p_source->get_sh_degree();
                asset->bounds = p_source->get_bounds();
                asset->metadata_dirty = true;
            }
        }
        quantization_dirty = true;
        quantization_cpu_cache_valid = false;
        global_atlas_registry.mark_asset_registry_dirty();
    }
}

void GaussianStreamingSystem::detach_source_data(uint32_t asset_id) {
    AtlasAssetState *asset = _get_asset_state(asset_id);
    ERR_FAIL_NULL_MSG(asset, vformat("[Streaming] detach_source_data: asset %d not registered.", asset_id));

    if (asset->payload_source.is_null()) {
        WARN_PRINT(vformat("[Streaming] detach_source_data: asset %d has no payload source; refusing to detach.", asset_id));
        return;
    }
    asset->data.unref();

    // For the primary asset, also release the system-level source_data reference.
    if (asset_id == PRIMARY_ASSET_ID) {
        source_data.unref();
    }
}

void GaussianStreamingSystem::_refresh_quantization_dc_compatibility() {
    bool compatible = true;
    for (const KeyValue<uint32_t, AtlasAssetState> &E : asset_registry.atlas_assets) {
        if (!_data_has_uniform_dc_encoding(E.value.data)) {
            compatible = false;
            break;
        }
    }

    if (per_chunk_quantization_dc_compatible == compatible) {
        return;
    }

    // #513: is_per_chunk_quantization_enabled() == (per_chunk_quantization_enabled &&
    // per_chunk_quantization_dc_compatible) drives the effective atlas byte stride
    // (_atlas_gaussian_stride_bytes(): 80 B quantized vs 144 B raw). Flipping
    // per_chunk_quantization_dc_compatible here can change that effective stride while
    // chunks packed at the OLD stride are still resident in the atlas (e.g. registering a
    // mixed-DC asset while another asset's chunks are loaded). Leaving them resident would
    // make the renderer reinterpret 80 B payloads at 144 B (or vice-versa) -> GPU data
    // corruption, and skew budget.vram_usage when they are later decremented at the *new*
    // stride (silently clamped at 0). Fail closed: when the effective stride changes, evict
    // every resident chunk BEFORE committing the flip, so the decrement uses the correct old
    // stride and nothing is ever read at a mismatched stride. The scheduler re-requests and
    // re-uploads the evicted chunks at the new stride on subsequent frames.
    const bool effective_stride_changes =
            per_chunk_quantization_enabled && (per_chunk_quantization_dc_compatible != compatible);
    if (effective_stride_changes) {
        _evict_all_resident_chunks_for_stride_change();
    }

    per_chunk_quantization_dc_compatible = compatible;
    quantization_dirty = true;
    quantization_cpu_cache_valid = false;
    global_atlas_registry.mark_asset_registry_dirty();
    if (!compatible) {
        WARN_PRINT_ONCE("[Quantization] Disabled per-chunk quantization for mixed DC-encoding assets; using the non-quantized upload path.");
    }
}

void GaussianStreamingSystem::_evict_all_resident_chunks_for_stride_change() {
    // Must run BEFORE per_chunk_quantization_dc_compatible is flipped: _unload_chunk()
    // decrements budget.vram_usage by _chunk_atlas_bytes() (page run * stride), and while
    // the flag still holds its old value that stride matches the one each chunk was loaded and
    // accounted at -- so the payload accounting returns exactly to its pre-load baseline
    // instead of skewing. Iterate by index; _unload_chunk() mutates chunks in place and never
    // removes entries, so the traversal stays valid. Snapshot the asset-order list because
    // _unload_chunk() does not touch it, keeping the outer loop stable.
    for (uint32_t i = 0; i < asset_registry.atlas_asset_order.size(); i++) {
        const uint32_t asset_id = asset_registry.atlas_asset_order[i];
        AtlasAssetState *asset = _get_asset_state(asset_id);
        if (!asset) {
            continue;
        }
        LocalVector<StreamingChunk> &asset_chunks = _get_asset_chunks(*asset);
        for (uint32_t chunk_idx = 0; chunk_idx < asset_chunks.size(); chunk_idx++) {
            if (asset_chunks[chunk_idx].is_loaded) {
                _unload_chunk(asset_id, chunk_idx);
                // BV-08a: a mandatory reload at the new stride is no refetch, and no thrash.
                asset_chunks[chunk_idx].last_evicted_usec = 0;
            }
        }
    }
}

uint32_t GaussianStreamingSystem::get_dense_asset_id(uint32_t asset_id) const {
    if (const uint32_t *dense = asset_registry.asset_id_to_dense.getptr(asset_id)) {
        return *dense;
    }
    return INVALID_ASSET_ID;
}

bool GaussianStreamingSystem::remap_instance_asset_ids(LocalVector<InstanceDataGPU> &p_instances, bool p_warn_on_missing) const {
    bool ok = true;
    for (uint32_t i = 0; i < p_instances.size(); i++) {
        const uint32_t incoming_asset_id = p_instances[i].ids[0];
        const uint32_t incoming_dense_generation = p_instances[i].placement_pad[1];
        uint32_t dense_id = INVALID_ASSET_ID;
        uint32_t dense_generation = 0;

        if (const uint32_t *dense_from_external = asset_registry.asset_id_to_dense.getptr(incoming_asset_id)) {
            dense_id = *dense_from_external;
            dense_generation = _get_dense_generation(dense_id);
        } else if (incoming_asset_id < asset_registry.dense_to_asset_id.size()) {
            const uint32_t mapped_asset = asset_registry.dense_to_asset_id[incoming_asset_id];
            const uint32_t mapped_generation = _get_dense_generation(incoming_asset_id);
            if (mapped_asset != INVALID_ASSET_ID &&
                    mapped_generation != 0 &&
                    incoming_dense_generation == mapped_generation) {
                dense_id = incoming_asset_id;
                dense_generation = mapped_generation;
            } else {
                ok = false;
                if (p_warn_on_missing) {
                    WARN_PRINT_ONCE(vformat("[Streaming] Stale dense asset mapping detected (dense_id=%u, generation=%u); rejecting instance mapping.",
                            incoming_asset_id, incoming_dense_generation));
                }
            }
        } else {
            ok = false;
            if (p_warn_on_missing) {
                WARN_PRINT_ONCE(vformat("[Streaming] Instance asset_id %u is not registered; rejecting instance mapping.", incoming_asset_id));
            }
        }

        if (dense_id == INVALID_ASSET_ID || dense_generation == 0) {
            continue;
        }

        p_instances[i].ids[0] = dense_id;
        p_instances[i].placement_pad[1] = dense_generation;
    }
    return ok;
}

bool GaussianStreamingSystem::_create_chunks() {
    asset_registry.primary_chunk_source_indices.clear();
    primary_chunk_layout_metrics.reset();
    const bool strict_layout_validation = _layout_hint_strict_validation_enabled();
    AtlasAssetState *primary_asset = _get_asset_state(PRIMARY_ASSET_ID);
    const Ref<ChunkPayloadSource> primary_payload_source = primary_asset ? primary_asset->payload_source : Ref<ChunkPayloadSource>();
    bool built_from_primary_layout = false;
	if (!asset_registry.primary_chunk_layout_hints.is_empty()) {
        built_from_primary_layout = _build_primary_chunks_from_layout_hints(
                source_data,
                asset_registry.primary_chunk_layout_hints,
                asset_registry.primary_chunk_layout_source_indices,
                chunks);
        if (!built_from_primary_layout) {
            const String fallback_message = _layout_hint_record_failure(
                    this,
                    LayoutHintUsage::PRIMARY,
                    "primary_asset",
                    strict_layout_validation);
            if (strict_layout_validation) {
                ERR_PRINT(vformat("%s [strict_mode=enabled]", fallback_message));
                return false;
            }
            WARN_PRINT(vformat("%s; falling back to runtime contiguous chunk partitioning.", fallback_message));
        }
    }
    if (!built_from_primary_layout) {
        if (source_data.is_valid()) {
            _build_chunks_for_data(source_data, chunks);
        } else {
            _build_chunks_for_payload_source(primary_payload_source, chunks);
        }
    }
    _refresh_primary_chunk_layout_metrics();
    eviction_controller.invalidate_resident_tracking();
    GS_LOG_STREAMING_INFO(vformat(
            "[Streaming] Created %d chunks with precomputed AABBs for frustum culling (spatial=%s avg_radius_ratio=%.4f volume_ratio=%.4f)",
            chunks.size(),
            primary_chunk_layout_metrics.spatial_partition_enabled ? "yes" : "no",
            primary_chunk_layout_metrics.avg_chunk_radius_ratio,
            primary_chunk_layout_metrics.bounds_volume_ratio));
    return true;
}

bool GaussianStreamingSystem::_build_primary_chunks_from_layout_hints(const Ref<GaussianData> &p_data,
        const Vector<ChunkLayoutHint> &p_hints, const LocalVector<uint32_t> &p_source_indices, LocalVector<StreamingChunk> &out_chunks) {
    out_chunks.clear();
    asset_registry.primary_chunk_source_indices.clear();
    AtlasAssetState *primary_asset = _get_asset_state(PRIMARY_ASSET_ID);
    const Ref<ChunkPayloadSource> primary_payload_source = primary_asset ? primary_asset->payload_source : Ref<ChunkPayloadSource>();
    const bool has_resident_data = p_data.is_valid();
    const bool has_payload_source = primary_payload_source.is_valid() && primary_payload_source->is_valid();
    if (!has_resident_data && !has_payload_source) {
        _layout_hint_set_last_failure(this, LayoutHintUsage::PRIMARY, LayoutHintValidationFailure{
                LayoutHintFailureReason::DATA_NULL, -1, 0, 0 });
        return false;
    }
    if (p_hints.is_empty()) {
        _layout_hint_set_last_failure(this, LayoutHintUsage::PRIMARY, LayoutHintValidationFailure{
                LayoutHintFailureReason::HINTS_EMPTY, -1, 0, 0 });
        return false;
    }
    if (p_source_indices.is_empty()) {
        const uint32_t expected_count = has_resident_data ? p_data->get_count() : primary_payload_source->get_count();
        _layout_hint_set_last_failure(this, LayoutHintUsage::PRIMARY, LayoutHintValidationFailure{
                LayoutHintFailureReason::REMAP_SOURCE_COUNT_MISMATCH, -1, 0, static_cast<uint64_t>(expected_count) });
        return false;
    }

    const uint32_t splat_count = has_resident_data ? p_data->get_count() : primary_payload_source->get_count();
    if (splat_count == 0) {
        _layout_hint_set_last_failure(this, LayoutHintUsage::PRIMARY, LayoutHintValidationFailure{
                LayoutHintFailureReason::SPLAT_COUNT_ZERO, -1, 0, 0 });
        return false;
    }

    LayoutHintValidationFailure validation_failure;
    uint64_t total_hint_count = 0;
    uint64_t required_chunk_count = 0;
    bool saw_oversized_hint = false;
    if (!_validate_layout_hint_ranges(
                p_hints,
                p_source_indices.size(),
                true,
                true,
                false,
                false,
                validation_failure,
                total_hint_count,
                required_chunk_count,
                saw_oversized_hint)) {
        _layout_hint_set_last_failure(this, LayoutHintUsage::PRIMARY, validation_failure);
        return false;
    }
    (void)required_chunk_count;
    (void)saw_oversized_hint;
    if (total_hint_count != p_source_indices.size()) {
        _layout_hint_set_last_failure(this, LayoutHintUsage::PRIMARY, LayoutHintValidationFailure{
                LayoutHintFailureReason::REMAP_TOTAL_COUNT_MISMATCH, -1, total_hint_count, p_source_indices.size() });
        return false;
    }
    if (p_source_indices.size() != splat_count) {
        _layout_hint_set_last_failure(this, LayoutHintUsage::PRIMARY, LayoutHintValidationFailure{
                LayoutHintFailureReason::REMAP_SOURCE_COUNT_MISMATCH, -1, p_source_indices.size(), splat_count });
        return false;
    }

    Vector<uint8_t> seen;
    // #794: the zero-fill below is bounded by seen.size() and so is safe on its own,
    // but the duplicate-detection loop that follows indexes `seen` by source_idx,
    // checked only against splat_count. On a failed resize seen.size() is 0 while
    // splat_count is not, so BOTH the read (seen[source_idx], which traps via
    // CowData::get -> CRASH_BAD_INDEX exactly like the write proxy) and the write
    // (seen.write[source_idx]) go out of bounds. splat_count is asset-sized, so this
    // is a real allocation, not a token one.
    if (!gs_resize_or_fail(seen, (int64_t)splat_count, "GaussianStreamingSystem::validate remap source indices")) {
        _layout_hint_set_last_failure(this, LayoutHintUsage::PRIMARY, LayoutHintValidationFailure{
                LayoutHintFailureReason::VALIDATION_ALLOCATION_FAILED, -1, splat_count, 0 });
        return false;
    }
    for (int i = 0; i < seen.size(); i++) {
        seen.write[i] = 0;
    }
    for (uint32_t i = 0; i < p_source_indices.size(); i++) {
        const uint32_t source_idx = p_source_indices[i];
        if (source_idx >= splat_count) {
            _layout_hint_set_last_failure(this, LayoutHintUsage::PRIMARY, LayoutHintValidationFailure{
                    LayoutHintFailureReason::REMAP_SOURCE_INDEX_OUT_OF_RANGE, static_cast<int>(i), source_idx, splat_count });
            return false;
        }
        if (seen[source_idx] != 0) {
            _layout_hint_set_last_failure(this, LayoutHintUsage::PRIMARY, LayoutHintValidationFailure{
                    LayoutHintFailureReason::REMAP_SOURCE_INDEX_DUPLICATE, static_cast<int>(i), source_idx, 0 });
            return false;
        }
        seen.write[source_idx] = 1;
    }

    _layout_hint_clear_last_failure(this, LayoutHintUsage::PRIMARY);
    asset_registry.primary_chunk_source_indices.resize(p_source_indices.size());
    for (uint32_t i = 0; i < p_source_indices.size(); i++) {
        asset_registry.primary_chunk_source_indices[i] = p_source_indices[i];
    }
    out_chunks.resize(p_hints.size());
    const bool quantize = per_chunk_quantization_enabled && has_resident_data;
    if (per_chunk_quantization_enabled && !has_resident_data) {
        WARN_PRINT_ONCE("[Streaming] Per-chunk quantization is deferred for file-backed primary worlds; using unquantized chunk payloads.");
    }

    for (int i = 0; i < p_hints.size(); i++) {
        const ChunkLayoutHint &hint = p_hints[i];
        StreamingChunk &chunk = out_chunks[i];
        chunk.start_idx = hint.source_index_offset;
        chunk.count = hint.count;
        chunk.source_index_remapped = true;
        chunk.is_loaded = false;
        chunk.is_visible = true;
        chunk.upload_pending = false;
        chunk.buffer_slot = UINT32_MAX;
        chunk.quantization_computed = false;
        chunk.effective_count = chunk.count;
        chunk.center = hint.center;
        chunk.bounds = hint.bounds;
        chunk.max_radius = MAX(hint.radius, chunk.bounds.size.length() * 0.5f);

        if (quantize) {
            LocalVector<Gaussian> remapped_chunk_gaussians;
            remapped_chunk_gaussians.resize(chunk.count);
            for (uint32_t local_idx = 0; local_idx < chunk.count; local_idx++) {
                const uint64_t remap_idx = uint64_t(chunk.start_idx) + uint64_t(local_idx);
                const uint32_t source_index = asset_registry.primary_chunk_source_indices[remap_idx];
                remapped_chunk_gaussians[local_idx] = p_data->get_gaussian(source_index);
            }
            chunk.quantization.compute_from_gaussians(
                    remapped_chunk_gaussians,
                    0,
                    chunk.count,
                    quantization_position_bits,
                    quantization_scale_bits,
                    quantization_scales_enabled);
            chunk.quantization_computed = true;
        }
    }

    return true;
}

void GaussianStreamingSystem::_build_chunks_for_data(const Ref<GaussianData> &p_data, LocalVector<StreamingChunk> &out_chunks) {
    out_chunks.clear();
    if (p_data.is_null()) {
        return;
    }

    const bool build_primary_spatial = (&out_chunks == &chunks);

    // Fast path: re-hydrate chunk bookkeeping from import-time bake. Avoids
    // re-walking every splat (the dominant per-asset register cost). Schema
    // mismatch (different CHUNK_SIZE / corrupt blob) falls through to the
    // full rebuild below. When this build owns the primary spatial remap we
    // also require the bake to carry one; importers currently skip Morton
    // sort, so without this gate primary datasets would silently fall back to
    // contiguous chunks and lose culling/streaming locality.
    const bool bake_usable_for_primary =
            !build_primary_spatial || p_data->has_baked_primary_source_indices();
    if (p_data->has_baked_streaming_chunks() && p_data->get_baked_chunk_size() == CHUNK_SIZE &&
            bake_usable_for_primary) {
        if (_populate_chunks_from_bake(p_data, out_chunks, build_primary_spatial)) {
            if (build_primary_spatial) {
                const PackedInt32Array &baked_primary = p_data->get_streaming_primary_source_indices_raw();
                const uint32_t expected = p_data->get_count();
                const int n = baked_primary.size();
                // Mirror _populate_chunks_from_bake: only adopt the remap when
                // it covers the full splat range; a truncated remap would
                // alias tail splats and is rejected upstream.
                if (n > 0 && uint32_t(n) == expected) {
                    asset_registry.primary_chunk_source_indices.resize(uint32_t(n));
                    const int32_t *src = baked_primary.ptr();
                    for (int i = 0; i < n; i++) {
                        asset_registry.primary_chunk_source_indices[uint32_t(i)] = uint32_t(src[i]);
                    }
                }
            }
            return;
        }
    }

    const uint32_t splat_count = p_data->get_count();
    const uint32_t num_chunks = (splat_count + CHUNK_SIZE - 1) / CHUNK_SIZE;
    out_chunks.resize(num_chunks);
    const bool quantize = per_chunk_quantization_enabled;
    const LocalVector<Gaussian> *gaussians = quantize ? &p_data->get_gaussian_storage() : nullptr;

    // Skip Morton sort for very large datasets.  The O(N*log(N)) sort on
    // hundreds of MB followed by random-access bounds computation into
    // multi-GB gaussian storage causes stalls of 30+ seconds.  Contiguous
    // chunks are sufficient for the initial pass; proper spatial layout
    // arrives from static chunk hints via set_primary_chunk_layout().
    static constexpr uint32_t kMortonSortSplatThreshold = 2'000'000;
    const bool morton_sort_feasible = splat_count <= kMortonSortSplatThreshold;
    if (build_primary_spatial && splat_count > 0 && !morton_sort_feasible) {
        WARN_PRINT(vformat("[Streaming] Skipping Morton sort for %d splats (threshold=%d); using contiguous chunk layout.",
                splat_count, kMortonSortSplatThreshold));
    }
    if (build_primary_spatial && splat_count > 0 && morton_sort_feasible) {
        struct MortonPair {
            uint32_t morton = 0;
            uint32_t source_index = 0;
        };

        const AABB scene_bounds = p_data->get_aabb();
        LocalVector<MortonPair> morton_pairs;
        morton_pairs.resize(splat_count);
        for (uint32_t i = 0; i < splat_count; i++) {
            const Gaussian g = p_data->get_gaussian(i);
            morton_pairs[i].morton = _compute_morton_code_10(g.position, scene_bounds);
            morton_pairs[i].source_index = i;
        }
        std::sort(morton_pairs.ptr(), morton_pairs.ptr() + morton_pairs.size(),
                [](const MortonPair &a, const MortonPair &b) {
                    if (a.morton == b.morton) {
                        return a.source_index < b.source_index;
                    }
                    return a.morton < b.morton;
                });

        asset_registry.primary_chunk_source_indices.resize(splat_count);
        for (uint32_t i = 0; i < splat_count; i++) {
            asset_registry.primary_chunk_source_indices[i] = morton_pairs[i].source_index;
        }
    }

    for (uint32_t i = 0; i < num_chunks; i++) {
        StreamingChunk &chunk = out_chunks[i];
        chunk.start_idx = i * CHUNK_SIZE;
        chunk.count = MIN(CHUNK_SIZE, splat_count - chunk.start_idx);
        chunk.source_index_remapped = build_primary_spatial && morton_sort_feasible;
        if (chunk.source_index_remapped &&
                (uint64_t(chunk.start_idx) + uint64_t(chunk.count)) > asset_registry.primary_chunk_source_indices.size()) {
            WARN_PRINT_ONCE("[Streaming] Primary spatial remap index range is invalid; falling back to contiguous chunk reads.");
            chunk.source_index_remapped = false;
        }
        chunk.is_loaded = false;
        chunk.is_visible = true;
        chunk.upload_pending = false;
        chunk.buffer_slot = UINT32_MAX;
        chunk.quantization_computed = false;
        chunk.effective_count = chunk.count;

        // Precompute chunk center and AABB from actual splat positions
        Vector3 center = Vector3();
        AABB bounds;
        bool bounds_initialized = false;
        float max_radius = 0.0f;
        LocalVector<Gaussian> remapped_chunk_gaussians;
        if (quantize && chunk.source_index_remapped && chunk.count > 0) {
            remapped_chunk_gaussians.resize(chunk.count);
        }

        for (uint32_t local_idx = 0; local_idx < chunk.count; local_idx++) {
            uint32_t source_index = chunk.start_idx + local_idx;
            if (chunk.source_index_remapped) {
                const uint64_t remap_idx = uint64_t(chunk.start_idx) + uint64_t(local_idx);
                source_index = asset_registry.primary_chunk_source_indices[remap_idx];
            }
            const Gaussian g = p_data->get_gaussian(source_index);
            if (!remapped_chunk_gaussians.is_empty()) {
                remapped_chunk_gaussians[local_idx] = g;
            }
            Vector3 pos = g.position;
            center += pos;

            // Compute splat radius from scale (conservative estimate)
            float radius = MAX(MAX(g.scale.x, g.scale.y), g.scale.z);
            max_radius = MAX(max_radius, radius);
            AABB splat_aabb(pos - Vector3(radius, radius, radius), Vector3(radius * 2, radius * 2, radius * 2));

            if (!bounds_initialized) {
                bounds = splat_aabb;
                bounds_initialized = true;
            } else {
                bounds = bounds.merge(splat_aabb);
            }
        }

        if (chunk.count > 0) {
            center /= float(chunk.count);
        }
        chunk.center = center;
        chunk.max_radius = max_radius;
        chunk.bounds = bounds;
        if (quantize && gaussians) {
            if (chunk.source_index_remapped && remapped_chunk_gaussians.size() == chunk.count) {
                chunk.quantization.compute_from_gaussians(
                        remapped_chunk_gaussians,
                        0,
                        chunk.count,
                        quantization_position_bits,
                        quantization_scale_bits,
                        quantization_scales_enabled);
                chunk.quantization_computed = true;
            } else {
                chunk.quantization.compute_from_gaussians(
                        *gaussians,
                        chunk.start_idx,
                        chunk.count,
                        quantization_position_bits,
                        quantization_scale_bits,
                        quantization_scales_enabled);
                chunk.quantization_computed = true;
            }
        }
    }
}

bool GaussianStreamingSystem::_populate_chunks_from_bake(const Ref<GaussianData> &p_data, LocalVector<StreamingChunk> &out_chunks, bool p_build_primary_spatial) {
    if (p_data.is_null()) {
        return false;
    }
    if (p_data->get_baked_chunk_size() != CHUNK_SIZE) {
        return false;
    }
    Vector<StreamingChunkBakeRecord> records;
    if (!StreamingChunkBakeIO::deserialize_records(p_data->get_streaming_chunk_records_raw(), records)) {
        return false;
    }

    const uint32_t splat_count = p_data->get_count();
    const uint32_t expected_num_chunks = (splat_count + CHUNK_SIZE - 1) / CHUNK_SIZE;
    if (uint32_t(records.size()) != expected_num_chunks) {
        return false;
    }

    const PackedInt32Array &baked_primary = p_data->get_streaming_primary_source_indices_raw();
    const bool has_baked_primary = !baked_primary.is_empty();
    // Only enable per-chunk source remap when the baked remap covers every
    // splat. A truncated/corrupt remap (e.g. crash mid-bake or stale schema)
    // would drop tail splats via failed _resolve_primary_chunk_source_index;
    // contiguous indices match the asset's storage order and are the safe
    // fallback the no-bake path produces.
    const bool baked_primary_size_matches = has_baked_primary && uint32_t(baked_primary.size()) == splat_count;
    if (has_baked_primary && !baked_primary_size_matches) {
        WARN_PRINT(vformat("[Streaming] Baked primary source remap length (%d) does not match splat count (%u); falling back to contiguous indices.",
                baked_primary.size(), splat_count));
    }
    const bool want_primary_remap = p_build_primary_spatial && baked_primary_size_matches;

    // Baked quantization reuse: only valid if (a) runtime requests it, (b) the
    // bake recorded matching params, (c) array sizes line up. Otherwise we
    // recompute below using compute_from_gaussians.
    const PackedByteArray &baked_quant_bytes = p_data->get_streaming_quantization_records_raw();
    const int baked_quant_count = baked_quant_bytes.size() / int(sizeof(ChunkQuantizationInfo));
    const bool baked_quant_size_matches = baked_quant_count == int(expected_num_chunks);
    const ChunkQuantizationInfo *baked_quant_ptr = baked_quant_size_matches
            ? reinterpret_cast<const ChunkQuantizationInfo *>(baked_quant_bytes.ptr())
            : nullptr;

    const bool quantize = per_chunk_quantization_enabled;
    const LocalVector<Gaussian> *gaussians_storage = quantize ? &p_data->get_gaussian_storage() : nullptr;

    out_chunks.resize(expected_num_chunks);
    for (uint32_t i = 0; i < expected_num_chunks; i++) {
        const StreamingChunkBakeRecord &rec = records[int(i)];
        StreamingChunk &chunk = out_chunks[i];
        chunk.start_idx = rec.start_idx;
        chunk.count = rec.count;
        chunk.source_index_remapped = want_primary_remap;
        chunk.is_loaded = false;
        chunk.is_visible = true;
        chunk.upload_pending = false;
        chunk.buffer_slot = UINT32_MAX;
        chunk.quantization_computed = false;
        chunk.effective_count = chunk.count;
        chunk.center = rec.center;
        chunk.max_radius = rec.max_radius;
        chunk.bounds = rec.bounds;

        if (quantize && gaussians_storage) {
            bool reused = false;
            if (baked_quant_ptr) {
                const ChunkQuantizationInfo &src = baked_quant_ptr[i];
                if (src.position_bits == quantization_position_bits &&
                        src.scale_bits == quantization_scale_bits &&
                        src.scales_quantized == quantization_scales_enabled) {
                    chunk.quantization = src;
                    chunk.quantization_computed = true;
                    reused = true;
                }
            }
            if (!reused) {
                chunk.quantization.compute_from_gaussians(
                        *gaussians_storage,
                        chunk.start_idx,
                        chunk.count,
                        quantization_position_bits,
                        quantization_scale_bits,
                        quantization_scales_enabled);
                chunk.quantization_computed = true;
            }
        }
    }
    return true;
}

void GaussianStreamingSystem::_build_chunks_for_payload_source(const Ref<ChunkPayloadSource> &p_source, LocalVector<StreamingChunk> &out_chunks) {
    out_chunks.clear();
    if (p_source.is_null() || !p_source->is_valid()) {
        return;
    }

    const uint32_t splat_count = p_source->get_count();
    const uint32_t num_chunks = (splat_count + CHUNK_SIZE - 1) / CHUNK_SIZE;
    out_chunks.resize(num_chunks);

    const AABB source_bounds = p_source->get_bounds();
    const Vector3 center = source_bounds.position + source_bounds.size * 0.5f;
    const float radius = source_bounds.size.length() * 0.5f;
    if (per_chunk_quantization_enabled) {
        WARN_PRINT_ONCE("[Streaming] Per-chunk quantization is deferred for file-backed primary worlds without static chunk metadata.");
    }

    for (uint32_t i = 0; i < num_chunks; i++) {
        StreamingChunk &chunk = out_chunks[i];
        chunk.start_idx = i * CHUNK_SIZE;
        chunk.count = MIN(CHUNK_SIZE, splat_count - chunk.start_idx);
        chunk.source_index_remapped = false;
        chunk.is_loaded = false;
        chunk.is_visible = true;
        chunk.upload_pending = false;
        chunk.buffer_slot = UINT32_MAX;
        chunk.quantization_computed = false;
        chunk.effective_count = chunk.count;
        chunk.center = center;
        chunk.max_radius = radius;
        chunk.bounds = source_bounds;
    }
}

bool GaussianStreamingSystem::_build_chunks_from_layout_hints(const Ref<GaussianData> &p_data,
		const Vector<ChunkLayoutHint> &p_hints, LocalVector<StreamingChunk> &out_chunks) {
	out_chunks.clear();
	if (p_data.is_null()) {
		_layout_hint_set_last_failure(this, LayoutHintUsage::IO, LayoutHintValidationFailure{
				LayoutHintFailureReason::DATA_NULL, -1, 0, 0 });
		return false;
	}
	if (p_hints.is_empty()) {
		_layout_hint_set_last_failure(this, LayoutHintUsage::IO, LayoutHintValidationFailure{
				LayoutHintFailureReason::HINTS_EMPTY, -1, 0, 0 });
		return false;
	}
	const uint32_t splat_count = p_data->get_count();
	if (splat_count == 0) {
		_layout_hint_set_last_failure(this, LayoutHintUsage::IO, LayoutHintValidationFailure{
				LayoutHintFailureReason::SPLAT_COUNT_ZERO, -1, 0, 0 });
		return false;
	}

	LayoutHintValidationFailure validation_failure;
	uint64_t total_hint_count = 0;
	uint64_t required_chunk_count = 0;
	bool saw_oversized_hint = false;
	if (!_validate_layout_hint_ranges(
				p_hints,
				splat_count,
				false,
				false,
				true,
				true,
				validation_failure,
				total_hint_count,
				required_chunk_count,
				saw_oversized_hint)) {
		_layout_hint_set_last_failure(this, LayoutHintUsage::IO, validation_failure);
		return false;
	}
	if (total_hint_count != splat_count) {
		_layout_hint_set_last_failure(this, LayoutHintUsage::IO, LayoutHintValidationFailure{
				LayoutHintFailureReason::HINT_NON_CONTIGUOUS_COVERAGE, -1, total_hint_count, splat_count });
		return false;
	}

	_layout_hint_clear_last_failure(this, LayoutHintUsage::IO);
	out_chunks.resize(uint32_t(required_chunk_count));
	const bool quantize = per_chunk_quantization_enabled;
	const LocalVector<Gaussian> *gaussians = quantize ? &p_data->get_gaussian_storage() : nullptr;
	uint32_t out_idx = 0;

	for (int i = 0; i < p_hints.size(); i++) {
		const ChunkLayoutHint &hint = p_hints[i];
		uint32_t split_start_idx = hint.start_idx;
		uint32_t remaining = hint.count;
		while (remaining > 0) {
			const uint32_t split_chunk_count = MIN(CHUNK_SIZE, remaining);
			StreamingChunk &chunk = out_chunks[out_idx++];
			chunk.start_idx = split_start_idx;
			chunk.count = split_chunk_count;
			chunk.source_index_remapped = false;
			chunk.is_loaded = false;
			chunk.is_visible = true;
			chunk.upload_pending = false;
			chunk.buffer_slot = UINT32_MAX;
			chunk.effective_count = chunk.count;
			chunk.quantization_computed = false;

			if (hint.count <= CHUNK_SIZE) {
				chunk.center = hint.center;
				chunk.bounds = hint.bounds;
				chunk.max_radius = MAX(0.0f, hint.radius);
			} else {
				// Oversized hint entries must be split to fit single atlas slots.
				// Recompute bounds/center for each split to keep culling conservative.
				Vector3 center = Vector3();
				AABB bounds;
				bool bounds_initialized = false;
				float max_radius = 0.0f;
				const uint32_t end_idx = split_start_idx + split_chunk_count;

				for (uint32_t j = split_start_idx; j < end_idx; j++) {
					const Gaussian &g = p_data->get_gaussian(j);
					const Vector3 pos = g.position;
					center += pos;
					const float radius = MAX(MAX(g.scale.x, g.scale.y), g.scale.z);
					max_radius = MAX(max_radius, radius);
					AABB splat_aabb(pos - Vector3(radius, radius, radius), Vector3(radius * 2, radius * 2, radius * 2));

					if (!bounds_initialized) {
						bounds = splat_aabb;
						bounds_initialized = true;
					} else {
						bounds = bounds.merge(splat_aabb);
					}
				}

				if (split_chunk_count > 0) {
					center /= float(split_chunk_count);
				}
				chunk.center = center;
				chunk.bounds = bounds;
				chunk.max_radius = max_radius;
			}

			if (quantize && gaussians) {
				chunk.quantization.compute_from_gaussians(
						*gaussians,
						chunk.start_idx,
						chunk.count,
						quantization_position_bits,
						quantization_scale_bits,
						quantization_scales_enabled);
				chunk.quantization_computed = true;
			}

			split_start_idx += split_chunk_count;
			remaining -= split_chunk_count;
		}
	}

	if (saw_oversized_hint) {
		WARN_PRINT_ONCE("[Streaming] IO chunk layout hint exceeded CHUNK_SIZE and was split across atlas slots.");
	}

	return true;
}

bool GaussianStreamingSystem::_resolve_primary_chunk_source_index(const StreamingChunk &chunk,
        uint32_t p_offset_in_chunk, uint32_t &r_source_index) const {
    if (p_offset_in_chunk >= chunk.count) {
        return false;
    }
    if (!chunk.source_index_remapped) {
        const uint64_t source_idx = uint64_t(chunk.start_idx) + uint64_t(p_offset_in_chunk);
        if (source_data.is_valid() && source_idx >= source_data->get_count()) {
            return false;
        }
        r_source_index = static_cast<uint32_t>(source_idx);
        return true;
    }

    const uint64_t remap_idx = uint64_t(chunk.start_idx) + uint64_t(p_offset_in_chunk);
    if (remap_idx >= asset_registry.primary_chunk_source_indices.size()) {
        return false;
    }
    const uint32_t source_idx = asset_registry.primary_chunk_source_indices[remap_idx];
    if (source_data.is_valid() && source_idx >= static_cast<uint32_t>(source_data->get_count())) {
        return false;
    }
    r_source_index = source_idx;
    return true;
}

void GaussianStreamingSystem::_refresh_primary_chunk_layout_metrics() {
    primary_chunk_layout_metrics.reset();
    primary_chunk_layout_metrics.spatial_partition_enabled = !chunks.is_empty() &&
            chunks[0].source_index_remapped &&
            !asset_registry.primary_chunk_source_indices.is_empty();
    primary_chunk_layout_metrics.source_index_count = asset_registry.primary_chunk_source_indices.size();

    AtlasAssetState *primary_asset = _get_asset_state(PRIMARY_ASSET_ID);
    const bool has_payload_source = primary_asset &&
            primary_asset->payload_source.is_valid() &&
            primary_asset->payload_source->is_valid();
    if (chunks.is_empty() || (source_data.is_null() && !has_payload_source)) {
        return;
    }

    const AABB asset_bounds = source_data.is_valid() ? source_data->get_aabb() : primary_asset->payload_source->get_bounds();
    const Vector3 asset_half = asset_bounds.size * 0.5f;
    const float asset_radius = asset_half.length();
    const double asset_volume = double(MAX(asset_bounds.size.x, 0.0f)) *
            double(MAX(asset_bounds.size.y, 0.0f)) *
            double(MAX(asset_bounds.size.z, 0.0f));

    double weighted_radius_ratio_sum = 0.0;
    uint64_t weighted_radius_count = 0;
    float max_radius_ratio = 0.0f;
    double total_chunk_volume = 0.0;

    for (const StreamingChunk &chunk : chunks) {
        if (chunk.count == 0) {
            continue;
        }
        const Vector3 half = chunk.bounds.size * 0.5f;
        const float chunk_radius = half.length();
        float radius_ratio = 0.0f;
        if (asset_radius > 1e-6f) {
            radius_ratio = chunk_radius / asset_radius;
        }
        max_radius_ratio = MAX(max_radius_ratio, radius_ratio);
        weighted_radius_ratio_sum += double(radius_ratio) * double(chunk.count);
        weighted_radius_count += chunk.count;

        const double chunk_volume = double(MAX(chunk.bounds.size.x, 0.0f)) *
                double(MAX(chunk.bounds.size.y, 0.0f)) *
                double(MAX(chunk.bounds.size.z, 0.0f));
        total_chunk_volume += chunk_volume;
    }

    if (weighted_radius_count > 0) {
        primary_chunk_layout_metrics.avg_chunk_radius_ratio =
                float(weighted_radius_ratio_sum / double(weighted_radius_count));
    }
    primary_chunk_layout_metrics.max_chunk_radius_ratio = max_radius_ratio;
    if (asset_volume > 1e-12) {
        primary_chunk_layout_metrics.bounds_volume_ratio = float(total_chunk_volume / asset_volume);
    }
}

void GaussianStreamingSystem::_register_primary_asset() {
    asset_registry.atlas_assets.clear();
    asset_registry.atlas_asset_order.clear();
    asset_registry.asset_id_to_dense.clear();
    asset_registry.dense_to_asset_id.clear();
    asset_registry.dense_id_generation.clear();
    asset_registry.free_dense_ids.clear();
    asset_registry.asset_generation_tracker.clear();
    asset_registry.io_chunk_layout_asset_id = INVALID_ASSET_ID;
    quantization_cpu_cache_valid = false;

    AtlasAssetState primary;
    primary.asset_id = PRIMARY_ASSET_ID;
    primary.dense_id = PRIMARY_ASSET_ID;
    primary.data = source_data;
    primary.uses_primary_chunks = true;
    primary.lod_count = 1;
    primary.sh_degree = source_data.is_valid() ? source_data->get_sh_degree() : 0;
    primary.bounds = source_data.is_valid() ? source_data->get_aabb() : AABB();
    primary.metadata_dirty = true;
    primary.generation = _advance_asset_generation(PRIMARY_ASSET_ID);

    asset_registry.atlas_assets.insert(PRIMARY_ASSET_ID, primary);
    asset_registry.atlas_asset_order.push_back(PRIMARY_ASSET_ID);
    asset_registry.asset_id_to_dense[PRIMARY_ASSET_ID] = PRIMARY_ASSET_ID;
    asset_registry.dense_to_asset_id.push_back(PRIMARY_ASSET_ID);
    asset_registry.dense_id_generation.push_back(1);
    eviction_controller.invalidate_resident_tracking();
    global_atlas_registry.mark_asset_registry_dirty();
}

uint32_t GaussianStreamingSystem::_advance_asset_generation(uint32_t asset_id) {
    uint32_t next_generation = 1;
    if (const uint32_t *existing = asset_registry.asset_generation_tracker.getptr(asset_id)) {
        next_generation = *existing + 1;
        if (next_generation == 0) {
            next_generation = 1;
        }
    }
    asset_registry.asset_generation_tracker[asset_id] = next_generation;
    return next_generation;
}

uint32_t GaussianStreamingSystem::_alloc_dense_id(uint32_t asset_id) {
    uint32_t dense_id = INVALID_ASSET_ID;
    if (!asset_registry.free_dense_ids.is_empty()) {
        dense_id = asset_registry.free_dense_ids[asset_registry.free_dense_ids.size() - 1];
        asset_registry.free_dense_ids.resize(asset_registry.free_dense_ids.size() - 1);
        if (dense_id >= asset_registry.dense_to_asset_id.size()) {
            asset_registry.dense_to_asset_id.resize(dense_id + 1);
        }
        if (dense_id >= asset_registry.dense_id_generation.size()) {
            asset_registry.dense_id_generation.resize(dense_id + 1);
        }
        asset_registry.dense_to_asset_id[dense_id] = asset_id;
        uint32_t next_generation = asset_registry.dense_id_generation[dense_id] + 1;
        if (next_generation == 0) {
            next_generation = 1;
        }
        asset_registry.dense_id_generation[dense_id] = next_generation;
    } else {
        dense_id = asset_registry.dense_to_asset_id.size();
        asset_registry.dense_to_asset_id.push_back(asset_id);
        asset_registry.dense_id_generation.push_back(1);
    }
    asset_registry.asset_id_to_dense[asset_id] = dense_id;
    return dense_id;
}

void GaussianStreamingSystem::_release_dense_id(uint32_t dense_id) {
    if (dense_id == PRIMARY_ASSET_ID || dense_id == INVALID_ASSET_ID) {
        return;
    }
    if (dense_id >= asset_registry.dense_to_asset_id.size()) {
        return;
    }
    asset_registry.dense_to_asset_id[dense_id] = INVALID_ASSET_ID;
    asset_registry.free_dense_ids.push_back(dense_id);
}

uint32_t GaussianStreamingSystem::_get_dense_generation(uint32_t dense_id) const {
    if (dense_id >= asset_registry.dense_id_generation.size()) {
        return 0;
    }
    return asset_registry.dense_id_generation[dense_id];
}

GaussianStreamingSystem::AtlasAssetState *GaussianStreamingSystem::_get_asset_state(uint32_t asset_id) {
    return asset_registry.atlas_assets.getptr(asset_id);
}

const GaussianStreamingSystem::AtlasAssetState *GaussianStreamingSystem::_get_asset_state(uint32_t asset_id) const {
    return asset_registry.atlas_assets.getptr(asset_id);
}

LocalVector<GaussianStreamingSystem::StreamingChunk> &GaussianStreamingSystem::_get_asset_chunks(AtlasAssetState &asset) {
    return asset.uses_primary_chunks ? chunks : asset.asset_chunks;
}

const LocalVector<GaussianStreamingSystem::StreamingChunk> &GaussianStreamingSystem::_get_asset_chunks(const AtlasAssetState &asset) const {
    return asset.uses_primary_chunks ? chunks : asset.asset_chunks;
}

uint64_t GaussianStreamingSystem::_make_chunk_key(uint32_t asset_id, uint32_t chunk_id) const {
    return (uint64_t(asset_id) << 32) | uint64_t(chunk_id);
}

#if defined(TESTS_ENABLED)
void GaussianStreamingSystem::_test_mark_chunk_loaded_for_eviction(uint32_t p_asset_id, uint32_t p_chunk_id,
        bool p_visible, uint64_t p_last_loaded_frame, uint64_t p_last_used_frame, float p_distance) {
    AtlasAssetState *asset = _get_asset_state(p_asset_id);
    ERR_FAIL_NULL(asset);
    LocalVector<StreamingChunk> &asset_chunks = _get_asset_chunks(*asset);
    ERR_FAIL_UNSIGNED_INDEX(p_chunk_id, asset_chunks.size());

	StreamingChunk &chunk = asset_chunks[p_chunk_id];
	uint32_t buffer_slot = UINT32_MAX;
	ERR_FAIL_COND_MSG(!atlas_allocator.allocate_slot(_make_chunk_key(p_asset_id, p_chunk_id),
			atlas_pages_for_splats(chunk.count), buffer_slot),
			"[Streaming][Test] Failed to allocate atlas slot for synthetic eviction resident chunk.");
	if (!chunk.is_loaded) {
		budget.loaded_chunks_count++;
		budget.vram_usage += _chunk_atlas_bytes(p_asset_id, p_chunk_id, chunk);
	}
	chunk.is_loaded = true;
	chunk.gpu_resident = true;
	chunk.upload_pending = false;
	chunk.upload_lifecycle_state = GaussianStreamingTypes::STREAMING_UPLOAD_STATE_GPU_RETIRED;
	chunk.is_visible = p_visible;
	chunk.buffer_slot = buffer_slot;
	chunk.last_loaded_frame = p_last_loaded_frame;
	chunk.last_used_frame = p_last_used_frame;
	chunk.distance = p_distance;
    eviction_controller.note_chunk_loaded(p_asset_id, p_chunk_id);
}
#endif

void GaussianStreamingSystem::set_chunk_radius_multiplier(float p_multiplier) {
    float clamped = CLAMP(p_multiplier, 1.0f, 16.0f);
    if (!Math::is_equal_approx(visibility.chunk_radius_multiplier, clamped)) {
        visibility.chunk_radius_multiplier = clamped;
    }
}

void GaussianStreamingSystem::update_streaming(const Transform3D &camera_transform, const Projection &projection, float frame_delta_seconds) {
    // Synchronize effective renderer quality before every production update,
    // including early-return paths and all registered asset instances.
    _reload_sh_config_if_dirty();
    set_global_sh_band_level(int(g_sh_config.sh_bands));
    _update_streaming(camera_transform, projection, frame_delta_seconds, false);
}

void GaussianStreamingSystem::update_streaming_for_admission(const Transform3D &camera_transform, const Projection &projection) {
    _reload_sh_config_if_dirty();
    set_global_sh_band_level(int(g_sh_config.sh_bands));
    _update_streaming(camera_transform, projection, -1.0f, true);
}

void GaussianStreamingSystem::_update_streaming(const Transform3D &camera_transform, const Projection &projection, float frame_delta_seconds,
        bool p_defer_draw_cap_decision) {
    // PR #352: short-circuit when initialize() previously failed. Without this
    // guard, every frame re-entered the full pipeline below, the runtime
    // capacity check below re-emitted the same ERR, and headless runs without
    // a RenderingDevice produced a 602-event SEH crash cascade in
    // run_module_tests.py (see #352 work-package brief). The warned-once
    // latch is owned by initialize()/initialize_empty() so a successful
    // re-init re-arms the one-shot diagnostic.
    if (!streaming_initialized) {
        return;
    }

    // Extract camera position from camera-to-world transform
    Vector3 camera_pos = camera_transform.origin;
    const float resolved_frame_delta_seconds = _resolve_frame_delta_seconds(frame_delta_seconds);
    OS *os = OS::get_singleton();
    const uint64_t scheduler_start_usec = os ? os->get_ticks_usec() : 0;

    _log_streaming_telemetry();
    _reload_config_if_dirty();

    if (!_is_finite_transform3d(camera_transform) || !_is_finite_projection(projection)) {
        invalid_camera_input_events++;
        if (last_invalid_camera_log_frame == UINT64_MAX ||
                total_frame_count >= last_invalid_camera_log_frame + invalid_camera_log_interval_frames) {
            WARN_PRINT(vformat("[Streaming] update_streaming skipped due invalid camera/projection input (frame=%d, invalid_events=%d).",
                    total_frame_count, invalid_camera_input_events));
            last_invalid_camera_log_frame = total_frame_count;
        }
        return;
    }

    const uint32_t regulated_max = budget.get_effective_max_chunks();
    const uint32_t effective_max = get_effective_max_chunks();
    const uint32_t runtime_capacity_max = _compute_runtime_chunk_capacity_limit();
    const bool persistent_buffer_valid = persistent_buffer.is_valid() && persistent_buffer_size > 0;
    const bool runtime_ready = streaming_initialized &&
            budget.vram_regulator.is_valid() &&
            effective_max > 0 &&
            runtime_capacity_max > 0 &&
            persistent_buffer_valid;
    if (!runtime_ready) {
        // PR #352: gate this ERR on the shared warned-once latch. The dynamic
        // re-emit on field changes used to fire many times per session in
        // headless lanes (and contributed to the 602-event crash cascade);
        // for failed-init we want at most one diagnostic per session, and
        // initialize() re-arms the latch on a successful re-init.
        if (!failed_init_warning_emitted &&
                (!runtime_capacity_guard_logged ||
                        runtime_capacity_guard_effective_max != effective_max ||
                        runtime_capacity_guard_runtime_capacity != runtime_capacity_max ||
                        runtime_capacity_guard_buffer_valid != persistent_buffer_valid ||
                        runtime_capacity_guard_initialized != streaming_initialized)) {
            ERR_PRINT(vformat("[Streaming] update_streaming aborted: runtime not loadable (initialized=%s, effective_max=%d, runtime_capacity=%d, persistent_buffer_valid=%s, configured_max=%d).",
                    streaming_initialized ? "yes" : "no",
                    effective_max,
                    runtime_capacity_max,
                    persistent_buffer_valid ? "yes" : "no",
                    regulated_max));
            runtime_capacity_guard_logged = true;
            runtime_capacity_guard_effective_max = effective_max;
            runtime_capacity_guard_runtime_capacity = runtime_capacity_max;
            runtime_capacity_guard_buffer_valid = persistent_buffer_valid;
            runtime_capacity_guard_initialized = streaming_initialized;
            failed_init_warning_emitted = true;
        }
        return;
    }
    if (runtime_capacity_guard_logged) {
        runtime_capacity_guard_logged = false;
        runtime_capacity_guard_effective_max = UINT32_MAX;
        runtime_capacity_guard_runtime_capacity = UINT32_MAX;
        runtime_capacity_guard_buffer_valid = true;
        runtime_capacity_guard_initialized = true;
    }

    _run_streaming_frame_pipeline(camera_transform, projection, camera_pos, resolved_frame_delta_seconds,
            regulated_max, effective_max, runtime_capacity_max, os, scheduler_start_usec, p_defer_draw_cap_decision);
}

void GaussianStreamingSystem::_run_streaming_frame_pipeline(const Transform3D &camera_transform, const Projection &projection,
        const Vector3 &camera_pos, float resolved_frame_delta_seconds, uint32_t regulated_max,
        uint32_t effective_max, uint32_t runtime_capacity_max, OS *os, uint64_t scheduler_start_usec, bool p_defer_draw_cap_decision) {
    const auto sample_cpu_ms = [&](uint64_t p_start_usec) -> double {
        if (!os || p_start_usec == 0) {
            return 0.0;
        }
        const uint64_t now_usec = os->get_ticks_usec();
        if (now_usec < p_start_usec) {
            return 0.0;
        }
        return double(now_usec - p_start_usec) / 1000.0;
    };

    _update_camera_tracking(camera_pos, resolved_frame_delta_seconds);
    uint64_t phase_start_usec = os ? os->get_ticks_usec() : 0;
    _update_chunk_visibility(camera_transform, projection);
    scheduler.last_visibility_cpu_ms = sample_cpu_ms(phase_start_usec);
    _handle_zero_visible_chunk_recovery();
    // Update distance-based LOD parameters for all chunks (Octree-GS)
    _update_chunk_lod_parameters(camera_pos);

    // Update LOD blend factors for smooth transitions (LODGE technique)
    _update_chunk_lod_blend_factors(camera_pos);

    if (per_frame_counters_reset_for_streaming_update) {
        per_frame_counters_reset_for_streaming_update = false;
    } else {
        _reset_per_frame_counters();
    }

    // Get effective max chunks from regulator
    if (effective_max < regulated_max) {
        if (!effective_max_guard_warning_emitted ||
                effective_max_guard_warning_regulated != regulated_max ||
                effective_max_guard_warning_capacity != runtime_capacity_max) {
            WARN_PRINT(vformat("[Streaming] Clamping effective max chunks from %d to %d (runtime capacity=%d).",
                    regulated_max, effective_max, runtime_capacity_max));
            effective_max_guard_warning_emitted = true;
            effective_max_guard_warning_regulated = regulated_max;
            effective_max_guard_warning_capacity = runtime_capacity_max;
        }
    } else if (effective_max_guard_warning_emitted) {
        effective_max_guard_warning_emitted = false;
        effective_max_guard_warning_regulated = 0;
        effective_max_guard_warning_capacity = 0;
    }

    uint32_t evictions_left = 0;
    bool eviction_blocked = false;
    phase_start_usec = os ? os->get_ticks_usec() : 0;
    // Admit against current visibility, including zero-visible recovery.
    // All resident candidates receive one frame generation before eviction.
    _refresh_visible_chunk_usage();
    _evict_for_vram_budget(evictions_left, eviction_blocked);
    uint32_t pack_queue_depth = 0;
    uint32_t upload_queue_depth = 0;
    upload_pipeline.get_pending_queue_depths_cached(pack_queue_depth, upload_queue_depth);
    const bool can_async_pack = _can_use_async_pack_path(pack_queue_depth, upload_queue_depth);
    if (can_async_pack && _get_sync_fallback_queue_depth() > 0) {
        scheduler.sync_fallback_chunk_load_queue.clear();
        scheduler.sync_fallback_chunk_load_set.clear();
        scheduler.sync_fallback_chunk_load_queue_read_idx = 0;
        scheduler.last_sync_fallback_queue_depth = 0;
    }
    if (can_async_pack) {
        _load_visible_chunks(effective_max, evictions_left, eviction_blocked);
        _apply_requested_residency(can_async_pack);
    } else {
        // In sync fallback mode the per-frame sync cap is very small; prioritize
        // explicit residency requests before opportunistic visible loads.
        _apply_requested_residency(can_async_pack);
        _load_visible_chunks(effective_max, evictions_left, eviction_blocked);
        const uint64_t sync_drain_start_usec = os ? os->get_ticks_usec() : 0;
        _drain_sync_fallback_chunk_loads(effective_max, evictions_left, eviction_blocked);
        scheduler.last_sync_fallback_cpu_ms = sample_cpu_ms(sync_drain_start_usec);
    }
    scheduler.last_load_cpu_ms = sample_cpu_ms(phase_start_usec);

    if (upload_pipeline.async_pack_enabled) {
        _process_upload_queue();
    }
    _process_upload_retirements();

    phase_start_usec = os ? os->get_ticks_usec() : 0;
    _build_visible_chunk_list();
    // Every completion path for this frame (begin_frame and the retirements above)
    // has run by now, so the needed-completion count is final for the stall decision.
    {
        uint32_t progress_pack_queue_depth = 0;
        uint32_t progress_upload_queue_depth = 0;
        upload_pipeline.get_pending_queue_depths_cached(progress_pack_queue_depth, progress_upload_queue_depth);
        StreamingQueuePressureController::NeededSetProgressInput progress_input;
        progress_input.needed_chunks = scheduler.last_needed_chunk_count;
        progress_input.needed_resident_chunks = scheduler.last_needed_resident_chunk_count;
        progress_input.needed_chunks_completed = scheduler.last_needed_chunks_completed;
        progress_input.needed_chunks_evicted = eviction_controller.get_visible_chunks_evicted_this_frame();
        progress_input.in_flight_loads = progress_pack_queue_depth + progress_upload_queue_depth +
                upload_pipeline.pack_jobs_in_flight.load(std::memory_order_relaxed) +
                _get_sync_fallback_queue_depth() + pending_upload_retirements.size();
        progress_input.frame_delta_seconds = resolved_frame_delta_seconds;
        StreamingQueuePressureController::NeededSetProgressState progress_state;
        progress_state.stall_seconds = scheduler.needed_set_stall_seconds;
        progress_state.displacement_debt = scheduler.needed_set_displacement_debt;
        scheduler.last_needed_set_net_progress =
                StreamingQueuePressureController::advance_needed_set_progress(progress_state, progress_input);
        scheduler.needed_set_stall_seconds = progress_state.stall_seconds;
        scheduler.needed_set_displacement_debt = progress_state.displacement_debt;
    }
    scheduler.last_build_visible_cpu_ms = sample_cpu_ms(phase_start_usec);
    phase_start_usec = os ? os->get_ticks_usec() : 0;
    _handle_predictive_prefetch(camera_pos, effective_max);
    scheduler.last_prefetch_cpu_ms = sample_cpu_ms(phase_start_usec);
    _update_vram_regulator();
    _log_streaming_frame_stats(effective_max);

    if (!p_defer_draw_cap_decision) {
        visibility.restore_draw_cap_lod_parameters(*this, true);
    }
    GaussianSplatManager *manager = GaussianSplatManager::get_singleton();
    RenderingDevice *rd = primary_device_override ? primary_device_override
            : (last_upload_device ? last_upload_device
                    : (manager ? manager->get_primary_rendering_device() : nullptr));
    if (!rd) {
        WARN_PRINT_ONCE("[Streaming DIAG] update_streaming has no RenderingDevice; atlas GPU sync is deferred.");
    }
    scheduler.last_update_cpu_ms = sample_cpu_ms(scheduler_start_usec);
    global_atlas_registry.sync_to_gpu(*this, rd);
}

uint32_t GaussianStreamingSystem::get_instance_sh_policy() const {
    const LODConfig &lod_config = _get_lod_config();
    return gs_splat_ref::gs_pack_instance_sh_policy(uint32_t(get_global_sh_band_level()),
            lod_config.enabled && lod_config.sh_reduction_enabled);
}

// The global SH config is shared with the raster params; only a real settings change
// reloads it (one process-wide latch, also consumed by the resident raster route), so
// values set directly in code survive until the next change.
void GaussianStreamingSystem::_reload_sh_config_if_dirty() {
    sh_config_reload_if_settings_changed();
}

void GaussianStreamingSystem::_reload_config_if_dirty() {
    _reload_sh_config_if_dirty();
    if (!config_dirty) {
        return;
    }

    _load_prefetch_config_from_project_settings();
    _load_lod_blend_config_from_project_settings();
    _load_lod_config_from_project_settings();
    _update_culling_config_from_project_settings();
    _load_zero_visible_recovery_config_from_project_settings();
    _load_streaming_tuning_config_from_project_settings();
    if (budget.vram_regulator.is_valid()) {
        budget.vram_regulator->reload_config();
    }
    _apply_config_overrides();
    _reload_debug_logging_config();
    last_config_reload_frame = total_frame_count;
    config_dirty = false;
}

float GaussianStreamingSystem::_resolve_frame_delta_seconds(float p_frame_delta_seconds) {
    OS *os = OS::get_singleton();
    if (Math::is_finite(p_frame_delta_seconds) && p_frame_delta_seconds > 0.0f) {
        last_streaming_frame_delta_seconds = CLAMP(p_frame_delta_seconds, 0.0005f, 0.25f);
        if (os) {
            last_streaming_update_usec = os->get_ticks_usec();
        }
        return last_streaming_frame_delta_seconds;
    }

    const uint64_t now_usec = os ? os->get_ticks_usec() : 0;
    if (now_usec > 0 && last_streaming_update_usec > 0 && now_usec >= last_streaming_update_usec) {
        const double measured_delta_seconds = double(now_usec - last_streaming_update_usec) / 1000000.0;
        if (Math::is_finite(measured_delta_seconds) && measured_delta_seconds > 0.0) {
            last_streaming_frame_delta_seconds = CLAMP(float(measured_delta_seconds), 0.0005f, 0.25f);
        }
    } else if (!Math::is_finite(last_streaming_frame_delta_seconds) || last_streaming_frame_delta_seconds <= 0.0f) {
        last_streaming_frame_delta_seconds = ESTIMATED_FRAME_DELTA_60FPS;
    }

    if (now_usec > 0) {
        last_streaming_update_usec = now_usec;
    }
    return last_streaming_frame_delta_seconds;
}

uint32_t GaussianStreamingSystem::_compute_runtime_chunk_capacity_limit() const {
    const uint32_t allocator_capacity_pages = atlas_allocator.get_capacity();
    const uint64_t page_bytes = _atlas_page_bytes();
    const uint32_t buffer_capacity_pages = page_bytes > 0
            ? static_cast<uint32_t>(uint64_t(persistent_buffer_size) / page_bytes)
            : 0;
    if (allocator_capacity_pages == 0 || buffer_capacity_pages == 0) {
        return 0;
    }
    return MIN(allocator_capacity_pages, buffer_capacity_pages);
}

uint64_t GaussianStreamingSystem::_atlas_page_bytes() const {
    return uint64_t(ATLAS_PAGE_SPLATS) * _atlas_gaussian_stride_bytes();
}

uint64_t GaussianStreamingSystem::_chunk_atlas_bytes(uint32_t p_asset_id, uint32_t p_chunk_idx,
        const StreamingChunk &p_chunk) const {
    GaussianAtlasAllocator::PageRun run;
    const uint32_t pages = atlas_allocator.get_run(_make_chunk_key(p_asset_id, p_chunk_idx), run)
            ? run.page_count
            : atlas_pages_for_splats(p_chunk.count);
    return uint64_t(pages) * _atlas_page_bytes();
}

uint64_t GaussianStreamingSystem::_estimate_auxiliary_vram_overhead_bytes() const {
    uint64_t chunk_count = 0;
    for (uint32_t asset_id : asset_registry.atlas_asset_order) {
        if (const AtlasAssetState *asset = _get_asset_state(asset_id)) {
            chunk_count += _get_asset_chunks(*asset).size();
        }
    }
    uint64_t estimate = chunk_count * (sizeof(ChunkMetaGPU) + sizeof(AssetChunkIndexGPU)) +
            uint64_t(asset_registry.atlas_asset_order.size()) * sizeof(AssetMetaGPU);
    if (per_chunk_quantization_enabled) {
        estimate += chunk_count * sizeof(ChunkQuantizationGPU);
    }
    return MAX(estimate, _get_auxiliary_vram_overhead_bytes());
}

uint32_t GaussianStreamingSystem::_atlas_occupancy_target_pages() const {
    const uint32_t ceiling = streaming_max_capacity;
    return ceiling > ATLAS_PAGES_PER_MAX_CHUNK ? ceiling - ATLAS_PAGES_PER_MAX_CHUNK : ceiling;
}

uint64_t GaussianStreamingSystem::_get_regulator_decision_usage_bytes() const {
    // #1088: the atlas is the streaming VRAM, already clamped to the budget in bytes, so the
    // regulator should act on how full it is, not on payload bytes against the whole budget.
    // Before, payload was compared to the budget and proactive eviction fired at 85% x 0.9 =
    // 76.5% of it, which left ~20% of a budget-sized atlas permanently empty. Map page occupancy
    // so the warning threshold is reached exactly at the occupancy target (ceiling minus one
    // full-size chunk of headroom).
    const uint32_t target = _atlas_occupancy_target_pages();
    if (!budget.vram_regulator.is_valid() || target == 0) {
        return _get_evictable_vram_usage_bytes();
    }
    const uint64_t budget_bytes = budget.vram_regulator->get_debug_stats().budget_bytes;
    const uint32_t threshold_percent = budget.vram_regulator->get_config().warning_threshold_percent;
    if (budget_bytes == 0 || threshold_percent == 0) {
        return _get_evictable_vram_usage_bytes();
    }
    const double occupancy = double(atlas_allocator.get_used_page_count()) / double(target);
    return uint64_t(occupancy * double(budget_bytes) * double(threshold_percent) / 100.0);
}

uint32_t GaussianStreamingSystem::_compute_atlas_page_ceiling(uint32_t p_max_chunks) const {
    const uint64_t page_bytes = _atlas_page_bytes();
    if (page_bytes == 0) {
        return 0;
    }
    // 32-bit RenderingDevice buffer addressing, and the max_chunks_in_vram backstop: never more
    // pages than p_max_chunks full-size chunks would take (the pre-#1088 allocation bound).
    uint64_t ceiling = MIN<uint64_t>(uint64_t(UINT32_MAX) / page_bytes,
            uint64_t(p_max_chunks) * ATLAS_PAGES_PER_MAX_CHUNK);
    // The VRAM budget in bytes: the persistent buffer plus the auxiliary atlas overhead must fit
    // it. Always leave room for one full-size chunk so a tiny budget cannot make the atlas unloadable.
    if (budget.vram_regulator.is_valid()) {
        const uint64_t budget_bytes = budget.vram_regulator->get_debug_stats().budget_bytes;
        if (budget_bytes > 0) {
            // At startup the meta/index buffers do not exist yet; estimate them from the chunk counts.
            const uint64_t aux_bytes = _estimate_auxiliary_vram_overhead_bytes();
            const uint64_t budget_pages = (budget_bytes > aux_bytes ? budget_bytes - aux_bytes : 0) / page_bytes;
            ceiling = MIN(ceiling, MAX(budget_pages, uint64_t(ATLAS_PAGES_PER_MAX_CHUNK)));
        }
    }
    return uint32_t(MIN<uint64_t>(ceiling, uint64_t(UINT32_MAX)));
}

uint64_t GaussianStreamingSystem::_get_auxiliary_vram_overhead_bytes() const {
    return uint64_t(quantization_buffer_size) +
            global_atlas_registry.get_auxiliary_vram_overhead_bytes();
}

uint64_t GaussianStreamingSystem::_get_total_vram_usage_bytes() const {
    // budget.vram_usage tracks the atlas page runs of *loaded chunks* (#1088: whole
    // pages, i.e. payload plus the unfilled tail of each chunk's last page) inside the
    // persistent storage buffer. The persistent buffer itself is the
    // single largest streaming VRAM allocation (sized for the resident chunk set
    // plus growth headroom), and chunk payloads are uploaded into it — so the
    // reserved VRAM is the whole buffer allocation, not just the bytes uploaded
    // so far. Reporting only the payload under-counts the regulator's true
    // footprint by the unfilled remainder of the buffer. Count the full
    // allocation (MAX guards against any transient payload > size accounting
    // skew, and degrades to the payload when the buffer is not yet allocated).
    // Only count the allocation when the RID is actually live: initialize() and
    // initialize_empty() set persistent_buffer_size *before* the storage_buffer_create()
    // that may fail and leave an invalid RID with a stale nonzero size. Without this
    // gate get_vram_usage()/diagnostics would report a phantom allocation after a failed
    // init instead of degrading to the payload as documented. (Codex #411)
    const uint64_t allocated_persistent_bytes = persistent_buffer.is_valid() ? uint64_t(persistent_buffer_size) : 0;
    const uint64_t resident_buffer_bytes = MAX(budget.vram_usage, allocated_persistent_bytes);
    return resident_buffer_bytes + _get_auxiliary_vram_overhead_bytes();
}

uint64_t GaussianStreamingSystem::_get_evictable_vram_usage_bytes() const {
    // Eviction/regulation/admission decision basis: ONLY the bytes that evicting chunks can
    // actually reclaim. Evicting a chunk frees only its slot in the persistent buffer, i.e. it
    // reduces budget.vram_usage. It does NOT free either non-reclaimable fixed cost:
    //   - the persistent-buffer ALLOCATION (the resident_buffer term in _get_total_vram_usage_bytes), nor
    //   - the auxiliary atlas/quantization overhead (_get_auxiliary_vram_overhead_bytes).
    // Including EITHER here would, whenever that fixed cost is large relative to the budget,
    // keep the decision basis above threshold even after every chunk is evicted — recreating
    // the infinite-pressure / evict-every-visible-chunk loop with no VRAM actually freed. The
    // only quantity that always falls to zero as chunks are evicted is the payload itself, so
    // that is the reclaimable basis. Reporting (get_vram_usage / analytics / overlay) and the
    // budget warning use the full allocation-inclusive total; decisions use this. (Codex #411)
    return budget.vram_usage;
}

uint32_t GaussianStreamingSystem::_get_reserved_chunk_count() const {
    return budget.loaded_chunks_count + budget.pending_upload_slots;
}

uint64_t GaussianStreamingSystem::_get_pending_upload_bytes_for_diagnostics() const {
    return budget.pending_upload_bytes;
}

void GaussianStreamingSystem::_load_zero_visible_recovery_config_from_project_settings() {
    visibility.load_zero_visible_recovery_config_from_project_settings();
}

void GaussianStreamingSystem::_update_camera_tracking(const Vector3 &camera_pos, float p_frame_delta_seconds) {
    visibility.update_camera_tracking(camera_pos, p_frame_delta_seconds);
}

void GaussianStreamingSystem::_handle_zero_visible_chunk_recovery() {
    visibility.handle_zero_visible_chunk_recovery(*this);
}

void GaussianStreamingSystem::_reset_per_frame_counters() {
    visibility.draw_cap_admission_cpu_usec_this_frame = 0;
    budget.chunks_loaded_this_frame = 0;
    budget.vram_chunk_cap_hit_this_frame = false;
    budget.retired_upload_bytes_this_frame = 0;
    budget.retired_upload_slots_this_frame = 0;
    eviction_controller.reset_per_frame_counters();
    upload_pipeline.queued_chunk_loads_this_frame = 0;
    upload_pipeline.upload_frame_cap_hit_this_frame = false;
    upload_pipeline.upload_slice_cap_hit_this_frame = false;
    upload_pipeline.upload_bandwidth_cap_hit_this_frame = false;
    upload_pipeline.chunk_load_cap_hit_this_frame = false;
    StreamingQueuePressureController::reset_latched_state(
            upload_pipeline.queue_pressure_active, upload_pipeline.queue_pressure_source, upload_pipeline.queue_pressure_reason);
    scheduler.last_visible_scan_count = 0;
    scheduler.last_visible_scan_budget_effective = 0;
    scheduler.last_load_candidate_count = 0;
    scheduler.last_primary_eviction_scan_count = 0;
    scheduler.last_primary_eviction_candidate_count = 0;
    scheduler.last_non_primary_scan_count = 0;
    scheduler.last_non_primary_eviction_candidate_count = 0;
    scheduler.last_prefetch_scan_count = 0;
    scheduler.last_prefetch_scan_budget_effective = 0;
    scheduler.last_prefetch_candidate_count = 0;
    scheduler.last_prefetch_upload_pending_skip_count = 0;
    scheduler.last_prefetch_enqueued_count = 0;
    scheduler.last_prefetch_enqueue_headroom_stall_count = 0;
    scheduler.last_sync_fallback_enqueued_count = 0;
    scheduler.last_sync_fallback_drained_count = 0;
    scheduler.last_sync_fallback_dropped_count = 0;
    scheduler.last_sync_fallback_attempted_count = 0;
    scheduler.last_sync_fallback_stalled_count = 0;
    scheduler.last_needed_chunk_count = 0;
    scheduler.last_needed_resident_chunk_count = 0;
    scheduler.last_needed_unserved_chunk_count = 0;
    scheduler.last_needed_not_resident_chunk_count = 0;
    scheduler.last_needed_upload_pending_chunk_count = 0;
    scheduler.last_padding_chunk_count = 0;
    scheduler.last_padding_resident_chunk_count = 0;
    scheduler.last_visible_scan_had_capacity = false;
    scheduler.last_visible_scan_starvation_eligible = false;
    scheduler.last_visible_scan_starved = false;
    scheduler.last_needed_set_measured = false;
    scheduler.last_needed_chunks_completed = 0;
    scheduler.last_needed_set_net_progress = 0;
    scheduler.last_sync_fallback_cpu_ms = 0.0;
    scheduler.queue_pressure_candidate_scan_throttle_active = false;
    scheduler.queue_pressure_candidate_scan_throttle_queue_depth = 0;
    scheduler.last_cpu_total_attributed_ms = 0.0;
    scheduler.last_cpu_unattributed_ms = 0.0;
    scheduler.last_sync_fallback_queue_depth = _get_sync_fallback_queue_depth();
    scheduler.prefetch_loads_remaining_this_frame = scheduler.max_prefetch_loads_per_frame;
    scheduler.prefetch_scan_budget_remaining_this_frame = scheduler.max_prefetch_chunk_scan_per_frame;
}

void GaussianStreamingSystem::_evict_for_vram_budget(uint32_t &evictions_left, bool &eviction_blocked) {
    const uint32_t max_evictions_per_frame = eviction_controller.get_max_evictions_per_frame();
    evictions_left = max_evictions_per_frame == 0 ? UINT32_MAX : max_evictions_per_frame;
    eviction_blocked = false;
    bool force_visible_eviction = false;
    const uint64_t evictable_vram_usage = _get_evictable_vram_usage_bytes();

    if (budget.vram_regulator.is_valid()) {
        const VRAMBudgetConfig &budget_config = budget.vram_regulator->get_config();
        const uint64_t budget_bytes = uint64_t(budget_config.budget_mb) * BYTES_PER_MB;
        force_visible_eviction = budget_bytes > 0 && evictable_vram_usage > budget_bytes;
    }

    // #1088: evict ahead of demand only when the atlas is past its occupancy target (ceiling minus
    // one full-size chunk) or the resident bytes exceed the budget (e.g. the budget was lowered).
    // The regulator's own trigger (85% x 0.9 of the budget) would keep ~20% of the budget-sized
    // atlas empty; admission still evicts on demand (evict-until-fit) when a chunk has no run.
    const uint32_t occupancy_target = _atlas_occupancy_target_pages();
    const uint64_t budget_limit_bytes = budget.vram_regulator.is_valid()
            ? uint64_t(budget.vram_regulator->get_config().budget_mb) * BYTES_PER_MB
            : 0;
    auto over_target = [&]() -> bool {
        return (occupancy_target > 0 && atlas_allocator.get_used_page_count() > occupancy_target) ||
                (budget_limit_bytes > 0 && _get_evictable_vram_usage_bytes() > budget_limit_bytes);
    };
    if (!budget.vram_regulator.is_valid() || !over_target()) {
        return;
    }

    while (budget.loaded_chunks_count > 0 && over_target() && evictions_left > 0) {
        // Non-primary-first eviction keeps primary visible residency stable
        // under budget pressure. _evict_non_primary_lru() now returns
        // EvictionResult and does NOT internally record (matches
        // _evict_least_recently_used()'s contract), so we record here.
        EvictionResult non_primary_result = _evict_non_primary_lru();
        if (non_primary_result == EvictionResult::EvictedNonVisible ||
                non_primary_result == EvictionResult::EvictedVisible) {
            eviction_controller.record_eviction_result(non_primary_result);
            evictions_left--;
            continue;
        }

        // BV-PRIO: padding goes before the frame's needed loads are blocked. Padding admission
        // stops at the occupancy target, so this cannot feed on itself.
        EvictionResult result = _evict_least_recently_used(force_visible_eviction, 0, /*p_allow_padding_eviction*/ true);
        if (result == EvictionResult::EvictedNonVisible || result == EvictionResult::EvictedVisible) {
            eviction_controller.record_eviction_result(result);
            evictions_left--;
            continue;
        }

        eviction_blocked = true;
        break;
    }
}

// Shared helper for chunk-load admission and atlas-slot scarcity only.
// VRAM-budget eviction stays on _evict_for_vram_budget() because it has
// separate budget accounting and fallback semantics.
GaussianStreamingSystem::EvictionResult GaussianStreamingSystem::_evict_for_admission_gate(
        const ResidencyBudgetController::AdmissionGate &p_admission_gate, bool &r_visible_fallback_attempted,
        uint32_t p_required_pages) {
    r_visible_fallback_attempted = false;
    // #1088: while the incoming chunk has no contiguous run, only a visible victim whose release
    // completes one may be taken. Otherwise an on-screen chunk could be popped and the frame's
    // eviction budget run out before anything loads.
    const uint32_t visible_fit_pages =
            p_required_pages > 0 && !atlas_allocator.can_allocate(p_required_pages) ? p_required_pages : 0;

    // Prefer evicting a non-primary-asset chunk first under atlas-slot
    // pressure. `_evict_least_recently_used()` walks `system.chunks`
    // (the primary-asset chunk list), so without this preliminary pass an
    // atlas-slot shortage triggered by a non-primary-asset load would
    // either evict primary chunks or report SkippedAllVisible even when
    // non-primary chunks are available, stalling multi-asset streaming.
    // Mirrors the VRAM-budget path in `_evict_for_vram_budget()` (~line 2668).
    // _evict_non_primary_lru() returns the actual EvictionResult; propagate it
    // so callers record visible-vs-nonvisible counts correctly (the previous
    // hardcoded EvictedNonVisible under-counted visible evictions).
    // Prediction protects visible chunks in every asset, not only the primary fallback.
    EvictionResult non_primary_result = _evict_non_primary_lru(p_admission_gate.context.allow_visible_eviction);
    if (non_primary_result == EvictionResult::EvictedNonVisible ||
            non_primary_result == EvictionResult::EvictedVisible) {
        return non_primary_result;
    }

    // BV-PRIO: a needed load displaces padding at any pressure; padding and prefetch do not.
    EvictionResult result = _evict_least_recently_used(false, 0, p_admission_gate.context.allow_visible_eviction);
    if (result == EvictionResult::NoEviction && non_primary_result == EvictionResult::SkippedAllVisible) {
        result = EvictionResult::SkippedAllVisible;
    }
    if (result == EvictionResult::SkippedAllVisible &&
            ResidencyBudgetController::should_attempt_visible_evict_fallback(p_admission_gate)) {
        r_visible_fallback_attempted = true;
        result = _evict_least_recently_used(true, visible_fit_pages);
    } else if (result == EvictionResult::SkippedAllVisible &&
            ResidencyBudgetController::is_visible_evict_fallback_refused_by_intent(p_admission_gate)) {
        // #1176: only visible chunks are left to evict, and this admission is a prediction
        // (prefetch). The load is skipped instead; counted so the skip is observable.
        diagnostics.prefetch_visible_eviction_refusals++;
    }

    return result;
}

bool GaussianStreamingSystem::_evict_until_atlas_fit(const ResidencyBudgetController::AdmissionGate &p_admission_gate,
        uint32_t p_required_pages, ResidencyBudgetController::AdmissionFrameBudget &r_frame_budget) {
    // #1088 fragmentation strategy: best-fit placement + coalescing on release, and on a miss
    // keep evicting least-recently-used chunks (same victim order as the first eviction) until
    // a contiguous run of the chunk's pages exists. No compaction. The loop is bounded by the
    // frame's eviction budget, so a fragmented atlas costs at most max_evictions_per_frame
    // evictions per frame; the freed pages stay usable by smaller chunks if the run never forms.
    if (p_required_pages == 0) {
        return false; // nothing to fit: never evict for it
    }
    while (!atlas_allocator.can_allocate(p_required_pages)) {
        if (r_frame_budget.evictions_left == 0 || r_frame_budget.eviction_blocked) {
            return false;
        }
        bool visible_fallback_attempted = false;
        const EvictionResult result = _evict_for_admission_gate(p_admission_gate, visible_fallback_attempted,
                p_required_pages);
        const bool evicted = result == EvictionResult::EvictedNonVisible || result == EvictionResult::EvictedVisible;
        if (visible_fallback_attempted) {
            diagnostics.visible_evict_fallback_attempts++;
            if (evicted) {
                diagnostics.visible_evict_fallback_successes++;
            }
        }
        if (!evicted) {
            // #1176: a prefetch refused only because the victims left are visible does not
            // block the frame's eviction budget: a needed load after it may still use it.
            if (!(result == EvictionResult::SkippedAllVisible &&
                        ResidencyBudgetController::is_visible_evict_fallback_refused_by_intent(p_admission_gate))) {
                ResidencyBudgetController::note_blocked_eviction(r_frame_budget);
            }
            return false;
        }
        eviction_controller.record_eviction_result(result);
        diagnostics.atlas_fit_extra_evictions++;
        ResidencyBudgetController::note_successful_eviction(r_frame_budget);
    }
    return true;
}

void GaussianStreamingSystem::_load_visible_chunks(uint32_t effective_max, uint32_t &evictions_left, bool &eviction_blocked) {
    // PR #352: short-circuit when initialize() previously failed so this
    // method never touches persistent_buffer / chunks[] from a half-built
    // runtime. The runtime_ready gate in update_streaming() already early-
    // returns in that case, but the brief calls for an entry-level guard
    // here too — _load_visible_chunks is reachable from
    // _run_streaming_frame_pipeline and the test surface, both of which can
    // be exercised independently.
    if (!streaming_initialized) {
        eviction_blocked = true;
        return;
    }

    const uint32_t runtime_capacity_max = _compute_runtime_chunk_capacity_limit();
    const bool persistent_buffer_valid = persistent_buffer.is_valid() && persistent_buffer_size > 0;
    if (effective_max == 0 || runtime_capacity_max == 0 || !persistent_buffer_valid) {
        // PR #352: gate on the warned-once latch so a regression that flips
        // a previously-ready system into a half-built state still produces a
        // single diagnostic instead of one per frame.
        if (!failed_init_warning_emitted &&
                (!runtime_capacity_guard_logged ||
                        runtime_capacity_guard_effective_max != effective_max ||
                        runtime_capacity_guard_runtime_capacity != runtime_capacity_max ||
                        runtime_capacity_guard_buffer_valid != persistent_buffer_valid ||
                        runtime_capacity_guard_initialized != streaming_initialized)) {
            ERR_PRINT(vformat("[Streaming] _load_visible_chunks aborted: runtime not loadable (initialized=%s, effective_max=%d, runtime_capacity=%d, persistent_buffer_valid=%s).",
                    streaming_initialized ? "yes" : "no",
                    effective_max,
                    runtime_capacity_max,
                    persistent_buffer_valid ? "yes" : "no"));
            runtime_capacity_guard_logged = true;
            runtime_capacity_guard_effective_max = effective_max;
            runtime_capacity_guard_runtime_capacity = runtime_capacity_max;
            runtime_capacity_guard_buffer_valid = persistent_buffer_valid;
            runtime_capacity_guard_initialized = streaming_initialized;
            failed_init_warning_emitted = true;
        }
        eviction_blocked = true;
        return;
    }

    const LocalVector<uint32_t> &visible_chunks = visibility.visible_chunk_indices;
    if (visible_chunks.is_empty()) {
        scheduler.last_visible_scan_count = 0;
        scheduler.last_visible_scan_budget_effective = 0;
        scheduler.last_load_candidate_count = 0;
        return;
    }

    const uint32_t visible_count = visible_chunks.size();
    uint32_t scan_budget = scheduler.max_visible_chunk_scan_per_frame == 0
            ? visible_count
            : MIN(visible_count, scheduler.max_visible_chunk_scan_per_frame);
    uint32_t pack_queue_depth = 0;
    uint32_t upload_queue_depth = 0;
    upload_pipeline.get_pending_queue_depths_cached(pack_queue_depth, upload_queue_depth);
    const uint32_t sync_fallback_queue_depth = _get_sync_fallback_queue_depth();
    const uint32_t observed_throttle_queue_depth =
            MAX(sync_fallback_queue_depth, MAX(pack_queue_depth, upload_queue_depth));
    const bool can_async_pack = _can_use_async_pack_path(pack_queue_depth, upload_queue_depth);
    const bool prioritize_sync_visible_enqueue = !can_async_pack && sync_fallback_queue_depth > 0;
    uint32_t enqueue_headroom = UINT32_MAX;
    if (can_async_pack) {
        enqueue_headroom = _compute_async_enqueue_headroom(
                upload_pipeline.queued_chunk_loads_this_frame,
                upload_pipeline.max_chunk_loads_per_frame,
                upload_pipeline.get_pack_jobs_in_flight_for_admission(),
                upload_pipeline.max_pack_jobs_in_flight);
    }
    StreamingQueuePressureController::ScanBudgetInput throttle_input;
    throttle_input.base_scan_budget = scan_budget;
    throttle_input.throttle_enabled = scheduler.queue_pressure_candidate_scan_throttle_enabled;
    throttle_input.throttle_min_queue_depth = scheduler.queue_pressure_candidate_scan_throttle_min_queue_depth;
    throttle_input.observed_queue_depth = observed_throttle_queue_depth;
    throttle_input.throttle_scan_cap = scheduler.queue_pressure_candidate_scan_throttle_visible_scan_cap;
    throttle_input.scanned_this_frame = 0;
    throttle_input.enqueue_headroom = enqueue_headroom;
    const StreamingQueuePressureController::ScanBudgetResult throttle_result =
            StreamingQueuePressureController::compute_candidate_scan_budget(throttle_input);
    scan_budget = throttle_result.scan_budget;
    scheduler.queue_pressure_candidate_scan_throttle_active = throttle_result.throttle_active;
    scheduler.queue_pressure_candidate_scan_throttle_queue_depth =
            MAX(scheduler.queue_pressure_candidate_scan_throttle_queue_depth,
                    throttle_result.effective_queue_depth);
    scheduler.last_visible_scan_budget_effective = scan_budget;
    if (scan_budget == 0) {
        scheduler.last_visible_scan_count = 0;
        scheduler.last_visible_scan_budget_effective = 0;
        scheduler.last_load_candidate_count = 0;
        return;
    }
    // #1086: record whether this scan could have enqueued work at all (headroom left),
    // so a frame whose scan was cut short by pack saturation is not read as starvation.
    // A throttled scan with headroom still counts: its restart-from-nearest prefix is
    // exactly where starvation happens.
    scheduler.last_visible_scan_had_capacity = StreamingQueuePressureController::visible_scan_had_capacity(
            true, enqueue_headroom);
    if (scheduler.visible_scan_cursor >= visible_count) {
        scheduler.visible_scan_cursor = 0;
    }

    // Under a throttled scan budget (queue pressure or limited enqueue headroom)
    // the round-robin cursor can starve the nearest prefix: a later frame resumes
    // mid-list and enqueues farther chunks before the nearest ones. visible_chunks
    // is sorted nearest-first (streaming_visibility_controller.cpp:463), so when
    // the budget can't cover the full list we always restart at 0 to prefer the
    // near field. Only fall back to the cursor when the budget can scan the whole
    // visible list in one frame (the fairness case).
    // BV-PRIO: padding chunks sort last and must stay behind the needed ones, so a list that
    // holds any is always scanned from the start.
    const uint32_t last_visible_chunk = visible_chunks[visible_count - 1];
    const bool padding_in_list = last_visible_chunk < chunks.size() && chunks[last_visible_chunk].padding_only;
    const bool restart_from_nearest = scan_budget < visible_count || padding_in_list;
    const uint32_t scan_origin = restart_from_nearest ? 0u : scheduler.visible_scan_cursor;

    ResidencyBudgetController::AdmissionFrameBudget admission_budget =
            ResidencyBudgetController::make_frame_budget(effective_max, evictions_left, eviction_blocked);
    const float load_threshold = _get_needed_set_load_threshold();
    uint32_t load_candidates = 0;
    uint32_t needed_queued = 0;
    bool blocked_by_chunk_cap = false;
    const uint32_t padding_occupancy_limit = _atlas_occupancy_target_pages();

    uint32_t scanned_chunks = 0;
    // Complexity: bounded by the effective throttled scan budget under queue pressure.
    for (; scanned_chunks < scan_budget; scanned_chunks++) {
        if (can_async_pack && scanned_chunks > 0 &&
                _compute_async_enqueue_headroom(
                        upload_pipeline.queued_chunk_loads_this_frame,
                        upload_pipeline.max_chunk_loads_per_frame,
                        upload_pipeline.get_pack_jobs_in_flight_for_admission(),
                        upload_pipeline.max_pack_jobs_in_flight) == 0) {
            break;
        }
        const uint32_t visible_idx = (scan_origin + scanned_chunks) % visible_count;
        const uint32_t chunk_idx = visible_chunks[visible_idx];
        if (chunk_idx >= chunks.size()) {
            continue;
        }
        StreamingChunk &chunk = chunks[chunk_idx];
        if (!_is_chunk_within_load_distance(chunk, load_threshold) || chunk.is_loaded || chunk.upload_pending) {
            continue;
        }
        if (_is_chunk_load_backing_off(chunk)) {
            continue; // #1178: its payload read failed recently; not a load candidate yet
        }
        // BV-PRIO: padding is what is left after the needed set. It takes free capacity only:
        // no slot while a needed load is still waiting, no eviction of anything visible, and
        // nothing past the occupancy target, where _evict_for_vram_budget() would remove it.
        const bool padding = chunk.padding_only;
        const uint32_t required_pages = atlas_pages_for_splats(chunk.count);
        if (padding && (load_candidates > needed_queued ||
                               (padding_occupancy_limit > 0 &&
                                       atlas_allocator.get_used_page_count() + required_pages > padding_occupancy_limit))) {
            break;
        }
        if (!padding) {
            load_candidates++;
        }

        ResidencyBudgetController::AdmissionPolicy admission_policy;
        // Sync fallback visible path can still make forward progress via drain-time replacement.
        admission_policy.can_replace_without_eviction = !can_async_pack;
        admission_policy.allow_visible_eviction = !padding;
        admission_policy.enforce_vram_regulator_gate = budget.vram_regulator.is_valid();
        const uint32_t reserved_chunks = _get_reserved_chunk_count();
        admission_policy.vram_regulator_allows_load =
                !admission_policy.enforce_vram_regulator_gate ||
                budget.vram_regulator->can_load_more_chunks(reserved_chunks);
        // #1088: the atlas is "full" for this chunk when no contiguous run of its pages is free.
        _try_grow_persistent_buffer_for_atlas_pressure(
                required_pages,
                reserved_chunks,
                get_regulated_max_chunks(),
                admission_policy.enforce_vram_regulator_gate,
                admission_policy.vram_regulator_allows_load);
        admission_policy.atlas_slots_full = required_pages > 0 && !atlas_allocator.can_allocate(required_pages);

        const ResidencyBudgetController::AdmissionGate admission_gate =
                ResidencyBudgetController::compute_admission_gate(
                        reserved_chunks,
                        admission_budget,
                        admission_policy);
        const ResidencyBudgetController::AdmissionDecision decision = admission_gate.decision;
        if (decision == ResidencyBudgetController::AdmissionDecision::Skip) {
            if (padding) {
                break; // the other padding chunks meet the same full cap
            }
            if (admission_gate.context.atlas_slots_full ||
                    admission_gate.context.loaded_chunks >= admission_gate.context.effective_max ||
                    (admission_gate.context.enforce_vram_regulator_gate &&
                            !admission_gate.context.vram_regulator_allows_load)) {
                blocked_by_chunk_cap = true;
            }
            continue;
        }
        if (decision == ResidencyBudgetController::AdmissionDecision::EvictThenLoad) {
            blocked_by_chunk_cap = blocked_by_chunk_cap || !padding;
            bool visible_fallback_attempted = false;
            EvictionResult result = _evict_for_admission_gate(admission_gate, visible_fallback_attempted,
                    admission_gate.context.atlas_slots_full ? required_pages : 0u);
            if (visible_fallback_attempted) {
                diagnostics.visible_evict_fallback_attempts++;
                if (result == EvictionResult::EvictedNonVisible || result == EvictionResult::EvictedVisible) {
                    diagnostics.visible_evict_fallback_successes++;
                }
            }
            if (result == EvictionResult::EvictedNonVisible || result == EvictionResult::EvictedVisible) {
                eviction_controller.record_eviction_result(result);
                ResidencyBudgetController::note_successful_eviction(admission_budget);
            } else if (padding) {
                break; // nothing off screen left: no free capacity for any padding chunk
            } else {
                ResidencyBudgetController::note_blocked_eviction(admission_budget);
                continue;
            }
            if (!_evict_until_atlas_fit(admission_gate, required_pages, admission_budget)) {
                continue;
            }
        }

        const bool queued = _enqueue_chunk_load_request(
                PRIMARY_ASSET_ID, chunk_idx, can_async_pack, prioritize_sync_visible_enqueue && !padding, !padding);
        if (!queued && !can_async_pack) {
            scheduler.last_sync_fallback_stalled_count++;
        }
        if (queued && !padding) {
            needed_queued++;
        }
    }
    // If we restarted from the nearest prefix this frame, the cursor stays where
    // it was so that a healthy (unthrottled) frame can resume fair round-robin.
    // Otherwise advance it by the scanned count.
    if (!restart_from_nearest) {
        scheduler.visible_scan_cursor = (scheduler.visible_scan_cursor + scanned_chunks) % visible_count;
    }
    scheduler.last_visible_scan_count = scanned_chunks;
    scheduler.last_visible_scan_budget_effective = scanned_chunks;
    scheduler.last_load_candidate_count = load_candidates;
    budget.vram_chunk_cap_hit_this_frame = blocked_by_chunk_cap;
    evictions_left = admission_budget.evictions_left;
    eviction_blocked = admission_budget.eviction_blocked;
    _record_visible_scan_starvation(scan_origin, scanned_chunks, load_threshold);
}

void GaussianStreamingSystem::_record_visible_scan_starvation(uint32_t p_scan_origin, uint32_t p_scanned_chunks,
        float p_load_threshold) {
    // #1086: decided here, against the state the scan itself saw. Judging it later
    // (after the upload queue may have evicted a visible chunk at admission) would
    // count chunks that became unserved after the scan as scan starvation.
    const LocalVector<uint32_t> &visible_chunks = visibility.visible_chunk_indices;
    const uint32_t visible_count = visible_chunks.size();
    uint32_t unscanned_unserved = 0;
    // Only when the scan had room and found nothing is the unscanned remainder
    // relevant: unserved demand there is demand the scan window never reached. A
    // scan that covered the whole visible list cannot have starved.
    if (scheduler.last_visible_scan_had_capacity && scheduler.last_load_candidate_count == 0 &&
            p_scanned_chunks < visible_count) {
        for (uint32_t i = p_scanned_chunks; i < visible_count; i++) {
            const uint32_t chunk_idx = visible_chunks[(p_scan_origin + i) % visible_count];
            if (chunk_idx >= chunks.size()) {
                continue;
            }
            const StreamingChunk &chunk = chunks[chunk_idx];
            if (!chunk.padding_only && _is_chunk_within_load_distance(chunk, p_load_threshold) && !chunk.is_loaded &&
                    !chunk.upload_pending && !_is_chunk_load_backing_off(chunk)) {
                unscanned_unserved++;
            }
        }
    }
    StreamingQueuePressureController::VisibleScanStarvationInput starvation_input;
    // Unserved demand known at scan time: the candidates it found plus any it missed.
    starvation_input.needed_unserved_chunks = scheduler.last_load_candidate_count + unscanned_unserved;
    starvation_input.scan_had_capacity = scheduler.last_visible_scan_had_capacity;
    starvation_input.load_candidates = scheduler.last_load_candidate_count;
    scheduler.last_visible_scan_starvation_eligible =
            StreamingQueuePressureController::is_visible_scan_starvation_eligible(starvation_input);
    scheduler.last_visible_scan_starved = StreamingQueuePressureController::is_visible_scan_starved(starvation_input);
}

float GaussianStreamingSystem::_get_needed_set_load_threshold() const {
    const float lod_mult = budget.vram_regulator.is_valid()
            ? budget.vram_regulator->get_lod_distance_multiplier()
            : 1.0f;
    return STREAMING_LOAD_DISTANCE_BASE / lod_mult;
}

void GaussianStreamingSystem::_refresh_visible_chunk_usage() {
    const float load_threshold = _get_needed_set_load_threshold();
    for (uint32_t chunk_idx : visibility.visible_chunk_indices) {
        if (chunk_idx >= chunks.size()) {
            continue;
        }
        StreamingChunk &chunk = chunks[chunk_idx];
        if (chunk.is_loaded && chunk.gpu_resident && _is_chunk_within_load_distance(chunk, load_threshold)) {
            eviction_controller.touch_chunk_use(chunk.last_used_frame, total_frame_count);
        }
    }
}

void GaussianStreamingSystem::_build_visible_chunk_list() {
    FrameData &frame = frame_data[current_frame_idx];
    frame.visible_chunks.clear();
    scheduler.last_needed_chunk_count = 0;
    scheduler.last_needed_resident_chunk_count = 0;
    scheduler.last_needed_unserved_chunk_count = 0;
    scheduler.last_needed_not_resident_chunk_count = 0;
    scheduler.last_needed_upload_pending_chunk_count = 0;
    scheduler.last_padding_chunk_count = 0;
    scheduler.last_padding_resident_chunk_count = 0;
    scheduler.last_needed_set_measured = true;

    const LocalVector<uint32_t> &visible_chunks = visibility.visible_chunk_indices;
    if (visible_chunks.is_empty()) {
        return;
    }

    // Same predicate _load_visible_chunks uses to decide load candidates, so the
    // needed set here is exactly the set the scheduler is trying to make resident.
    const float visible_threshold = _get_needed_set_load_threshold();

    // BV-PRIO: padding chunks draw when resident but are not demand: a view is served once its
    // frustum chunks are, whatever the padding around them holds.
    uint32_t needed_chunks = 0;
    uint32_t needed_resident_chunks = 0;
    uint32_t needed_unserved_chunks = 0;
    uint32_t needed_not_resident_chunks = 0;
    uint32_t needed_upload_pending_chunks = 0;
    uint32_t padding_chunks = 0;
    uint32_t padding_resident_chunks = 0;
    for (uint32_t chunk_idx : visible_chunks) {
        if (chunk_idx >= chunks.size()) {
            continue;
        }
        StreamingChunk &chunk = chunks[chunk_idx];
        if (!_is_chunk_within_load_distance(chunk, visible_threshold)) {
            continue;
        }
        const bool resident = chunk.is_loaded && chunk.gpu_resident;
        if (resident) {
            frame.visible_chunks.push_back(chunk_idx);
            eviction_controller.touch_chunk_use(chunk.last_used_frame, total_frame_count);
        }
        if (chunk.padding_only) {
            padding_chunks++;
            padding_resident_chunks += resident ? 1 : 0;
            continue;
        }
        needed_chunks++;
        needed_resident_chunks += resident ? 1 : 0;
        if (!resident) {
            // Not drawn this frame, whatever the pipeline is doing with it: queued and
            // in-flight chunks are still holes in the view.
            needed_not_resident_chunks++;
            needed_upload_pending_chunks += chunk.upload_pending ? 1 : 0;
        }
        if (!resident && !chunk.is_loaded && !chunk.upload_pending) {
            needed_unserved_chunks++;
        }
    }

    // #1086: publish the needed set so the proof lane can measure how complete the
    // working set is (resident-needed / needed), not visible splats over the world.
    scheduler.last_needed_chunk_count = needed_chunks;
    scheduler.last_needed_resident_chunk_count = needed_resident_chunks;
    scheduler.last_needed_unserved_chunk_count = needed_unserved_chunks;
    scheduler.last_needed_not_resident_chunk_count = needed_not_resident_chunks;
    scheduler.last_needed_upload_pending_chunk_count = needed_upload_pending_chunks;
    scheduler.last_padding_chunk_count = padding_chunks;
    scheduler.last_padding_resident_chunk_count = padding_resident_chunks;
}

void GaussianStreamingSystem::_handle_predictive_prefetch(const Vector3 &camera_pos, uint32_t effective_max) {
    if (!visibility.predictive_prefetch_enabled || !visibility.camera_tracker.has_previous_position) {
        return;
    }

    const float base_lookahead = MAX(0.0f, visibility.prefetch_lookahead_distance);
    if (base_lookahead <= 0.0f) {
        return;
    }

    uint32_t pack_queue_depth = 0;
    uint32_t upload_queue_depth = 0;
    upload_pipeline.get_pending_queue_depths_cached(pack_queue_depth, upload_queue_depth);
    const bool can_async_pack = _can_use_async_pack_path(pack_queue_depth, upload_queue_depth);
    uint32_t frame_prefetch_budget = scheduler.prefetch_loads_remaining_this_frame;
    if (upload_pipeline.max_chunk_loads_per_frame > 0) {
        const uint32_t frame_loads_used = can_async_pack
                ? upload_pipeline.queued_chunk_loads_this_frame
                : budget.chunks_loaded_this_frame;
        const uint32_t frame_load_budget = frame_loads_used < upload_pipeline.max_chunk_loads_per_frame
                ? (upload_pipeline.max_chunk_loads_per_frame - frame_loads_used)
                : 0;
        frame_prefetch_budget = MIN(frame_prefetch_budget, frame_load_budget);
    }
    if (!can_async_pack) {
        const uint32_t sync_queue_depth = _get_sync_fallback_queue_depth();
        const uint32_t sync_drain_capacity = scheduler.max_sync_fallback_loads_per_frame;
        const uint32_t sync_prefetch_capacity = sync_queue_depth >= sync_drain_capacity
                ? 0
                : (sync_drain_capacity - sync_queue_depth);
        frame_prefetch_budget = MIN(frame_prefetch_budget, sync_prefetch_capacity);
    }

    upload_pipeline.get_pending_queue_depths_cached(pack_queue_depth, upload_queue_depth);
    const bool pack_inflight_saturated = upload_pipeline.max_pack_jobs_in_flight > 0 &&
            upload_pipeline.get_pack_jobs_in_flight_for_admission() >= upload_pipeline.max_pack_jobs_in_flight;
    const bool visible_backlog_exists =
            scheduler.last_load_candidate_count > 0 || scheduler.last_sync_fallback_stalled_count > 0;
    const bool pack_upload_pressure_high = pack_queue_depth > 0 ||
            upload_queue_depth > 0 ||
            pack_inflight_saturated ||
            upload_pipeline.upload_frame_cap_hit_this_frame ||
            upload_pipeline.upload_bandwidth_cap_hit_this_frame;
    if (visible_backlog_exists && pack_upload_pressure_high) {
        frame_prefetch_budget = 0;
    } else if (visible_backlog_exists && upload_pipeline.queue_pressure_active) {
        frame_prefetch_budget = MIN<uint32_t>(frame_prefetch_budget, 1u);
    }
    if (frame_prefetch_budget == 0) {
        return;
    }

    // Multi-horizon prefetch: near -> mid -> far. Near horizon gets first
    // access to per-frame queue budget, while farther horizons opportunistically
    // consume remaining capacity.
    static const float horizon_multipliers[] = { 0.5f, 1.0f, 2.0f };
    for (uint32_t horizon_idx = 0; horizon_idx < 3; horizon_idx++) {
        if (frame_prefetch_budget == 0) {
            break;
        }
        uint32_t horizon_scan_budget = UINT32_MAX;
        if (scheduler.max_prefetch_chunk_scan_per_frame > 0) {
            const uint32_t remaining_scan_budget = scheduler.prefetch_scan_budget_remaining_this_frame;
            if (remaining_scan_budget == 0) {
                break;
            }
            const uint32_t remaining_horizons = 3 - horizon_idx;
            horizon_scan_budget = (remaining_scan_budget + remaining_horizons - 1) / remaining_horizons;
        }
        const uint32_t in_flight = _get_reserved_chunk_count();
        const uint32_t available_slots = in_flight < effective_max ? (effective_max - in_flight) : 0;
        const uint32_t load_budget = frame_prefetch_budget;
        if (available_slots == 0 || load_budget == 0) {
            break;
        }

        const float horizon_lookahead = base_lookahead * horizon_multipliers[horizon_idx];
        Vector3 predicted_pos = visibility.camera_tracker.predict_position(camera_pos, horizon_lookahead);
        const uint32_t queued_prefetch = _prefetch_chunks_at_predicted_position(
                predicted_pos, available_slots, load_budget, horizon_scan_budget);
        if (queued_prefetch == 0) {
            continue;
        }
        scheduler.last_prefetch_enqueued_count += queued_prefetch;
        frame_prefetch_budget = queued_prefetch >= frame_prefetch_budget
                ? 0
                : (frame_prefetch_budget - queued_prefetch);
        scheduler.prefetch_loads_remaining_this_frame =
                queued_prefetch >= scheduler.prefetch_loads_remaining_this_frame
                ? 0
                : (scheduler.prefetch_loads_remaining_this_frame - queued_prefetch);
    }
}

void GaussianStreamingSystem::_update_vram_regulator() {
    if (!budget.vram_regulator.is_valid()) {
        return;
    }

    // Feed the regulator BOTH bases: the allocation-inclusive total for reporting (debug
    // overlay + budget warning, matching get_vram_usage()) and the reclaimable/evictable
    // figure for decisions (admission gate + auto-regulation). Evicting/regulating frees only
    // budget.vram_usage, never the persistent-buffer allocation, so decisions must not gate on
    // the non-reclaimable allocation (it would deny loads / ratchet the cap down while no VRAM
    // can be freed); but the overlay must still show the true footprint. (Codex #411)
    budget.vram_regulator->update(_get_total_vram_usage_bytes(), _get_regulator_decision_usage_bytes(),
            budget.loaded_chunks_count, budget.chunks_loaded_this_frame,
            eviction_controller.get_chunks_evicted_this_frame(), total_frame_count,
            budget.visible_refetches_this_frame, _wall_clock_usec(),
            // BV-REG: the strict-frustum needed set of this frame (_build_visible_chunk_list ran
            // first) floors any thrash cut; padding is not demand (BV-PRIO).
            scheduler.last_needed_chunk_count);
    budget.visible_refetches_this_frame = 0;
}

uint64_t GaussianStreamingSystem::_wall_clock_usec() const {
#if defined(TESTS_ENABLED)
    if (test_wall_clock_usec != 0) {
        return test_wall_clock_usec;
    }
#endif
    return OS::get_singleton()->get_ticks_usec();
}

void GaussianStreamingSystem::_update_chunk_visibility(const Transform3D &camera_transform, const Projection &projection) {
    visibility.update_chunk_visibility(*this, camera_transform, projection);
}

Error GaussianStreamingSystem::_load_chunk(uint32_t chunk_idx) {
    return _load_chunk(PRIMARY_ASSET_ID, chunk_idx);
}

void GaussianStreamingSystem::_assert_chunk_state_invariant(uint32_t asset_id, uint32_t chunk_idx,
        const StreamingChunk &chunk, const char *context,
        bool allow_deferred_allocator_release) {
    const uint64_t chunk_key = _make_chunk_key(asset_id, chunk_idx);
    if (_record_streaming_invariant(chunk.count == 0 || chunk.count > CHUNK_SIZE,
                diagnostics,
                diagnostics.invariant_upload_lifecycle_violations,
                context,
                vformat("[Streaming] Invalid chunk state (%s): asset=%d chunk=%d count=%d must be in [1, %d].",
                        context, asset_id, chunk_idx, chunk.count, CHUNK_SIZE))) {
        return;
    }
    if (chunk.upload_pending) {
        _validate_pending_upload_chunk_invariant(atlas_allocator, chunk, chunk_key,
                asset_id, chunk_idx, context, diagnostics);
        return;
    }

    if (chunk.is_loaded) {
        _validate_loaded_chunk_invariant(atlas_allocator, chunk, chunk_key,
                asset_id, chunk_idx, context, diagnostics);
        return;
    }

    // Some cancellation/error paths clear chunk state first and release allocator slot immediately after.
    _validate_idle_chunk_invariant(atlas_allocator, chunk, chunk_key, asset_id, chunk_idx,
            context, allow_deferred_allocator_release, diagnostics);
}

bool GaussianStreamingSystem::_begin_chunk_upload(uint32_t asset_id, uint32_t chunk_idx,
        StreamingChunk &chunk, uint32_t buffer_slot) {
    if (buffer_slot == UINT32_MAX || chunk.is_loaded || chunk.upload_pending) {
        return false;
    }

    const uint64_t chunk_key = _make_chunk_key(asset_id, chunk_idx);
    if (chunk.buffer_slot != UINT32_MAX) {
        // Defensive cleanup: stale slot assignment must not block new upload_pipeline.
        _release_chunk_slot_if_matches(atlas_allocator, chunk_key, chunk.buffer_slot);
        chunk.buffer_slot = UINT32_MAX;
    }

    uint32_t mapped_slot = UINT32_MAX;
    ERR_FAIL_COND_V_MSG(!_chunk_slot_matches_allocator(atlas_allocator, chunk_key, buffer_slot, &mapped_slot),
            false,
            vformat("[Streaming] Begin upload rejected: allocator slot mismatch asset=%d chunk=%d expected=%d mapped=%d.",
                    asset_id, chunk_idx, buffer_slot, mapped_slot == UINT32_MAX ? -1 : int(mapped_slot)));

    // BV-08a: visible-set refetch, judged once per eviction, also when this upload fails later.
    if (chunk.last_evicted_usec != 0) {
        const uint64_t now_usec = _wall_clock_usec();
        if (chunk.is_needed_for_view() &&
                now_usec - chunk.last_evicted_usec <= VRAMBudgetRegulator::THRASH_REFETCH_WINDOW_USEC) {
            budget.visible_refetches_this_frame++;
        }
        chunk.last_evicted_usec = 0;
    }
    chunk.buffer_slot = buffer_slot;
    chunk.upload_pending = true;
    chunk.gpu_resident = false;
    // #1177: a new upload of this chunk; any job or ticket still carrying the previous
    // sequence is stale from here on. 0 is reserved for "never began".
    chunk.upload_sequence = chunk.upload_sequence == UINT32_MAX ? 1u : chunk.upload_sequence + 1u;
    chunk.upload_lifecycle_state = GaussianStreamingTypes::STREAMING_UPLOAD_STATE_CPU_PACKED;
    chunk.upload_completion_mode = GaussianStreamingTypes::STREAMING_UPLOAD_COMPLETION_NONE;
    chunk.upload_ticket_id = 0;
    chunk.upload_submit_frame = 0;
    chunk.upload_retire_frame = 0;
    chunk.pending_upload_bytes = uint64_t(chunk.count) * _atlas_gaussian_stride_bytes();
    budget.pending_upload_bytes += chunk.pending_upload_bytes;
    budget.pending_upload_slots++;
    global_atlas_registry.mark_chunk_meta_dirty(*this, asset_id, chunk_idx);
    _assert_chunk_state_invariant(asset_id, chunk_idx, chunk, "_begin_chunk_upload");
    return true;
}

bool GaussianStreamingSystem::_stage_chunk_upload_retirement(uint32_t asset_id, uint32_t chunk_idx,
        StreamingChunk &chunk, uint32_t buffer_slot, uint64_t bytes,
        const SHCompressionMetrics &metrics, RenderingDevice *submission_rd,
        uint32_t override_retire_after_frames,
        StreamingUploadCompletionMode override_completion_mode,
        uint64_t override_packed_stride_bytes,
        uint32_t override_upload_sequence) {
    if (!chunk.upload_pending || chunk.is_loaded || chunk.buffer_slot != buffer_slot ||
            buffer_slot == UINT32_MAX || bytes == 0) {
        _mark_chunk_upload_failed(asset_id, chunk_idx, chunk, "_stage_chunk_upload_retirement.invalid_state");
        _rollback_pending_chunk(asset_id, chunk_idx, chunk, true);
        return false;
    }

    const uint64_t ticket_id = next_upload_ticket_id++;
    uint8_t completion_mode = override_completion_mode;
    uint32_t retire_after_frames = override_retire_after_frames;
    if (completion_mode == GaussianStreamingTypes::STREAMING_UPLOAD_COMPLETION_NONE) {
        if (submission_rd && !submission_rd->is_main_rendering_device()) {
            completion_mode = GaussianStreamingTypes::STREAMING_UPLOAD_COMPLETION_LOCAL_RD_SUBMIT_SYNC;
            retire_after_frames = 0;
        } else {
            completion_mode = GaussianStreamingTypes::STREAMING_UPLOAD_COMPLETION_MAIN_RD_FRAME_DELAY_BARRIER;
            retire_after_frames = _streaming_upload_frame_delay(submission_rd);
        }
    }
    if (retire_after_frames == UINT32_MAX) {
        retire_after_frames = completion_mode == GaussianStreamingTypes::STREAMING_UPLOAD_COMPLETION_LOCAL_RD_SUBMIT_SYNC
                ? 0
                : _streaming_upload_frame_delay(submission_rd);
    }

    AtlasAssetState *asset = _get_asset_state(asset_id);
    PendingUploadRetirement ticket;
    ticket.ticket_id = ticket_id;
    ticket.asset_id = asset_id;
    ticket.chunk_idx = chunk_idx;
    ticket.buffer_slot = buffer_slot;
    ticket.asset_generation = asset ? asset->generation : 0;
    ticket.submit_frame = total_frame_count;
    ticket.retire_frame = total_frame_count + retire_after_frames;
    ticket.bytes = bytes;
    // #757: record the atlas stride the chunk's GPU payload was actually written at. If it no
    // longer matches at retirement time (a mixed-DC registration flipped
    // per_chunk_quantization_dc_compatible in the interim), _process_upload_retirements() drops the
    // ticket instead of completing the load at a mismatched stride. Captured here (not derived from
    // `bytes`) so the guard stays exact even if chunk.count were to change under the ticket.
    //
    // #766: for the SYNC path (_load_chunk) pack and stage are the same main-thread call, so the
    // effective stride sampled now IS the pack stride -- override is 0 and we fall through to
    // _atlas_gaussian_stride_bytes(), preserving pre-#766 behavior exactly. For the ASYNC path pack
    // and stage are decoupled (packed on a worker, staged later in finalize_upload_job), so the
    // caller passes the recorded pack-time stride (PendingChunkUpload::packed_stride_bytes, non-zero)
    // and we record THAT verbatim -- otherwise a 144->80 flip between pack and stage would be
    // snapshotted post-flip and slip past the guard (the #513/#757 corruption, async twin).
    ticket.packed_stride_bytes = override_packed_stride_bytes != 0
            ? override_packed_stride_bytes
            : _atlas_gaussian_stride_bytes();
    ticket.upload_sequence = override_upload_sequence != 0 ? override_upload_sequence : chunk.upload_sequence;
    ticket.completion_mode = completion_mode;
    ticket.metrics = metrics;
    pending_upload_retirements.push_back(ticket);

    chunk.upload_lifecycle_state = GaussianStreamingTypes::STREAMING_UPLOAD_STATE_GPU_RETIRE_PENDING;
    chunk.upload_completion_mode = completion_mode;
    chunk.upload_ticket_id = ticket_id;
    chunk.upload_submit_frame = ticket.submit_frame;
    chunk.upload_retire_frame = ticket.retire_frame;
    chunk.upload_device = submission_rd;
    last_upload_completion_mode = _streaming_upload_completion_mode_name(completion_mode);
    global_atlas_registry.mark_chunk_meta_dirty(*this, asset_id, chunk_idx);
    _assert_chunk_state_invariant(asset_id, chunk_idx, chunk, "_stage_chunk_upload_retirement");
    return true;
}

bool GaussianStreamingSystem::_has_pending_upload_retirement(uint32_t asset_id, uint32_t chunk_idx, uint32_t buffer_slot) const {
    for (uint32_t i = 0; i < pending_upload_retirements.size(); i++) {
        const PendingUploadRetirement &ticket = pending_upload_retirements[i];
        if (ticket.asset_id == asset_id && ticket.chunk_idx == chunk_idx &&
                (buffer_slot == UINT32_MAX || ticket.buffer_slot == buffer_slot)) {
            return true;
        }
    }
    return false;
}

void GaussianStreamingSystem::_mark_chunk_upload_failed(uint32_t asset_id, uint32_t chunk_idx,
        StreamingChunk &chunk, const char *context) {
    chunk.upload_lifecycle_state = GaussianStreamingTypes::STREAMING_UPLOAD_STATE_FAILED_OR_ROLLED_BACK;
    budget.failed_upload_retirements++;
    diagnostics.invariant_upload_lifecycle_violations++;
    diagnostics.last_invariant_context = context ? context : "upload_failed";
    diagnostics.last_invariant_message = vformat(
            "[Streaming] Upload failed/rolled back before GPU retirement: asset=%d chunk=%d slot=%d state=%d.",
            asset_id, chunk_idx, chunk.buffer_slot == UINT32_MAX ? -1 : int(chunk.buffer_slot),
            int(chunk.upload_lifecycle_state));
}

void GaussianStreamingSystem::_rollback_pending_chunk(uint32_t asset_id, uint32_t chunk_idx,
        StreamingChunk &chunk, bool release_slot) {
    if (chunk.is_loaded) {
        // Loaded chunks should use unload/cancel paths, never rollback.
        ERR_FAIL_COND_MSG(chunk.upload_pending,
                vformat("[Streaming] Invalid rollback state: asset=%d chunk=%d is loaded and upload_pending.",
                        asset_id, chunk_idx));
        return;
    }

    const bool was_upload_pending = chunk.upload_pending;
    const uint32_t slot = chunk.buffer_slot;
    if (release_slot && slot != UINT32_MAX) {
        _release_chunk_slot_if_matches(atlas_allocator, _make_chunk_key(asset_id, chunk_idx), slot);
    }

    if (chunk.pending_upload_bytes > 0) {
        budget.pending_upload_bytes = budget.pending_upload_bytes > chunk.pending_upload_bytes
                ? (budget.pending_upload_bytes - chunk.pending_upload_bytes)
                : 0;
        chunk.pending_upload_bytes = 0;
    }
    if (was_upload_pending && budget.pending_upload_slots > 0) {
        budget.pending_upload_slots--;
    }
    chunk.upload_pending = false;
    chunk.gpu_resident = false;
    chunk.upload_lifecycle_state = GaussianStreamingTypes::STREAMING_UPLOAD_STATE_FAILED_OR_ROLLED_BACK;
    chunk.upload_completion_mode = GaussianStreamingTypes::STREAMING_UPLOAD_COMPLETION_NONE;
    chunk.upload_ticket_id = 0;
    chunk.upload_submit_frame = 0;
    chunk.upload_retire_frame = 0;
    chunk.upload_device = nullptr;
    chunk.buffer_slot = UINT32_MAX;
    global_atlas_registry.mark_chunk_meta_dirty(*this, asset_id, chunk_idx);
    _assert_chunk_state_invariant(asset_id, chunk_idx, chunk, "_rollback_pending_chunk",
            !release_slot);
}

void GaussianStreamingSystem::_record_chunk_payload_read_failure(uint32_t asset_id, uint32_t chunk_idx,
        StreamingChunk &chunk) {
    // #1178: without this memo the rolled-back chunk is idle and still in range, so the load
    // scan re-queued it on the very next frame, forever, each attempt taking a pack slot and a
    // failed disk read while healthy chunks behind it starved, with nothing in the log.
    diagnostics.chunk_payload_read_failures++;
    if (chunk.load_failures < UINT32_MAX) {
        chunk.load_failures++;
    }
    const uint32_t doublings = MIN<uint32_t>(chunk.load_failures - 1u, 6u);
    const uint32_t backoff_frames = MIN<uint32_t>(CHUNK_LOAD_RETRY_BASE_FRAMES << doublings, CHUNK_LOAD_RETRY_MAX_FRAMES);
    chunk.retry_after_frame = total_frame_count + backoff_frames;
    if (chunk.load_failures == 1) {
        // Once per failure episode of this chunk; later failures only count.
        WARN_PRINT(vformat("[Streaming] Chunk payload read failed: asset=%d chunk=%d (start=%d, %d splats). "
                           "Retrying with backoff from %d frames up to %d; repeats are counted in chunk_payload_read_failures.",
                asset_id, chunk_idx, chunk.start_idx, chunk.count, CHUNK_LOAD_RETRY_BASE_FRAMES, CHUNK_LOAD_RETRY_MAX_FRAMES));
    }
}

void GaussianStreamingSystem::_process_upload_retirements() {
    if (pending_upload_retirements.is_empty()) {
        return;
    }

    uint32_t write_idx = 0;
    for (uint32_t read_idx = 0; read_idx < pending_upload_retirements.size(); read_idx++) {
        PendingUploadRetirement ticket = pending_upload_retirements[read_idx];
        if (ticket.retire_frame > total_frame_count) {
            if (write_idx != read_idx) {
                pending_upload_retirements[write_idx] = ticket;
            }
            write_idx++;
            continue;
        }

        AtlasAssetState *asset = _get_asset_state(ticket.asset_id);
        if (!asset || asset->generation != ticket.asset_generation) {
            _release_cancelled_upload_retirement(atlas_allocator, budget, last_completed_upload_ticket_id,
                    ticket, _make_chunk_key(ticket.asset_id, ticket.chunk_idx));
            continue;
        }

        LocalVector<StreamingChunk> &asset_chunks = _get_asset_chunks(*asset);
        if (ticket.chunk_idx >= asset_chunks.size()) {
            _release_failed_upload_retirement(atlas_allocator, budget, last_completed_upload_ticket_id,
                    ticket, _make_chunk_key(ticket.asset_id, ticket.chunk_idx));
            continue;
        }

        StreamingChunk &chunk = asset_chunks[ticket.chunk_idx];
        if (ticket.upload_sequence != chunk.upload_sequence) {
            // #1177: the ticket belongs to an upload that was cancelled and superseded by a later
            // _begin_chunk_upload(), which may own the very same page run. Rolling the chunk back
            // here (the state-mismatch path below) would discard that newer, valid upload, so
            // drop the ticket and leave the chunk and any run it owns alone.
            const bool chunk_owns_ticket_slot = chunk.buffer_slot == ticket.buffer_slot &&
                    (chunk.upload_pending || chunk.is_loaded);
            if (!chunk_owns_ticket_slot) {
                _release_chunk_slot_if_matches(atlas_allocator,
                        _make_chunk_key(ticket.asset_id, ticket.chunk_idx), ticket.buffer_slot);
            }
            budget.stale_sequence_dropped_upload_retirements++;
            last_completed_upload_ticket_id = ticket.ticket_id;
            continue;
        }
        if (!_retirement_ticket_matches_chunk(ticket, chunk)) {
            if (_retirement_state_mismatch_can_rollback(ticket, chunk)) {
                _mark_chunk_upload_failed(ticket.asset_id, ticket.chunk_idx, chunk,
                        "_process_upload_retirements.state_mismatch");
                _rollback_pending_chunk(ticket.asset_id, ticket.chunk_idx, chunk, true);
            } else {
                _release_chunk_slot_if_matches(atlas_allocator,
                        _make_chunk_key(ticket.asset_id, ticket.chunk_idx), ticket.buffer_slot);
            }
            last_completed_upload_ticket_id = ticket.ticket_id;
            continue;
        }

        // #757 (extends #513): fail-closed atlas-stride guard for the frame-delay upload window.
        // This ticket's chunk was packed and written to the atlas at ticket.packed_stride_bytes,
        // but the EFFECTIVE per-chunk quantization stride (_atlas_gaussian_stride_bytes(): 80 B
        // quantized vs 144 B raw) can flip while the ticket waits here -- e.g. registering a
        // mixed-DC asset toggles per_chunk_quantization_dc_compatible in
        // _refresh_quantization_dc_compatibility(). #513's guard evicts only *resident* chunks;
        // an upload_pending chunk (is_loaded == false) is invisible to it and survives the flip.
        // Completing the load now would call _complete_chunk_load_common(), marking the OLD-stride
        // payload resident and accounting/rendering it at the NEW stride -> silent GPU corruption
        // and a skewed budget.vram_usage. Drop the ticket (roll the chunk back to idle and release
        // its slot) instead; the scheduler re-requests and re-packs it at the current stride on a
        // later frame -- the same recovery #513 relies on for the chunks it evicts.
        if (ticket.packed_stride_bytes != _atlas_gaussian_stride_bytes()) {
            _rollback_pending_chunk(ticket.asset_id, ticket.chunk_idx, chunk, true);
            budget.stride_flip_dropped_upload_retirements++;
            last_completed_upload_ticket_id = ticket.ticket_id;
            continue;
        }

        _mark_upload_ticket_gpu_retired(chunk, ticket);
        if (asset->generation != ticket.asset_generation || chunk.upload_sequence != ticket.upload_sequence) {
            ++budget.stale_generation_publications;
        }
        _complete_chunk_load_common(ticket.asset_id, ticket.chunk_idx, chunk);
        _record_successful_upload_retirement(budget, total_sh_metrics,
                last_completed_upload_ticket_id, last_upload_completion_mode, ticket);
        // #1086: only a needed chunk (primary, visible, inside the load distance)
        // completing is needed-set progress; prefetch completions are not.
        if (ticket.asset_id == PRIMARY_ASSET_ID && chunk.is_needed_for_view() &&
                _is_chunk_within_load_distance(chunk, _get_needed_set_load_threshold())) {
            scheduler.last_needed_chunks_completed++;
        }
    }

    pending_upload_retirements.resize(write_idx);
}

Error GaussianStreamingSystem::_load_chunk(uint32_t asset_id, uint32_t chunk_idx) {
    AtlasAssetState *asset = _get_asset_state(asset_id);
    if (!asset || (!asset->data.is_valid() && !asset->payload_source.is_valid())) {
        return ERR_DOES_NOT_EXIST;
    }

    LocalVector<StreamingChunk> &asset_chunks = _get_asset_chunks(*asset);
    if (chunk_idx >= asset_chunks.size()) {
        return ERR_INVALID_PARAMETER;
    }

    StreamingChunk &chunk = asset_chunks[chunk_idx];
    if (chunk.is_loaded || chunk.upload_pending) {
        return ERR_BUSY;
    }
    if (_has_pending_upload_retirement(asset_id, chunk_idx, UINT32_MAX)) {
        return ERR_BUSY;
    }

    _assert_chunk_state_invariant(asset_id, chunk_idx, chunk, "_load_chunk.pre");
    if (chunk.buffer_slot != UINT32_MAX) {
        _rollback_pending_chunk(asset_id, chunk_idx, chunk, true);
    }

    GaussianSplatManager *manager = GaussianSplatManager::get_singleton();
    GaussianSplatManager::ScopedSubmissionLock submission_lock;
    RenderingDevice *submission_rd = _resolve_submission_device(manager, submission_lock);

    if (!submission_rd) {
        return ERR_UNAVAILABLE;
    }
    if (!persistent_buffer.is_valid()) {
        return ERR_UNAVAILABLE;
    }
    const uint32_t required_pages = atlas_pages_for_splats(chunk.count);
    if (required_pages == 0 || !atlas_allocator.can_allocate(required_pages)) {
        return ERR_BUSY;
    }

    uint32_t buffer_slot = UINT32_MAX;
    if (!atlas_allocator.allocate_slot(_make_chunk_key(asset_id, chunk_idx), required_pages, buffer_slot)) {
        return ERR_BUSY;
    }

    if (!_begin_chunk_upload(asset_id, chunk_idx, chunk, buffer_slot)) {
        atlas_allocator.release_slot(_make_chunk_key(asset_id, chunk_idx));
        return FAILED;
    }

    const uint64_t buffer_offset64 = uint64_t(buffer_slot) * _atlas_page_bytes();
    if (buffer_offset64 > uint64_t(UINT32_MAX)) {
        _rollback_pending_chunk(asset_id, chunk_idx, chunk, true);
        return FAILED;
    }
    const uint32_t buffer_offset = static_cast<uint32_t>(buffer_offset64);

    Vector<uint8_t> chunk_data;
    SHCompressionMetrics metrics;
    bool payload_read_failed = false;
    if (!_pack_chunk_data(asset_id, chunk_idx, *asset, chunk, chunk_data, metrics, &payload_read_failed)) {
        _rollback_pending_chunk(asset_id, chunk_idx, chunk, true);
        if (payload_read_failed) {
            _record_chunk_payload_read_failure(asset_id, chunk_idx, chunk);
        }
        return FAILED;
    }
    _log_chunk_load_metrics(chunk_idx, metrics);
    if (!_upload_chunk_to_gpu(submission_rd, buffer_offset, chunk_data, asset_id, chunk_idx, buffer_slot, chunk.count)) {
        _rollback_pending_chunk(asset_id, chunk_idx, chunk, true);
        return FAILED;
    }
    const uint64_t upload_bytes = uint64_t(chunk.count) * _atlas_gaussian_stride_bytes();
    if (!_stage_chunk_upload_retirement(asset_id, chunk_idx, chunk, buffer_slot,
                upload_bytes, SHCompressionMetrics(), submission_rd)) {
        return FAILED;
    }
    _process_upload_retirements();
    return OK;
}

RenderingDevice *GaussianStreamingSystem::_resolve_submission_device(GaussianSplatManager *manager,
        GaussianSplatManager::ScopedSubmissionLock &submission_lock) const {
    RenderingDevice *rd = primary_device_override ? primary_device_override
            : (last_upload_device ? last_upload_device
                    : (manager ? manager->get_primary_rendering_device() : nullptr));
    if (!manager) {
        return rd;
    }
    RenderingDevice *submission_rd = manager->acquire_submission_device(rd, submission_lock);
    if (submission_rd) {
        return submission_rd;
    }
    // If the resolved device is not the shared submission device, uploads can
    // still proceed without the shared-device lock.
    if (rd && !manager->is_shared_submission_device(rd)) {
        return rd;
    }
    return nullptr;
}

uint64_t GaussianStreamingSystem::_atlas_gaussian_stride_bytes() const {
    // Use the EFFECTIVE quantization state (enabled && dc_compatible), not the raw flag.
    // The renderer/shader interpret the atlas via is_per_chunk_quantization_enabled(), and
    // _refresh_quantization_dc_compatibility() promises a "non-quantized upload path" for
    // mixed-DC assets. If stride/pack keyed off the raw flag they would allocate 80 B slots
    // and pack the quantized layout while the renderer reads 144 B -> corruption exactly in
    // that fallback. Deriving stride, the buffer allocation (initialize/_grow), the pack, and
    // the renderer interpretation from this one predicate keeps them in lockstep.
    return is_per_chunk_quantization_enabled() ? sizeof(PackedGaussianQuantized) : sizeof(PackedGaussian);
}

bool GaussianStreamingSystem::_pack_chunk_data(uint32_t asset_id, uint32_t chunk_idx, const AtlasAssetState &asset, StreamingChunk &chunk,
        Vector<uint8_t> &chunk_bytes, SHCompressionMetrics &metrics, bool *r_payload_read_failed) {
    chunk_bytes.clear();
    metrics = SHCompressionMetrics();
    if (r_payload_read_failed) {
        *r_payload_read_failed = false;
    }

    // Resolve data source: prefer payload_source (supports out-of-core),
    // fall back to in-memory asset.data.
    const bool has_payload_source = asset.payload_source.is_valid();
    const bool has_data = asset.data.is_valid();
    if (!has_payload_source && !has_data) {
        return false;
    }

    // Lambdas that abstract contiguous / indexed reads regardless of source.
    const auto read_contiguous = [&](uint32_t start, uint32_t count,
            LocalVector<Gaussian> &g, LocalVector<Vector3> &sh,
            uint32_t &fo, uint32_t &ho) -> bool {
        if (has_payload_source) {
            return asset.payload_source->capture_chunk_snapshot(start, count, g, sh, fo, ho);
        }
        return asset.data->capture_chunk_snapshot(start, count, g, sh, fo, ho);
    };
    const auto read_indexed = [&](const uint32_t *indices, uint32_t count,
            LocalVector<Gaussian> &g, LocalVector<Vector3> &sh,
            uint32_t &fo, uint32_t &ho) -> bool {
        if (has_payload_source) {
            return asset.payload_source->capture_indexed_chunk_snapshot(indices, count, g, sh, fo, ho);
        }
        return asset.data->capture_indexed_chunk_snapshot(indices, count, g, sh, fo, ho);
    };

    LocalVector<Gaussian> gaussian_snapshot;
    LocalVector<Vector3> sh_high_order_snapshot;
    LocalVector<uint32_t> source_indices;
    uint32_t sh_first_order = 0;
    uint32_t sh_high_order = 0;
    if (chunk.source_index_remapped && asset_id == PRIMARY_ASSET_ID) {
        source_indices.resize(chunk.count);
        for (uint32_t i = 0; i < chunk.count; i++) {
            uint32_t source_index = 0;
            if (!_resolve_primary_chunk_source_index(chunk, i, source_index)) {
                return false;
            }
            source_indices[i] = source_index;
        }
        if (!read_indexed(source_indices.ptr(), chunk.count,
                    gaussian_snapshot, sh_high_order_snapshot, sh_first_order, sh_high_order)) {
            if (r_payload_read_failed) {
                *r_payload_read_failed = true;
            }
            return false;
        }
    } else {
        if (!read_contiguous(chunk.start_idx, chunk.count,
                    gaussian_snapshot, sh_high_order_snapshot, sh_first_order, sh_high_order)) {
            if (r_payload_read_failed) {
                *r_payload_read_failed = true;
            }
            return false;
        }
    }

    if (chunk.count == 0) {
        return true;
    }
    if (gaussian_snapshot.size() != chunk.count) {
        if (r_payload_read_failed) {
            *r_payload_read_failed = true;
        }
        return false;
    }

    // Effective state (matches _atlas_gaussian_stride_bytes() and the renderer): a mixed-DC
    // fallback must pack the 144 B layout even while per_chunk_quantization_enabled is set.
    const bool quantize = is_per_chunk_quantization_enabled();
    const uint64_t stride = quantize ? sizeof(PackedGaussianQuantized) : sizeof(PackedGaussian);
    if (chunk_bytes.resize(int64_t(chunk.count) * int64_t(stride)) != OK) {
        return false;
    }

    static int gaussians_check_count = 0;
    if (++gaussians_check_count <= 3) {
        if (!gaussian_snapshot.is_empty()) {
            const Gaussian &g0 = gaussian_snapshot[0];
            GaussianSplatting::debug_trace_record_gaussians_check(asset_id,
                    gaussian_snapshot.size(),
                    chunk.start_idx,
                    chunk.count,
                    g0.sh_dc,
                    g0.opacity);
        } else {
            GaussianSplatting::debug_trace_record_gaussians_check(asset_id,
                    gaussian_snapshot.size(),
                    chunk.start_idx,
                    chunk.count,
                    Color(),
                    0.0f);
        }
    }

    static int diag_count = 0;
    if (++diag_count <= 3) {
        uint32_t zero_scale_count = 0;
        uint32_t zero_opacity_count = 0;
        uint32_t nan_pos_count = 0;
        for (uint32_t i = 0; i < chunk.count; i++) {
            const Gaussian &g = gaussian_snapshot[i];
            if (g.scale.x < 0.0001f && g.scale.y < 0.0001f && g.scale.z < 0.0001f) {
                zero_scale_count++;
            }
            if (g.opacity < 0.01f) {
                zero_opacity_count++;
            }
            if (!Math::is_finite(g.position.x) || !Math::is_finite(g.position.y) || !Math::is_finite(g.position.z)) {
                nan_pos_count++;
            }
        }
        GaussianSplatting::debug_trace_record_chunk_diagnostics(chunk_idx,
                zero_scale_count,
                zero_opacity_count,
                nan_pos_count,
                chunk.count);
    }

    const Vector3 *sh_coeffs = sh_high_order_snapshot.is_empty() ? nullptr : sh_high_order_snapshot.ptr();
    if (quantize) {
        // chunk_id is the global index into the ChunkQuantizationGPU / ChunkMetaGPU
        // buffers: it must match how streaming_global_atlas_registry builds chunk_meta
        // (asset.quant_base + chunk_idx), so the shader dereferences the right bounds.
        if (!chunk.quantization_computed) {
            _compute_chunk_quantization(asset_id, chunk_idx);
        }
        const uint64_t global_chunk_id = uint64_t(asset.quant_base) + uint64_t(chunk_idx);
        if (global_chunk_id > 0xFFFFu) {
            // chunk_id is a uint16 field; a scene exceeding 65535 chunks cannot address
            // its per-chunk bounds. Fail the pack so the caller keeps the legacy path.
            ERR_PRINT_ONCE("[Quantization] Chunk id exceeds 16-bit range; per-chunk quantization unavailable for this atlas.");
            return false;
        }
        pack_gaussians_range_quantized(gaussian_snapshot,
                0,
                chunk.count,
                chunk.quantization,
                uint16_t(global_chunk_id),
                reinterpret_cast<PackedGaussianQuantized *>(chunk_bytes.ptrw()),
                metrics,
                sh_coeffs,
                sh_first_order,
                sh_high_order);
    } else {
        pack_gaussians_range_raw(gaussian_snapshot,
                0,
                chunk.count,
                reinterpret_cast<PackedGaussian *>(chunk_bytes.ptrw()),
                metrics,
                sh_coeffs,
                sh_first_order,
                sh_high_order);
    }
    return true;
}

void GaussianStreamingSystem::_log_chunk_load_metrics(uint32_t chunk_idx, const SHCompressionMetrics &metrics) {
    if (metrics.coefficient_count > 0) {
        float raw_mb = metrics.raw_bytes / (1024.0f * 1024.0f);
        float compressed_mb = metrics.compressed_bytes / (1024.0f * 1024.0f);
        float ratio = metrics.raw_bytes > 0
                ? (metrics.compressed_bytes * 100.0f) / float(metrics.raw_bytes)
                : 0.0f;
        GS_LOG_STREAMING_DEBUG(vformat("[Streaming] Chunk %d SH compression: %.3f MB -> %.3f MB (%.1f%%)",
                chunk_idx, raw_mb, compressed_mb, ratio));
    }

    total_sh_metrics.raw_bytes += metrics.raw_bytes;
    total_sh_metrics.compressed_bytes += metrics.compressed_bytes;
    total_sh_metrics.coefficient_count += metrics.coefficient_count;
    total_sh_metrics.non_finite_rejected += metrics.non_finite_rejected;
    total_sh_metrics.dropped_coefficient_count += metrics.dropped_coefficient_count;

    if (total_sh_metrics.coefficient_count > 0) {
        float total_raw_mb = total_sh_metrics.raw_bytes / (1024.0f * 1024.0f);
        float total_compressed_mb = total_sh_metrics.compressed_bytes / (1024.0f * 1024.0f);
        float total_ratio = total_sh_metrics.raw_bytes > 0
                ? (total_sh_metrics.compressed_bytes * 100.0f) / float(total_sh_metrics.raw_bytes)
                : 0.0f;
        GS_LOG_STREAMING_DEBUG(vformat("[Streaming] Accumulated SH compression: %.3f MB -> %.3f MB (%.1f%%)",
                total_raw_mb, total_compressed_mb, total_ratio));
    }
}

bool GaussianStreamingSystem::_upload_chunk_to_gpu(RenderingDevice *submission_rd, uint32_t buffer_offset,
        const Vector<uint8_t> &chunk_bytes, uint32_t asset_id, uint32_t chunk_idx,
        uint32_t buffer_slot, uint32_t chunk_count) const {
#if defined(TESTS_ENABLED)
    if (const_cast<GaussianStreamingSystem *>(this)->test_force_next_chunk_upload_failure) {
        const_cast<GaussianStreamingSystem *>(this)->test_force_next_chunk_upload_failure = false;
        return false;
    }
#endif
    if (!submission_rd || !persistent_buffer.is_valid() || buffer_slot == UINT32_MAX || chunk_count == 0 || chunk_count > CHUNK_SIZE) {
        return false;
    }
    const uint64_t stride = _atlas_gaussian_stride_bytes();
    const uint64_t upload_bytes = uint64_t(chunk_count) * stride;
    if (uint64_t(chunk_bytes.size()) != upload_bytes) {
        return false;
    }
    // #1088: the write must stay inside the chunk's own page run (as the allocator records it),
    // never spill into a neighbouring chunk's pages.
    GaussianAtlasAllocator::PageRun run;
    if (!atlas_allocator.get_run(_make_chunk_key(asset_id, chunk_idx), run) || run.first_page != buffer_slot) {
        return false;
    }
    const uint64_t run_capacity_bytes = uint64_t(run.page_count) * _atlas_page_bytes();
    if (upload_bytes > run_capacity_bytes || uint64_t(buffer_offset) != uint64_t(buffer_slot) * _atlas_page_bytes()) {
        return false;
    }
    if (upload_bytes > persistent_buffer_size || buffer_offset > persistent_buffer_size - upload_bytes) {
        return false;
    }

    submission_rd->buffer_update(persistent_buffer, buffer_offset,
            uint32_t(upload_bytes),
            chunk_bytes.ptr());
    if (submission_rd->is_main_rendering_device()) {
        gs_device_utils::safe_submit(submission_rd);
    } else {
        gs_device_utils::safe_submit_and_sync(submission_rd);
    }
    return true;
}

void GaussianStreamingSystem::_finalize_chunk_load(uint32_t asset_id, uint32_t chunk_idx,
        StreamingChunk &chunk, uint32_t buffer_slot, uint32_t asset_chunk_count) {
    if (!chunk.upload_pending || chunk.buffer_slot != buffer_slot) {
        _rollback_pending_chunk(asset_id, chunk_idx, chunk, true);
        return;
    }

    chunk.buffer_slot = buffer_slot;
    _complete_chunk_load_common(asset_id, chunk_idx, chunk);

    GS_LOG_STREAMING_DEBUG(vformat("[STREAM-LOAD] asset=%d chunk=%d/%d start=%d count=%d slot=%d loaded_total=%d",
            asset_id, chunk_idx, asset_chunk_count, chunk.start_idx, chunk.count,
            chunk.buffer_slot, budget.loaded_chunks_count));
}

void GaussianStreamingSystem::_complete_chunk_load_common(uint32_t asset_id, uint32_t chunk_idx, StreamingChunk &chunk) {
    // #1178: a successful load ends the chunk's failure episode.
    chunk.load_failures = 0;
    chunk.retry_after_frame = 0;
    if (chunk.pending_upload_bytes > 0) {
        budget.pending_upload_bytes = budget.pending_upload_bytes > chunk.pending_upload_bytes
                ? (budget.pending_upload_bytes - chunk.pending_upload_bytes)
                : 0;
        chunk.pending_upload_bytes = 0;
    }
    if (budget.pending_upload_slots > 0) {
        budget.pending_upload_slots--;
    }
    chunk.is_loaded = true;
    chunk.gpu_resident = true;
    chunk.upload_pending = false;
    chunk.upload_lifecycle_state = GaussianStreamingTypes::STREAMING_UPLOAD_STATE_GPU_RETIRED;
    chunk.last_loaded_frame = total_frame_count;
    eviction_controller.touch_chunk_use(chunk.last_used_frame, total_frame_count);
    budget.loaded_chunks_count++;
    // #1088: account the chunk's whole page run (the bytes it actually holds and that
    // evicting it frees), not just its payload.
    budget.vram_usage += _chunk_atlas_bytes(asset_id, chunk_idx, chunk);
    eviction_controller.note_chunk_loaded(asset_id, chunk_idx);
    AtlasAssetState *asset = _get_asset_state(asset_id);
    if (asset) {
        if (chunk.explicit_request_generation != 0) {
            _update_requested_chunk_state_for_generation(*asset, chunk_idx,
                    chunk.explicit_request_generation,
                    GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_SATISFIED,
                    GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_SATISFIED,
                    OK);
        } else {
            _update_requested_chunk_state(*asset, chunk_idx,
                    GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_SATISFIED,
                    GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_SATISFIED,
                    OK);
        }
    }
    chunk.explicit_request_generation = 0;
    chunk.upload_ticket_id = 0;
    chunk.upload_submit_frame = 0;
    chunk.upload_retire_frame = 0;
    chunk.upload_device = nullptr;
    global_atlas_registry.mark_chunk_meta_dirty(*this, asset_id, chunk_idx);
    _assert_chunk_state_invariant(asset_id, chunk_idx, chunk, "_complete_chunk_load_common");
}

void GaussianStreamingSystem::_unload_chunk(uint32_t chunk_idx) {
    _unload_chunk(PRIMARY_ASSET_ID, chunk_idx);
}

void GaussianStreamingSystem::_unload_chunk(uint32_t asset_id, uint32_t chunk_idx) {
    AtlasAssetState *asset = _get_asset_state(asset_id);
    if (!asset) {
        return;
    }

    LocalVector<StreamingChunk> &asset_chunks = _get_asset_chunks(*asset);
    if (chunk_idx >= asset_chunks.size() || !asset_chunks[chunk_idx].is_loaded) {
        return;
    }

    StreamingChunk &chunk = asset_chunks[chunk_idx];
    _assert_chunk_state_invariant(asset_id, chunk_idx, chunk, "_unload_chunk.pre");
    const uint64_t chunk_bytes = _chunk_atlas_bytes(asset_id, chunk_idx, chunk); // before the run is released
    if (chunk.buffer_slot != UINT32_MAX) {
        atlas_allocator.release_slot(_make_chunk_key(asset_id, chunk_idx));
    }

    chunk.is_loaded = false;
    chunk.last_evicted_usec = _wall_clock_usec();
    chunk.gpu_resident = false;
    chunk.upload_pending = false;
    chunk.upload_lifecycle_state = GaussianStreamingTypes::STREAMING_UPLOAD_STATE_NONE;
    chunk.upload_completion_mode = GaussianStreamingTypes::STREAMING_UPLOAD_COMPLETION_NONE;
    chunk.upload_ticket_id = 0;
    chunk.upload_submit_frame = 0;
    chunk.upload_retire_frame = 0;
    chunk.pending_upload_bytes = 0;
    chunk.upload_device = nullptr;
    chunk.buffer_slot = UINT32_MAX; // Clear buffer slot
    eviction_controller.note_chunk_unloaded(asset_id, chunk_idx);
    global_atlas_registry.mark_chunk_meta_dirty(*this, asset_id, chunk_idx);
    _assert_chunk_state_invariant(asset_id, chunk_idx, chunk, "_unload_chunk.post");
    budget.loaded_chunks_count--;
    const uint64_t evicted_bytes = budget.vram_usage > chunk_bytes ? chunk_bytes : budget.vram_usage;
    budget.vram_usage = budget.vram_usage > chunk_bytes ? (budget.vram_usage - chunk_bytes) : 0;
    budget.evicted_bytes_total += evicted_bytes;
}

GaussianStreamingSystem::EvictionResult GaussianStreamingSystem::_evict_least_recently_used(bool p_allow_visible_eviction,
        uint32_t p_visible_fit_pages, bool p_allow_padding_eviction) {
    return eviction_controller.evict_least_recently_used(*this, p_allow_visible_eviction, p_visible_fit_pages,
            p_allow_padding_eviction);
}

GaussianStreamingSystem::EvictionResult GaussianStreamingSystem::_evict_non_primary_lru(bool p_allow_visible_eviction) {
    return eviction_controller.evict_non_primary_lru(*this, p_allow_visible_eviction);
}

void GaussianStreamingSystem::begin_frame() {
    // Nominal policy state is independent; retain the last published draw view
    // until this frame's admission decision, including across retirements/rebuilds.
    visibility.restore_draw_cap_lod_parameters(*this);
    current_frame_idx = (current_frame_idx + 1) % RING_BUFFER_FRAMES;
    FrameData &frame = frame_data[current_frame_idx];
    frame.frame_number = total_frame_count++;
    frame.visible_chunks.clear();
    _reset_per_frame_counters();
    per_frame_counters_reset_for_streaming_update = true;
    _process_upload_retirements();
}

RID GaussianStreamingSystem::get_frame_buffer() const {
    return persistent_buffer;
}

uint64_t GaussianStreamingSystem::get_vram_usage() const {
    return _get_total_vram_usage_bytes();
}

uint32_t GaussianStreamingSystem::get_pending_pack_jobs() {
    return upload_pipeline.get_pack_queue_depth_cached();
}

uint32_t GaussianStreamingSystem::get_pending_upload_jobs() {
    return upload_pipeline.get_upload_queue_depth_cached();
}

uint32_t GaussianStreamingSystem::get_pending_upload_retirement_slots() const {
    return budget.pending_upload_slots;
}

uint64_t GaussianStreamingSystem::get_pending_upload_retirement_bytes() const {
    return budget.pending_upload_bytes;
}

uint32_t GaussianStreamingSystem::get_visible_count() const {
    const FrameData &frame = frame_data[current_frame_idx];
    uint32_t count = 0;
    for (uint32_t chunk_idx : frame.visible_chunks) {
        if (chunk_idx >= chunks.size()) {
            continue;
        }
        count += chunks[chunk_idx].count;
    }
    return count;
}

Variant GaussianStreamingSystem::get_payload_telemetry() {
    const AtlasAssetState *primary = asset_registry.atlas_assets.getptr(PRIMARY_ASSET_ID);
    Ref<GsqPagedChunkPayloadSource> source = primary ? primary->payload_source : Ref<ChunkPayloadSource>();
    if (source.is_null()) { return Variant(); }
    Dictionary out = source->get_decode_stats();
    Dictionary queues = out.get("queue_observations", Dictionary());
    const Dictionary ready = upload_pipeline.get_queue_observations();
    queues["ready"] = ready;
    out["queue_observations"] = queues;
    out["ready_bytes"] = ready["bytes"];
    out["ready_bytes_peak"] = ready["peak_bytes"];
    out["ready_bytes_scope"] = "packed_allocation_capacity";
    out["staging_allowance_bytes"] = int64_t(upload_pipeline.get_frame_upload_limit_bytes());
    out["stale_generation_publications"] = int64_t(budget.stale_generation_publications);
    out["admission_waits"] = int64_t(upload_pipeline.admission_waits);
    out["stale_generation_rejections"] = int64_t(budget.stale_sequence_dropped_uploads + budget.stale_sequence_dropped_upload_retirements);
    return out;
}

LocalVector<Gaussian> GaussianStreamingSystem::get_visible_gaussians() const {
    LocalVector<Gaussian> visible_gaussians;
    const FrameData &frame = frame_data[current_frame_idx];
    const LODConfig &lod_config = _get_lod_config();
    const AtlasAssetState *primary_asset = asset_registry.atlas_assets.getptr(PRIMARY_ASSET_ID);
    const Ref<ChunkPayloadSource> payload_source = primary_asset ? primary_asset->payload_source : Ref<ChunkPayloadSource>();
    if (source_data.is_null() && (payload_source.is_null() || !payload_source->is_valid())) {
        return visible_gaussians;
    }

    // Calculate total count after LOD reduction (using effective_count)
    uint32_t total_count = get_effective_splat_count();
    visible_gaussians.reserve(total_count);

    for (uint32_t chunk_idx : frame.visible_chunks) {
        if (chunk_idx >= chunks.size()) {
            continue;
        }
        const StreamingChunk &chunk = chunks[chunk_idx];
        uint32_t skip_factor = MAX(1u, (uint32_t)chunk.splat_skip_factor);

        LocalVector<Gaussian> payload_gaussians;
        LocalVector<Vector3> payload_sh;
        uint32_t payload_sh_first = 0;
        uint32_t payload_sh_high = 0;
        if (source_data.is_null()) {
            bool snapshot_ok = false;
            if (chunk.source_index_remapped) {
                LocalVector<uint32_t> source_indices;
                source_indices.resize(chunk.count);
                for (uint32_t i = 0; i < chunk.count; i++) {
                    uint32_t source_index = 0;
                    if (!_resolve_primary_chunk_source_index(chunk, i, source_index)) {
                        source_indices.clear();
                        break;
                    }
                    source_indices[i] = source_index;
                }
                snapshot_ok = !source_indices.is_empty() &&
                        payload_source->capture_indexed_chunk_snapshot(source_indices.ptr(), chunk.count,
                                payload_gaussians, payload_sh, payload_sh_first, payload_sh_high);
            } else {
                snapshot_ok = payload_source->capture_chunk_snapshot(chunk.start_idx, chunk.count,
                        payload_gaussians, payload_sh, payload_sh_first, payload_sh_high);
            }
            if (!snapshot_ok || payload_gaussians.size() < chunk.count) {
                continue;
            }
        }

        // Apply LOD-based splat skipping: render every Nth splat
        for (uint32_t i = 0; i < chunk.count; i += skip_factor) {
            Gaussian g;
            if (source_data.is_valid()) {
                uint32_t source_index = 0;
                if (!_resolve_primary_chunk_source_index(chunk, i, source_index)) {
                    continue;
                }
                g = source_data->get_gaussian(source_index);
            } else {
                g = payload_gaussians[i];
            }

            // Apply LOD-based opacity fade if enabled
            if (lod_config.opacity_fade_enabled && chunk.opacity_multiplier < 1.0f) {
                g.opacity *= chunk.opacity_multiplier;
            }

            visible_gaussians.push_back(g);
        }
    }

    return visible_gaussians;
}

LocalVector<uint32_t> GaussianStreamingSystem::get_visible_indices() const {
    LocalVector<uint32_t> indices;
    const FrameData &frame = frame_data[current_frame_idx];

    // Calculate total count after LOD reduction
    uint32_t total_count = get_effective_splat_count();
    indices.reserve(total_count);

    for (uint32_t chunk_idx : frame.visible_chunks) {
        const StreamingChunk &chunk = chunks[chunk_idx];
        int skip_factor = chunk.splat_skip_factor;

        // CRITICAL FIX: Return BUFFER-SPACE indices, not source-space indices!
        // The shader uses identity mapping (gaussian_idx = global_idx), so indices
        // must match the actual GPU buffer layout (first page * ATLAS_PAGE_SPLATS + offset).
        // Previously this returned chunk.start_idx (source space) which only worked
        // when chunks loaded in sequential order - causing rectangular holes otherwise.
        uint32_t buffer_base = chunk.buffer_slot * ATLAS_PAGE_SPLATS;

        // Apply LOD-based splat skipping: return every Nth index
        for (uint32_t i = 0; i < chunk.count; i += skip_factor) {
            indices.push_back(buffer_base + i);
        }
    }

    return indices;
}

bool GaussianStreamingSystem::is_runtime_capacity_zero() const {
    if (get_effective_max_chunks() == 0) {
        return true;
    }
    if (_compute_runtime_chunk_capacity_limit() == 0) {
        return true;
    }
    return atlas_allocator.get_capacity() == 0;
}

bool GaussianStreamingSystem::is_persistent_buffer_invalid() const {
    return !persistent_buffer.is_valid() || persistent_buffer_size == 0;
}

bool GaussianStreamingSystem::is_runtime_ready(String *r_reason) const {
	if (!streaming_initialized) {
		if (r_reason) {
			*r_reason = "streaming system is not initialized";
		}
		return false;
	}
	if (!budget.vram_regulator.is_valid()) {
		if (r_reason) {
			*r_reason = "VRAM regulator is not initialized";
		}
		return false;
	}
	if (is_runtime_capacity_zero()) {
		if (r_reason) {
			*r_reason = "runtime chunk capacity resolved to 0";
		}
		return false;
	}
	if (is_persistent_buffer_invalid()) {
		if (r_reason) {
			*r_reason = "persistent streaming buffer is invalid";
		}
		return false;
	}
	return true;
}

uint32_t GaussianStreamingSystem::get_registered_asset_count_with_data() const {
	uint32_t count = 0;
	for (const KeyValue<uint32_t, AtlasAssetState> &E : asset_registry.atlas_assets) {
		if (E.value.data.is_valid() || (E.value.payload_source.is_valid() && E.value.payload_source->is_valid())) {
			count++;
		}
	}
	return count;
}

bool GaussianStreamingSystem::_is_chunk_in_frustum(const AABB &p_bounds, const Vector<Plane> &p_frustum_planes) const {
    return visibility.is_chunk_in_frustum(p_bounds, p_frustum_planes);
}

void GaussianStreamingSystem::_update_culling_config_from_project_settings() {
    visibility.update_culling_config_from_project_settings();
}

void GaussianStreamingSystem::_load_streaming_tuning_config_from_project_settings() {
    eviction_controller.load_streaming_tuning_config_from_project_settings();
    upload_pipeline.load_streaming_tuning_config_from_project_settings(*this);
}

void GaussianStreamingSystem::_reload_debug_logging_config() {
#ifdef GS_SILENCE_LOGS
    debug_logging_enabled = false;
    debug_frame_log_frequency = 0;
#else
    debug_logging_enabled = GaussianSplatting::is_debug_frame_logging_enabled();
    debug_frame_log_frequency = GaussianSplatting::get_debug_frame_log_frequency(0);
    if (debug_logging_enabled && debug_frame_log_frequency <= 0) {
        debug_frame_log_frequency = 1;
    }
#endif
}

void GaussianStreamingSystem::_start_pack_threads() {
    upload_pipeline.start_pack_threads(*this);
}

void GaussianStreamingSystem::_stop_pack_threads() {
    upload_pipeline.stop_pack_threads(*this);
}

bool GaussianStreamingSystem::_enqueue_chunk_load_request(
        uint32_t asset_id, uint32_t chunk_idx, bool can_async_pack, bool prioritize_sync_fallback,
        bool p_allow_visible_eviction) {
    if (can_async_pack) {
        return _queue_chunk_load(asset_id, chunk_idx, p_allow_visible_eviction);
    }
    return _enqueue_sync_fallback_chunk_load(asset_id, chunk_idx, prioritize_sync_fallback);
}

bool GaussianStreamingSystem::_should_force_sync_fallback_for_async_stall(
        uint32_t pack_queue_depth, uint32_t upload_queue_depth) {
    const bool async_threads_available =
            upload_pipeline.async_pack_enabled && upload_pipeline.pack_thread_running.load();
    if (!async_threads_available) {
        return false;
    }

    GaussianStreamingTypes::AsyncStallFallbackInputs stall_inputs;
    stall_inputs.currently_forced = scheduler.force_sync_fallback_due_to_async_stall;
    stall_inputs.pack_queue_depth = pack_queue_depth;
    stall_inputs.upload_queue_depth = upload_queue_depth;
    stall_inputs.sync_fallback_queue_depth = _get_sync_fallback_queue_depth();
    stall_inputs.last_upload_chunks = upload_pipeline.last_upload_chunks;
    stall_inputs.upload_stall_frames = diagnostics.upload_stall_frames;
    stall_inputs.upload_stall_wall_usec = diagnostics.upload_stall_wall_usec;
    scheduler.force_sync_fallback_due_to_async_stall =
            GaussianStreamingTypes::evaluate_async_stall_sync_fallback(stall_inputs);
    return scheduler.force_sync_fallback_due_to_async_stall;
}

bool GaussianStreamingSystem::_can_use_async_pack_path(
        uint32_t pack_queue_depth, uint32_t upload_queue_depth) {
    const bool async_threads_available =
            upload_pipeline.async_pack_enabled && upload_pipeline.pack_thread_running.load();
    if (!async_threads_available) {
        return false;
    }
    // Quantized chunks upload the 80-byte layout only through the SYNC path
    // (_load_chunk -> _pack_chunk_data -> _upload_chunk_to_gpu, which honor
    // _atlas_gaussian_stride_bytes()). The async pack pipeline still emits the 144-byte
    // PackedGaussian (pack_gaussians_range + sizeof(PackedGaussian) sizing/offsets), which
    // would write 144 B into 80 B atlas slots. Force the sync path while quantization is
    // effectively active until the async pipeline carries the packed stride.
    if (is_per_chunk_quantization_enabled()) {
        return false;
    }
    return !_should_force_sync_fallback_for_async_stall(pack_queue_depth, upload_queue_depth);
}

uint32_t GaussianStreamingSystem::_get_sync_fallback_queue_depth() const {
    return scheduler.sync_fallback_chunk_load_queue_read_idx < scheduler.sync_fallback_chunk_load_queue.size()
            ? (scheduler.sync_fallback_chunk_load_queue.size() - scheduler.sync_fallback_chunk_load_queue_read_idx)
            : 0;
}

void GaussianStreamingSystem::_compact_sync_fallback_queue() {
    if (scheduler.sync_fallback_chunk_load_queue_read_idx >= scheduler.sync_fallback_chunk_load_queue.size()) {
        scheduler.sync_fallback_chunk_load_queue.clear();
        scheduler.sync_fallback_chunk_load_set.clear();
        scheduler.sync_fallback_chunk_load_queue_read_idx = 0;
        return;
    }
    if (scheduler.sync_fallback_chunk_load_queue_read_idx >= SchedulerState::SYNC_FALLBACK_QUEUE_COMPACT_MIN_PREFIX &&
            scheduler.sync_fallback_chunk_load_queue_read_idx * 2 >= scheduler.sync_fallback_chunk_load_queue.size()) {
        const uint32_t remaining = scheduler.sync_fallback_chunk_load_queue.size() -
                scheduler.sync_fallback_chunk_load_queue_read_idx;
        for (uint32_t i = 0; i < remaining; i++) {
            scheduler.sync_fallback_chunk_load_queue[i] =
                    scheduler.sync_fallback_chunk_load_queue[scheduler.sync_fallback_chunk_load_queue_read_idx + i];
        }
        scheduler.sync_fallback_chunk_load_queue.resize(remaining);
        scheduler.sync_fallback_chunk_load_queue_read_idx = 0;
    }
}

bool GaussianStreamingSystem::_enqueue_sync_fallback_chunk_load(uint32_t asset_id, uint32_t chunk_idx, bool prioritize) {
    AtlasAssetState *asset = _get_asset_state(asset_id);
    if (!asset || (!asset->data.is_valid() && !asset->payload_source.is_valid())) {
        return false;
    }

    LocalVector<StreamingChunk> &asset_chunks = _get_asset_chunks(*asset);
    if (chunk_idx >= asset_chunks.size()) {
        return false;
    }

    const StreamingChunk &chunk = asset_chunks[chunk_idx];
    if (chunk.is_loaded || chunk.upload_pending) {
        return false;
    }
    if (_is_chunk_load_backing_off(chunk)) {
        return false; // #1178: its payload read failed recently
    }

    const uint64_t chunk_key = _make_chunk_key(asset_id, chunk_idx);
    if (scheduler.sync_fallback_chunk_load_set.has(chunk_key)) {
        return true;
    }

    if (scheduler.sync_fallback_chunk_load_queue_read_idx > 0) {
        _compact_sync_fallback_queue();
    }

    uint32_t queue_depth = _get_sync_fallback_queue_depth();
    if (scheduler.max_sync_fallback_queue_size > 0 &&
            queue_depth >= scheduler.max_sync_fallback_queue_size) {
        StreamingQueuePressureController::mark_latched_state(
                upload_pipeline.queue_pressure_active,
                upload_pipeline.queue_pressure_source,
                upload_pipeline.queue_pressure_reason,
                StreamingQueuePressureController::SOURCE_SYNC,
                StreamingQueuePressureController::REASON_SYNC_QUEUE_CAP);
        StreamingQueuePressureController::validate_latched_state(
                upload_pipeline.queue_pressure_active,
                upload_pipeline.queue_pressure_source,
                upload_pipeline.queue_pressure_reason,
                "_enqueue_sync_fallback_chunk_load.queue_cap");
        if (!prioritize || queue_depth == 0) {
            scheduler.last_sync_fallback_dropped_count++;
            return false;
        }
        const uint32_t tail_idx = scheduler.sync_fallback_chunk_load_queue.size() - 1;
        const uint64_t dropped_key = scheduler.sync_fallback_chunk_load_queue[tail_idx];
        scheduler.sync_fallback_chunk_load_queue.remove_at(tail_idx);
        scheduler.sync_fallback_chunk_load_set.erase(dropped_key);
        scheduler.last_sync_fallback_dropped_count++;
        queue_depth--;
    }

    scheduler.sync_fallback_chunk_load_queue.push_back(chunk_key);
    scheduler.sync_fallback_chunk_load_set.insert(chunk_key);
    if (prioritize && queue_depth > 0) {
        const uint32_t tail_idx = scheduler.sync_fallback_chunk_load_queue.size() - 1;
        const uint32_t front_idx = scheduler.sync_fallback_chunk_load_queue_read_idx;
        uint64_t *queue_write = scheduler.sync_fallback_chunk_load_queue.ptr();
        const uint64_t front_key = queue_write[front_idx];
        queue_write[front_idx] = queue_write[tail_idx];
        queue_write[tail_idx] = front_key;
    }
    scheduler.last_sync_fallback_enqueued_count++;
    scheduler.last_sync_fallback_queue_depth = _get_sync_fallback_queue_depth();
    return true;
}

uint32_t GaussianStreamingSystem::_drain_sync_fallback_chunk_loads(
        uint32_t effective_max, uint32_t &evictions_left, bool &eviction_blocked) {
    const uint32_t queue_depth_before = _get_sync_fallback_queue_depth();
    scheduler.last_sync_fallback_queue_depth = queue_depth_before;
    if (queue_depth_before == 0) {
        return 0;
    }

    uint32_t drain_budget = scheduler.max_sync_fallback_loads_per_frame;
    if (upload_pipeline.max_chunk_loads_per_frame > 0) {
        if (budget.chunks_loaded_this_frame >= upload_pipeline.max_chunk_loads_per_frame) {
            return 0;
        }
        const uint32_t remaining_frame_budget = upload_pipeline.max_chunk_loads_per_frame - budget.chunks_loaded_this_frame;
        drain_budget = MIN(drain_budget, remaining_frame_budget);
    }
    if (drain_budget == 0) {
        return 0;
    }

    const float primary_load_threshold = _get_needed_set_load_threshold();
    const bool primary_prefetch_enabled = visibility.predictive_prefetch_enabled &&
            visibility.prefetch_lookahead_distance > 0.0f &&
            visibility.camera_tracker.has_previous_position &&
            visibility.camera_tracker.velocity.length_squared() >= 0.01f;
    const Vector3 primary_camera_pos = visibility.camera_tracker.last_position;
    const float primary_prefetch_threshold_sq = visibility.prefetch_lookahead_distance *
            visibility.prefetch_lookahead_distance * 2.25f;
    const auto is_primary_chunk_needed = [&](const StreamingChunk &p_chunk) -> bool {
        return p_chunk.is_needed_for_view() && _is_chunk_within_load_distance(p_chunk, primary_load_threshold);
    };
    // BV-PRIO: padding drains like prefetch, with allow_visible_eviction = false below.
    const auto is_primary_chunk_padding = [&](const StreamingChunk &p_chunk) -> bool {
        return p_chunk.is_visible && p_chunk.padding_only &&
                _is_chunk_within_load_distance(p_chunk, primary_load_threshold);
    };
    // #1176: relevant only through the camera prediction (the prefetch branch). Such a chunk
    // is admitted with allow_visible_eviction = false below.
    const auto is_primary_chunk_predicted = [&](const StreamingChunk &p_chunk) -> bool {
        if (!primary_prefetch_enabled) {
            return false;
        }
        static const float horizon_multipliers[] = { 0.5f, 1.0f, 2.0f };
        for (float multiplier : horizon_multipliers) {
            const Vector3 predicted_pos = visibility.camera_tracker.predict_position(
                    primary_camera_pos,
                    visibility.prefetch_lookahead_distance * multiplier);
            if ((predicted_pos - p_chunk.center).length_squared() < primary_prefetch_threshold_sq) {
                return true;
            }
        }
        return false;
    };

    ResidencyBudgetController::AdmissionFrameBudget admission_budget =
            ResidencyBudgetController::make_frame_budget(effective_max, evictions_left, eviction_blocked);
    uint32_t drained = 0;
    uint32_t attempted = 0;
    uint32_t scanned = 0;
    const uint32_t scan_budget = MAX<uint32_t>(drain_budget, drain_budget * 8u);
    const uint32_t initial_queue_end = scheduler.sync_fallback_chunk_load_queue.size();
    while (attempted < drain_budget &&
            scanned < scan_budget &&
            scheduler.sync_fallback_chunk_load_queue_read_idx < initial_queue_end) {
        scanned++;
        const uint64_t chunk_key = scheduler.sync_fallback_chunk_load_queue[scheduler.sync_fallback_chunk_load_queue_read_idx++];
        scheduler.sync_fallback_chunk_load_set.erase(chunk_key);
        const uint32_t asset_id = uint32_t(chunk_key >> 32);
        const uint32_t chunk_idx = uint32_t(chunk_key & 0xffffffffu);

        AtlasAssetState *asset = _get_asset_state(asset_id);
        if (!asset || (!asset->data.is_valid() && !asset->payload_source.is_valid())) {
            continue;
        }

        LocalVector<StreamingChunk> &asset_chunks = _get_asset_chunks(*asset);
        if (chunk_idx >= asset_chunks.size()) {
            continue;
        }

        StreamingChunk &chunk = asset_chunks[chunk_idx];
        if (chunk.is_loaded || chunk.upload_pending) {
            continue;
        }
        const bool explicitly_requested = _is_requested_chunk_in_current_generation(*asset, chunk_idx);
        bool enforce_vram_regulator_gate = true;
        bool allow_visible_eviction = true;
        if (asset_id == PRIMARY_ASSET_ID) {
            const bool needed = explicitly_requested || is_primary_chunk_needed(chunk);
            if (!needed && !is_primary_chunk_padding(chunk) && !is_primary_chunk_predicted(chunk)) {
                scheduler.last_sync_fallback_stalled_count++;
                continue;
            }
            allow_visible_eviction = needed;
            if (explicitly_requested) {
                enforce_vram_regulator_gate = false;
            }
        } else {
            enforce_vram_regulator_gate = false;
            if (!explicitly_requested) {
                continue;
            }
        }
        attempted++;
        scheduler.last_sync_fallback_attempted_count++;

        ResidencyBudgetController::AdmissionPolicy admission_policy;
        admission_policy.can_replace_without_eviction = false;
        admission_policy.allow_visible_eviction = allow_visible_eviction;
        admission_policy.enforce_vram_regulator_gate =
                enforce_vram_regulator_gate && budget.vram_regulator.is_valid();
        const uint32_t reserved_chunks = _get_reserved_chunk_count();
        admission_policy.vram_regulator_allows_load =
                !admission_policy.enforce_vram_regulator_gate ||
                budget.vram_regulator->can_load_more_chunks(reserved_chunks);
        const uint32_t required_pages = atlas_pages_for_splats(chunk.count);
        _try_grow_persistent_buffer_for_atlas_pressure(
                required_pages,
                reserved_chunks,
                get_regulated_max_chunks(),
                admission_policy.enforce_vram_regulator_gate,
                admission_policy.vram_regulator_allows_load);
        admission_policy.atlas_slots_full = required_pages > 0 && !atlas_allocator.can_allocate(required_pages);

        const ResidencyBudgetController::AdmissionGate admission_gate =
                ResidencyBudgetController::compute_admission_gate(
                        reserved_chunks,
                        admission_budget,
                        admission_policy);
        const ResidencyBudgetController::AdmissionDecision decision = admission_gate.decision;
        if (decision == ResidencyBudgetController::AdmissionDecision::Skip) {
            scheduler.last_sync_fallback_stalled_count++;
            _update_requested_chunk_state(*asset, chunk_idx,
                    GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_DEFERRED,
                    GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_DEFERRED,
                    ERR_BUSY);
            _enqueue_sync_fallback_chunk_load(asset_id, chunk_idx, asset_id != PRIMARY_ASSET_ID);
            continue;
        }
        if (decision == ResidencyBudgetController::AdmissionDecision::EvictThenLoad) {
            bool visible_fallback_attempted = false;
            EvictionResult result = _evict_for_admission_gate(admission_gate, visible_fallback_attempted,
                    admission_gate.context.atlas_slots_full ? required_pages : 0u);
            if (visible_fallback_attempted) {
                diagnostics.visible_evict_fallback_attempts++;
                if (result == EvictionResult::EvictedNonVisible || result == EvictionResult::EvictedVisible) {
                    diagnostics.visible_evict_fallback_successes++;
                }
            }
            const bool evicted = result == EvictionResult::EvictedNonVisible || result == EvictionResult::EvictedVisible;
            if (evicted) {
                eviction_controller.record_eviction_result(result);
                ResidencyBudgetController::note_successful_eviction(admission_budget);
            } else if (!(result == EvictionResult::SkippedAllVisible &&
                               ResidencyBudgetController::is_visible_evict_fallback_refused_by_intent(admission_gate))) {
                // #1176: a refused prefetch leaves the budget to the needed loads behind it.
                ResidencyBudgetController::note_blocked_eviction(admission_budget);
            }
            if (!evicted || !_evict_until_atlas_fit(admission_gate, required_pages, admission_budget)) {
                scheduler.last_sync_fallback_stalled_count++;
                _update_requested_chunk_state(*asset, chunk_idx,
                        GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_DEFERRED,
                        GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_DEFERRED,
                        ERR_BUSY);
                _enqueue_sync_fallback_chunk_load(asset_id, chunk_idx, asset_id != PRIMARY_ASSET_ID);
                continue;
            }
        }

        const RequestedChunkState *request_state = asset->requested_chunk_state.getptr(chunk_idx);
        chunk.explicit_request_generation = request_state ? request_state->stamp : uint64_t(0);
        const Error load_error = _load_chunk(asset_id, chunk_idx);
        if (chunk.is_loaded) {
            _update_requested_chunk_state(*asset, chunk_idx,
                    GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_SATISFIED,
                    GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_SATISFIED,
                    OK);
            drained++;
            scheduler.last_sync_fallback_drained_count++;
            continue;
        }

        if (chunk.upload_pending) {
            _update_requested_chunk_state(*asset, chunk_idx,
                    GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_QUEUED,
                    GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_QUEUED,
                    OK);
        } else if (_is_terminal_residency_request_error(load_error)) {
            scheduler.last_sync_fallback_stalled_count++;
            _update_requested_chunk_state(*asset, chunk_idx,
                    GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_FAILED,
                    GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_FAILED,
                    load_error);
            chunk.explicit_request_generation = 0;
        } else {
            scheduler.last_sync_fallback_stalled_count++;
            _update_requested_chunk_state(*asset, chunk_idx,
                    GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_DEFERRED,
                    GaussianStreamingTypes::RESIDENCY_REQUEST_STATE_DEFERRED,
                    load_error == OK ? ERR_BUSY : load_error);
            _enqueue_sync_fallback_chunk_load(asset_id, chunk_idx, asset_id != PRIMARY_ASSET_ID);
        }
    }

    _compact_sync_fallback_queue();
    scheduler.last_sync_fallback_queue_depth = _get_sync_fallback_queue_depth();
    evictions_left = admission_budget.evictions_left;
    eviction_blocked = admission_budget.eviction_blocked;

    // Track consecutive frames where the sync fallback queue has entries but
    // drains zero chunks. When the staleness limit is reached, flush the
    // queue to prevent indefinite re-enqueue loops under sustained pressure.
    if (drained == 0 && scheduler.last_sync_fallback_queue_depth > 0) {
        scheduler.sync_fallback_no_progress_frames++;
        if (scheduler.sync_fallback_no_progress_frames >= SchedulerState::SYNC_FALLBACK_STALENESS_LIMIT_FRAMES) {
            WARN_PRINT(vformat("[Streaming] Sync fallback queue stale for %d frames — flushing %d entries.",
                    scheduler.sync_fallback_no_progress_frames,
                    scheduler.last_sync_fallback_queue_depth));
            scheduler.sync_fallback_chunk_load_queue.clear();
            scheduler.sync_fallback_chunk_load_set.clear();
            scheduler.sync_fallback_chunk_load_queue_read_idx = 0;
            scheduler.sync_fallback_no_progress_frames = 0;
            scheduler.last_sync_fallback_queue_depth = 0;
        }
    } else {
        scheduler.sync_fallback_no_progress_frames = 0;
    }

    return drained;
}

bool GaussianStreamingSystem::_queue_chunk_load(uint32_t chunk_idx) {
    return _queue_chunk_load(PRIMARY_ASSET_ID, chunk_idx);
}

bool GaussianStreamingSystem::_queue_chunk_load(uint32_t asset_id, uint32_t chunk_idx, bool p_allow_visible_eviction) {
    return upload_pipeline.queue_chunk_load(*this, asset_id, chunk_idx, p_allow_visible_eviction);
}

void GaussianStreamingSystem::_process_upload_queue() {
    upload_pipeline.process_upload_queue(*this);
}

void GaussianStreamingSystem::_clear_pending_uploads() {
    upload_pipeline.clear_pending_uploads(*this);
}

void GaussianStreamingSystem::_apply_config_overrides() {
    if (!config_overrides_active) {
        if (budget.vram_regulator.is_valid() && budget.vram_regulator->is_config_override_active()) {
            budget.vram_regulator->clear_config_override();
        }
        return;
    }

    if (config_overrides.override_chunk_culling) {
        visibility.chunk_frustum_culling_enabled = config_overrides.chunk_frustum_culling_enabled;
        visibility.chunk_frustum_padding = MAX(1.0f, config_overrides.chunk_frustum_padding);
    }

    if (config_overrides.override_prefetch) {
        visibility.predictive_prefetch_enabled = config_overrides.predictive_prefetch_enabled;
        visibility.prefetch_lookahead_distance = MAX(0.0f, config_overrides.prefetch_lookahead_distance);
    }

    if (config_overrides.override_streaming_tuning) {
        upload_pipeline.max_chunk_loads_per_frame = config_overrides.max_chunk_loads_per_frame;
    }

    if (config_overrides.override_lod_blend) {
        visibility.lod_blend_config = config_overrides.lod_blend_config;
        visibility.lod_blend_config.blend_distance = MAX(0.1f, visibility.lod_blend_config.blend_distance);
        visibility.lod_blend_config.hysteresis_zone = MAX(0.0f, visibility.lod_blend_config.hysteresis_zone);
    }

    if (budget.vram_regulator.is_valid()) {
        if (config_overrides.override_vram_budget) {
            VRAMBudgetConfig override_config = config_overrides.vram_budget_config;
            override_config.cap_tier_preset = "override";
            override_config.cap_tier_active = false;
            override_config.source_budget_mb = "runtime_override";
            override_config.source_min_chunks = "runtime_override";
            override_config.source_max_chunks = "runtime_override";
            budget.vram_regulator->set_config_override(override_config);
        } else if (budget.vram_regulator->is_config_override_active()) {
            budget.vram_regulator->clear_config_override();
        }
    }
}

const LODConfig &GaussianStreamingSystem::_get_lod_config() const {
    if (config_overrides_active && config_overrides.override_lod_config) {
        return config_overrides.lod_config;
    }
    return g_lod_config;
}

void GaussianStreamingSystem::_load_prefetch_config_from_project_settings() {
    visibility.load_prefetch_config_from_project_settings();
}

uint32_t GaussianStreamingSystem::_prefetch_chunks_at_predicted_position(const Vector3 &predicted_pos,
        uint32_t available_slots, uint32_t load_budget, uint32_t max_scan_budget) {
    return visibility.prefetch_chunks_at_predicted_position(*this, predicted_pos, available_slots, load_budget, max_scan_budget);
}

bool GaussianStreamingSystem::is_vram_budget_warning_active() const {
    return budget.is_vram_budget_warning_active();
}

uint32_t GaussianStreamingSystem::get_effective_max_chunks() const {
    const uint32_t regulated_max = budget.get_effective_max_chunks();
    if (!streaming_initialized) {
        return regulated_max;
    }
    const uint32_t runtime_capacity_max = _compute_runtime_chunk_capacity_limit();
    if (runtime_capacity_max == 0) {
        return 0;
    }
    return MIN(regulated_max, runtime_capacity_max);
}

uint32_t GaussianStreamingSystem::get_regulated_max_chunks() const {
    return budget.get_effective_max_chunks();
}

Dictionary GaussianStreamingTypes::BudgetState::get_vram_debug_stats() const {
    if (vram_regulator.is_valid()) {
        return vram_regulator->get_debug_stats_dictionary();
    }
    return Dictionary();
}

bool GaussianStreamingTypes::BudgetState::is_vram_budget_warning_active() const {
    if (vram_regulator.is_valid()) {
        return vram_regulator->is_budget_warning_active();
    }
    return false;
}

uint32_t GaussianStreamingTypes::BudgetState::get_effective_max_chunks() const {
    if (vram_regulator.is_valid()) {
        return vram_regulator->get_current_max_chunks();
    }
    return GaussianStreamingSystem::MAX_CHUNKS_IN_VRAM;
}

float GaussianStreamingSystem::get_visible_count_change_ratio() const {
    return visibility.get_visible_count_change_ratio();
}

float GaussianStreamingSystem::get_visible_chunk_change_ratio() const {
    // Alias — same metric viewed from chunk perspective.
    return get_visible_count_change_ratio();
}

float GaussianStreamingSystem::get_effective_count_change_ratio() const {
    return visibility.get_effective_count_change_ratio(eviction_controller.get_visible_chunks_evicted_this_frame());
}

uint32_t GaussianStreamingSystem::get_buffer_capacity_splats() const {
    return atlas_allocator.get_capacity() * ATLAS_PAGE_SPLATS;
}

// ==============================================================================
// GaussianStreamingSystem Quantization Methods
// ==============================================================================

// The 80-byte quantized layout (renderer/gaussian_gpu_layout.h GS_QUANTIZED_BITS_MAX)
// stores position/scale in uint16 slots. Mirror that cap here rather than depend on the
// renderer header from this core translation unit; a static_assert-style mismatch would
// surface as a truncated-position render, caught by the quantized render validation.
static constexpr uint32_t kQuantizedBitsMax = 16u;

void GaussianStreamingSystem::_load_quantization_config_from_project_settings() {
    per_chunk_quantization_enabled = g_quantization_config.per_chunk_quantization;
    quantization_position_bits = g_quantization_config.position_bits;
    quantization_scale_bits = g_quantization_config.scale_bits;
    quantization_scales_enabled = g_quantization_config.quantize_scales;
}

void GaussianStreamingSystem::_compute_chunk_quantization(uint32_t chunk_idx) {
    _compute_chunk_quantization(PRIMARY_ASSET_ID, chunk_idx);
}

void GaussianStreamingSystem::_compute_chunk_quantization(uint32_t asset_id, uint32_t chunk_idx) {
    AtlasAssetState *asset = _get_asset_state(asset_id);
    if (!asset || !asset->data.is_valid()) {
        return;
    }

    LocalVector<StreamingChunk> &asset_chunks = _get_asset_chunks(*asset);
    if (chunk_idx >= asset_chunks.size()) {
        return;
    }

    StreamingChunk &chunk = asset_chunks[chunk_idx];
    if (chunk.quantization_computed) {
        return; // Already computed
    }

    if (chunk.source_index_remapped && asset_id == PRIMARY_ASSET_ID) {
        LocalVector<Gaussian> remapped_chunk_gaussians;
        remapped_chunk_gaussians.resize(chunk.count);
        for (uint32_t i = 0; i < chunk.count; i++) {
            uint32_t source_index = 0;
            if (!_resolve_primary_chunk_source_index(chunk, i, source_index)) {
                chunk.quantization.clear();
                chunk.quantization_computed = true;
                WARN_PRINT_ONCE("[Quantization] Spatial chunk source index resolve failed; using cleared bounds.");
                return;
            }
            remapped_chunk_gaussians[i] = asset->data->get_gaussian(source_index);
        }
        chunk.quantization.compute_from_gaussians(
                remapped_chunk_gaussians,
                0,
                chunk.count,
                MIN(quantization_position_bits, kQuantizedBitsMax),
                MIN(quantization_scale_bits, kQuantizedBitsMax),
                /*quantize_scale=*/true);
    } else {
        const LocalVector<Gaussian> &gaussians = asset->data->get_gaussian_storage();
        chunk.quantization.compute_from_gaussians(
            gaussians,
            chunk.start_idx,
            chunk.count,
            MIN(quantization_position_bits, kQuantizedBitsMax),
            MIN(quantization_scale_bits, kQuantizedBitsMax),
            /*quantize_scale=*/true
        );
    }
    chunk.quantization_computed = true;

    // Log quantization stats for first few chunks
    static uint32_t logged_chunks = 0;
    if (logged_chunks < 3) {
        float max_pos_err = chunk.quantization.get_max_position_error();
        GS_LOG_STREAMING_DEBUG(vformat("[Quantization] Asset %d Chunk %d: pos_range=(%.3f, %.3f, %.3f), max_err=%.6f",
            asset_id,
            chunk_idx,
            chunk.quantization.position_range.x,
            chunk.quantization.position_range.y,
            chunk.quantization.position_range.z,
            max_pos_err));
        logged_chunks++;
    }
}

bool GaussianStreamingSystem::_release_quantization_buffer(RenderingDevice *p_rd, const char *p_context, bool p_allow_deferred_release) {
    if (!quantization_buffer.is_valid()) {
        bool changed_state = false;
        if (quantization_buffer_size != 0) {
            WARN_PRINT(vformat("[Quantization] %s: quantization buffer size (%d) was non-zero with invalid RID; resetting state.",
                    p_context ? p_context : "quantization_buffer_release",
                    quantization_buffer_size));
            changed_state = true;
        }
        quantization_buffer_size = 0;
        quantization_release_deferred_logged = false;
        return changed_state;
    }

    if (!p_rd) {
        if (p_allow_deferred_release) {
            if (!quantization_release_deferred_logged) {
                WARN_PRINT(vformat("[Quantization] %s: deferred quantization buffer free because RenderingDevice is null (rid=%s size=%d).",
                        p_context ? p_context : "quantization_buffer_release",
                        String::num_uint64(static_cast<uint64_t>(quantization_buffer.get_id())),
                        quantization_buffer_size));
                quantization_release_deferred_logged = true;
            }
            return false;
        }
        WARN_PRINT(vformat("[Quantization] %s: RenderingDevice is null while releasing quantization buffer RID %s; dropping handle.",
                p_context ? p_context : "quantization_buffer_release",
                String::num_uint64(static_cast<uint64_t>(quantization_buffer.get_id()))));
    } else {
        p_rd->free(quantization_buffer);
    }

    quantization_buffer = RID();
    quantization_buffer_size = 0;
    quantization_release_deferred_logged = false;
    return true;
}

bool GaussianStreamingSystem::_upload_quantization_buffer(RenderingDevice *p_rd) {
    if (!per_chunk_quantization_enabled) {
        return false;
    }

    const bool rebuild_cache = !quantization_cpu_cache_valid || quantization_dirty;
    if (rebuild_cache) {
        uint32_t total_chunks = 0;
        for (uint32_t asset_id : asset_registry.atlas_asset_order) {
            AtlasAssetState *asset = _get_asset_state(asset_id);
            if (!asset) {
                continue;
            }
            total_chunks += _get_asset_chunks(*asset).size();
        }

        quantization_gpu_data.clear();
        quantization_gpu_data.reserve(total_chunks);

        for (uint32_t asset_id : asset_registry.atlas_asset_order) {
            AtlasAssetState *asset = _get_asset_state(asset_id);
            if (!asset) {
                continue;
            }

            LocalVector<StreamingChunk> &asset_chunks = _get_asset_chunks(*asset);
            asset->quant_base = quantization_gpu_data.size();
            asset->quant_count = asset_chunks.size();

            for (uint32_t i = 0; i < asset_chunks.size(); i++) {
                if (!asset_chunks[i].quantization_computed) {
                    // Quantization is expected to be computed during chunk creation.
                    // Avoid per-frame recompute; fallback to cleared bounds if missing.
                    WARN_PRINT_ONCE("[Quantization] Missing precomputed chunk quantization; using cleared bounds. Reinitialize to avoid this.");
                    asset_chunks[i].quantization.clear();
                    asset_chunks[i].quantization_computed = true;
                }
                quantization_gpu_data.push_back(_create_gpu_quantization_data(
                    asset_chunks[i].quantization,
                    asset_chunks[i].start_idx,
                    asset_chunks[i].count));
            }
        }

        quantization_cpu_cache_valid = true;
        quantization_dirty = false;
    }

    const uint32_t buffer_size = uint32_t(quantization_gpu_data.size()) * sizeof(ChunkQuantizationGPU);
    bool quant_resource_changed = false;
    if (buffer_size == 0) {
        return _release_quantization_buffer(p_rd, "_upload_quantization_buffer(empty)", true);
    }

    if (!p_rd) {
        return false;
    }

    Span<const ChunkQuantizationGPU> quant_span(quantization_gpu_data.ptr(), quantization_gpu_data.size());
    const bool needs_recreate = !quantization_buffer.is_valid() || quantization_buffer_size != buffer_size;
    if (needs_recreate) {
        if (quantization_buffer.is_valid() || quantization_buffer_size != 0) {
            const bool released = _release_quantization_buffer(p_rd, "_upload_quantization_buffer(recreate)", true);
            const bool has_stale_quant_state = quantization_buffer.is_valid() || quantization_buffer_size != 0;
            if (!released && has_stale_quant_state) {
                return false;
            }
        }
        quantization_buffer = p_rd->storage_buffer_create(buffer_size, quant_span.reinterpret<uint8_t>());
        p_rd->set_resource_name(quantization_buffer, "GS_Streaming_QuantizationBuffer");
        quantization_buffer_size = buffer_size;
        quantization_release_deferred_logged = false;
        quant_resource_changed = true;
        GS_LOG_STREAMING_INFO(vformat("[Quantization] Created GPU buffer for %d chunks (%d bytes)",
            quantization_gpu_data.size(), buffer_size));
    } else {
        p_rd->buffer_update(quantization_buffer, 0, buffer_size, quant_span.reinterpret<uint8_t>().ptr());
    }
    return quant_resource_changed;
}

ChunkQuantizationGPU GaussianStreamingSystem::_create_gpu_quantization_data(
    const ChunkQuantizationInfo &info, uint32_t start_idx, uint32_t count) const {

    ChunkQuantizationGPU gpu_data;

    gpu_data.position_min[0] = info.position_min.x;
    gpu_data.position_min[1] = info.position_min.y;
    gpu_data.position_min[2] = info.position_min.z;
    gpu_data.position_bits = info.position_bits;

    gpu_data.position_range[0] = info.position_range.x;
    gpu_data.position_range[1] = info.position_range.y;
    gpu_data.position_range[2] = info.position_range.z;
    gpu_data.scale_bits = info.scales_quantized ? info.scale_bits : 0;

    gpu_data.scale_min[0] = info.scale_min.x;
    gpu_data.scale_min[1] = info.scale_min.y;
    gpu_data.scale_min[2] = info.scale_min.z;
    gpu_data.start_index = start_idx;

    gpu_data.scale_range[0] = info.scale_range.x;
    gpu_data.scale_range[1] = info.scale_range.y;
    gpu_data.scale_range[2] = info.scale_range.z;
    gpu_data.count = count;

    return gpu_data;
}

Dictionary GaussianStreamingSystem::get_quantization_stats() const {
    Dictionary stats;
    stats["enabled"] = is_per_chunk_quantization_enabled();
    stats["configured_enabled"] = per_chunk_quantization_enabled;
    stats["dc_compatible"] = per_chunk_quantization_dc_compatible;
    stats["position_bits"] = quantization_position_bits;
    stats["scale_bits"] = quantization_scale_bits;
    stats["scales_quantized"] = quantization_scales_enabled;

    if (is_per_chunk_quantization_enabled() && !asset_registry.atlas_asset_order.is_empty()) {
        // Calculate average and max errors across all chunks
        float total_pos_error = 0.0f;
        float max_pos_error = 0.0f;
        uint32_t computed_count = 0;

        for (uint32_t asset_id : asset_registry.atlas_asset_order) {
            const AtlasAssetState *asset = _get_asset_state(asset_id);
            if (!asset) {
                continue;
            }
            const LocalVector<StreamingChunk> &asset_chunks = _get_asset_chunks(*asset);
            for (const StreamingChunk &chunk : asset_chunks) {
                if (chunk.quantization_computed) {
                    float err = chunk.quantization.get_max_position_error();
                    total_pos_error += err;
                    max_pos_error = MAX(max_pos_error, err);
                    computed_count++;
                }
            }
        }

        if (computed_count > 0) {
            stats["avg_position_error"] = total_pos_error / float(computed_count);
            stats["max_position_error"] = max_pos_error;
            stats["chunks_computed"] = computed_count;
        }

        // Calculate compression ratio
        float pos_compression = g_quantization_config.get_position_compression_ratio();
        float total_compression = g_quantization_config.get_total_compression_ratio();
        stats["position_compression_ratio"] = pos_compression;
        stats["total_compression_ratio"] = total_compression;
    }

    return stats;
}
