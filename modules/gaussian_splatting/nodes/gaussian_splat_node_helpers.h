#ifndef GAUSSIAN_SPLAT_NODE_HELPERS_H
#define GAUSSIAN_SPLAT_NODE_HELPERS_H

#include "core/string/ustring.h"
#include <cstdint>

class Dictionary;

class GaussianSplatNode3D;
class GaussianSplatRenderer;
class Viewport;
class RenderingServer;
class RID;
struct Vector2i;

class GaussianSplatNodeAssetHelper {
public:
    explicit GaussianSplatNodeAssetHelper(GaussianSplatNode3D &p_owner) : owner(p_owner) {}

    void update_asset();
    void clear_asset();

private:
    GaussianSplatNode3D &owner;
};

class GaussianSplatNodeViewportHelper {
public:
    explicit GaussianSplatNodeViewportHelper(GaussianSplatNode3D &p_owner) : owner(p_owner) {}

    Viewport *find_editor_scene_viewport() const;
    void update_cached_render_target(Viewport *p_viewport);
    bool acquire_viewport_render_target(Viewport *p_viewport);
    void connect_viewport_observers(Viewport *p_viewport);
    void disconnect_viewport_observers();
    void ensure_viewport_texture_binding(Viewport *p_viewport);
    void queue_viewport_bootstrap();
    void deferred_viewport_bootstrap();
    void on_viewport_texture_ready();
    void on_viewport_size_changed();
    void on_observed_viewport_exited();

    // #1092: the only route to RenderingServer::viewport_get_render_target() and
    // viewport_get_texture() in the node. Both are FUNC1RC getters: under
    // rendering/driver/threads/thread_model=2 each call blocks the main thread on
    // the render thread, so they must not run on every frame.
    void query_viewport_render_target(RenderingServer *p_rs, const RID &p_viewport_rid, RID &r_render_target, RID &r_render_texture);
    // True while the cached render target still belongs to p_viewport at its
    // current size, i.e. the per-frame step may skip the RenderingServer query.
    bool is_cached_render_target_current(Viewport *p_viewport) const;
    void commit_acquired_render_target(Viewport *p_viewport, const Vector2i &p_visible_size, const RID &p_render_target, const RID &p_render_texture);

private:
    GaussianSplatNode3D &owner;
};

class GaussianSplatNodeDebugHelper {
public:
    explicit GaussianSplatNodeDebugHelper(GaussianSplatNode3D &p_owner) : owner(p_owner) {}

    void apply_renderer_debug_settings();
    void set_show_tile_grid(bool p_show);
    void set_show_density_heatmap(bool p_show);
    void set_show_performance_hud(bool p_show);
    void set_show_lod_spheres(bool p_show);
    void set_show_timing_gizmo(bool p_show);
    void set_debug_overlay_opacity(float p_opacity);
    void set_debug_draw_mode(int p_mode);
    void set_runtime_preview_enabled(bool p_enabled);
    void set_show_residency_hud(bool p_show);

    // #831: push the renderer-wide screen-space overlay flags as the union over
    // every node bound to this node's renderer. Edge-triggered against the last
    // union any node pushed to that renderer, so an unchanged node does NOT
    // re-assert the flags every frame -- that re-assertion is what silently
    // reverted every GaussianSplatRenderer::set_debug_show_*() call one frame
    // after it was made.
    //
    // When the union actually CHANGES, this also fans HUD-control reconciliation
    // out to the renderer's peers: the flags are renderer-wide but the control is
    // drawn by exactly one node (the HUD owner elected by can_own_debug_hud), so a
    // peer flipping show_performance_hud / show_residency_hud has to reach that
    // owner or the flag is enabled with no HUD on screen (#839 round 2,
    // finding 1). Unchanged pushes stay free.
    void push_debug_overlay_union();
    // #839 round 4, thread 1: is this node the ONE node that draws its renderer's
    // debug HUD? Weaker than GaussianSplatNodeRendererHelper::can_apply_renderer_settings()
    // on purpose -- hosting a CanvasLayer of renderer-wide stats does not require
    // owning the renderer's scene data, and requiring it left a world-backed
    // shared renderer with NO eligible node at all.
    bool can_own_debug_hud() const;
    // #839 round 3, thread B: recompute and push the union from the renderer's
    // CURRENT registered node set, with no "self" seed. push_debug_overlay_union()
    // cannot do this job when the observing node is the one that just left: it
    // early-returns on the out-of-tree owner, and even if it did not it would
    // contribute the departed node's own flags. Needed for the 1 -> 0 transition,
    // where the peer walk in _notify_renderer_peers_shared_state_changed() has
    // nobody left to delegate to but the renderer is still alive on a
    // GaussianSplatWorld3D submission, so the departed node's tile-grid or
    // heatmap request would stay enabled forever.
    static void reconcile_debug_overlay_union_for_renderer(GaussianSplatRenderer *p_renderer);
    // #839 round 7: the overlay union's peer set is "every node BOUND to the
    // renderer", which is strictly larger than "every node the scene director has
    // an instance record for": GaussianSplatNode3D::_register_shared_renderer()
    // returns before registering when the node has no splat asset, no
    // renderer_data and no runtime asset, yet such a node still resolves and
    // holds the world's shared renderer and still owns the four overlay
    // properties. Two of them therefore each saw an empty peer list and the last
    // one to push retracted the other's request -- last-writer-wins, the very
    // defect #831 removes.
    //
    // #839 round 8: the record's lifetime tracks the node's `renderer` Ref and is
    // INDEPENDENT of whether the node has content -- register from
    // GaussianSplatNodeRendererHelper::ensure_renderer() (bind), unregister ONLY
    // from GaussianSplatNode3D::_unbind_renderer_binding_record() (unbind: Ref
    // dropped / left the tree / left the world). Do NOT call unregister from a
    // content path; `set_splat_asset(null)` on an in-tree node is not an unbind.
    // The full invariant, and why the unbind must be explicit rather than derived
    // from is_inside_tree(), is stated at `g_renderer_bound_nodes` in
    // gaussian_splat_node_helpers.cpp.
    static void register_renderer_bound_node(GaussianSplatRenderer *p_renderer, GaussianSplatNode3D *p_node);
    static void unregister_renderer_bound_node(GaussianSplatRenderer *p_renderer, GaussianSplatNode3D *p_node);

#ifdef TESTS_ENABLED
    // #1081: a work counter for the walks over a renderer's peer set (the
    // registration fan-out, the overlay-union collection and union, the HUD
    // election and fan-out). One step per peer entry visited or compared. The
    // regression test compares it across node counts, so the verdict does not
    // depend on wall-clock time on a contended runner. TESTS_ENABLED only:
    // absent from editor and export builds (see #725).
    static void count_peer_walk_step();
    static uint64_t get_peer_walk_steps();
#endif

private:
    GaussianSplatNode3D &owner;
};

#ifdef TESTS_ENABLED
#define GS_COUNT_PEER_WALK_STEP() GaussianSplatNodeDebugHelper::count_peer_walk_step()
#else
#define GS_COUNT_PEER_WALK_STEP() ((void)0)
#endif

class GaussianSplatNodeQualityHelper {
public:
    explicit GaussianSplatNodeQualityHelper(GaussianSplatNode3D &p_owner) : owner(p_owner) {}

    void apply_quality_preset();
    void fill_preset_config(int p_preset, Dictionary &config) const;
    void apply_quality_tier_limits(int &effective_max_splats, int &effective_max_gpu_mb,
            int &effective_target_gpu_mb, float &effective_load_ahead, float &effective_unload,
            int &effective_concurrent_loads, int &effective_stream_budget_ms) const;
    void update_quality_settings();
    void apply_quality_lod_config(float lod0_distance, float lod1_distance, float lod2_distance, float lod3_distance,
            float effective_distance, uint32_t max_budget, uint32_t min_budget, float importance_threshold, float size_cull_threshold,
            bool smooth_transitions, float transition_time, float target_fps, float quality_rate,
            bool temporal_coherence);
    void apply_streaming_config_values(int effective_max_gpu_mb, int effective_target_gpu_mb,
            float effective_distance, float effective_load_ahead, float effective_unload, int effective_concurrent_loads,
            bool predictive_loading, float prediction_time, int lod_level_count, float lod_distance_multiplier,
            bool adaptive_quality, int effective_stream_budget_ms, bool async_loading, bool compression);

private:
    GaussianSplatNode3D &owner;
};

class GaussianSplatNodeVisibilityHelper {
public:
    explicit GaussianSplatNodeVisibilityHelper(GaussianSplatNode3D &p_owner) : owner(p_owner) {}

    void clear_parent_visibility_tracking();
    void update_parent_visibility_tracking();
    void update_parent_visibility_state();
    void on_parent_visibility_changed_with_bool(bool p_visible);
    void on_parent_visibility_changed();

private:
    GaussianSplatNode3D &owner;
};

class GaussianSplatNodeRendererHelper {
public:
    explicit GaussianSplatNodeRendererHelper(GaussianSplatNode3D &p_owner) : owner(p_owner) {}

    bool can_apply_renderer_settings() const;
    void release_renderer_settings_ownership();
    void ensure_renderer();
    void apply_renderer_settings();
    void mark_render_state_dirty();
    void upload_asset_to_renderer();
    String get_not_drawn_reason() const; // Empty while nothing keeps the renderer from drawing the node.

private:
    uint64_t _settings_key(bool p_renderer_shared, bool p_painterly_shared) const; // Every value of the node that apply_renderer_settings() writes.

    GaussianSplatNode3D &owner;
    uint64_t settings_written = 0;
};

#endif // GAUSSIAN_SPLAT_NODE_HELPERS_H
