#include "gpu_memory_stream.h"
#include "gpu_record_sizes.h"
#include "../core/gs_vector_alloc.h" // #798: gs_resize_or_fail() for resize-then-ptrw() outputs
#include "core/error/error_macros.h"
#include "core/math/math_funcs.h"
#include "core/object/object.h"
#include "core/os/os.h"
#include "core/os/thread.h"
#include "servers/rendering/rendering_device.h"
#include "../logger/gs_logger.h"
#include "servers/rendering/rendering_device_commons.h"

#include "../core/gaussian_splat_manager.h"
#include "../interfaces/render_device_manager.h"
#include "../interfaces/sync_policy.h"
#include <cstring>

namespace {

static constexpr uint32_t kUploadAlignmentBytes = 256;
static constexpr uint32_t kBandwidthSampleMinBytes = 4 * 1024 * 1024;
static constexpr float kBandwidthWarnThresholdMBps = 8000.0f;
static constexpr float kBandwidthTargetMBps = 10000.0f;
static constexpr uint64_t kUploadStallWarnUsec = 5000;

uint32_t _get_frame_fence_delay(RenderingDevice *p_device) {
    if (!p_device) {
        return 1;
    }
    uint32_t delay = p_device->get_frame_delay();
    return delay > 0 ? delay : 1;
}

void _advance_completed_timeline(std::atomic<uint64_t> &p_timeline, uint64_t p_value) {
    uint64_t observed = p_timeline.load(std::memory_order_acquire);
    while (observed < p_value &&
            !p_timeline.compare_exchange_weak(observed, p_value,
                    std::memory_order_release, std::memory_order_relaxed)) {
    }
}

RenderingDevice *_resolve_device(RenderingDevice *p_fallback, const ObjectID &p_id) {
	if (p_id.is_valid()) {
		if (Object *obj = ObjectDB::get_instance(p_id)) {
			if (RenderingDevice *resolved = Object::cast_to<RenderingDevice>(obj)) {
				return resolved;
			}
		}
		// Owner was tracked but no longer resolves: avoid using fallback device for explicit free.
		return nullptr;
	}
	return p_fallback;
}

} // namespace

// ==============================================================================
// GaussianMemoryStream Implementation
// ==============================================================================

GaussianMemoryStream::GaussianMemoryStream() {
    // Initialize with default values
}

GaussianMemoryStream::~GaussianMemoryStream() {
    shutdown();
}

void GaussianMemoryStream::set_device_manager(const Ref<RenderDeviceManager> &p_device_manager) {
    device_manager = p_device_manager;
    if (!device_manager.is_valid()) {
        return;
    }

    for (int i = 0; i < BUFFER_COUNT; i++) {
        StreamBuffer &buffer = buffers[i];
        if (!buffer.gpu_buffer.is_valid()) {
            continue;
        }
        RenderingDevice *owner = _resolve_device(buffer.gpu_allocation_device, buffer.gpu_allocation_device_id);
        if (!owner) {
            owner = rd;
        }
        if (!owner) {
            continue;
        }
        device_manager->track_resource(buffer.gpu_buffer, owner, true, "gaussian_memory_stream_buffer");
    }
}

void GaussianMemoryStream::_bind_methods() {
    ClassDB::bind_method(D_METHOD("initialize", "rendering_device", "max_gaussians", "buffer_size_mb"), &GaussianMemoryStream::initialize, DEFVAL(256));
    ClassDB::bind_method(D_METHOD("shutdown"), &GaussianMemoryStream::shutdown);

    ClassDB::bind_method(D_METHOD("get_current_gpu_buffer"), &GaussianMemoryStream::get_current_gpu_buffer);
    ClassDB::bind_method(D_METHOD("swap_buffers"), &GaussianMemoryStream::swap_buffers);
    ClassDB::bind_method(D_METHOD("is_upload_complete"), &GaussianMemoryStream::is_upload_complete);
    ClassDB::bind_method(D_METHOD("wait_for_all_uploads"), &GaussianMemoryStream::wait_for_all_uploads);

    ClassDB::bind_method(D_METHOD("compact_memory"), &GaussianMemoryStream::compact_memory);
    ClassDB::bind_method(D_METHOD("get_allocated_memory_mb"), &GaussianMemoryStream::get_allocated_memory_mb);
    ClassDB::bind_method(D_METHOD("get_used_memory_mb"), &GaussianMemoryStream::get_used_memory_mb);
    ClassDB::bind_method(D_METHOD("get_memory_efficiency"), &GaussianMemoryStream::get_memory_efficiency);
    ClassDB::bind_method(D_METHOD("get_task_debug_state"), &GaussianMemoryStream::get_task_debug_state);
}

Error GaussianMemoryStream::initialize(RenderingDevice *p_rd, uint32_t p_max_gaussians, uint32_t p_buffer_size_mb) {
    ERR_FAIL_NULL_V_MSG(p_rd, ERR_INVALID_PARAMETER, "RenderingDevice is null");
    ERR_FAIL_COND_V_MSG(p_max_gaussians == 0, ERR_INVALID_PARAMETER, "Max gaussians must be > 0");
    ERR_FAIL_COND_V_MSG(rd != nullptr, ERR_ALREADY_IN_USE, "Shut down the memory stream before initializing it again");

    // Calculate buffer size
    uint32_t gaussian_buffer_size = 0;
    uint32_t aligned_total_buffer_size = 0;
    ERR_FAIL_COND_V_MSG(!gs_gpu_record_buffer_size(p_max_gaussians, sizeof(PackedGaussian), 1, gaussian_buffer_size) ||
            !gs_gpu_record_buffer_size(p_max_gaussians, sizeof(PackedGaussian) + sizeof(uint32_t),
                    kUploadAlignmentBytes, aligned_total_buffer_size),
            ERR_INVALID_PARAMETER, "Gaussian stream capacity exceeds addressable GPU buffer bytes");

    rd = p_rd;
    upload_owner_thread = Thread::get_caller_id();
    max_gaussians = p_max_gaussians;
    buffer_size_mb = p_buffer_size_mb;

    // Make pool sizing responsive to configured memory budget, while guaranteeing enough
    // space for the active triple-buffer footprint.
    const uint64_t minimum_pool_size = uint64_t(aligned_total_buffer_size) * BUFFER_COUNT;
    uint64_t requested_pool_size = uint64_t(MAX(buffer_size_mb, 1u)) * 1024u * 1024u;
    uint64_t pool_size_u64 = MAX(minimum_pool_size, requested_pool_size);
    pool_size_u64 = (pool_size_u64 + kUploadAlignmentBytes - 1) & ~(uint64_t(kUploadAlignmentBytes) - 1);
    if (pool_size_u64 > UINT32_MAX) {
        GS_LOG_GPU_MEMORY_WARN(vformat("[MEMORY POOL] Requested size exceeds addressable range; clamping to %d bytes.",
                UINT32_MAX));
        pool_size_u64 = (uint64_t(UINT32_MAX) / kUploadAlignmentBytes) * kUploadAlignmentBytes;
    }
    uint32_t pool_size = static_cast<uint32_t>(pool_size_u64);
    gpu_memory_pool.total_size = pool_size;
    gpu_memory_pool.blocks.clear();
    gpu_memory_pool.blocks.push_back({0, pool_size, true, 0});
    gpu_memory_pool.used_size = 0;

    GS_LOG_GPU_MEMORY_INFO(vformat("[MEMORY POOL] Initialized pool with %d MB (%d bytes), requested=%d MB, minimum_required=%d MB",
                      pool_size / (1024 * 1024), pool_size,
                      MAX(buffer_size_mb, 1u),
                      uint32_t((minimum_pool_size + (1024u * 1024u - 1)) / (1024u * 1024u))));

    // Reset statistics
    stats = StreamingStats();

    // Create triple buffers to minimize GPU stalls
    for (int i = 0; i < BUFFER_COUNT; i++) {
        const Error err = _create_buffer(buffers[i], aligned_total_buffer_size);
        if (err != OK) {
            shutdown();
            return err;
        }
        buffers[i].gaussian_offset = 0;
        buffers[i].sort_key_offset = gaussian_buffer_size;
    }

    // Explicitly log the triple buffering configuration for performance diagnostics
    GS_LOG_GPU_MEMORY_INFO("[GPU Memory Stream] Triple buffering enabled for asynchronous uploads");

    GS_LOG_GPU_MEMORY_INFO(vformat("[GPU Memory Stream] Initialized with %d buffers, %d max gaussians, %d MB per buffer",
                      BUFFER_COUNT, max_gaussians, aligned_total_buffer_size / (1024 * 1024)));
    GS_LOG_GPU_MEMORY_INFO(vformat("[GPU Memory Stream] Total pool size: %d MB, fragmentation threshold: %d%%",
                      pool_size / (1024 * 1024), gpu_memory_pool.fragmentation_threshold));

    return OK;
}

void GaussianMemoryStream::shutdown() {
    if (!rd) return;

    wait_for_all_uploads();

    // Destroy all buffers
    for (int i = 0; i < BUFFER_COUNT; i++) {
        _destroy_buffer(buffers[i]);
    }

    // Clear memory pool
    gpu_memory_pool.blocks.clear();
    gpu_memory_pool.total_size = 0;
    gpu_memory_pool.used_size = 0;

    write_index.store(0);
    read_index.store(0);
    upload_index.store(0);
    active_rendering_index.store(-1);
    upload_timeline.store(0);
    completed_timeline.store(0);
    upload_owner_thread = Thread::UNASSIGNED_ID;
    rd = nullptr;
    GS_LOG_GPU_MEMORY_INFO("[GPU Memory Stream] Shutdown complete");
}

Error GaussianMemoryStream::_create_buffer(StreamBuffer &buffer, uint32_t size) {
    ERR_FAIL_NULL_V_MSG(rd, ERR_UNCONFIGURED, "RenderingDevice is null");

    RenderingDevice *submission_device = rd;
    GaussianSplatManager::ScopedSubmissionLock submission_lock;
    if (GaussianSplatManager *manager = GaussianSplatManager::get_singleton()) {
        submission_device = manager->acquire_submission_device(rd, submission_lock);
    }
    ERR_FAIL_NULL_V_MSG(submission_device, ERR_UNCONFIGURED, "RenderingDevice unavailable for buffer allocation");

    // Try to allocate from memory pool first
    MutexLock lock(pool_mutex);
    uint32_t pool_offset = gpu_memory_pool.allocate(size, kUploadAlignmentBytes);

    RID gpu_buffer;
    bool fail_allocation = false;
#ifdef TESTS_ENABLED
    fail_allocation = buffer_allocation_failure_after == 0;
    if (buffer_allocation_failure_after >= 0) {
        --buffer_allocation_failure_after;
    }
#endif
    if (!fail_allocation && pool_offset != UINT32_MAX) {
        // Successfully allocated from pool
        gpu_buffer = _allocate_from_pool(submission_device, size, pool_offset);
    } else if (!fail_allocation) {
        // Pool allocation failed, allocate directly
        gpu_buffer = submission_device->storage_buffer_create(size, Vector<uint8_t>());
        if (gpu_buffer.is_valid()) {
            submission_device->set_resource_name(gpu_buffer, "GS_GaussianMemoryStream_DirectBuffer");
        }
    }

    if (!gpu_buffer.is_valid()) {
        // The pool is bookkeeping for independent RIDs. Roll back its reservation
        // even when RenderingDevice never returned a RID to destroy.
        if (pool_offset != UINT32_MAX) {
            gpu_memory_pool.deallocate(pool_offset);
        }
        ERR_FAIL_V_MSG(ERR_OUT_OF_MEMORY, "Failed to create GPU buffer");
    }

    buffer.gpu_buffer = gpu_buffer;
    buffer.pool_offset = pool_offset;
    buffer.from_pool = pool_offset != UINT32_MAX;
    if (buffer.from_pool) {
        stats.pool_hits++;
        GS_LOG_GPU_MEMORY_DEBUG(vformat("[MEMORY POOL] Allocated %d bytes from pool at offset %d", size, pool_offset));
    } else {
        stats.pool_misses++;
        GS_LOG_GPU_MEMORY_WARN(vformat("[MEMORY POOL] Direct allocation of %d bytes (pool full)", size));
    }

    buffer.gpu_allocation_device = submission_device;
    buffer.gpu_allocation_device_id = submission_device->get_instance_id();
    if (device_manager.is_valid()) {
        device_manager->track_resource(buffer.gpu_buffer, submission_device, true, "gaussian_memory_stream_buffer");
    }

    // Per-buffer staging buffers removed; rely on RenderingDevice internal staging.

    // Initialize transfer optimization metrics
    buffer.transfer_start_time = 0;
    buffer.last_bandwidth_mbps = 0.0f;

    buffer.capacity = size;
    buffer.used = 0;
    buffer.upload_fence = 0;
    buffer.upload_submit_frame = 0;
    buffer.upload_frame_delay = 0;
    buffer.upload_submitted.store(false, std::memory_order_release);
    buffer.state = BUFFER_FREE;
    buffer.frame_last_used = 0;

    // Print pool effectiveness metrics
    if (stats.pool_hits + stats.pool_misses > 0) {
        float hit_rate = (stats.pool_hits * 100.0f) / (stats.pool_hits + stats.pool_misses);
        GS_LOG_GPU_MEMORY_INFO(vformat("[MEMORY POOL] Hits: %d, Misses: %d, Hit Rate: %.1f%%",
                          stats.pool_hits, stats.pool_misses, hit_rate));
    }
    return OK;
}

void GaussianMemoryStream::_destroy_buffer(StreamBuffer &buffer) {
    if (buffer.gpu_buffer.is_valid()) {
        if (buffer.from_pool) {
            // Return memory to pool
            MutexLock lock(pool_mutex);
            gpu_memory_pool.deallocate(buffer.pool_offset);
            GS_LOG_GPU_MEMORY_DEBUG(vformat("[MEMORY POOL] Returned %d bytes to pool at offset %d",
                              buffer.capacity, buffer.pool_offset));
        }

        RenderingDevice *allocation_device = _resolve_device(
                buffer.gpu_allocation_device, buffer.gpu_allocation_device_id);
        if (device_manager.is_valid()) {
            if (allocation_device) {
                RenderingDevice *tracked_owner = device_manager->get_resource_owner(buffer.gpu_buffer, nullptr);
                if (!tracked_owner) {
                    device_manager->track_resource(buffer.gpu_buffer, allocation_device, true, "gaussian_memory_stream_buffer");
                }
            }
            device_manager->free_owned_resource(allocation_device, buffer.gpu_buffer);
        } else if (allocation_device) {
            allocation_device->free(buffer.gpu_buffer);
            buffer.gpu_buffer = RID();
        } else {
            WARN_PRINT_ONCE(vformat("[MemoryStream] _destroy_buffer: GPU buffer RID %s exists but neither device_manager nor allocation_device is resolvable; dropping stale RID handle.",
                    String::num_uint64(static_cast<uint64_t>(buffer.gpu_buffer.get_id()))));
            buffer.gpu_buffer = RID();
        }
    }

    buffer.capacity = 0;
    buffer.used = 0;
    buffer.upload_fence = 0;
    buffer.upload_submit_frame = 0;
    buffer.upload_frame_delay = 0;
    buffer.upload_submitted.store(false, std::memory_order_release);
    buffer.state = BUFFER_FREE;
    buffer.from_pool = false;
    buffer.pool_offset = UINT32_MAX;
    buffer.gpu_allocation_device = nullptr;
    buffer.gpu_allocation_device_id = ObjectID();
}

// #798 review round 3: the claim sites below do NOT clear upload_submitted before their CAS, and
// that is deliberate -- doing so would be a bug. A CAS that FAILS here can fail precisely because
// the slot is BUFFER_UPLOADING with a real upload in flight; clearing another tenant's flag would
// then wedge that upload as unpublishable forever. The invariant is maintained on the way OUT of
// the upload phase instead, where the slot is exclusively owned:
//
//   * _wait_for_buffer_complete() clears it when it publishes UPLOADING -> READY (the only exit
//     that ever had it set),
//   * _create_buffer()/_destroy_buffer() clear it when a slot is (re)initialised to FREE.
//
// Every other transition into a claimable state (READY/FREE) comes from a path that never set the
// flag, so a claim always inherits `false` with no window at all. The defensive clear after a
// SUCCESSFUL claim below is a backstop for any future exit path that forgets, not the mechanism.
int GaussianMemoryStream::_get_next_write_buffer() {
    // Find next free buffer using atomic operations
    for (int attempts = 0; attempts < BUFFER_COUNT * 2; attempts++) {
        int idx = write_index.load() % BUFFER_COUNT;
        BufferState expected = BUFFER_FREE;

        if (buffers[idx].state.compare_exchange_weak(expected, BUFFER_UPLOADING)) {
            buffers[idx].upload_submitted.store(false, std::memory_order_release);
            write_index = (idx + 1) % BUFFER_COUNT;
            return idx;
        }

        // Try next buffer
        write_index = (write_index + 1) % BUFFER_COUNT;
    }

    // No free buffer available - try to complete uploads and reuse a ready buffer.
    for (int i = 0; i < BUFFER_COUNT; i++) {
        if (buffers[i].state.load() == BUFFER_UPLOADING) {
            _wait_for_buffer_complete(i, false);
        }
    }

    for (int attempts = 0; attempts < BUFFER_COUNT * 2; attempts++) {
        int idx = write_index.load() % BUFFER_COUNT;
        BufferState expected = BUFFER_FREE;
        if (buffers[idx].state.compare_exchange_weak(expected, BUFFER_UPLOADING)) {
            buffers[idx].upload_submitted.store(false, std::memory_order_release);
            write_index = (idx + 1) % BUFFER_COUNT;
            return idx;
        }
        write_index = (write_index + 1) % BUFFER_COUNT;
    }

    int ready_idx = -1;
    uint64_t oldest_frame = UINT64_MAX;
    for (int i = 0; i < BUFFER_COUNT; i++) {
        if (buffers[i].state.load() == BUFFER_READY && buffers[i].frame_last_used < oldest_frame) {
            oldest_frame = buffers[i].frame_last_used;
            ready_idx = i;
        }
    }
    if (ready_idx >= 0) {
        BufferState expected = BUFFER_READY;
        if (buffers[ready_idx].state.compare_exchange_weak(expected, BUFFER_UPLOADING)) {
            buffers[ready_idx].upload_submitted.store(false, std::memory_order_release);
            stats.reused_ready_buffers++;
            if (stats.reused_ready_buffers == 1 || stats.reused_ready_buffers % 100 == 0) {
                GS_LOG_GPU_MEMORY_WARN(vformat(
                        "[STREAM] Reusing READY buffer %d due to upload backpressure (count=%d)",
                        ready_idx, stats.reused_ready_buffers));
            }
            return ready_idx;
        }
    }

    // Still no buffer available - caller may choose to block.
    stats.stalls++;
    stats.total_frames++;

    return -1;
}

int GaussianMemoryStream::_get_current_read_buffer() const {
    // Find buffer ready for rendering
    for (int i = 0; i < BUFFER_COUNT; i++) {
        int idx = (read_index + i) % BUFFER_COUNT;
        BufferState state = buffers[idx].state.load();

        if (state == BUFFER_READY || state == BUFFER_RENDERING) {
            // Don't change state in const method, just return the index
            return idx;
        }
    }

    return -1; // No buffer ready
}

Error GaussianMemoryStream::stream_gaussians_async(const LocalVector<Gaussian> &gaussians,
        uint32_t start,
        uint32_t count,
        const Vector3 *higher_order_coeffs,
        uint32_t first_order_count,
        uint32_t higher_order_count,
        const uint8_t *coefficient_limits) {
    return _stream_internal(gaussians, start, count, higher_order_coeffs, first_order_count,
            higher_order_count, coefficient_limits, true);
}

Error GaussianMemoryStream::stream_gaussians_immediate(const LocalVector<Gaussian> &gaussians,
        uint32_t start,
        uint32_t count,
        const Vector3 *higher_order_coeffs,
        uint32_t first_order_count,
        uint32_t higher_order_count,
        const uint8_t *coefficient_limits) {
    return _stream_internal(gaussians, start, count, higher_order_coeffs, first_order_count,
            higher_order_count, coefficient_limits, false);
}

Error GaussianMemoryStream::_stream_internal(const LocalVector<Gaussian> &gaussians,
        uint32_t start,
        uint32_t count,
        const Vector3 *higher_order_coeffs,
        uint32_t first_order_count,
        uint32_t higher_order_count,
        const uint8_t *coefficient_limits,
        bool async_mode) {
    MutexLock lock(buffer_mutex);
    ERR_FAIL_NULL_V_MSG(rd, ERR_UNCONFIGURED, "RenderingDevice not initialized");

    ERR_FAIL_COND_V_MSG(start > gaussians.size(), ERR_INVALID_PARAMETER, "Invalid start for streaming gaussians");
    if (count == UINT32_MAX) {
        count = gaussians.size() - start;
    }

    ERR_FAIL_COND_V_MSG(count > gaussians.size() - start, ERR_INVALID_PARAMETER, "Invalid range for streaming gaussians");
    uint32_t data_size = 0;
    ERR_FAIL_COND_V_MSG(count > max_gaussians ||
            !gs_gpu_record_buffer_size(count, sizeof(PackedGaussian), 1, data_size),
            ERR_INVALID_PARAMETER, "Gaussian upload exceeds configured or addressable capacity");

    // #787: pack BEFORE claiming a stream buffer. _get_next_write_buffer() flips the slot from
    // BUFFER_FREE to BUFFER_UPLOADING, so returning early after that point would strand it in
    // BUFFER_UPLOADING with upload_fence == 0; _wait_for_buffer_complete() would then treat the
    // never-written slot as complete and publish it BUFFER_READY, letting
    // get_current_gpu_buffer() hand stale or empty data to the renderer. Packing first means the
    // allocation-failure path cannot leave a claimed buffer behind at all.
    Vector<PackedGaussian> packed_gaussians;
    SHCompressionMetrics compression_metrics;
    bool packed_ok = false;
    if (coefficient_limits) {
        packed_ok = pack_gaussians_range_limited(gaussians,
                start,
                count,
                packed_gaussians,
                compression_metrics,
                higher_order_coeffs,
                first_order_count,
                higher_order_count,
                coefficient_limits,
                sh_coefficient_limit);
    } else {
        packed_ok = pack_gaussians_range(gaussians,
                start,
                count,
                packed_gaussians,
                compression_metrics,
                higher_order_coeffs,
                first_order_count,
                higher_order_count,
                sh_coefficient_limit);
    }
    // #787: report the allocation failure instead of streaming a short payload, which would
    // otherwise look like a successful upload of fewer splats than the caller asked for.
    ERR_FAIL_COND_V_MSG(!packed_ok || (uint32_t)packed_gaussians.size() != count, ERR_OUT_OF_MEMORY,
            vformat("Failed to pack %d gaussians for streaming (packed %d).", count, packed_gaussians.size()));

    int buffer_idx = _get_next_write_buffer();
    if (buffer_idx < 0) {
        if (async_mode) {
            wait_for_all_uploads();
            buffer_idx = _get_next_write_buffer();
        }
        ERR_FAIL_COND_V_MSG(buffer_idx < 0, ERR_BUSY, "No buffers available for streaming");
    }

    StreamBuffer &buffer = buffers[buffer_idx];

    ERR_FAIL_COND_V_MSG(data_size > buffer.capacity, ERR_OUT_OF_MEMORY,
            vformat("Data size (%d bytes) exceeds buffer capacity (%d bytes)", data_size, buffer.capacity));

    if (async_mode && enable_async_upload) {
        if (!_upload_buffer_coalesced(buffer_idx, packed_gaussians.ptr(), packed_gaussians.size())) {
            // #798 review: the slot is already BUFFER_UPLOADING at this point. Per the #787
            // note above, abandoning it here would strand it with upload_fence == 0, and
            // _wait_for_buffer_complete() would publish that never-written slot BUFFER_READY --
            // handing stale data to the renderer as a successful upload. Release it back to
            // BUFFER_FREE (the same transition wait_for_all_uploads() performs) and report the
            // failure instead of returning OK.
            //
            // #798 review round 3. Round 2 tried to make this safe from HERE, and could not:
            // _wait_for_buffer_complete() takes no lock, so holding buffer_mutex does not exclude
            // it, and it could publish the slot before or after this CAS either way. Round 2 also
            // claimed that clearing `used` first made a published slot harmless -- that was WRONG,
            // and the review was right to reject it: get_current_gpu_buffer() selects a slot
            // purely by `state` and returns its RID. `used` is read only by get_used_memory_mb()
            // and get_memory_efficiency(); no render path consults it. A published slot therefore
            // still serves the PREVIOUS upload's GPU bytes no matter what `used` says.
            //
            // The race is now closed at its source instead: the slot's upload_submitted flag is
            // still false (nothing was ever submitted), and _wait_for_buffer_complete() refuses to
            // publish an unsubmitted slot. So the poller cannot move this slot in either
            // interleaving, and this CAS cannot lose. `used` is still cleared -- the slot really
            // does hold no valid bytes and the memory stats should not count them -- but it is
            // bookkeeping now, not a safety claim.
            buffer.used = 0;
            BufferState expected = BUFFER_UPLOADING;
            if (buffer.state.compare_exchange_strong(expected, BUFFER_FREE)) {
                ERR_FAIL_V_MSG(ERR_OUT_OF_MEMORY,
                        "Coalesced upload scratch allocation failed; released the claimed stream buffer.");
            }
            // Unreachable given the guard above -- no other transition out of an unsubmitted
            // BUFFER_UPLOADING slot exists (_get_next_write_buffer() runs under buffer_mutex,
            // get_current_gpu_buffer() only takes READY -> RENDERING, swap_buffers() only
            // RENDERING -> FREE). Kept, and kept honest, rather than asserting a release that did
            // not happen: if a future path does move the slot, this says so.
            ERR_FAIL_V_MSG(ERR_OUT_OF_MEMORY,
                    vformat("Coalesced upload scratch allocation failed and the stream buffer moved to "
                            "state %d before it could be released; the slot was NOT reclaimed.",
                            int(expected)));
        }
    } else {
        uint32_t dst_offset = 0;
        if (!buffer.from_pool && buffer.pool_offset != UINT32_MAX) {
            dst_offset = buffer.pool_offset;
        }
        const Error upload_error = rd->buffer_update(buffer.gpu_buffer, dst_offset, data_size, packed_gaussians.ptr());
        if (upload_error != OK) {
            buffer.used = 0;
            buffer.upload_fence = 0;
            buffer.upload_submitted.store(false, std::memory_order_release);
            buffer.state.store(BUFFER_FREE, std::memory_order_release);
            return upload_error;
        }
        // submit() and sync() only work on local (non-main) RenderingDevices
        gs_device_utils::safe_submit_and_sync(rd);
        buffer.used = data_size;
        buffer.upload_fence = 0;
        buffer.upload_submit_frame = 0;
        buffer.upload_frame_delay = 0;
        buffer.state = BUFFER_READY;
    }

    stats.total_bytes_uploaded += data_size;
    stats.buffer_switches++;
    stats.sh_raw_bytes_uploaded += compression_metrics.raw_bytes;
    stats.sh_compressed_bytes_uploaded += compression_metrics.compressed_bytes;
    stats.sh_coefficients_streamed += compression_metrics.coefficient_count;

    return OK;
}

void GaussianMemoryStream::_upload_buffer_async(int buffer_index, const uint8_t *data, uint32_t size) {
    ERR_FAIL_INDEX_MSG(buffer_index, BUFFER_COUNT, "Invalid buffer index");
    ERR_FAIL_NULL_MSG(data, "Data pointer is null");

    StreamBuffer &buffer = buffers[buffer_index];
    RenderingDevice *transfer_rd = buffer.gpu_allocation_device;
    GaussianSplatManager::ScopedSubmissionLock submission_lock;
    if (GaussianSplatManager *manager = GaussianSplatManager::get_singleton()) {
        transfer_rd = manager->acquire_submission_device(buffer.gpu_allocation_device, submission_lock);
    }
    ERR_FAIL_NULL_MSG(transfer_rd, "RenderingDevice unavailable for GPU transfer");

    if (size == 0) {
        buffer.used = 0;
        buffer.upload_fence = 0;
        buffer.upload_submit_frame = 0;
        buffer.upload_frame_delay = 0;
        buffer.state = BUFFER_READY;
        return;
    }
    transfer_rd->buffer_update(buffer.gpu_buffer, 0, size, data);
    static constexpr const char *async_upload_context = "GaussianMemoryStream::_upload_buffer_async";
    (void)async_upload_context;
    gs_device_utils::safe_submit(transfer_rd);

    uint64_t fence_value = upload_timeline.fetch_add(1, std::memory_order_relaxed) + 1;
    buffer.upload_fence = fence_value;
    buffer.upload_submit_frame = current_frame;
    buffer.upload_frame_delay = _get_frame_fence_delay(transfer_rd);

    buffer.used = size;
    // #798 review round 3: release-store LAST. The slot is already BUFFER_UPLOADING (claimed), so
    // this flag -- not the state store below -- is what actually authorises the lock-free poller
    // to publish, and it is the release edge that hands it the fence fields written above.
    buffer.upload_submitted.store(true, std::memory_order_release);
    buffer.state = BUFFER_UPLOADING;
}

// ======================================================================
// MEMORY ACCESS PATTERN OPTIMIZATION (Issue #108)
// ======================================================================

bool GaussianMemoryStream::_upload_buffer_coalesced(int buffer_index, const PackedGaussian *data, uint32_t count) {
    ERR_FAIL_INDEX_V_MSG(buffer_index, BUFFER_COUNT, false, "Invalid buffer index");
    // #798 review: null is LEGITIMATE when count == 0. Vector<T>::ptr() returns nullptr for an
    // empty vector, so stream_gaussians_async() on an empty LocalVector -- including the default
    // count == UINT32_MAX range call, which resolves to 0 -- arrives here as (nullptr, 0). The
    // unconditional ERR_FAIL_NULL rejected it before the zero-count completion branch below could
    // run; harmless while this function was void, but now that the result is propagated it turned
    // a legitimate empty upload into ERR_OUT_OF_MEMORY plus a slot release. Validate the pointer
    // only when there is something to copy.
    ERR_FAIL_COND_V_MSG(count > 0 && data == nullptr, false, "Data pointer is null");

    StreamBuffer &buffer = buffers[buffer_index];
    RenderingDevice *transfer_rd = buffer.gpu_allocation_device;
    GaussianSplatManager::ScopedSubmissionLock submission_lock;
    if (GaussianSplatManager *manager = GaussianSplatManager::get_singleton()) {
        transfer_rd = manager->acquire_submission_device(buffer.gpu_allocation_device, submission_lock);
    }
    ERR_FAIL_NULL_V_MSG(transfer_rd, false, "RenderingDevice unavailable for GPU transfer");

    if (count == 0) {
        buffer.used = 0;
        buffer.upload_fence = 0;
        buffer.upload_submit_frame = 0;
        buffer.upload_frame_delay = 0;
        buffer.state = BUFFER_READY;
        // Legitimate completion, not a failure: the slot is published READY with used == 0.
        return true;
    }

    uint32_t aligned_size = 0;
    ERR_FAIL_COND_V_MSG(!gs_gpu_record_buffer_size(count, sizeof(PackedGaussian),
                    kUploadAlignmentBytes, aligned_size),
            false, "Gaussian upload exceeds addressable GPU buffer bytes");

    // #798 review: now that this function reports status, this pre-existing bail returns
    // false too, so the caller releases the claimed slot instead of stranding it in
    // BUFFER_UPLOADING with upload_fence == 0. That also closes the same #787 strand on this
    // older path -- a scope widening beyond the allocation fix, called out deliberately
    // rather than slipped in: returning true here would assert a success that did not happen.
    ERR_FAIL_COND_V_MSG(aligned_size > buffer.capacity, false,
            vformat("Upload size (%d) exceeds buffer capacity (%d)", aligned_size, buffer.capacity));

    const uint32_t aligned_count = gs_gpu_upload_scratch_count(aligned_size, sizeof(PackedGaussian));

    uint32_t scratch_size = static_cast<uint32_t>(coalesced_upload_scratch.size());
    if (scratch_size < aligned_count) {
        uint32_t grown = scratch_size > 0 ? (scratch_size + scratch_size / 2) : aligned_count;
        uint32_t new_size = MAX(aligned_count, grown);
        // #798: this is the #787 shape verbatim -- a PERSISTENT Vector<PackedGaussian> that
        // grows across calls. A failed grow leaves it non-empty at its old, too-short size
        // with a still-valid ptrw() (CowData::_fork_allocate() only nulls _ptr when shrinking
        // to zero), and _validate_and_copy_gaussians() below writes `count` entries -- the
        // REQUESTED count, not the vector's own size() -- so it would silently overflow a
        // live heap block. Fail closed with this function's own contract: the sibling
        // ERR_FAIL_COND_V_MSG(aligned_size > buffer.capacity) path above also returns without
        // touching buffer.state/buffer.used, so the buffer keeps its previous state and the
        // next stream request re-uploads. gs_resize_or_fail() already reports the failing
        // count/element size/total bytes and names this function, so no second message here.
        bool grow_ok = gs_resize_or_fail(coalesced_upload_scratch, int64_t(new_size),
                "GaussianMemoryStream::_upload_buffer_coalesced scratch");
#ifdef TESTS_ENABLED
        // #798 review round 3: deterministic injection (see ScratchGrowInjection in the header
        // for why a hook is unavoidable here). It reproduces gs_resize_or_fail()'s failure
        // post-state exactly -- output cleared, false returned -- so the code below runs against
        // the same state a real allocation failure produces, not an approximation of it.
        if (grow_ok && scratch_grow_injection != SCRATCH_GROW_INJECT_NONE) {
            const bool poll_at_failure = (scratch_grow_injection == SCRATCH_GROW_INJECT_FAIL_AND_POLL);
            scratch_grow_injection = SCRATCH_GROW_INJECT_NONE; // one-shot
            coalesced_upload_scratch.clear();
            grow_ok = false;
            if (poll_at_failure) {
                // Run the poller inside the claim window, on this thread. This is the race the
                // round-2 fix could not exclude, made deterministic: without the upload_submitted
                // guard this call publishes the claimed slot BUFFER_READY, the cleanup CAS in
                // _stream_internal() then loses, and get_current_gpu_buffer() serves the previous
                // upload's GPU contents.
                _poll_uploads();
            }
            WARN_PRINT("[TEST INJECTION] Forcing a coalesced-upload scratch grow failure.");
        }
#endif
        if (!grow_ok) {
            return false;
        }
    }

    PackedGaussian *scratch_ptr = coalesced_upload_scratch.ptrw();
    _validate_and_copy_gaussians(data, scratch_ptr, count);

    if (aligned_count > count) {
        memset(scratch_ptr + count, 0, (aligned_count - count) * sizeof(PackedGaussian));
    }

    const uint8_t *upload_ptr = reinterpret_cast<const uint8_t *>(scratch_ptr);
    // Measure CPU submission throughput; GPU-side timings aren't exposed for buffer_update.
    uint64_t submit_start = OS::get_singleton()->get_ticks_usec();
    buffer.transfer_start_time = submit_start;
    transfer_rd->buffer_update(buffer.gpu_buffer, 0, aligned_size, upload_ptr);

    gs_device_utils::safe_submit(transfer_rd);

    uint64_t fence_value = upload_timeline.fetch_add(1, std::memory_order_relaxed) + 1;

    buffer.upload_fence = fence_value;
    buffer.upload_submit_frame = current_frame;
    buffer.upload_frame_delay = _get_frame_fence_delay(transfer_rd);
    buffer.used = count * sizeof(PackedGaussian);
    // #798 review round 3: release-store LAST, after the fence fields. See _upload_buffer_async().
    buffer.upload_submitted.store(true, std::memory_order_release);
    buffer.state = BUFFER_UPLOADING;

    // Measure and update bandwidth statistics (CPU submit path only).
    uint64_t submit_end = OS::get_singleton()->get_ticks_usec();
    if (aligned_size >= kBandwidthSampleMinBytes) {
        float bandwidth_mbps = _measure_transfer_bandwidth(aligned_size, submit_start, submit_end);
        _update_bandwidth_stats(buffer_index, aligned_size, bandwidth_mbps);
    }
    return true;
}

void GaussianMemoryStream::_validate_and_copy_gaussians(const PackedGaussian *src, PackedGaussian *dst, uint32_t count) {
    if (count == 0) {
        return;
    }

    for (uint32_t i = 0; i < count; i++) {
        const PackedGaussian &gaussian = src[i];
        PackedGaussian &opt_gaussian = dst[i];

        opt_gaussian = gaussian;

        Quaternion rotation(
                gaussian.rotation[0],
                gaussian.rotation[1],
                gaussian.rotation[2],
                gaussian.rotation[3]);
        float len_sq = rotation.length_squared();
        if (len_sq > 0.0f && Math::abs(len_sq - 1.0f) > 1e-3f) {
            rotation.normalize();
        } else if (len_sq == 0.0f) {
            rotation = Quaternion(0.0f, 0.0f, 0.0f, 1.0f);
        }

        opt_gaussian.rotation[0] = rotation.x;
        opt_gaussian.rotation[1] = rotation.y;
        opt_gaussian.rotation[2] = rotation.z;
        opt_gaussian.rotation[3] = rotation.w;
    }
}

float GaussianMemoryStream::_measure_transfer_bandwidth(uint32_t bytes, uint64_t start_time, uint64_t end_time) {
    if (end_time <= start_time) {
        return 0.0f;
    }
    uint64_t transfer_time_usec = end_time - start_time;
    if (transfer_time_usec == 0) return 0.0f;

    // Calculate bandwidth in MB/s
    float transfer_time_sec = transfer_time_usec / 1000000.0f;
    float bytes_mb = bytes / (1024.0f * 1024.0f);
    float bandwidth_mbps = bytes_mb / transfer_time_sec;

    return bandwidth_mbps;
}

void GaussianMemoryStream::_update_bandwidth_stats(int buffer_index, uint32_t bytes, float bandwidth_mbps) {
    ERR_FAIL_INDEX(buffer_index, BUFFER_COUNT);

    StreamBuffer &buffer = buffers[buffer_index];
    buffer.last_bandwidth_mbps = bandwidth_mbps;

    // Log CPU submission throughput (buffer_update + submit), not GPU transfer bandwidth.
    GS_LOG_GPU_MEMORY_DEBUG(vformat("[GPU Memory] Buffer %d: %.2f MB submitted at %.1f MB/s (CPU submit, target: >%.0f MB/s)",
                      buffer_index, bytes / (1024.0f * 1024.0f), bandwidth_mbps, kBandwidthTargetMBps));

    // Performance warning if CPU submission throughput is too low.
    if (bandwidth_mbps > 0.0f && bandwidth_mbps < kBandwidthWarnThresholdMBps) {
        GS_LOG_GPU_MEMORY_WARN(vformat("[PERF WARNING] Low upload submission throughput: %.1f MB/s (CPU submit)",
                bandwidth_mbps));
    }
}

void GaussianMemoryStream::wait_for_all_uploads() {
    for (int i = 0; i < BUFFER_COUNT; i++) {
        _wait_for_buffer_complete(i, true);
    }
}

bool GaussianMemoryStream::is_upload_complete() const {
    for (int i = 0; i < BUFFER_COUNT; i++) {
        if (buffers[i].state.load() == BUFFER_UPLOADING) {
            return false;
        }
    }
    return true;
}

void GaussianMemoryStream::_poll_uploads() {
    for (int i = 0; i < BUFFER_COUNT; i++) {
        _wait_for_buffer_complete(i, false);
    }
}

void GaussianMemoryStream::_wait_for_buffer_complete(int buffer_index, bool p_block) {
    if (buffer_index < 0 || buffer_index >= BUFFER_COUNT) {
        return;
    }

    StreamBuffer &buffer = buffers[buffer_index];
    BufferState state = buffer.state.load();
    if (state != BUFFER_UPLOADING) {
        return;
    }

    // #798 review round 3: BUFFER_UPLOADING is not proof that an upload exists. _stream_internal()
    // claims the slot before packing/uploading, so in the claim window the slot is UPLOADING with
    // upload_fence == 0 -- and `fence_value == 0` is read below as "already complete". Publishing
    // that slot BUFFER_READY hands get_current_gpu_buffer() a slot whose GPU contents are whatever
    // the PREVIOUS upload left there; clearing `used` does not help, because the render-buffer
    // selection path consults only `state` (`used` is read solely by get_used_memory_mb() /
    // get_memory_efficiency()).
    //
    // This is the fix for the round-2 finding: with the claim/submit distinction explicit, BOTH
    // interleavings of the allocation-failure cleanup are safe. If this poller runs first it
    // returns here and publishes nothing, so the cleanup's CAS cannot lose the race; if the
    // cleanup runs first the slot is already BUFFER_FREE and the check above returns. The window
    // is closed, not narrowed -- and this function still takes no lock.
    if (!buffer.upload_submitted.load(std::memory_order_acquire)) {
        return;
    }

    uint64_t fence_value = buffer.upload_fence;
    bool completed = (fence_value == 0);

    if (!completed) {
        uint64_t known_completed = completed_timeline.load(std::memory_order_acquire);
        if (known_completed >= fence_value) {
            completed = true;
        } else if (fine_grained_upload_supported) {
            completed = _wait_for_upload_fence_value(fence_value);
        }
    }

    if (!completed) {
        uint32_t delay = buffer.upload_frame_delay;
        if (delay == 0) {
            RenderingDevice *device_hint = buffer.gpu_allocation_device ? buffer.gpu_allocation_device : rd;
            delay = _get_frame_fence_delay(device_hint);
        }
        uint64_t submit_frame = buffer.upload_submit_frame;
        if (current_frame >= submit_frame + delay) {
            completed = true;
        }
    }

    if (!completed && p_block) {
        uint64_t latest_known = upload_timeline.load(std::memory_order_acquire);
        RenderingDevice *transfer_rd = buffer.gpu_allocation_device;
        GaussianSplatManager::ScopedSubmissionLock submission_lock;
        if (GaussianSplatManager *manager = GaussianSplatManager::get_singleton()) {
            transfer_rd = manager->acquire_submission_device(buffer.gpu_allocation_device, submission_lock);
        }
        if (transfer_rd) {
            uint64_t block_start = OS::get_singleton()->get_ticks_usec();
            gs_device_utils::safe_submit_and_sync(transfer_rd);
            uint64_t block_end = OS::get_singleton()->get_ticks_usec();
            if (block_end > block_start && (block_end - block_start) > kUploadStallWarnUsec) {
                GS_LOG_GPU_MEMORY_WARN(vformat("[STALL] Upload sync blocked for %.2f ms",
                        (block_end - block_start) / 1000.0f));
            }
        }
        _advance_completed_timeline(completed_timeline, latest_known);
        completed = latest_known >= fence_value;
    }

    if (completed) {
        // Clear upload_submitted BEFORE publishing: this is the only exit from the upload phase
        // that ever had it set, and the slot must be back to "no upload in flight" by the time it
        // becomes claimable again (READY -> UPLOADING reuse, or READY -> RENDERING -> FREE).
        // Ordering matters -- the state store is what makes the slot visible to a claimer, so the
        // flag must already be false when that store lands.
        buffer.upload_submitted.store(false, std::memory_order_release);
        buffer.state = BUFFER_READY;
        buffer.upload_fence = 0;
        buffer.upload_submit_frame = 0;
        buffer.upload_frame_delay = 0;
        if (fence_value > 0) {
            _advance_completed_timeline(completed_timeline, fence_value);
        }
    }
}

bool GaussianMemoryStream::_wait_for_upload_fence_value(uint64_t fence_value) {
    if (fence_value == 0) {
        return true;
    }

    uint64_t known_completed = completed_timeline.load(std::memory_order_acquire);
    if (known_completed >= fence_value) {
        return true;
    }

    // No direct GPU fence wait is exposed yet; indicate incomplete so caller can fall back.
    return false;
}

RID GaussianMemoryStream::get_current_gpu_buffer() {
    int idx = _get_current_read_buffer();
    if (idx >= 0) {
        _wait_for_buffer_complete(idx, false);
        BufferState expected = BUFFER_READY;
        if (!buffers[idx].state.compare_exchange_strong(expected, BUFFER_RENDERING)) {
            if (expected == BUFFER_RENDERING) {
                // Already being rendered - still safe to return
                active_rendering_index.store(idx);
                return buffers[idx].gpu_buffer;
            }
            // Buffer is in unexpected state (FREE/UPLOADING) - fall through to linear scan
        } else {
            active_rendering_index.store(idx);
            return buffers[idx].gpu_buffer;
        }
    }

    for (int i = 0; i < BUFFER_COUNT; i++) {
        BufferState state = buffers[i].state.load();
        if (state == BUFFER_UPLOADING) {
            _wait_for_buffer_complete(i, false);
            state = buffers[i].state.load();
        }

        if (state == BUFFER_READY || state == BUFFER_RENDERING) {
            if (state == BUFFER_READY) {
                BufferState expected2 = BUFFER_READY;
                if (!buffers[i].state.compare_exchange_strong(expected2, BUFFER_RENDERING)) {
                    if (expected2 == BUFFER_RENDERING) {
                        active_rendering_index.store(i);
                        return buffers[i].gpu_buffer;
                    }
                    continue;  // State changed unexpectedly, try next buffer
                }
            }
            active_rendering_index.store(i);
            return buffers[i].gpu_buffer;
        }
    }

    return RID();
}

void GaussianMemoryStream::swap_buffers() {
    int current_idx = active_rendering_index.load();
    if (current_idx >= 0 && current_idx < BUFFER_COUNT) {
        BufferState expected = BUFFER_RENDERING;
        if (buffers[current_idx].state.compare_exchange_strong(expected, BUFFER_FREE)) {
            buffers[current_idx].frame_last_used = current_frame;
        }
    }
    active_rendering_index.store(-1);

    read_index = (read_index + 1) % BUFFER_COUNT;
}

void GaussianMemoryStream::compact_memory() {
    MutexLock lock(pool_mutex);

    bool merged;
    do {
        merged = false;
        for (uint32_t i = 0; i + 1 < gpu_memory_pool.blocks.size(); i++) {
            auto &block1 = gpu_memory_pool.blocks[i];
            auto &block2 = gpu_memory_pool.blocks[i + 1];

            if (block1.free && block2.free && block1.offset + block1.size == block2.offset) {
                block1.size += block2.size;
                gpu_memory_pool.blocks.remove_at(i + 1);
                merged = true;
                break;
            }
        }
    } while (merged);
}

void GaussianMemoryStream::defragment_if_needed() {
    float fragmentation = gpu_memory_pool.get_fragmentation_ratio();
    if (fragmentation > gpu_memory_pool.fragmentation_threshold / 100.0f) {
        // Hard guard: pool defragmentation rewrites offsets, but active owners still reference
        // their previous pool offsets and RIDs. Without coordinated owner remap + GPU data
        // relocation this corrupts allocation bookkeeping.
        static bool unsafe_defrag_warned = false;
        if (!unsafe_defrag_warned) {
            GS_LOG_GPU_MEMORY_WARN(vformat("[GPU Memory Stream] Skipping unsafe defragmentation at %.1f%% fragmentation "
                                           "(offset remap/data relocation path not implemented).",
                    fragmentation * 100.0f));
            unsafe_defrag_warned = true;
        }
        compact_memory();
    }
}

uint32_t GaussianMemoryStream::get_allocated_memory_mb() const {
    uint64_t total_bytes = 0;
    for (int i = 0; i < BUFFER_COUNT; i++) {
        total_bytes += buffers[i].capacity;
    }
    return static_cast<uint32_t>(total_bytes / (1024 * 1024));
}

uint32_t GaussianMemoryStream::get_used_memory_mb() const {
    uint32_t total_used = 0;
    for (int i = 0; i < BUFFER_COUNT; i++) {
        total_used += buffers[i].used;
    }
    return total_used / (1024 * 1024);
}

float GaussianMemoryStream::get_memory_efficiency() const {
    uint32_t allocated = get_allocated_memory_mb();
    uint32_t used = get_used_memory_mb();

    if (allocated == 0) return 0.0f;
    return (float)used / (float)allocated;
}

Dictionary GaussianMemoryStream::get_task_debug_state() const {
    Dictionary result;
    Dictionary upload_state;
    upload_state["name"] = "upload";
    Dictionary residency_state;
    residency_state["name"] = "residency";
    Dictionary eviction_state;
    eviction_state["name"] = "eviction";
    result["upload"] = upload_state;
    result["residency"] = residency_state;
    result["eviction"] = eviction_state;
    return result;
}

void GaussianMemoryStream::begin_frame(uint64_t frame_number) {
    current_frame = frame_number;
    stats.total_frames++;
    _poll_uploads();
}

void GaussianMemoryStream::end_frame() {
    float current_mb = get_used_memory_mb();
    if (current_mb > stats.peak_memory_mb) {
        stats.peak_memory_mb = current_mb;
    }

    if (current_frame > 0 && current_frame % 100 == 0) {
        float stall_rate = (stats.stalls * 100.0f) / MAX(1u, stats.total_frames);
        float pool_hit_rate = (stats.pool_hits * 100.0f) /
                MAX(1u, stats.pool_hits + stats.pool_misses);

        float total_bandwidth = 0.0f;
        uint32_t buffer_count = 0;
        for (int i = 0; i < BUFFER_COUNT; i++) {
            if (buffers[i].last_bandwidth_mbps > 0.0f) {
                total_bandwidth += buffers[i].last_bandwidth_mbps;
                buffer_count++;
            }
        }
        float avg_bandwidth_mbps = (buffer_count > 0) ? (total_bandwidth / buffer_count) : 0.0f;

        GS_LOG_GPU_MEMORY_DEBUG("======== GPU PERFORMANCE METRICS (Issues #107 & #108) ========");
        GS_LOG_GPU_MEMORY_DEBUG(vformat("Frame %d - Stalls: %d (%.1f%%), Ready Reuse: %d, Pool Hit Rate: %.1f%%",
                current_frame, stats.stalls, stall_rate,
                stats.reused_ready_buffers, pool_hit_rate));
        GS_LOG_GPU_MEMORY_DEBUG(vformat("Memory: Used %.1f MB / Peak %.1f MB, Efficiency: %.1f%%",
                current_mb, stats.peak_memory_mb, get_memory_efficiency() * 100.0f));
        GS_LOG_GPU_MEMORY_DEBUG(vformat("Upload submit: %.1f MB/s (CPU target: >10000 MB/s), Buffer switches: %d",
                avg_bandwidth_mbps, stats.buffer_switches));
        GS_LOG_GPU_MEMORY_DEBUG("==============================================================");

        bool performance_good = true;
        if (stall_rate > 5.0f) {
            GS_LOG_GPU_MEMORY_WARN(vformat("[ISSUE #107 WARNING] Stall rate %.1f%% exceeds 5%% target!", stall_rate));
            performance_good = false;
        }
        if (avg_bandwidth_mbps < 8000.0f && avg_bandwidth_mbps > 0.0f) {
            GS_LOG_GPU_MEMORY_WARN(vformat("[ISSUE #108 WARNING] Upload submit %.1f MB/s below 8000 MB/s target!", avg_bandwidth_mbps));
            performance_good = false;
        }
        float memory_efficiency = get_memory_efficiency() * 100.0f;
        if (memory_efficiency < 80.0f) {
            performance_good = false;
        }
        if (performance_good) {
            GS_LOG_GPU_MEMORY_DEBUG("[SUCCESS] All performance targets met!");
        }
    }

    defragment_if_needed();
}

RID GaussianMemoryStream::_allocate_from_pool(RenderingDevice *p_device, uint32_t size, uint32_t pool_offset) {
    ERR_FAIL_NULL_V_MSG(p_device, RID(), "RenderingDevice is null");

    // Create GPU buffer from pool allocation
    // Note: Godot's RenderingDevice doesn't support suballocations directly
    // We create a buffer but track it as part of our pool for management
    // In a real implementation with direct memory access, we would:
    // 1. Use a single large buffer for the pool
    // 2. Return views/offsets into that buffer
    // Since Godot doesn't expose this, we create individual buffers
    // but track them in our pool for statistics and management
    RID buffer = p_device->storage_buffer_create(size, Vector<uint8_t>());

    if (buffer.is_valid()) {
        p_device->set_resource_name(buffer, "GS_GaussianMemoryStream_PoolBuffer");
        GS_LOG_GPU_MEMORY_DEBUG(vformat("[MEMORY POOL] Created GPU buffer from pool: size=%d, offset=%d", size, pool_offset));
    }

    return buffer;
}

// ==============================================================================
// MemoryPool Implementation
// ==============================================================================

uint32_t GaussianMemoryStream::MemoryPool::allocate(uint32_t size, uint32_t alignment) {
    // Align size
    size = (size + alignment - 1) & ~(alignment - 1);

    // Find first fit
    for (uint32_t i = 0; i < blocks.size(); i++) {
        Block &block = blocks[i];
        if (block.free && block.size >= size) {
            uint32_t offset = block.offset;

            if (block.size == size) {
                // Exact fit
                block.free = false;
            } else {
                // Split block
                Block remainder_block;
                remainder_block.offset = block.offset + size;
                remainder_block.size = block.size - size;
                remainder_block.free = true;
                remainder_block.last_frame_used = block.last_frame_used;

                block.size = size;
                block.free = false;

                // Insert new block after current
                blocks.insert(i + 1, remainder_block);
            }

            used_size += size;
            return offset;
        }
    }

    return UINT32_MAX; // Allocation failed
}

void GaussianMemoryStream::MemoryPool::deallocate(uint32_t offset) {
    for (auto &block : blocks) {
        if (block.offset == offset && !block.free) {
            block.free = true;
            used_size -= block.size;
            return;
        }
    }
}

void GaussianMemoryStream::MemoryPool::defragment() {
    // Disabled: this method used to rewrite allocation offsets without remapping all
    // owners that hold pool_offset/RID pairs. That is unsafe until a coordinated owner
    // remap + GPU relocation pipeline exists.
    GS_LOG_GPU_MEMORY_WARN("[MEMORY POOL] Defragmentation disabled: unsafe without owner remap/data relocation.");
}

float GaussianMemoryStream::MemoryPool::get_fragmentation_ratio() const {
    if (total_size == 0 || used_size == 0) return 0.0f;

    uint32_t free_blocks = 0;
    uint32_t largest_free_block = 0;

    for (const auto &block : blocks) {
        if (block.free) {
            free_blocks++;
            if (block.size > largest_free_block) {
                largest_free_block = block.size;
            }
        }
    }

    uint32_t total_free = total_size - used_size;
    if (total_free == 0) return 0.0f;

    // Fragmentation ratio: 1.0 - (largest free block / total free space)
    return 1.0f - ((float)largest_free_block / (float)total_free);
}

// ==============================================================================
// StreamingPipeline Implementation
// ==============================================================================

StreamingPipeline::StreamingPipeline() {
    // Initialize with defaults
}

StreamingPipeline::~StreamingPipeline() {
    shutdown();
}

void StreamingPipeline::_bind_methods() {
    ClassDB::bind_method(D_METHOD("initialize", "memory_stream", "gaussian_data"), &StreamingPipeline::initialize);
    ClassDB::bind_method(D_METHOD("shutdown"), &StreamingPipeline::shutdown);

    ClassDB::bind_method(D_METHOD("start_streaming"), &StreamingPipeline::start_streaming);
    ClassDB::bind_method(D_METHOD("stop_streaming"), &StreamingPipeline::stop_streaming);
    ClassDB::bind_method(D_METHOD("process_uploads"), &StreamingPipeline::process_uploads);

    ClassDB::bind_method(D_METHOD("set_lod_level", "lod"), &StreamingPipeline::set_lod_level);
    ClassDB::bind_method(D_METHOD("get_current_lod"), &StreamingPipeline::get_current_lod);

    ClassDB::bind_method(D_METHOD("compact_memory"), &StreamingPipeline::compact_memory);
    ClassDB::bind_method(D_METHOD("get_current_buffer"), &StreamingPipeline::get_current_buffer);
    ClassDB::bind_method(D_METHOD("get_streaming_stats"), &StreamingPipeline::get_streaming_stats);
}

Error StreamingPipeline::initialize(Ref<GaussianMemoryStream> p_stream, Ref<::GaussianData> p_data) {
    ERR_FAIL_COND_V(!p_stream.is_valid(), ERR_INVALID_PARAMETER);
    ERR_FAIL_COND_V(!p_data.is_valid(), ERR_INVALID_PARAMETER);
    ERR_FAIL_COND_V_MSG(p_stream->get_upload_owner_thread() != Thread::get_caller_id(), ERR_UNAVAILABLE,
            "Initialize StreamingPipeline on its memory stream's upload owner thread.");

    memory_stream = p_stream;
    gaussian_data = p_data;
    upload_owner_thread = Thread::get_caller_id();

    GS_LOG_STREAMING_INFO("[Streaming Pipeline] Initialized with " + itos(gaussian_data->get_count()) + " gaussians");

    return OK;
}

void StreamingPipeline::shutdown() {
    stop_streaming();

    if (memory_stream.is_valid()) {
        memory_stream->shutdown();
    }

    memory_stream.unref();
    gaussian_data.unref();
    MutexLock lock(state_mutex);
    pending_gaussians.clear();
    pending_sh.clear();
    upload_pending = false;
}

void StreamingPipeline::start_streaming() {
    if (thread_running.load(std::memory_order_acquire)) {
        return;
    }

    thread_running.store(true, std::memory_order_release);
    thread_exit.store(false, std::memory_order_release);

    streaming_thread.start(_streaming_thread_entry, this);

    bool should_post = false;
    {
        MutexLock lock(state_mutex);
        if (state.needs_update && !state.is_streaming) {
            state.is_streaming = true;
            should_post = true;
        }
    }

    if (should_post) {
        stream_semaphore.post();
    }
    GS_LOG_STREAMING_INFO("[Streaming Pipeline] Streaming thread started");
}

void StreamingPipeline::stop_streaming() {
    if (!thread_running.load(std::memory_order_acquire)) {
        return;
    }

    thread_exit.store(true, std::memory_order_release);
    stream_semaphore.post(); // Wake up thread

    streaming_thread.wait_to_finish();
    thread_running.store(false, std::memory_order_release);

    if (Thread::get_caller_id() == upload_owner_thread) {
        process_uploads();
    }

    MutexLock lock(state_mutex);
    state.is_streaming = false;

    GS_LOG_STREAMING_INFO("[Streaming Pipeline] Streaming thread stopped");
}

void StreamingPipeline::set_lod_level(uint32_t p_lod) {
    bool should_post = false;
    {
        MutexLock lock(state_mutex);
        if (state.current_lod == p_lod) {
            return;
        }

        state.current_lod = p_lod;
        state.needs_update = true;

        if (thread_running.load(std::memory_order_acquire) && !state.is_streaming) {
            state.is_streaming = true;
            should_post = true;
        }
    }

    if (should_post) {
        stream_semaphore.post();
    }
}

void StreamingPipeline::_streaming_thread_func() {
    while (!thread_exit.load(std::memory_order_acquire)) {
        // Wait for work
        stream_semaphore.wait();

        if (thread_exit.load(std::memory_order_acquire)) {
            break;
        }

        while (!thread_exit.load(std::memory_order_acquire)) {
            uint32_t visible_start = 0;
            uint32_t visible_count = 0;
            {
                MutexLock lock(state_mutex);
                if (!state.needs_update) {
                    state.is_streaming = false;
                    break;
                }

                visible_start = state.visible_start;
                visible_count = state.visible_count;
                state.needs_update = false;
            }

            if (memory_stream.is_valid() && gaussian_data.is_valid()) {
                LocalVector<Gaussian> gaussians_snapshot;
                LocalVector<Vector3> sh_snapshot;
                uint32_t sh_first_order = 0;
                uint32_t sh_high_order = 0;
                const bool capture_ok = visible_count == 0 || gaussian_data->capture_chunk_snapshot(visible_start,
                        visible_count, gaussians_snapshot, sh_snapshot, sh_first_order, sh_high_order);
                MutexLock lock(state_mutex);
                if (capture_ok && gaussians_snapshot.size() == visible_count) {
                    // RenderingDevice is thread-affine, including local devices.
                    // Keep only the latest snapshot; the owner drains it per frame.
                    pending_gaussians = std::move(gaussians_snapshot);
                    pending_sh = std::move(sh_snapshot);
                    pending_sh_first_order = sh_first_order;
                    pending_sh_high_order = sh_high_order;
                    upload_pending = true;
                    last_capture_error = OK;
                } else {
                    pending_gaussians.clear();
                    pending_sh.clear();
                    upload_pending = false;
                    last_capture_error = ERR_INVALID_DATA;
                }
            }
        }
    }

    MutexLock lock(state_mutex);
    state.is_streaming = false;
}

void StreamingPipeline::_streaming_thread_entry(void *p_userdata) {
    StreamingPipeline *pipeline = static_cast<StreamingPipeline *>(p_userdata);
    if (pipeline != nullptr) {
        pipeline->_streaming_thread_func();
    }
}

void StreamingPipeline::update_visible_range(uint32_t start, uint32_t count) {
    bool should_post = false;
    {
        MutexLock lock(state_mutex);
        if (start != state.visible_start || count != state.visible_count) {
            state.visible_start = start;
            state.visible_count = count;
            state.needs_update = true;

            if (thread_running.load(std::memory_order_acquire) && !state.is_streaming) {
                state.is_streaming = true;
                should_post = true;
            }
        }
    }

    if (should_post) {
        stream_semaphore.post(); // Trigger streaming
    }
}

uint32_t StreamingPipeline::get_current_lod() const {
    MutexLock lock(state_mutex);
    return state.current_lod;
}

Error StreamingPipeline::process_uploads() {
    ERR_FAIL_COND_V_MSG(Thread::get_caller_id() != upload_owner_thread, ERR_UNAVAILABLE,
            "StreamingPipeline uploads must run on its initialization thread.");
    LocalVector<Gaussian> gaussians;
    LocalVector<Vector3> sh;
    uint32_t first_order = 0;
    uint32_t high_order = 0;
    {
        MutexLock lock(state_mutex);
        if (last_capture_error != OK) {
            return last_capture_error;
        }
        if (!upload_pending) {
            return last_upload_error;
        }
        gaussians = std::move(pending_gaussians);
        sh = std::move(pending_sh);
        first_order = pending_sh_first_order;
        high_order = pending_sh_high_order;
        upload_pending = false;
        upload_in_progress = true;
    }
    const Error error = memory_stream.is_valid()
            ? (gaussians.is_empty() ? OK
                                   : memory_stream->stream_gaussians_async(gaussians, 0, gaussians.size(),
                                             sh.is_empty() ? nullptr : sh.ptr(), first_order, high_order))
            : ERR_UNCONFIGURED;
    {
        MutexLock lock(state_mutex);
        last_upload_error = error;
        upload_in_progress = false;
        if (error == OK) {
            uploaded_visible_count = gaussians.size();
            if (last_capture_error != OK) {
                return last_capture_error;
            }
        }
    }
    return error;
}

RID StreamingPipeline::get_current_buffer() {
    if (process_uploads() != OK) {
        return RID();
    }
    {
        MutexLock lock(state_mutex);
        if (uploaded_visible_count == 0 || last_capture_error != OK || last_upload_error != OK) {
            return RID();
        }
    }
    return memory_stream.is_valid() ? memory_stream->get_current_gpu_buffer() : RID();
}

Dictionary StreamingPipeline::get_streaming_stats() const {
    Dictionary stats;

    if (memory_stream.is_valid()) {
        StreamingStats mem_stats = memory_stream->get_stats();
        stats["bytes_uploaded"] = mem_stats.total_bytes_uploaded;
        stats["buffer_switches"] = mem_stats.buffer_switches;
        stats["stalls"] = mem_stats.stalls;
        stats["peak_memory_mb"] = mem_stats.peak_memory_mb;
        stats["memory_efficiency"] = memory_stream->get_memory_efficiency();
        stats["sh_raw_bytes"] = mem_stats.sh_raw_bytes_uploaded;
        stats["sh_compressed_bytes"] = mem_stats.sh_compressed_bytes_uploaded;
        stats["sh_coefficients"] = mem_stats.sh_coefficients_streamed;
        float sh_ratio = mem_stats.sh_raw_bytes_uploaded > 0
                ? float(mem_stats.sh_compressed_bytes_uploaded) / float(mem_stats.sh_raw_bytes_uploaded)
                : 0.0f;
        stats["sh_compression_ratio"] = sh_ratio;
    }

    uint32_t visible_start = 0;
    uint32_t visible_count = 0;
    uint32_t current_lod = 0;
    bool is_streaming = false;
    {
        MutexLock lock(state_mutex);
        visible_start = state.visible_start;
        visible_count = state.visible_count;
        current_lod = state.current_lod;
        is_streaming = state.is_streaming || upload_pending || upload_in_progress;
        stats["upload_pending"] = upload_pending;
        stats["upload_in_progress"] = upload_in_progress;
        stats["pending_splat_count"] = int64_t(pending_gaussians.size());
        stats["last_upload_error"] = int(last_upload_error);
        stats["last_capture_error"] = int(last_capture_error);
    }

    stats["visible_start"] = visible_start;
    stats["visible_count"] = visible_count;
    stats["current_lod"] = current_lod;
    stats["is_streaming"] = is_streaming;

    return stats;
}
