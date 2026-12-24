#ifndef GAUSSIAN_SPLAT_RENDER_INSTANCE_H
#define GAUSSIAN_SPLAT_RENDER_INSTANCE_H

#include "core/object/callable_method_pointer.h"
#include "core/object/object_id.h"
#include "servers/rendering/renderer_rd/storage_rd/gaussian_splat_storage.h"
#include "servers/rendering_server.h"
#include <atomic>

// A node's RenderingServer instance that forwards only what differs from the last value sent. The node derives its state
// from live values in every frame and hands all of it over; there is no dirty flag that a new setter could forget.
//
// This matters because the server does not compare: instance_set_scenario() and instance_set_base() take the instance out
// of the spatial index and build it anew, and instance_set_transform() and instance_set_custom_aabb() queue an update of
// it. With a separate render thread every call is a queued command on top.
//
// The RID is private, so that nothing can change the instance behind the record kept here.
class GaussianSplatRenderInstance {
    enum Field : uint32_t {
        SCENARIO = 1u << 0,
        BASE = 1u << 1,
        TRANSFORM = 1u << 2,
        VISIBLE = 1u << 3,
        CUSTOM_AABB = 1u << 4,
        CAST_SHADOW = 1u << 5,
        EXTRA_MARGIN = 1u << 6,
    };
    RID rid;
    uint32_t sent = 0; // Fields that this instance has received; the others hold the server's defaults.
    RID scenario;
    RID base;
    Transform3D transform;
    bool visible = false;
    AABB custom_aabb;
    bool cast_shadow = false;
    real_t extra_margin = 0;
    static inline std::atomic<uint64_t> forwarded{ 0 }; // get_global_stats() may read it from any thread.

    template <typename T>
    bool _differs(Field p_field, T &r_known, const T &p_value) {
        // A NaN never equals itself: it is sent every time, and the server reports it.
        if (!rid.is_valid() || ((sent & p_field) && r_known == p_value)) { return false; }
        r_known = p_value;
        sent |= p_field;
        forwarded.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

public:
    GaussianSplatRenderInstance() = default;
    GaussianSplatRenderInstance(const GaussianSplatRenderInstance &) = delete;
    GaussianSplatRenderInstance &operator=(const GaussianSplatRenderInstance &) = delete;

    bool is_valid() const { return rid.is_valid(); }
    // Values sent by all nodes so far. Objects at rest add none.
    static uint64_t get_forwarded_count() { return forwarded.load(std::memory_order_relaxed); }

    void create(ObjectID p_owner) {
        RenderingServer *rs = RenderingServer::get_singleton();
        if (rid.is_valid() || !rs) { return; }
        rid = rs->instance_create();
        sent = 0;
        rs->instance_attach_object_instance_id(rid, p_owner);
    }
    void free_instance() {
        if (rid.is_valid() && RenderingServer::get_singleton()) { RenderingServer::get_singleton()->free(rid); }
        rid = RID();
        sent = 0;
    }
    void set_scenario(const RID &p_scenario) {
        if (_differs(SCENARIO, scenario, p_scenario)) { RenderingServer::get_singleton()->instance_set_scenario(rid, scenario); }
    }
    void set_base(const RID &p_base) {
        if (_differs(BASE, base, p_base)) { RenderingServer::get_singleton()->instance_set_base(rid, base); }
    }
    void set_transform(const Transform3D &p_transform) {
        if (_differs(TRANSFORM, transform, p_transform)) { RenderingServer::get_singleton()->instance_set_transform(rid, transform); }
    }
    void set_visible(bool p_visible) {
        if (!_differs(VISIBLE, visible, p_visible)) { return; }
        RenderingServer::get_singleton()->instance_set_visible(rid, visible);
        if (!visible) {
            // Hiding takes the instance out of the server's spatial index, and any later update puts a hidden splat instance
            // back (rendering/limits/spatial_indexer/hidden_visibility_indexing_policy). The renderer needs it there: its
            // main view commits what changed, and without one the objects outside the image lose their shadows.
            RenderingServer::get_singleton()->instance_set_extra_visibility_margin(rid, extra_margin);
        }
    }
    void set_custom_aabb(const AABB &p_aabb) {
        if (_differs(CUSTOM_AABB, custom_aabb, p_aabb)) { RenderingServer::get_singleton()->instance_set_custom_aabb(rid, custom_aabb); }
    }
    void set_cast_shadow(bool p_cast_shadow) {
        if (_differs(CAST_SHADOW, cast_shadow, p_cast_shadow)) {
            RenderingServer::get_singleton()->instance_geometry_set_cast_shadows_setting(rid,
                    cast_shadow ? RS::SHADOW_CASTING_SETTING_ON : RS::SHADOW_CASTING_SETTING_OFF);
        }
    }
    void set_extra_visibility_margin(real_t p_margin) {
        if (_differs(EXTRA_MARGIN, extra_margin, p_margin)) { RenderingServer::get_singleton()->instance_set_extra_visibility_margin(rid, extra_margin); }
    }
};

// Whether a node's storage slot casts shadows. The render thread reads it while it draws, so a change goes through the server's
// queue, behind the frame that is being drawn, like the change of the instance. Not for a slot that no instance uses yet.
class GaussianSplatSlotShadow {
    bool sent = false;

    static void _apply(RID p_slot, bool p_casts_shadow) {
        if (RendererRD::GaussianSplatStorage *storage = RendererRD::GaussianSplatStorage::get_singleton()) {
            storage->gaussian_set_casts_shadow(p_slot, p_casts_shadow);
        }
    }

public:
    void init(RID p_new_slot, bool p_casts_shadow) {
        sent = p_casts_shadow;
        _apply(p_new_slot, p_casts_shadow);
    }
    void set(RID p_slot, bool p_casts_shadow) {
        if (sent == p_casts_shadow) { return; }
        sent = p_casts_shadow;
        if (RenderingServer *rs = RenderingServer::get_singleton()) {
            rs->call_on_render_thread(callable_mp_static(&GaussianSplatSlotShadow::_apply).bind(p_slot, p_casts_shadow));
        } else {
            _apply(p_slot, p_casts_shadow);
        }
    }
};

#endif // GAUSSIAN_SPLAT_RENDER_INSTANCE_H
