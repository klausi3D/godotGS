/**
 * @file gaussian_splat_node_3d.h
 * @brief Scene node for Gaussian Splatting visualization.
 *
 * This file defines GaussianSplatNode3D, the primary scene node for adding
 * Gaussian splat content to a Godot scene. It handles asset loading, viewport
 * management, quality settings, and integration with the rendering pipeline.
 */

#ifndef GAUSSIAN_SPLAT_NODE_3D_H
#define GAUSSIAN_SPLAT_NODE_3D_H

#include "scene/3d/node_3d.h"
#include "gaussian_splat_render_instance.h"
#include "../resources/gaussian_splat_region_override.h"
#include "../core/gaussian_splat_asset.h"
#include "../core/gaussian_splat_quality_config.h"
#include "../core/painterly_manager.h"
#include "../painterly/painterly_material.h"
#include "core/math/aabb.h"
#include "core/math/vector2i.h"
#include "core/object/object_id.h"
#include "core/string/node_path.h"
#include "core/templates/rid.h"
#include "core/variant/dictionary.h"
#include "core/variant/typed_array.h"
#include "core/variant/variant.h"
#include "gaussian_splat_node_helpers.h"


class Node;
class GaussianData;
class GaussianSplatRenderer;
class Camera3D;
class Control;
class CanvasLayer;
class Viewport;
class ViewportTexture;
class GaussianSplatDebugHUD;

/**
 * @class GaussianSplatNode3D
 * @brief 3D scene node for displaying Gaussian splat content.
 *
 * GaussianSplatNode3D is the main scene node for integrating Gaussian Splatting
 * into Godot projects. It provides:
 *
 * - **Asset Loading**: Load .ply or .spz content via GaussianSplatAsset resources
 * - **Quality Presets**: Performance, Balanced, Quality, and Custom modes
 * - **LOD Control**: Level-of-detail bias, max distance, and splat count limits
 * - **Painterly Effects**: Optional stylized brush-stroke rendering
 * - **Editor Integration**: Preview rendering, debug overlays, and drag-drop support
 *
 * ## Supported Formats
 *
 * - **PLY**: Standard Gaussian Splatting format (ASCII or binary)
 * - **SPZ**: Niantic compressed format (~10x smaller files)
 *
 * ## Basic Usage
 *
 * In the editor:
 * 1. Add a GaussianSplatNode3D to your scene
 * 2. Assign a "Splat Asset" resource or drag a .ply/.spz file onto the node
 * 3. Adjust quality preset and rendering options as needed
 *
 * From GDScript:
 * @code
 * var splat_node = GaussianSplatNode3D.new()
 * splat_node.splat_asset = load("res://my_scan.ply")
 * splat_node.quality_preset = GaussianSplatNode3D.QUALITY_BALANCED
 * add_child(splat_node)
 * @endcode
 *
 * @note Use `splat_asset` (imported or raw PLY/SPZ resource) or
 *       `set_splat_data()` (procedural) instead. This node and
 *       GaussianSplatWorld3D are the two canonical public scene surfaces for
 *       Gaussian splatting content.
 * @note This node participates in the shared scene renderer registry and does not
 *       own a dedicated GaussianSplatRenderer instance. It always registers as
 *       a resident instance submission; the project-wide streaming/route_policy
 *       applies to GaussianSplatWorld3D only.
 */
class GaussianSplatNode3D : public Node3D {
    GDCLASS(GaussianSplatNode3D, Node3D);
    Ref<GSRegionOverrideState> region_overrides;
    void _sync_region_overrides();
    bool _write_region_field(const StringName &p_region, const StringName &p_field, const Variant &p_value);
    Variant _read_whole_field(const StringName &p_field) const;

public:
    /**
     * @enum QualityPreset
     * @brief Predefined quality/performance tradeoff configurations.
     */
    enum QualityPreset {
        QUALITY_PERFORMANCE,
        QUALITY_BALANCED,
        QUALITY_QUALITY,
        QUALITY_CUSTOM      ///< Manual configuration of all quality settings.
    };

    /**
     * @enum ViewportUpdateMode
     * @brief Controls when the splat rendering is updated.
     */
    enum ViewportUpdateMode {
        UPDATE_MODE_ALWAYS,
        UPDATE_MODE_WHEN_VISIBLE,
        UPDATE_MODE_WHEN_PARENT_VISIBLE,
        UPDATE_MODE_MANUAL  ///< Only update when update_splats() is called.
    };

    /**
     * @enum DebugDrawMode
     * @brief Debug visualization modes for development.
     */
    enum DebugDrawMode {
        DEBUG_DRAW_OFF = 0,
        DEBUG_DRAW_WIREFRAME,
        DEBUG_DRAW_POINTS,
        DEBUG_DRAW_HEATMAP
    };

    /**
     * @enum AntialiasingCompensation
     * @brief How the asset was trained, which decides the Mip-Splatting opacity
     * compensation in binning (#1173).
     */
    enum AntialiasingCompensation {
        ANTIALIASING_COMPENSATION_AUTO = 0, ///< On for recorded antialiased training (SPZ flag), else the project mode.
        ANTIALIASING_COMPENSATION_OFF,      ///< Never compensated.
        ANTIALIASING_COMPENSATION_ON        ///< Always compensated.
    };

private:
    // These helper classes are value-member subsystems that decompose this node's
    // implementation across multiple files (gaussian_splat_node_helpers.cpp). They
    // access 50+ private fields and methods as part of the node's own logic. Exposing
    // all accessed state through public accessors would create a larger encapsulation
    // surface than friendship. Kept intentionally as tightly-coupled decomposition.
    friend class GaussianSplatNodeAssetHelper;
    friend class GaussianSplatNodeViewportHelper;
    friend class GaussianSplatNodeDebugHelper;
    friend class GaussianSplatNodeQualityHelper;
    friend class GaussianSplatNodeVisibilityHelper;
    friend class GaussianSplatNodeRendererHelper;

    // Asset management
    Ref<GaussianSplatAsset> splat_asset;
    Ref<GaussianSplatAsset> runtime_asset;
    bool asset_loading = false;

    // Quality settings
    QualityPreset quality_preset = QUALITY_BALANCED;
    float lod_bias = 1.0f;
    float max_render_distance = 1000.0f;
    int max_splat_count = 1000000;

    // Asset-level import settings (read from asset metadata)
    bool asset_lod_enabled = true;         // From import metadata "enable_lod"
    bool asset_optimize_for_gpu = true;    // From import metadata "optimize_for_gpu"

    GaussianSplatting::GaussianSplatLODConfig lod_config;
    GaussianSplatting::GaussianSplatStreamingConfig streaming_config;
    Dictionary effective_config_snapshot;

    // Painterly settings. PR-11b (OD-4a): kept and settable, but without effect; painterly is refused renderer-wide
    // (renderer/painterly_refusal.h). The node warns once itself, because a node on a shared renderer never passes
    // painterly on to it (#329 P2 gate) and the renderer's stats would not show the refusal.
    bool enable_painterly = false;
    bool painterly_refusal_warned = false;
    float edge_threshold = 0.1f;
    float stroke_opacity = 0.8f;
    float stroke_width = 1.0f;
    float color_variation = 0.05f; // Legacy serialized compatibility only (not an exposed node property).
    float temporal_blend = 0.9f;
    uint32_t painterly_seed = 1337;
    // #997/#851: the authored PainterlyMaterial. Without this slot Godot
    // silently discarded `painterly/material = SubResource(...)` at scene load
    // and every painterly frame fell back to the baseline raster
    // (render_pipeline_stages.cpp PAINTERLY_MATERIAL_UNAVAILABLE).
    Ref<PainterlyMaterial> painterly_material;
    // Push the material to the shared renderer only when the NODE changed it.
    //
    // apply_renderer_settings() runs every frame (update_splats() calls it
    // before the render_state_dirty check), so an unconditional push would make
    // the node overwrite the renderer's material on every frame -- with an
    // empty Ref for any node that never authored one. That would break
    // GaussianSplatRenderer.painterly_material, the script route that is the
    // only one that existed before `painterly/material` was bound: the renderer
    // would be cleared one frame after the script set it and painterly would
    // silently fall back to the baseline raster.
    //
    // Armed by set_painterly_material(), by acquiring a renderer reference, and
    // by the peer-set convergence hook when this node stops being a non-owner
    // peer; cleared the moment the push happens.
    bool painterly_material_push_pending = false;
    GaussianSplatting::PainterlyManager painterly_manager;

    // Rendering settings
    ViewportUpdateMode update_mode = UPDATE_MODE_WHEN_VISIBLE;
    bool cast_shadow = false;
    AntialiasingCompensation antialiasing_compensation = ANTIALIASING_COMPENSATION_AUTO;
    bool use_frustum_culling = true;
    bool use_occlusion_culling = true; // Legacy serialized compatibility only (not an exposed node property).
    float opacity = 1.0f;
    float effect_position_scale = 1.0f;
    float effect_opacity_scale = 1.0f;
    bool scene_effectors_enabled = true;
    uint32_t scene_effector_layer_mask = 1u;
    NodePath scene_effector_scope_root;
    uint32_t pick_layer = 1u;
    bool wind_override_enabled = false;
    bool wind_enabled = true;
    float wind_strength = 1.0f;
    Vector3 wind_direction = Vector3();
    float wind_frequency = 1.0f;

    // Color grading
    Ref<class ColorGradingResource> color_grading;
    // Tracks whether the cached color_grading has already been pushed to the
    // current renderer/data window while this node was active content. Cleared
    // when the node loses its data or renderer relationship; left intact across
    // detach/re-attach so passive tree transitions do not re-clobber peers on a
    // shared renderer. Detached or data-less edits can re-arm a pending replay by
    // setting this back to false.
    bool grading_pushed_for_current_data = false;
    // Tracks an explicit user grading edit (setter or resource "changed" signal)
    // that could not be pushed immediately because the node was detached or had
    // no local source data. Persists until the node next becomes active content
    // and the cached color_grading — including null — is delivered to the
    // renderer. Distinguishes user-explicit intent (which is allowed to push
    // null and override peers under last-writer-wins) from implicit init replay
    // (which must reject null to avoid wiping a peer that already pushed).
    bool grading_explicit_pending = false;

    // Performance monitoring
    uint32_t visible_splat_count = 0;
    uint32_t total_splat_count = 0;
    float last_update_time_ms = 0.0f;
    float gpu_memory_mb = 0.0f;
    uint64_t last_stats_inspector_refresh_usec = 0;

    // Bounds and visibility
    AABB local_aabb;
    AABB world_aabb;
    // Where the object is drawn. With physics interpolation SceneTreeFTI decides that once per frame, between two ticks;
    // without it, it follows get_global_transform(). Read it through _get_drawn_transform().
    Transform3D drawn_transform;
    bool drawn_with_interpolation = false; // Whether interpolation was on when drawn_transform was set.
    bool bounds_dirty = true;

    // Rendering resources
    GaussianSplatRenderInstance render_instance;
    static inline std::atomic<uint64_t> frustums_built{ 0 }; // get_global_stats() may read it from any thread.
    real_t deformation_scene_visibility_margin = 0.0;
    RID gaussian_base;
    // Cached on every register so NOTIFICATION_PREDELETE can call
    // GaussianSplatSceneDirector::try_prune_world_if_unused() without depending on
    // get_world_3d() (which can return null by the time PREDELETE fires after the
    // node has already exited its tree). PR 4 of #352 -- the F6 reload teardown
    // path. NOT teardown_world_for_scenario(): a per-node PREDELETE must not run a
    // scenario-wide teardown (see the NOTIFICATION_PREDELETE handler in the .cpp).
    RID last_known_scenario;
    bool visible_in_viewport = false;
    // One-route PR-4: visible_in_viewport is false because of the camera-frustum test alone (not distance, tree or
    // parent). The director keeps such a node's HLOD row so it can cast shadows from outside the camera's view.
    bool viewport_frustum_culled = false;
    bool parent_visible = true;
    Node *parent_visibility_target = nullptr;

    enum class ViewportTextureState {
        INACTIVE,
        WAITING_FOR_TEXTURE,
        READY
    };

    ObjectID cached_viewport_id = ObjectID();
    RID cached_viewport_render_target;
    RID cached_viewport_render_texture;
    Ref<ViewportTexture> cached_viewport_texture;
    Viewport *observed_viewport = nullptr;
    ViewportTextureState viewport_texture_state = ViewportTextureState::INACTIVE;
    Vector2i cached_viewport_size = Vector2i();
    // #1092: the viewport RID and visible size the cached render target was
    // acquired for. While both still match, the per-frame binding step reuses the
    // cached RIDs instead of re-querying the RenderingServer (a main/render-thread
    // sync per getter under thread_model=2).
    RID cached_viewport_rid;
    Vector2i cached_viewport_acquired_size = Vector2i();
#ifdef TESTS_ENABLED
    uint64_t viewport_render_target_query_count = 0;
#endif
    bool viewport_bootstrap_deferred = false;
    bool first_frame_render_deferred = false;
    bool viewport_texture_missing_reported = false;

    Ref<GaussianSplatRenderer> renderer;
    Ref<::GaussianData> renderer_data;
    bool render_state_dirty = true;
    // #1128 review: last can_bake_color_grading() value the inspector was notified of.
    bool bake_eligibility_last_notified = false;
    bool shared_renderer_multi_instance_state = false;

    // Editor state
    bool preview_enabled = true;
    bool show_bounds = false;
    bool show_statistics = false;
    bool show_tile_grid = false;
    bool show_density_heatmap = false;
    bool show_performance_hud = false;
    bool show_lod_spheres = true;
    bool show_timing_gizmo = false;
    float debug_overlay_opacity = 0.3f;
    // #1220: Off by default. Points drew up to 1000 AABB-scaled crosses over the
    // splats of every node in the editor. Saved scenes store only non-default
    // values, so a scene that relied on the old Points default now opens with Off.
    DebugDrawMode debug_draw_mode = DEBUG_DRAW_OFF;
    bool runtime_preview_enabled = false;
    bool show_residency_hud = false;
    int runtime_preview_restore_mode = DEBUG_DRAW_OFF;
    CanvasLayer *debug_hud_layer = nullptr;
    GaussianSplatDebugHUD *debug_hud_control = nullptr;

    GaussianSplatNodeAssetHelper asset_helper;
    GaussianSplatNodeViewportHelper viewport_helper;
    GaussianSplatNodeDebugHelper debug_helper;
    GaussianSplatNodeQualityHelper quality_helper;
    GaussianSplatNodeVisibilityHelper visibility_helper;
    GaussianSplatNodeRendererHelper renderer_helper;

    void _load_asset();
    void _update_asset();
    void _clear_asset();

    void _update_bounds();
    // What one pass over the nodes has worked out for all of them: the camera, its frustum and projection. Without one, a
    // call works it out for itself.
    struct FrameView;
    void _update_visibility(FrameView *p_view = nullptr);
    void _update_quality_settings();
    void _apply_painterly_settings();
    void _log_update_splats_call(int update_call_count, int asset_splat_count, int procedural_splat_count) const;
    bool _handle_empty_splat_frame(RenderingServer *rs, uint64_t start_time,
            int asset_splat_count, int procedural_splat_count);
    void _sync_renderer_splat_counts(int asset_splat_count, int procedural_splat_count);
    void _update_renderer_gpu_memory();
    void _update_viewport_render_state(RenderingServer *rs, int update_call_count, FrameView *p_view);
    void _apply_render_instance_state();
    void _finalize_update_splats(uint64_t start_time);
    bool _ensure_renderer_for_manual_data();
    bool _validate_splat_data_inputs(int splat_count,
            const PackedVector3Array &p_positions,
            const PackedColorArray &p_colors,
            const PackedVector3Array &p_scales,
            const PackedFloat32Array &p_opacities,
            const TypedArray<Quaternion> &p_rotations,
            const PackedFloat32Array &p_spherical_harmonics,
            const PackedInt32Array &p_palette_ids,
            const PackedInt32Array &p_painterly_flags,
            const PackedVector3Array &p_normals,
            const PackedVector2Array &p_brush_axes,
            const PackedFloat32Array &p_stroke_ages) const;
    void _reset_manual_splat_state();
    void _ensure_renderer_data_for_splats(int splat_count, const PackedVector3Array &p_positions);
    // #798: false means a splat_count-sized derived array could not be allocated; the
    // caller must NOT go on to publish/finalize the node.
    bool _apply_optional_splat_arrays(int splat_count,
            const PackedColorArray &p_colors,
            const PackedVector3Array &p_scales,
            const PackedFloat32Array &p_opacities,
            const TypedArray<Quaternion> &p_rotations,
            const PackedFloat32Array &p_spherical_harmonics,
            const PackedInt32Array &p_palette_ids,
            const PackedInt32Array &p_painterly_flags,
            const PackedVector3Array &p_normals,
            const PackedVector2Array &p_brush_axes,
            const PackedFloat32Array &p_stroke_ages);
    void _populate_runtime_asset_from_renderer_data();
    void _compute_manual_splat_bounds(int splat_count,
            const PackedVector3Array &p_positions,
            const PackedVector3Array &p_scales);
    void _finalize_manual_splat_setup(int splat_count);
    void _apply_quality_tier_limits(int &effective_max_splats, int &effective_max_gpu_mb,
            int &effective_target_gpu_mb, float &effective_load_ahead, float &effective_unload,
            int &effective_concurrent_loads, int &effective_stream_budget_ms) const;
    void _apply_quality_lod_config(float lod0_distance, float lod1_distance, float lod2_distance, float lod3_distance,
            float effective_distance, uint32_t max_budget, uint32_t min_budget, float importance_threshold, float size_cull_threshold,
            bool smooth_transitions, float transition_time, float target_fps, float quality_rate,
            bool temporal_coherence);
    void _apply_streaming_config_values(int effective_max_gpu_mb, int effective_target_gpu_mb,
            float effective_distance, float effective_load_ahead, float effective_unload, int effective_concurrent_loads,
            bool predictive_loading, float prediction_time, int lod_level_count, float lod_distance_multiplier,
            bool adaptive_quality, int effective_stream_budget_ms, bool async_loading, bool compression);
    void _fill_preset_config(QualityPreset p_preset, Dictionary &config) const;
    void _ensure_debug_hud_control();
    void _destroy_debug_hud_control();
    void _update_debug_hud_visibility();

    void _ensure_renderer();
    void _apply_renderer_settings();
    void _update_render_instance(FrameView *p_view = nullptr);
    void _update_deformation_visibility_margin(FrameView *p_view = nullptr);
    void _on_frame_pre_draw_without_manager() { _update_deformation_visibility_margin(); }
    void _update_splats(FrameView *p_view);
    void _process_gaussian_render(FrameView *p_view);
    void _upload_asset_to_renderer();
    void _mark_render_state_dirty();
    void _register_shared_renderer();
    void _unregister_shared_renderer();
    // #839 round 8: DROP the renderer BINDING record. Deliberately NOT part of
    // `_unregister_shared_renderer()`, which removes the director's CONTENT
    // record and is reached from content-lifecycle paths (clear_asset,
    // upload_asset_to_renderer with nothing to upload) where this node keeps its
    // `renderer` Ref and stays in the tree and the world. The binding record's
    // lifetime tracks that Ref, not the content -- see the invariant stated at
    // `g_renderer_bound_nodes` in gaussian_splat_node_helpers.cpp. Call this only
    // where the node genuinely stops being bound: EXIT_TREE, EXIT_WORLD,
    // PREDELETE (before `renderer.unref()`, while the Ref still names the
    // renderer to forget).
    void _unbind_renderer_binding_record();
    // #329: P2 shared-renderer convergence. `_converge_shared_renderer_state` is
    // edge-triggered on this node; `_notify_renderer_peers_shared_state_changed`
    // fans it out to the other nodes sharing `p_renderer`, which is the direction
    // the P1 lease blocks.
    void _converge_shared_renderer_state();
    void _notify_renderer_peers_shared_state_changed(const Ref<GaussianSplatRenderer> &p_renderer);
    // #839 round 2: single entry point for "the set of nodes bound to
    // p_renderer just changed". The debug-overlay union is a function of that
    // set, so it must be recomputed on EVERY peer-set change, not only when the
    // set crosses the 1<->2 shared/not-shared boundary that
    // `_converge_shared_renderer_state` is edge-triggered on. `p_include_self`
    // is false when this node is the one leaving.
    void _on_renderer_peer_set_changed(const Ref<GaussianSplatRenderer> &p_renderer, bool p_include_self);
    // Recompute this node's contribution to the renderer-wide overlay union and
    // reconcile its own HUD control against the result.
    void _reconcile_debug_overlay_state();
    // Fan HUD-control reconciliation out to every node bound to this node's
    // renderer, including this one. The overlay flags are renderer-wide but the
    // control is drawn only by the settings-owner lease holder, so a peer that
    // changes a HUD flag must notify the holder.
    void _notify_renderer_peers_debug_hud_dirty();

public:
    // #839 round 3, thread C: renderer-addressed HUD reconciliation. Public and
    // static because it is installed as
    // GaussianSplatSceneDirector::set_renderer_debug_hud_sources_changed_callback()
    // from register_types.cpp -- the renderer layer cannot call into nodes/
    // directly, and the trigger (a write on GaussianSplatRenderer) has no node.
    static void _notify_debug_hud_dirty_for_renderer(GaussianSplatRenderer *p_renderer);

private:
    void _update_shared_transform();
    bool _resolve_is_2d_mode() const;
    bool _resolve_antialiasing_compensation() const;
    uint32_t _get_instance_flags() const;
    float _get_instance_wind_intensity() const;
    uint32_t _get_instance_wind_mode() const;
    Vector3 _get_instance_wind_direction() const;
    float _get_instance_wind_frequency() const;
    Node *_resolve_scene_effector_scope_root() const;
    void _register_instance_in_director();
    void _unregister_instance_in_director();
    void _update_instance_transform_in_director();
    void _update_instance_params_in_director();
    void _notification_enter_tree();
    void _notification_enter_world();
    void _notification_exit_tree();
    void _notification_process();

    void _ensure_gaussian_base();
    void _release_gaussian_base();
    void _sync_gaussian_storage();
    void _set_instance_base(const RID &p_base);
    void _update_cached_render_target(Viewport *p_viewport);
    Viewport *_find_editor_scene_viewport() const;
    bool _acquire_viewport_render_target(Viewport *p_viewport);
    void _connect_viewport_observers(Viewport *p_viewport);
    void _disconnect_viewport_observers();
    void _ensure_viewport_texture_binding(Viewport *p_viewport);
    void _queue_viewport_bootstrap();
    void _deferred_viewport_bootstrap();
    void _queue_first_frame_render();
    void _dispatch_first_frame_render();
    void _on_viewport_texture_ready();
    void _on_viewport_size_changed();
    void _on_observed_viewport_exited();

    void _on_asset_changed();
    void _on_color_grading_changed();
    bool _has_local_source_data() const;
    // #1105: true for a splat_asset node with no set_splat_data() payload to bake.
    bool _is_bake_unsupported_asset_node() const;
    void _notify_if_bake_eligibility_changed();
    bool _can_push_color_grading_to_renderer() const;
    bool _push_color_grading_to_renderer(bool p_allow_null, bool p_force_refresh = false);

    // Push the cached color_grading to the renderer if it has not been
    // pushed yet for the current renderer/data window AND the node is active
    // content. The replay path covers async asset load, procedural data
    // setup, and deferred sync after detached edits. Skipping when the flag
    // is already true prevents hot-reload / reimport from re-pushing this
    // node's grading and clobbering a peer on a shared renderer.
    void _replay_color_grading_if_pending();
    void _on_transform_changed();
    Transform3D _get_drawn_transform() const;
    void _push_drawn_transform(const Transform3D &p_transform);
    void _update_parent_visibility_tracking();
    void _clear_parent_visibility_tracking();
    void _update_parent_visibility_state();
    void _on_parent_visibility_changed();
    void _on_parent_visibility_changed_with_bool(bool p_visible);

    // Quality preset configurations
    void _apply_quality_preset();
    Dictionary _get_preset_config(QualityPreset p_preset) const;

protected:
    static void _bind_methods();
    void _notification(int p_what);

    bool _set(const StringName &p_name, const Variant &p_value);
    bool _get(const StringName &p_name, Variant &r_ret) const;
    void _get_property_list(List<PropertyInfo> *p_list) const;

    void _validate_property(PropertyInfo &p_property) const;
    virtual void fti_update_servers_xform() override;
    bool _property_can_revert(const StringName &p_name) const;
    bool _property_get_revert(const StringName &p_name, Variant &r_property) const;

public:
    GaussianSplatNode3D();
    ~GaussianSplatNode3D();

    /// @name Asset Management
    /// @{

    /** @brief Sets a GaussianSplatAsset resource to display. */
    void set_splat_asset(const Ref<GaussianSplatAsset> &p_asset);
    Ref<GaussianSplatAsset> get_splat_asset() const { return splat_asset; }
    String get_asset_origin_label() const;
    /**
     * @brief This node's admission on the HLOD route in the last main view: empty when it was drawn (or was not
     * visible), otherwise the refusal reason ("hlod_instance_reserve_exceeds_object_share": its reserve did not fit
     * the objects' share of the view caps; it was not drawn at all). Internal C++ query, deliberately not bound.
     */
    String get_hlod_instance_refusal_reason() const;

    /** @brief Forces a reload of the current bound asset from its source path. */
    void reload_asset();

    /** @brief Returns true if an asset is currently being loaded asynchronously. */
    bool is_asset_loading() const { return asset_loading; }

    /**
     * @brief Sets splat data directly from arrays (procedural generation).
     * @param p_positions Array of 3D positions for each splat.
     * @param p_colors Optional array of RGBA colors.
     * @param p_scales Optional array of per-axis scales.
     * @param p_opacities Optional array of opacity values.
     * @param p_rotations Optional array of rotation quaternions.
     * @param p_spherical_harmonics Optional packed SH coefficients.
     * @param p_palette_ids Optional palette indices for painterly rendering.
     * @param p_painterly_flags Optional painterly flag bitfields.
     * @param p_normals Optional per-splat surface normals (shading normals).
     * @param p_brush_axes Optional brush axis vectors.
     * @param p_stroke_ages Optional stroke age values.
     * @param p_is_2d_mode Sets the metadata-only 2D (surfel) flag; it does not change
     *        rendering and warns once when true (#1185).
     */
    void set_splat_data(const PackedVector3Array &p_positions,
            const PackedColorArray &p_colors = PackedColorArray(),
            const PackedVector3Array &p_scales = PackedVector3Array(),
            const PackedFloat32Array &p_opacities = PackedFloat32Array(),
            const TypedArray<Quaternion> &p_rotations = TypedArray<Quaternion>(),
            const PackedFloat32Array &p_spherical_harmonics = PackedFloat32Array(),
            const PackedInt32Array &p_palette_ids = PackedInt32Array(),
            const PackedInt32Array &p_painterly_flags = PackedInt32Array(),
            const PackedVector3Array &p_normals = PackedVector3Array(),
            const PackedVector2Array &p_brush_axes = PackedVector2Array(),
            const PackedFloat32Array &p_stroke_ages = PackedFloat32Array(),
            bool p_is_2d_mode = false);

    /// @}

    /// @name Quality Settings
    /// @{

    /**
     * @brief Applies a quality preset configuration.
     * @param p_preset One of QUALITY_PERFORMANCE, QUALITY_BALANCED, QUALITY_QUALITY, or QUALITY_CUSTOM.
     */
    void set_quality_preset(QualityPreset p_preset);
    QualityPreset get_quality_preset() const { return quality_preset; }

    /** @brief Returns the current LOD configuration. */
    const GaussianSplatting::GaussianSplatLODConfig &get_lod_config() const { return lod_config; }

    /** @brief Returns the current streaming configuration. */
    const GaussianSplatting::GaussianSplatStreamingConfig &get_streaming_config() const { return streaming_config; }

    /** @brief Returns the latest read-only effective configuration snapshot. */
    Dictionary get_effective_config_snapshot() const;

    /** @brief Sets LOD bias (higher values keep more detail at distance). */
    void set_lod_bias(float p_bias);
    float get_lod_bias() const { return lod_bias; }

    /** @brief Sets maximum render distance in world units. */
    void set_max_render_distance(float p_distance);
    float get_max_render_distance() const { return max_render_distance; }

    /** @brief Sets maximum number of splats to render per frame. */
    void set_max_splat_count(int p_count);
    int get_max_splat_count() const { return max_splat_count; }

    /// @}

    /// @name Painterly Settings
    /// @brief Controls for stylized brush-stroke rendering.
    /// @{

    /**
     * @brief Enables or disables painterly rendering effects.
     * @param p_enabled When true, applies stylized brush-stroke rendering.
     */
    void set_enable_painterly(bool p_enabled);

    /** @brief Returns true if painterly rendering is enabled. */
    bool is_painterly_enabled() const { return enable_painterly; }

    /**
     * @brief Sets the edge detection threshold for painterly outlines.
     * @param p_threshold Threshold in [0, 1]; lower values detect more edges.
     */
    void set_edge_threshold(float p_threshold);

    /** @brief Returns the painterly edge threshold. */
    float get_edge_threshold() const { return edge_threshold; }

    /**
     * @brief Sets the opacity of painterly brush strokes.
     * @param p_opacity Opacity in [0, 1].
     */
    void set_stroke_opacity(float p_opacity);

    /** @brief Returns the stroke opacity. */
    float get_stroke_opacity() const { return stroke_opacity; }

    /**
     * @brief Sets the width of painterly brush strokes.
     * @param p_width Stroke width in pixels.
     */
    void set_stroke_width(float p_width);

    /** @brief Returns the stroke width. */
    float get_stroke_width() const { return stroke_width; }

    /** @brief Legacy compatibility setter retained for serialized scenes/scripts. Not exposed as a node property. */
    void set_color_variation(float p_variation);
    float get_color_variation() const { return color_variation; }

    /**
     * @brief Sets the temporal blend factor for painterly stability.
     * @param p_blend Blend factor in [0, 1]; higher values reduce flickering.
     */
    void set_temporal_blend(float p_blend);

    /** @brief Returns the temporal blend factor. */
    float get_temporal_blend() const { return temporal_blend; }

    /**
     * @brief Sets the random seed for painterly noise patterns.
     * @param p_seed Random seed value.
     */
    void set_painterly_seed(uint32_t p_seed);

    /** @brief Returns the painterly seed. */
    uint32_t get_painterly_seed() const { return painterly_seed; }

    /**
     * @brief Sets the PainterlyMaterial this node renders with.
     *
     * The painterly raster path is renderer-wide, so the material is pushed to
     * the shared GaussianSplatRenderer and, exactly like the other painterly
     * controls, is refused while the renderer is shared with other content.
     * A painterly frame without a valid material falls back to the baseline
     * raster (RenderFallbackReason::PAINTERLY_MATERIAL_UNAVAILABLE), so this is
     * a required input for painterly, not an optional decoration.
     *
     * @param p_material The material, or an empty Ref to clear it.
     */
    void set_painterly_material(const Ref<PainterlyMaterial> &p_material);

    /** @brief Returns the node's authored PainterlyMaterial. */
    Ref<PainterlyMaterial> get_painterly_material() const { return painterly_material; }

    /// @}

    /// @name Rendering Settings
    /// @{

    /**
     * @brief Sets when the splat rendering is updated.
     * @param p_mode One of UPDATE_MODE_ALWAYS, UPDATE_MODE_WHEN_VISIBLE, etc.
     */
    void set_update_mode(ViewportUpdateMode p_mode);

    /** @brief Returns the current update mode. */
    ViewportUpdateMode get_update_mode() const { return update_mode; }

    /**
     * @brief Enables or disables shadow casting.
     * @param p_enabled When true, splats cast shadows (if supported).
     */
    void set_cast_shadow(bool p_enabled);

    /** @brief Returns true if shadow casting is enabled. */
    bool get_cast_shadow() const { return cast_shadow; }

    /**
     * @brief Sets whether this scan's opacity is compensated for the low-pass
     * (#1173, #1737). Auto compensates an asset recorded as trained with
     * antialiasing, else it follows
     * `rendering/gaussian_splatting/rasterization/antialiasing_compensation`.
     */
    void set_antialiasing_compensation(AntialiasingCompensation p_mode);

    /** @brief Returns the antialiasing-compensation mode. */
    AntialiasingCompensation get_antialiasing_compensation() const { return antialiasing_compensation; }

    /**
     * @brief Enables or disables frustum culling.
     * @param p_enabled When true, splats outside the view frustum are culled.
     */
    void set_use_frustum_culling(bool p_enabled);

    /** @brief Returns true if frustum culling is enabled. */
    bool is_frustum_culling_enabled() const { return use_frustum_culling; }

    /** @brief Legacy compatibility setter retained for serialized scenes/scripts. Not exposed as a node property. */
    void set_use_occlusion_culling(bool p_enabled);
    bool is_occlusion_culling_enabled() const { return use_occlusion_culling; }

    /** @brief Sets the per-instance opacity multiplier for this node. */
    int get_region_id(const StringName &p_name) const;
    PackedStringArray get_region_names() const;
    void set_region_override(int p_region, const Ref<GaussianSplatRegionOverride> &p_override);
    void clear_region_override(int p_region);
    void clear_all_region_overrides();
    void set_tint(const Color &p_color, float p_strength);
    void set_emissive(const Color &p_color);
    void set_hidden(bool p_hidden);
    // The same values as single properties. Named regions follow as regions/<name>/<field> through _set()/_get().
    void set_tint_color(const Color &p_color);
    Color get_tint_color() const;
    void set_tint_strength(float p_strength);
    float get_tint_strength() const;
    Color get_emissive() const;
    bool is_hidden() const;
#ifdef TESTS_ENABLED
    Ref<GSRegionOverrideState> test_region_overrides() const { return region_overrides; }
#endif

    void set_opacity(float p_opacity);
    float get_opacity() const { return opacity; }

    /** @brief Scales sphere-driven position deformation for this node. */
    void set_effect_position_scale(float p_scale);
    float get_effect_position_scale() const { return effect_position_scale; }

    /** @brief Scales sphere-driven opacity modulation for this node. */
    void set_effect_opacity_scale(float p_scale);
    float get_effect_opacity_scale() const { return effect_opacity_scale; }

    /** @brief Enables participation in scene-registered sphere effectors. */
    void set_scene_effectors_enabled(bool p_enabled);
    bool is_scene_effectors_enabled() const { return scene_effectors_enabled; }

    /** @brief Bitmask used to match this node against scene sphere effector masks. */
    void set_scene_effector_layer_mask(uint32_t p_mask);
    uint32_t get_scene_effector_layer_mask() const { return scene_effector_layer_mask; }

    /** @brief Optional root node used to constrain matching to effectors scoped to the same subtree. */
    void set_scene_effector_scope_root(const NodePath &p_scope_root);
    NodePath get_scene_effector_scope_root() const { return scene_effector_scope_root; }

    /** @brief Layers on which GaussianSplatSceneDirector::intersect_ray() finds this node. The query reads it live. */
    void set_pick_layer(uint32_t p_layer) { pick_layer = p_layer; }
    uint32_t get_pick_layer() const { return pick_layer; }

    /** @brief Returns the number of currently matched scene effectors for this node. */
    uint32_t get_last_matched_scene_effector_count() const;

    /** @brief Returns detailed runtime scene-effector matching/debug state for this node. */
    Dictionary get_scene_effector_debug_state() const;

    /** @brief Returns true when at least one matched scene effector currently contributes position deformation. */
    bool is_scene_effector_position_active() const;

    /** @brief Returns true when at least one matched scene effector currently contributes opacity modulation. */
    bool is_scene_effector_opacity_active() const;

    /** @brief Enables per-instance wind overrides for this node. */
    void set_wind_override_enabled(bool p_enabled);
    bool is_wind_override_enabled() const { return wind_override_enabled; }

    /** @brief Overrides global wind enable state for this instance when wind override is enabled. */
    void set_wind_enabled(bool p_enabled);
    bool is_wind_enabled() const { return wind_enabled; }

    /** @brief Scales wind displacement for this instance when wind override is enabled. */
    void set_wind_strength(float p_strength);
    float get_wind_strength() const { return wind_strength; }

    /** @brief Overrides global wind direction for this instance when non-zero and wind override is enabled. */
    void set_wind_direction(const Vector3 &p_direction);
    Vector3 get_wind_direction() const { return wind_direction; }

    /** @brief Scales global wind frequency for this instance when wind override is enabled. */
    void set_wind_frequency(float p_frequency);
    float get_wind_frequency() const { return wind_frequency; }

    /** @brief Sets color grading resource for real-time or baked color adjustments. */
    void set_color_grading(const Ref<class ColorGradingResource> &p_grading);
    Ref<class ColorGradingResource> get_color_grading() const { return color_grading; }

    /**
     * @brief Bakes the current color grading into the splat data.
     * @return OK on success, error code on failure.
     *
     * This permanently applies color grading to the base colors (SH DC coefficients).
     * The original colors are backed up and can be restored via restore_color_grading().
     * Baked color grading has zero runtime cost.
     *
     * Only data supplied through set_splat_data() can be baked. A node that renders a
     * splat_asset returns ERR_UNAVAILABLE (#1105): its live color grading already applies
     * per instance, and the asset is shared and must not be rewritten.
     */
    Error bake_color_grading();

    /**
     * @brief Bakes a provided color grading snapshot into the splat data.
     * @param p_grading_snapshot Color grading parameters captured at action creation time.
     * @return OK on success, ERR_UNAVAILABLE on a splat_asset node (#1105), other error code on failure.
     */
    Error bake_color_grading_snapshot(const Ref<class ColorGradingResource> &p_grading_snapshot);

    /**
     * @brief Restores original colors before any color grading was baked.
     *
     * This reverts all splat colors to their state before the first bake_color_grading() call.
     * Does nothing (and returns OK) if no baking has been applied.
     * @return OK, ERR_UNAVAILABLE on a splat_asset node (#1105), ERR_UNCONFIGURED with no data,
     *         or ERR_INVALID_DATA when set_splat_data() replaced the data since the bake (nothing
     *         restored; grading stays disabled).
     */
    Error restore_color_grading();

    /** @brief Returns true if color grading has been baked into the splat data. */
    bool is_color_grading_baked() const;

    /**
     * @brief Returns true if this node holds its own bakeable data (set_splat_data()).
     *
     * False for a node that renders a splat_asset (#1105) and for a node with no data.
     * The inspector gates its Bake/Restore section on this, not on the shared renderer's
     * data, which can belong to a peer node.
     */
    bool can_bake_color_grading() const;

    /**
     * @brief Returns a copy of the grade that is currently baked into the data, or null.
     *
     * The copy carries the grade's state at bake time, including enabled = true, although
     * the bake disables the node's own resource. The inspector's Restore action uses it as
     * the undo snapshot, so Undo re-bakes the grade that was actually applied.
     */
    Ref<class ColorGradingResource> get_baked_color_grading() const;

    /// @}

    /// @name Performance Monitoring
    /// @{

    /** @brief Returns the number of splats visible after culling. */
    uint32_t get_visible_splat_count() const { return visible_splat_count; }

    /** @brief Returns the total number of splats in the loaded asset. */
    uint32_t get_total_splat_count() const { return total_splat_count; }

    /** @brief Returns the last frame's update time in milliseconds. */
    float get_last_update_time_ms() const { return last_update_time_ms; }

    /** @brief Returns estimated GPU memory usage in megabytes. */
    float get_gpu_memory_mb() const { return gpu_memory_mb; }

    /**
     * @brief Returns comprehensive statistics as a Dictionary.
     * @return Dictionary containing:
     *   - "visible_splats", "total_splats" - Splat counts
     *   - "update_time_ms", "gpu_memory_mb" - Performance metrics
     *   - "bounds" - AABB of the splat data
     *   - "debug_draw_mode", "show_lod_spheres", "show_timing_gizmo", "preview_enabled" - Debug state
     *   - Additional renderer statistics from get_render_stats()
     */
    Dictionary get_statistics() const;

    /// @}

    /// @name Bounds
    /// @{

    /** @brief Returns the axis-aligned bounding box in local space. */
    AABB get_aabb() const;

    /// @}

    /// @name Editor Helpers
    /// @{

    /**
     * @brief Enables or disables editor preview rendering.
     * @param p_enabled When true, renders splats in the editor viewport.
     */
    void set_preview_enabled(bool p_enabled);

    /** @brief Returns true if editor preview is enabled. */
    bool is_preview_enabled() const { return preview_enabled; }

    /**
     * @brief Shows or hides the bounding box visualization.
     * @param p_show When true, draws the AABB in the editor.
     */
    void set_show_bounds(bool p_show);

    /** @brief Returns true if bounds are being shown. */
    bool is_showing_bounds() const { return show_bounds; }

    /**
     * @brief Shows or hides performance statistics overlay.
     * @param p_show When true, displays stats in the editor.
     */
    void set_show_statistics(bool p_show);

    /** @brief Returns true if statistics are being shown. */
    bool is_showing_statistics() const { return show_statistics; }

    /// @}

    /// @name Debug Overlays
    /// @{

    /**
     * @brief Shows or hides the tile grid debug overlay.
     * @param p_show When true, renders tile boundaries.
     */
    void set_show_tile_grid(bool p_show);

    /** @brief Returns true if the tile grid is being shown. */
    bool is_showing_tile_grid() const { return show_tile_grid; }

    /**
     * @brief Shows or hides the density heatmap overlay.
     * @param p_show When true, renders splat density per tile.
     */
    void set_show_density_heatmap(bool p_show);

    /** @brief Returns true if the density heatmap is being shown. */
    bool is_showing_density_heatmap() const { return show_density_heatmap; }

    /**
     * @brief Shows or hides the internal Route & residency HUD (no timings; #1084).
     * @param p_show When true, displays frame time and splat count.
     */
    void set_show_performance_hud(bool p_show);

    /** @brief Returns true if the Route & residency HUD is requested. */
    bool is_showing_performance_hud() const { return show_performance_hud; }

    /**
     * @brief Shows or hides LOD sphere visualization.
     * @param p_show When true, renders LOD distance spheres.
     */
    void set_show_lod_spheres(bool p_show);

    /** @brief Returns true if LOD spheres are being shown. */
    bool is_showing_lod_spheres() const { return show_lod_spheres; }

    /**
     * @brief Shows or hides the editor timing gizmo (update/render/sort bars).
     * @param p_show When true, renders performance metrics.
     */
    void set_show_timing_gizmo(bool p_show);

    /** @brief Returns true if the editor timing gizmo is drawn. */
    bool is_showing_timing_gizmo() const { return show_timing_gizmo; }

    /**
     * @brief Sets the opacity of debug overlays (tile grid, heatmap).
     * @param p_opacity Blend opacity (0.0-1.0). Default is 0.3.
     */
    void set_debug_overlay_opacity(float p_opacity);

    /** @brief Returns the current debug overlay opacity. */
    float get_debug_overlay_opacity() const { return debug_overlay_opacity; }

    /**
     * @brief Sets the debug visualization mode.
     * @param p_mode One of DEBUG_DRAW_OFF, DEBUG_DRAW_WIREFRAME, etc.
     */
    void set_debug_draw_mode(DebugDrawMode p_mode);

    /** @brief Returns the current debug draw mode. */
    DebugDrawMode get_debug_draw_mode() const { return debug_draw_mode; }

    /**
     * @brief Enables or disables runtime preview (in-game debug).
     * @param p_enabled When true, allows debug visualization at runtime.
     */
    void set_runtime_preview_enabled(bool p_enabled);

    /** @brief Returns true if runtime preview is enabled. */
    bool is_runtime_preview_enabled() const { return runtime_preview_enabled; }

    /**
     * @brief Shows or hides the memory residency HUD.
     * @param p_show When true, displays GPU memory residency info.
     */
    void set_show_residency_hud(bool p_show);

    /** @brief Returns true if the residency HUD is being shown. */
    bool is_showing_residency_hud() const { return show_residency_hud; }

    /// @}

    /// @name Renderer Access
    /// @{

    /**
     * @brief Returns the shared GaussianSplatRenderer for this World3D.
     * @return Reference to the renderer, or an invalid reference if not initialized.
     */
    Ref<GaussianSplatRenderer> get_renderer();

    /**
     * @brief The renderer this node already holds, without creating one.
     *
     * get_renderer() calls _ensure_renderer(); an observer such as
     * GaussianSplatPerformanceOverlay must not bring renderers into existence
     * just by looking for one (#1084). C++ only, not bound.
     */
    Ref<GaussianSplatRenderer> get_existing_renderer() const;

    /// @}

    /// @name Manual Update
    /// @{

    /** @brief Triggers a splat update (use with UPDATE_MODE_MANUAL). */
    void update_splats();

    /** @brief Forces a complete re-render regardless of update mode. */
    void force_update();

    /** @brief Internal method to process Gaussian rendering for the current frame. */
    void process_gaussian_render();

    enum FramePass {
        FRAME_PASS_PRE_DRAW, // Bounds and visibility for the frame that is about to be drawn.
        FRAME_PASS_UPDATE, // process_gaussian_render().
    };
    // Runs one pass over the nodes. GaussianSplatManager calls it once per frame and pass. IDs without a node are returned.
    static void run_frame_pass(FramePass p_pass, const LocalVector<ObjectID> &p_nodes, LocalVector<ObjectID> &r_stale);
    // Work since the start, for tests and diagnostics: it does not depend on the machine.
    static uint64_t get_frustums_built() { return frustums_built.load(std::memory_order_relaxed); }

    /// @}

    /// @name Utility
    /// @{

    PackedStringArray get_configuration_warnings() const override;

    /// @}

#ifdef TOOLS_ENABLED
    // Editor-specific functionality
    bool _can_drop_data_fw(const Point2 &p_point, const Variant &p_data, Control *p_from) const;
    void _drop_data_fw(const Point2 &p_point, const Variant &p_data, Control *p_from);
#endif

#ifdef TESTS_ENABLED
    // Test-only (#1092). The headless test RenderingServer uses the dummy
    // rasterizer, whose render targets are always RID(), so the READY state a real
    // renderer reaches after its first frame is seeded through the same commit
    // path a successful query takes.
    void test_update_viewport_render_target();
    void test_mark_viewport_render_target_acquired(const RID &p_render_target, const RID &p_render_texture);
    bool test_is_viewport_render_target_ready() const;
    uint64_t test_get_viewport_render_target_query_count() const { return viewport_render_target_query_count; }
    bool test_resolve_antialiasing_compensation() const { return _resolve_antialiasing_compensation(); }
#endif
};

VARIANT_ENUM_CAST(GaussianSplatNode3D::QualityPreset);
VARIANT_ENUM_CAST(GaussianSplatNode3D::ViewportUpdateMode);
VARIANT_ENUM_CAST(GaussianSplatNode3D::DebugDrawMode);
VARIANT_ENUM_CAST(GaussianSplatNode3D::AntialiasingCompensation);

#endif // GAUSSIAN_SPLAT_NODE_3D_H
