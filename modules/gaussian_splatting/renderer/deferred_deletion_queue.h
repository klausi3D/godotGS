#ifndef DEFERRED_DELETION_QUEUE_H
#define DEFERRED_DELETION_QUEUE_H

#include "core/templates/local_vector.h"
#include "core/templates/rid.h"
#include "servers/rendering/rendering_device.h"

// Frees RenderingDevice resources a fixed number of frames after they were queued, so a
// resource still referenced by in-flight GPU work is not freed under it. Owned by the
// renderer facade state (render_facade_state_types.h); process_frame() runs once per
// renderer frame and flush_all() runs on teardown. Moved out of the removed script-side
// GPU buffer manager class unchanged (#1763).
class DeferredDeletionQueue {
    struct PendingDelete {
        RID rid;
        RenderingDevice *device = nullptr;
        uint32_t frame_delay = 0;
        bool auto_free = false;
    };

    LocalVector<PendingDelete> pending;
    uint32_t current_frame = 0;

    static bool _auto_free_is_valid(RenderingDevice *p_device, const RID &p_rid) {
        return p_device->uniform_set_is_valid(p_rid) ||
                p_device->compute_pipeline_is_valid(p_rid) ||
                p_device->render_pipeline_is_valid(p_rid) ||
                p_device->framebuffer_is_valid(p_rid);
    }

    static void _free_pending_delete(const PendingDelete &p_pending_delete) {
        if (!p_pending_delete.rid.is_valid() || !p_pending_delete.device) {
            return;
        }

        if (p_pending_delete.auto_free) {
            // Auto-free types (PR 103113): only free if still valid.
            if (_auto_free_is_valid(p_pending_delete.device, p_pending_delete.rid)) {
                p_pending_delete.device->free(p_pending_delete.rid);
            }
        } else {
            p_pending_delete.device->free(p_pending_delete.rid);
        }
    }

public:
    void queue_free(RenderingDevice *p_device, const RID &p_rid, uint32_t p_delay = 2) {
        if (!p_device || !p_rid.is_valid()) {
            return;
        }
        bool auto_free = _auto_free_is_valid(p_device, p_rid);
        pending.push_back({p_rid, p_device, current_frame + p_delay, auto_free});
    }

    void process_frame() {
        current_frame++;
        uint32_t write_index = 0;
        const uint32_t pending_count = pending.size();
        for (uint32_t read_index = 0; read_index < pending_count; read_index++) {
            if (pending[read_index].frame_delay <= current_frame) {
                _free_pending_delete(pending[read_index]);
                continue;
            }

            if (write_index != read_index) {
                pending[write_index] = pending[read_index];
            }
            write_index++;
        }
        pending.resize(write_index);
    }

    void flush_all() {
        for (uint32_t i = 0; i < pending.size(); i++) {
            _free_pending_delete(pending[i]);
        }
        pending.clear();
    }
};

#endif // DEFERRED_DELETION_QUEUE_H
