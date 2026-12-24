#ifndef GAUSSIAN_EDITOR_PLUGIN_H
#define GAUSSIAN_EDITOR_PLUGIN_H

#ifdef TOOLS_ENABLED

#include "editor/plugins/editor_plugin.h"
#include "editor/scene/3d/node_3d_editor_gizmos.h"
#include "editor/gui/editor_file_dialog.h"
#include "editor/file_system/editor_file_system.h"
#include "core/io/resource_loader.h"
#include "core/templates/hash_map.h"
#include "core/templates/vector.h"
#include "../renderer/gaussian_splat_renderer.h"
#include "../core/gaussian_splat_asset.h"
#include "../nodes/gaussian_splat_node_3d.h"
#include "gaussian_splat_gizmo_plugin.h"
#include "gaussian_import_dialog.h"
#include "gaussian_editor_integration.h"
#include "gaussian_inspector_plugins.h"
#include "gaussian_world_export_plugin.h"
#include "gaussian_world_transform_plugin.h"
#include "gaussian_world_file_plugin.h"

class Label;
class GaussianSplatNode3D;
class GaussianThumbnailGenerator;
class GaussianSplatAssetPreviewGenerator;
class GaussianImportSettingsDialog;
class SceneTreeTimer;

// Custom editor plugin for Gaussian Splatting
class GaussianEditorPlugin : public EditorPlugin {
    GDCLASS(GaussianEditorPlugin, EditorPlugin);

private:
    EditorFileDialog *import_dialog = nullptr;
    GaussianImportDialog *import_settings_dialog = nullptr;
    GaussianImportSettingsDialog *gaussian_import_settings_dialog = nullptr;

    // Current selection
    Ref<GaussianSplatRenderer> current_renderer;
    // The selected node is dereferenced from deferred/async contexts (the
    // hot-reload timer callback, _import_from_path()), so it is tracked by
    // ObjectID and resolved via ObjectDB::get_instance() at each use — the
    // same pattern as the inspector plugins and the hot-reload node lists
    // (HotReloadWatch::node_ids) below — instead of a raw pointer that could
    // dangle if the node is freed between edit() and a later deferred call.
    ObjectID current_node_id;
    Ref<GaussianSplatAsset> active_asset;
    String current_source_path;
    Dictionary last_import_options;

    // Gizmo plugin for 3D visualization
    Ref<GaussianSplatGizmoPlugin> gizmo_plugin;

    Ref<GaussianDataInspectorPlugin> data_inspector_plugin;
    Ref<GaussianRendererInspectorPlugin> renderer_inspector_plugin;
    Ref<GaussianSplatNodeInspectorPlugin> node_inspector_plugin;
    Ref<GaussianAssetInspectorPlugin> asset_inspector_plugin;
    Ref<GaussianWorldExportPlugin> world_export_plugin;
    Ref<GaussianWorldTransformInspectorPlugin> world_transform_plugin;
    Ref<GaussianWorldFileInspectorPlugin> world_file_plugin;
    Ref<GaussianEditorIntegration> editor_integration;
    Ref<GaussianThumbnailGenerator> runtime_thumbnail_generator;
    Ref<GaussianSplatAssetPreviewGenerator> resource_preview_generator;

    struct HotReloadWatch {
        uint64_t last_modified = 0;
        Dictionary import_options;
        Vector<ObjectID> node_ids;
    };

    HashMap<String, HotReloadWatch> hot_reload_watches;
    Ref<SceneTreeTimer> hot_reload_timer;
    bool hot_reload_processing = false;

    struct InspectorStatsBinding {
        ObjectID node_id = ObjectID();
        Label *label = nullptr;
    };

    Vector<InspectorStatsBinding> inspector_stats_bindings;
    int inspector_stats_frame_accumulator = 0;

    void _initialize_editor_ui_once();
    // Around a reload after an import or from disk; see gs_import_source_guard.
    void _on_resources_reloading(const PackedStringArray &p_paths);
    void _on_resources_reloaded(const PackedStringArray &p_paths);
    // Resolves current_node_id to a live node, or nullptr if it has been
    // freed since it was set. Call this at the top of any method (including
    // deferred/timer callbacks) that needs to dereference the selection.
    GaussianSplatNode3D *_get_current_node() const;
    // #698: resolve an ObjectID that was captured BEFORE a re-entrant editor
    // call (a reimport emits `resources_reimported` synchronously, and a
    // handler can close the scene) into a live node, or nullptr if the node was
    // freed in between. This is the only construct that observes the free: a
    // null test on the retained raw pointer reads freed memory and can report
    // non-null. Static because it depends on nothing but the id.
    static GaussianSplatNode3D *_resolve_splat_node(ObjectID p_node_id);
    void _on_import_file_selected(const String &p_path);
    void _update_stats();
    void _update_inspector_stats();
    void _on_stats_label_tree_exiting(Node *p_label);
    Error _import_from_path(const String &p_path, const Dictionary &p_options);
    void _sync_ui_from_asset();
    void _clear_selection();
    HashMap<StringName, Variant> _dictionary_to_hashmap(const Dictionary &p_dict) const;
    void _on_import_settings_confirmed(const String &p_source_path, const Dictionary &p_options);
    void _show_reimport_dialog(const Dictionary &p_options);
    void _refresh_active_asset_metadata(bool p_force_reload = false);
    Ref<Texture2D> _resolve_asset_thumbnail(const Ref<GaussianSplatAsset> &p_asset);
    void _apply_brush_stroke(ObjectID p_node_id, const Vector3 &p_center, float p_radius, const Color &p_color, float p_strength, float p_hardness);
    void _commit_runtime_modifications(ObjectID p_node_id);
    void _revert_runtime_modifications(ObjectID p_node_id);
    void _track_hot_reload_source(const String &p_path, const Dictionary &p_options, ObjectID p_node_id = ObjectID());
    void _schedule_hot_reload_poll();
    void _on_hot_reload_timer_timeout();
    void _process_hot_reload_for_watch(const String &p_path, HotReloadWatch &p_watch);
    void _apply_hot_reload_asset_to_nodes(const String &p_path, const Vector<GaussianSplatNode3D *> &p_nodes,
            const Ref<GaussianSplatAsset> &p_refreshed_asset);
    void _on_import_dialog_watch(const String &p_path);

protected:
    void _notification(int p_what);
    static void _bind_methods();

public:
    GaussianEditorPlugin();
    ~GaussianEditorPlugin();

    String get_plugin_name() const override { return "GaussianSplatting"; }
    virtual bool has_main_screen() const override { return false; }
    virtual void edit(Object *p_object) override;
    virtual bool handles(Object *p_object) const override;
    virtual void make_visible(bool p_visible) override;

    void register_inspector_stats(ObjectID p_node_id, Label *p_label);
    void unregister_inspector_stats(Label *p_label);

    void request_asset_reimport(const Ref<GaussianSplatAsset> &p_asset, const Dictionary &p_override = Dictionary());

    // Internal API for inspector plugins and editor integration subsystems.
    // These methods are not part of the user-facing API but must be accessible
    // to tightly-coupled editor helper classes.
    Ref<Texture2D> _internal_resolve_asset_thumbnail(const Ref<GaussianSplatAsset> &p_asset) { return _resolve_asset_thumbnail(p_asset); }
    // #698: exposed so the post-reimport re-resolve contract can be tested
    // directly. `_import_from_path()` itself is not reachable from a test — it
    // returns ERR_UNCONFIGURED without an EditorFileSystem singleton — so this
    // helper is the testable half; the other half (that no raw pointer survives
    // the reimport call) is enforced by
    // tests/ci/check_editor_node_pointer_lifetime.py.
    static GaussianSplatNode3D *_internal_resolve_splat_node(ObjectID p_node_id) { return _resolve_splat_node(p_node_id); }
    void _internal_apply_brush_stroke(ObjectID p_node_id, const Vector3 &p_center, float p_radius, const Color &p_color, float p_strength, float p_hardness) {
        _apply_brush_stroke(p_node_id, p_center, p_radius, p_color, p_strength, p_hardness);
    }
    void _internal_commit_runtime_modifications(ObjectID p_node_id) { _commit_runtime_modifications(p_node_id); }
    void _internal_revert_runtime_modifications(ObjectID p_node_id) { _revert_runtime_modifications(p_node_id); }
    void _internal_refresh_active_asset_metadata() { _refresh_active_asset_metadata(true); }
    void _test_track_hot_reload_source(const String &p_path, const Dictionary &p_options, ObjectID p_node_id = ObjectID()) {
        _track_hot_reload_source(p_path, p_options, p_node_id);
    }
    bool _test_process_hot_reload_path_now(const String &p_path, const Ref<GaussianSplatAsset> &p_refreshed_asset = Ref<GaussianSplatAsset>());
    // #698 (container half): lets a test observe that re-collecting the live
    // set actually DROPS a freed node, rather than carrying a dangling pointer
    // forward in the `Vector<GaussianSplatNode3D *>`. Returns -1 when the path
    // is not watched, which a count alone could not distinguish from "watched,
    // but empty".
    int _test_hot_reload_node_id_count(const String &p_path) const {
        const HotReloadWatch *watch = hot_reload_watches.getptr(p_path);
        return watch ? watch->node_ids.size() : -1;
    }
};

#endif // TOOLS_ENABLED

#endif // GAUSSIAN_EDITOR_PLUGIN_H
