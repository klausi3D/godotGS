#ifdef TOOLS_ENABLED

#include "gaussian_inspector_plugins.h"
#include "gaussian_editor_plugin.h"
#include "gaussian_editor_services.h"
#include "gaussian_asset_preview_control.h"
#include "editor/editor_undo_redo_manager.h"
#include "editor/themes/editor_scale.h"
#include "scene/gui/box_container.h"
#include "scene/gui/button.h"
#include "scene/gui/check_button.h"
#include "scene/gui/container.h"
#include "scene/gui/control.h"
#include "scene/gui/flow_container.h"
#include "scene/gui/grid_container.h"
#include "scene/gui/label.h"
#include "scene/gui/option_button.h"
#include "scene/gui/separator.h"
#include "servers/text_server.h"
#include "core/error/error_macros.h"
#include "core/math/math_funcs.h"
#include "core/object/object.h"
#include "core/string/translation.h"
#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_scene_director.h"
#include "../core/gaussian_splat_asset.h"
#include "../renderer/gaussian_splat_renderer.h"
#include "../nodes/gaussian_splat_node_3d.h"
#include "../resources/color_grading_resource.h"

namespace {

static Ref<ColorGradingResource> clone_color_grading_resource(const Ref<ColorGradingResource> &p_grading) {
    if (!p_grading.is_valid()) {
        return Ref<ColorGradingResource>();
    }

    Ref<ColorGradingResource> snapshot;
    snapshot.instantiate();
    snapshot->set_enabled(p_grading->get_enabled());
    snapshot->set_exposure(p_grading->get_exposure());
    snapshot->set_contrast(p_grading->get_contrast());
    snapshot->set_saturation(p_grading->get_saturation());
    snapshot->set_temperature(p_grading->get_temperature());
    snapshot->set_tint(p_grading->get_tint());
    snapshot->set_hue_shift(p_grading->get_hue_shift());
    return snapshot;
}

static bool is_renderer_shared_with_other_content(GaussianSplatNode3D *p_node) {
    if (p_node == nullptr) {
        return false;
    }
    Ref<GaussianSplatRenderer> renderer = p_node->get_renderer();
    if (!renderer.is_valid()) {
        return false;
    }
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!director) {
        return false;
    }
    const GaussianSplatRenderer *renderer_ptr = renderer.ptr();
    return director->get_instance_count_for_renderer(renderer_ptr) > 1u ||
            director->has_world_submission_for_renderer(renderer_ptr);
}

} // namespace

GaussianAssetInspectorPlugin::GaussianAssetInspectorPlugin(GaussianEditorPlugin *p_plugin) {
    editor_plugin = p_plugin;
}

GaussianSplatNodeInspectorPlugin::GaussianSplatNodeInspectorPlugin(GaussianEditorPlugin *p_plugin) {
    editor_plugin = p_plugin;
}

bool GaussianAssetInspectorPlugin::can_handle(Object *p_object) {
    return Object::cast_to<GaussianSplatAsset>(p_object) != nullptr;
}

void GaussianAssetInspectorPlugin::parse_begin(Object *p_object) {
    GaussianSplatAsset *asset = Object::cast_to<GaussianSplatAsset>(p_object);
    if (!asset) {
        return;
    }

    Ref<GaussianSplatAsset> asset_ref(asset);

    VBoxContainer *root = memnew(VBoxContainer);
    root->set_h_size_flags(Control::SIZE_EXPAND_FILL);
    root->add_theme_constant_override("separation", int(Math::round(6.0f * EDSCALE)));

    GaussianAssetPreviewControl *preview = memnew(GaussianAssetPreviewControl);
    preview->set_custom_minimum_size(Size2(0, 220 * EDSCALE));
    preview->set_asset(asset_ref);
    root->add_child(preview);

    HBoxContainer *info_row = memnew(HBoxContainer);
    info_row->set_h_size_flags(Control::SIZE_EXPAND_FILL);
    root->add_child(info_row);

    VBoxContainer *info_column = memnew(VBoxContainer);
    info_column->set_h_size_flags(Control::SIZE_EXPAND_FILL);
    info_row->add_child(info_column);

    Label *summary = memnew(Label);
    summary->set_autowrap_mode(TextServer::AUTOWRAP_WORD_SMART);
    summary->set_text(GaussianEditorServices::format_asset_metadata_summary(asset_ref, asset->get_import_metadata(), 128));
    info_column->add_child(summary);

    Button *reimport_button = memnew(Button);
    reimport_button->set_text(TTR("Reimport..."));
    reimport_button->set_focus_mode(Control::FOCUS_NONE);
    reimport_button->set_tooltip_text(TTR("Open the Gaussian import dialog with the saved settings."));
    reimport_button->connect("pressed", callable_mp(this, &GaussianAssetInspectorPlugin::_on_reimport_pressed).bind(asset_ref));
    info_row->add_child(reimport_button);

    add_custom_control(root);
}

void GaussianAssetInspectorPlugin::_on_reimport_pressed(const Ref<GaussianSplatAsset> &p_asset) {
    if (!editor_plugin) {
        return;
    }
    editor_plugin->request_asset_reimport(p_asset);
}

// GaussianDataInspectorPlugin implementation

bool GaussianDataInspectorPlugin::can_handle(Object *p_object) {
    return Object::cast_to<::GaussianData>(p_object) != nullptr;
}

void GaussianDataInspectorPlugin::parse_begin(Object *p_object) {
    ::GaussianData *data = Object::cast_to<::GaussianData>(p_object);
    if (!data) {
        return;
    }

    // Add custom properties to the inspector
    // This would add UI for:
    // - Data statistics (count, memory usage, etc.)
    // - Import/export options
    // - Optimization settings
    // - Preview controls

    // For now, just add a simple label
    Label *info_label = memnew(Label);
    info_label->set_text(vformat(TTR("Gaussian Data: %d splats"), data->get_count()));
    add_custom_control(info_label);
}

// GaussianRendererInspectorPlugin implementation

bool GaussianRendererInspectorPlugin::can_handle(Object *p_object) {
    return Object::cast_to<GaussianSplatRenderer>(p_object) != nullptr;
}

void GaussianRendererInspectorPlugin::parse_begin(Object *p_object) {
    GaussianSplatRenderer *renderer = Object::cast_to<GaussianSplatRenderer>(p_object);
    if (!renderer) {
        return;
    }

    // Add custom properties to the inspector
    // This would add UI for:
    // - Quality presets dropdown
    // - Performance monitoring
    // - Debug visualization options
    // - Real-time statistics

    // Add quality preset buttons. "Custom" is intentionally omitted:
    // renderer presets only accept named quality tiers and "custom" is a no-op.
    HFlowContainer *preset_container = memnew(HFlowContainer);
    preset_container->set_h_size_flags(Control::SIZE_EXPAND_FILL);

    Button *performance_preset = memnew(Button);
    performance_preset->set_text(TTR("Performance"));
    performance_preset->set_h_size_flags(Control::SIZE_EXPAND_FILL);
    performance_preset->connect("pressed", callable_mp(renderer, &GaussianSplatRenderer::set_quality_preset).bind("performance"));
    preset_container->add_child(performance_preset);

    Button *balanced_preset = memnew(Button);
    balanced_preset->set_text(TTR("Balanced"));
    balanced_preset->set_h_size_flags(Control::SIZE_EXPAND_FILL);
    balanced_preset->connect("pressed", callable_mp(renderer, &GaussianSplatRenderer::set_quality_preset).bind("balanced"));
    preset_container->add_child(balanced_preset);

    Button *quality_preset = memnew(Button);
    quality_preset->set_text(TTR("Quality"));
    quality_preset->set_h_size_flags(Control::SIZE_EXPAND_FILL);
    quality_preset->connect("pressed", callable_mp(renderer, &GaussianSplatRenderer::set_quality_preset).bind("quality"));
    preset_container->add_child(quality_preset);

    add_custom_control(preset_container);

    // Add performance stats
    Dictionary stats = renderer->get_render_stats();
    Label *stats_label = memnew(Label);
    String stats_text = TTR("Performance:") + "\n";
    stats_text += vformat(TTR("Visible: %d/%d splats"), (int64_t)stats["visible_splats"], (int64_t)stats["total_splats"]) + "\n";
    // #1084: an absent or not-yet-measured time is n/a, never "0.0 ms".
    auto ms_or_na = [&stats](const char *p_key) -> String {
        const double ms = stats.has(p_key) ? double(stats[p_key]) : 0.0;
        return ms > 0.0 ? String::num(ms, 1) + " ms" : String("n/a");
    };
    stats_text += vformat(TTR("Sort: %s"), ms_or_na("sort_time_ms")) + " | ";
    stats_text += vformat(TTR("Render: %s"), ms_or_na("render_time_ms"));
    stats_label->set_text(stats_text);
    add_custom_control(stats_label);
}

// #839 round 3: the two constructors for the Debug Visualization block.
//
// Each control also carries the property it replaces as metadata under
// GS_DEBUG_REPLACEMENT_META (declared in the header). That is what lets a test
// observe "a replacement control exists for X" from the CONSTRUCTED control
// tree, independently of the suppression registry — so the strengthened #838
// case can cross-check parse_property()'s answers against the real UI instead
// of restating the same name predicate the code uses.
//
// Every replacement control in that block is built through one of these, and
// both take the debug/* property the control replaces as a REQUIRED argument
// and record it in `built_debug_replacements`. parse_property() suppresses that
// recorded set and nothing else, which makes the suppression FAIL-SAFE: a
// debug/* property that gains no control here keeps its default editor, instead
// of being silently deleted from the inspector by a predicate that only looks
// at the property's name. (#838 fixed the one property the hand-written
// predicate had eaten — debug/overlay_opacity — but left the shape intact, so
// the 13th debug/* property would have hit the same trap.)
CheckButton *GaussianSplatNodeInspectorPlugin::_add_debug_toggle(Container *p_row, const String &p_text, const String &p_property_path, bool p_pressed, const Callable &p_on_toggled) {
    if (!p_row) {
        return nullptr;
    }

    CheckButton *toggle = memnew(CheckButton);
    toggle->set_text(p_text);
    toggle->set_h_size_flags(Control::SIZE_EXPAND_FILL);
    toggle->set_pressed(p_pressed);
    toggle->connect("toggled", p_on_toggled);
    p_row->add_child(toggle);

    // Recorded only after the control is actually in the tree, so an early
    // return above cannot register a replacement that does not exist.
    toggle->set_meta(GS_DEBUG_REPLACEMENT_META, p_property_path);
    built_debug_replacements.insert(p_property_path);
    return toggle;
}

OptionButton *GaussianSplatNodeInspectorPlugin::_add_debug_option_button(Container *p_row, const String &p_property_path) {
    if (!p_row) {
        return nullptr;
    }

    OptionButton *option = memnew(OptionButton);
    option->set_h_size_flags(Control::SIZE_EXPAND_FILL);
    p_row->add_child(option);

    option->set_meta(GS_DEBUG_REPLACEMENT_META, p_property_path);
    built_debug_replacements.insert(p_property_path);
    return option;
}

void GaussianSplatNodeInspectorPlugin::_add_quality_button(Container *p_container, const String &p_label, ObjectID p_node_id, int p_preset) {
    if (!p_container) {
        return;
    }

    Button *button = memnew(Button);
    button->set_text(p_label);
    button->set_h_size_flags(Control::SIZE_EXPAND_FILL);
    button->set_focus_mode(Control::FOCUS_NONE);
    button->connect("pressed", callable_mp(this, &GaussianSplatNodeInspectorPlugin::_on_quality_preset_pressed).bind(p_node_id, p_preset));
    p_container->add_child(button);
}

void GaussianSplatNodeInspectorPlugin::_update_stats_label(Label *p_label, GaussianSplatNode3D *p_node) {
    if (!p_label || !p_node) {
        return;
    }

    Ref<GaussianSplatRenderer> renderer = p_node->get_renderer();
    p_label->set_text(GaussianEditorServices::format_gaussian_splat_stats(p_node, renderer));
}

GaussianSplatNode3D *GaussianSplatNodeInspectorPlugin::_get_node(ObjectID p_node_id) const {
    return Object::cast_to<GaussianSplatNode3D>(ObjectDB::get_instance(p_node_id));
}

// The Inspector and the shortcut buttons both record the preset before calling this hook.
// Named presets derive both values. Custom keeps whatever the last preset left in the node,
// so its two editable values must be restored AFTER the preset in the same action.
void GaussianSplatNodeInspectorPlugin::append_preset_history(Object *p_manager, Object *p_object, const String &p_property, const Variant &p_value) {
    if (p_property != "quality/preset") {
        return;
    }
    GaussianSplatNode3D *node = Object::cast_to<GaussianSplatNode3D>(p_object);
    if (!node) {
        return;
    }
    EditorUndoRedoManager *manager = Object::cast_to<EditorUndoRedoManager>(p_manager);
    ERR_FAIL_NULL(manager);
    if (node->get_quality_preset() == GaussianSplatNode3D::QUALITY_CUSTOM) {
        manager->add_undo_property(node, "quality/lod_bias", node->get_lod_bias());
        manager->add_undo_property(node, "quality/max_splat_count", node->get_max_splat_count());
    }
    // A rapid dropdown sequence can merge Custom -> Performance -> Custom. MERGE_ENDS
    // discards the Performance do operation, so redo needs its values explicitly.
    if (int(p_value) == GaussianSplatNode3D::QUALITY_CUSTOM && manager->get_history_for_object(node).undo_redo->is_merging()) {
        manager->add_do_property(node, "quality/lod_bias", node->get_lod_bias());
        manager->add_do_property(node, "quality/max_splat_count", node->get_max_splat_count());
    }
}

void GaussianSplatNodeInspectorPlugin::_commit_node_property_change(ObjectID p_node_id, const String &p_action_name, const StringName &p_property, const Variant &p_new_value, bool p_notify_property_list_changed) {
    GaussianSplatNode3D *node = _get_node(p_node_id);
    if (!node) {
        return;
    }

    const Variant old_value = node->get(p_property);
    if (old_value == p_new_value) {
        return;
    }

    EditorUndoRedoManager *undo_redo = EditorUndoRedoManager::get_singleton();
    if (!undo_redo) {
        node->set(p_property, p_new_value);
        if (p_notify_property_list_changed) {
            node->notify_property_list_changed();
        }
        return;
    }

    undo_redo->create_action(p_action_name, UndoRedo::MERGE_DISABLE, node);
    undo_redo->add_do_property(node, p_property, p_new_value);
    undo_redo->add_undo_property(node, p_property, old_value);
    append_preset_history(undo_redo, node, p_property, p_new_value);
    if (p_notify_property_list_changed) {
        undo_redo->add_do_method(node, "notify_property_list_changed");
        undo_redo->add_undo_method(node, "notify_property_list_changed");
    }
    undo_redo->commit_action();
}

void GaussianSplatNodeInspectorPlugin::_on_quality_preset_pressed(ObjectID p_node_id, int p_preset) {
    _commit_node_property_change(p_node_id, TTR("Set Gaussian Quality Preset"), "quality/preset", p_preset, true);
}

void GaussianSplatNodeInspectorPlugin::_on_reload_pressed(ObjectID p_node_id) {
    if (GaussianSplatNode3D *node = _get_node(p_node_id)) {
        node->reload_asset();
    }
}

void GaussianSplatNodeInspectorPlugin::_on_force_update_pressed(ObjectID p_node_id) {
    if (GaussianSplatNode3D *node = _get_node(p_node_id)) {
        node->force_update();
    }
}

void GaussianSplatNodeInspectorPlugin::_on_preview_toggled(bool p_pressed, ObjectID p_node_id) {
    _commit_node_property_change(p_node_id, TTR("Toggle Gaussian Preview"), "debug/preview_enabled", p_pressed, true);
}

void GaussianSplatNodeInspectorPlugin::_on_bounds_toggled(bool p_pressed, ObjectID p_node_id) {
    _commit_node_property_change(p_node_id, TTR("Toggle Gaussian Bounds"), "debug/show_bounds", p_pressed, true);
}

void GaussianSplatNodeInspectorPlugin::_on_stats_toggled(bool p_pressed, ObjectID p_node_id) {
    _commit_node_property_change(p_node_id, TTR("Toggle Gaussian Statistics"), "debug/show_statistics", p_pressed, true);
}

void GaussianSplatNodeInspectorPlugin::_on_tile_grid_toggled(bool p_pressed, ObjectID p_node_id) {
    _commit_node_property_change(p_node_id, TTR("Toggle Gaussian Tile Grid"), "debug/show_tile_grid", p_pressed, true);
}

void GaussianSplatNodeInspectorPlugin::_on_density_heatmap_toggled(bool p_pressed, ObjectID p_node_id) {
    _commit_node_property_change(p_node_id, TTR("Toggle Gaussian Heatmap"), "debug/show_density_heatmap", p_pressed, true);
}

void GaussianSplatNodeInspectorPlugin::_on_performance_hud_toggled(bool p_pressed, ObjectID p_node_id) {
    _commit_node_property_change(p_node_id, TTR("Toggle Gaussian Route & Residency HUD"), "debug/show_performance_hud", p_pressed, true);
}

void GaussianSplatNodeInspectorPlugin::_on_lod_spheres_toggled(bool p_pressed, ObjectID p_node_id) {
    _commit_node_property_change(p_node_id, TTR("Toggle Gaussian LOD Spheres"), "debug/show_lod_spheres", p_pressed, true);
}

void GaussianSplatNodeInspectorPlugin::_on_timing_gizmo_toggled(bool p_pressed, ObjectID p_node_id) {
    _commit_node_property_change(p_node_id, TTR("Toggle Gaussian Timing Gizmo"), "debug/show_timing_gizmo", p_pressed, true);
}

void GaussianSplatNodeInspectorPlugin::_on_debug_draw_mode_selected(int p_index, ObjectID p_node_id, OptionButton *p_source) {
    if (!p_source) {
        return;
    }

    int item_id = p_source->get_item_id(p_index);
    _commit_node_property_change(p_node_id, TTR("Set Gaussian Preview Mode"), "debug/debug_draw_mode", item_id, true);
}

void GaussianSplatNodeInspectorPlugin::_on_runtime_preview_toggled(bool p_pressed, ObjectID p_node_id, OptionButton *p_preview_mode) {
    _commit_node_property_change(p_node_id, TTR("Toggle Gaussian Runtime Preview"), "debug/runtime_preview", p_pressed, true);

    if (p_preview_mode) {
        p_preview_mode->set_disabled(p_pressed);
        p_preview_mode->set_tooltip_text(p_pressed ?
                        TTR("Preview mode is locked while Runtime Preview is enabled.") :
                        String());
    }
}

void GaussianSplatNodeInspectorPlugin::_on_residency_hud_toggled(bool p_pressed, ObjectID p_node_id) {
    _commit_node_property_change(p_node_id, TTR("Toggle Gaussian Residency HUD"), "debug/show_residency_hud", p_pressed, true);
}

void GaussianSplatNodeInspectorPlugin::_on_bake_color_grading_pressed(ObjectID p_node_id) {
    GaussianSplatNode3D *node = _get_node(p_node_id);
    if (!node) {
        ERR_PRINT("GaussianSplatNode3D not found for color grading bake");
        return;
    }
    if (node->is_color_grading_baked()) {
        return;
    }

    Ref<ColorGradingResource> grading_snapshot = clone_color_grading_resource(node->get_color_grading());
    Error err = node->bake_color_grading_snapshot(grading_snapshot);
    if (err == OK) {
        EditorUndoRedoManager *undo_redo = EditorUndoRedoManager::get_singleton();
        if (undo_redo) {
            undo_redo->create_action(TTR("Bake Gaussian Color Grading"), UndoRedo::MERGE_DISABLE, node);
            undo_redo->add_do_method(node, "bake_color_grading_snapshot", grading_snapshot);
            undo_redo->add_do_method(node, "notify_property_list_changed");
            undo_redo->add_undo_method(node, "restore_color_grading");
            undo_redo->add_undo_method(node, "notify_property_list_changed");
            undo_redo->commit_action(false);
        }
        node->notify_property_list_changed();
    } else {
        ERR_PRINT("Failed to bake color grading");
    }
}

void GaussianSplatNodeInspectorPlugin::_on_restore_color_grading_pressed(ObjectID p_node_id) {
    GaussianSplatNode3D *node = _get_node(p_node_id);
    if (!node) {
        ERR_PRINT("GaussianSplatNode3D not found for color grading restore");
        return;
    }
    if (!node->is_color_grading_baked()) {
        return;
    }

    // #1128 review: the undo must re-bake the grade that was BAKED. The node's own resource
    // is disabled by the bake (and, for bake_color_grading(), is the baked object itself), so
    // a clone of it would re-bake a disabled, no-op grade while still marking the data baked.
    Ref<ColorGradingResource> grading_snapshot = node->get_baked_color_grading();
    if (grading_snapshot.is_null()) {
        ERR_PRINT("Cannot restore color grading: the baked grade is unknown");
        return;
    }
    // #1128 review: record the action only for a restore that happened. A failed
    // restore (ERR_INVALID_DATA after the data was replaced) changed nothing, and its
    // undo would bake the replacement payload.
    const Error err = node->restore_color_grading();
    if (err != OK) {
        ERR_PRINT("Failed to restore color grading");
        node->notify_property_list_changed();
        return;
    }
    EditorUndoRedoManager *undo_redo = EditorUndoRedoManager::get_singleton();
    if (undo_redo) {
        undo_redo->create_action(TTR("Restore Gaussian Color Grading"), UndoRedo::MERGE_DISABLE, node);
        undo_redo->add_do_method(node, "restore_color_grading");
        undo_redo->add_do_method(node, "notify_property_list_changed");
        undo_redo->add_undo_method(node, "bake_color_grading_snapshot", grading_snapshot);
        undo_redo->add_undo_method(node, "notify_property_list_changed");
        undo_redo->commit_action(false);
    }
    node->notify_property_list_changed();
}

bool GaussianSplatNodeInspectorPlugin::can_handle(Object *p_object) {
    return Object::cast_to<GaussianSplatNode3D>(p_object) != nullptr;
}

void GaussianSplatNodeInspectorPlugin::parse_begin(Object *p_object) {
    GaussianSplatNode3D *node = Object::cast_to<GaussianSplatNode3D>(p_object);
    if (!node) {
        return;
    }

    // #839 round 3: start the replacement registry empty for this object. Whatever
    // the Debug Visualization block below actually builds gets recorded here, and
    // parse_property() suppresses exactly that. Under DEBUG_ENABLED=off the block
    // is not compiled at all, so the set stays empty and every debug/* property
    // correctly keeps its default editor rather than vanishing with no replacement.
    built_debug_replacements.clear();
    built_debug_replacements_for = node->get_instance_id();

    // This block used to be a bare VBoxContainer, which the inspector renders with no
    // fold arrow at all - roughly 1700 px of telemetry permanently pinned above the
    // first real property (#836). EditorInspectorSection gives it the same header and
    // fold arrow as a native property group. setup() reads the per-object fold state,
    // which defaults to folded, so the block starts collapsed and the user's choice
    // persists in the scene's folding cfg like any other section. The bg color passed
    // here is a placeholder: the section recomputes it from the editor theme on
    // NOTIFICATION_THEME_CHANGED (editor/inspector/editor_inspector.cpp:1891).
    EditorInspectorSection *section = memnew(EditorInspectorSection);
    section->setup("gaussian_splat_overview", TTR("Gaussian Splat Overview"), node, Color(0, 0, 0, 0), true);

    VBoxContainer *root = section->get_vbox();
    root->set_h_size_flags(Control::SIZE_EXPAND_FILL);
    root->add_theme_constant_override("separation", int(Math::round(4.0f * EDSCALE)));

    Label *origin = memnew(Label);
    origin->set_autowrap_mode(TextServer::AUTOWRAP_WORD_SMART);
    origin->set_text(vformat(TTR("Asset Origin: %s"), node->get_asset_origin_label()));
    root->add_child(origin);

    Label *stats = memnew(Label);
    stats->set_autowrap_mode(TextServer::AUTOWRAP_WORD_SMART);
    _update_stats_label(stats, node);
    root->add_child(stats);

    if (editor_plugin) {
        editor_plugin->register_inspector_stats(node->get_instance_id(), stats);
    }

    HFlowContainer *actions = memnew(HFlowContainer);
    actions->set_h_size_flags(Control::SIZE_EXPAND_FILL);

    Button *reload = memnew(Button);
    reload->set_text(TTR("Reload"));
    reload->set_h_size_flags(Control::SIZE_EXPAND_FILL);
    reload->connect("pressed", callable_mp(this, &GaussianSplatNodeInspectorPlugin::_on_reload_pressed).bind(node->get_instance_id()));
    actions->add_child(reload);

    Button *force_update = memnew(Button);
    force_update->set_text(TTR("Force Update"));
    force_update->set_h_size_flags(Control::SIZE_EXPAND_FILL);
    force_update->connect("pressed", callable_mp(this, &GaussianSplatNodeInspectorPlugin::_on_force_update_pressed).bind(node->get_instance_id()));
    actions->add_child(force_update);

    root->add_child(actions);

    Label *quality_label = memnew(Label);
    quality_label->set_text(TTR("Quality Presets"));
    root->add_child(quality_label);

    HFlowContainer *quality_row = memnew(HFlowContainer);
    quality_row->set_h_size_flags(Control::SIZE_EXPAND_FILL);
    _add_quality_button(quality_row, TTR("Performance"), node->get_instance_id(), GaussianSplatNode3D::QUALITY_PERFORMANCE);
    _add_quality_button(quality_row, TTR("Balanced"), node->get_instance_id(), GaussianSplatNode3D::QUALITY_BALANCED);
    _add_quality_button(quality_row, TTR("Quality"), node->get_instance_id(), GaussianSplatNode3D::QUALITY_QUALITY);
    root->add_child(quality_row);

#ifdef DEBUG_ENABLED
    const bool shared_renderer_debug_controls = is_renderer_shared_with_other_content(node);

    Label *debug_label = memnew(Label);
    debug_label->set_text(TTR("Debug Visualization"));
    root->add_child(debug_label);

    HFlowContainer *toggle_row = memnew(HFlowContainer);
    toggle_row->set_h_size_flags(Control::SIZE_EXPAND_FILL);

    _add_debug_toggle(toggle_row, TTR("Preview"), "debug/preview_enabled",
            node->is_preview_enabled(),
            callable_mp(this, &GaussianSplatNodeInspectorPlugin::_on_preview_toggled).bind(node->get_instance_id()));

    _add_debug_toggle(toggle_row, TTR("Bounds"), "debug/show_bounds",
            node->is_showing_bounds(),
            callable_mp(this, &GaussianSplatNodeInspectorPlugin::_on_bounds_toggled).bind(node->get_instance_id()));

    _add_debug_toggle(toggle_row, TTR("Statistics"), "debug/show_statistics",
            node->is_showing_statistics(),
            callable_mp(this, &GaussianSplatNodeInspectorPlugin::_on_stats_toggled).bind(node->get_instance_id()));

    root->add_child(toggle_row);

    // #831: these overlays used to be hidden whenever the renderer was shared,
    // because the underlying push forced them false. They are now the union
    // over every node bound to the renderer, so they work while shared and the
    // controls stay available. The hint states what "shared" means for them
    // instead of claiming they are unavailable.
    HFlowContainer *overlay_row = memnew(HFlowContainer);
    overlay_row->set_h_size_flags(Control::SIZE_EXPAND_FILL);

    _add_debug_toggle(overlay_row, TTR("Tile Grid"), "debug/show_tile_grid",
            node->is_showing_tile_grid(),
            callable_mp(this, &GaussianSplatNodeInspectorPlugin::_on_tile_grid_toggled).bind(node->get_instance_id()));

    _add_debug_toggle(overlay_row, TTR("Heatmap"), "debug/show_density_heatmap",
            node->is_showing_density_heatmap(),
            callable_mp(this, &GaussianSplatNodeInspectorPlugin::_on_density_heatmap_toggled).bind(node->get_instance_id()));

    _add_debug_toggle(overlay_row, TTR("Route HUD"), "debug/show_performance_hud",
            node->is_showing_performance_hud(),
            callable_mp(this, &GaussianSplatNodeInspectorPlugin::_on_performance_hud_toggled).bind(node->get_instance_id()));

    root->add_child(overlay_row);

    if (shared_renderer_debug_controls) {
        Label *shared_debug_hint = memnew(Label);
        shared_debug_hint->set_autowrap_mode(TextServer::AUTOWRAP_WORD_SMART);
        shared_debug_hint->set_text(TTR("This renderer is shared with other content. Tile grid, heatmap and HUD are renderer-wide: enabling one here enables it for every splat node on this renderer, and it stays on until every node has it off."));
        root->add_child(shared_debug_hint);
    }

    HFlowContainer *lod_row = memnew(HFlowContainer);
    lod_row->set_h_size_flags(Control::SIZE_EXPAND_FILL);

    _add_debug_toggle(lod_row, TTR("LOD Spheres"), "debug/show_lod_spheres",
            node->is_showing_lod_spheres(),
            callable_mp(this, &GaussianSplatNodeInspectorPlugin::_on_lod_spheres_toggled).bind(node->get_instance_id()));

    _add_debug_toggle(lod_row, TTR("Timing Gizmo"), "debug/show_timing_gizmo",
            node->is_showing_timing_gizmo(),
            callable_mp(this, &GaussianSplatNodeInspectorPlugin::_on_timing_gizmo_toggled).bind(node->get_instance_id()));

    root->add_child(lod_row);

    GridContainer *preview_row = memnew(GridContainer);
    preview_row->set_columns(2);
    preview_row->set_h_size_flags(Control::SIZE_EXPAND_FILL);

    Label *preview_label = memnew(Label);
    preview_label->set_text(TTR("Preview Mode"));
    preview_row->add_child(preview_label);

    // _add_debug_option_button() creates the control, parents it to preview_row
    // and records debug/debug_draw_mode as replaced, in that order -- so the
    // registry entry exists only if the control does.
    OptionButton *preview_mode = _add_debug_option_button(preview_row, "debug/debug_draw_mode");
    if (preview_mode) {
        preview_mode->add_item(TTR("Off"), GaussianSplatNode3D::DEBUG_DRAW_OFF);
        preview_mode->add_item(TTR("Wireframe"), GaussianSplatNode3D::DEBUG_DRAW_WIREFRAME);
        preview_mode->add_item(TTR("Points"), GaussianSplatNode3D::DEBUG_DRAW_POINTS);
        preview_mode->add_item(TTR("Heatmap"), GaussianSplatNode3D::DEBUG_DRAW_HEATMAP);
        int selected_index = preview_mode->get_item_index(node->get_debug_draw_mode());
        if (selected_index >= 0) {
            preview_mode->select(selected_index);
        }
        if (node->is_runtime_preview_enabled()) {
            preview_mode->set_disabled(true);
            preview_mode->set_tooltip_text(TTR("Preview mode is locked while Runtime Preview is enabled."));
        }
        preview_mode->connect("item_selected", callable_mp(this, &GaussianSplatNodeInspectorPlugin::_on_debug_draw_mode_selected).bind(node->get_instance_id(), preview_mode));
    }

    root->add_child(preview_row);

    HFlowContainer *runtime_row = memnew(HFlowContainer);
    runtime_row->set_h_size_flags(Control::SIZE_EXPAND_FILL);

    // _on_runtime_preview_toggled() null-checks the bound OptionButton.
    _add_debug_toggle(runtime_row, TTR("Runtime Preview"), "debug/runtime_preview",
            node->is_runtime_preview_enabled(),
            callable_mp(this, &GaussianSplatNodeInspectorPlugin::_on_runtime_preview_toggled).bind(node->get_instance_id(), preview_mode));

    // #831: renderer-wide but reachable while shared (union over peers).
    _add_debug_toggle(runtime_row, TTR("Residency HUD"), "debug/show_residency_hud",
            node->is_showing_residency_hud(),
            callable_mp(this, &GaussianSplatNodeInspectorPlugin::_on_residency_hud_toggled).bind(node->get_instance_id()));

    root->add_child(runtime_row);
#endif

    // Color Grading bake section: only shown when the node holds its OWN bakeable data
    // (set_splat_data()). #1105: this used to read the shared renderer's GaussianData,
    // which is not the node's and was null on the instance-pipeline path, so the section
    // was hidden even for a set_splat_data() node that CAN bake (measured on an RTX 3090:
    // the old gate offered Bake to neither node in the #1105 GPU case). Baking is
    // unsupported on splat_asset nodes; live grading applies there.
    {
        const bool cg_has_valid_data = node->can_bake_color_grading();

        if (cg_has_valid_data) {
            HSeparator *color_grading_separator = memnew(HSeparator);
            root->add_child(color_grading_separator);

            Label *color_grading_label = memnew(Label);
            color_grading_label->set_text(TTR("Color Grading"));
            root->add_child(color_grading_label);

            HFlowContainer *color_grading_actions = memnew(HFlowContainer);
            color_grading_actions->set_h_size_flags(Control::SIZE_EXPAND_FILL);

            const bool is_baked = node->is_color_grading_baked();
            const bool has_color_grading = node->get_color_grading().is_valid();

            Button *bake_button = memnew(Button);
            bake_button->set_text(TTR("Bake Color Grading"));
            bake_button->set_h_size_flags(Control::SIZE_EXPAND_FILL);
            bake_button->set_tooltip_text(TTR("Permanently applies color grading to splat colors (zero runtime cost)"));
            bake_button->set_disabled(is_baked || !has_color_grading);
            bake_button->connect("pressed", callable_mp(this, &GaussianSplatNodeInspectorPlugin::_on_bake_color_grading_pressed).bind(node->get_instance_id()));
            color_grading_actions->add_child(bake_button);

            Button *restore_button = memnew(Button);
            restore_button->set_text(TTR("Restore Original"));
            restore_button->set_h_size_flags(Control::SIZE_EXPAND_FILL);
            restore_button->set_tooltip_text(TTR("Restores original colors before baking"));
            restore_button->set_disabled(!is_baked);
            restore_button->connect("pressed", callable_mp(this, &GaussianSplatNodeInspectorPlugin::_on_restore_color_grading_pressed).bind(node->get_instance_id()));
            color_grading_actions->add_child(restore_button);

            root->add_child(color_grading_actions);

            // Display bake status
            if (is_baked) {
                Label *bake_status = memnew(Label);
                bake_status->set_text(TTR("Status: Color grading is baked"));
                bake_status->add_theme_color_override("font_color", Color(0.4, 1.0, 0.4));
                root->add_child(bake_status);
            }
        }
    }

    add_custom_control(section);
}

void GaussianSplatNodeInspectorPlugin::parse_category(Object *p_object, const String &p_category) {
    // Use default behavior for categories.
    EditorInspectorPlugin::parse_category(p_object, p_category);
}

bool GaussianSplatNodeInspectorPlugin::parse_property(Object *p_object, const Variant::Type p_type, const String &p_path, const PropertyHint p_hint, const String &p_hint_text, const BitField<PropertyUsageFlags> p_usage, const bool p_wide) {
    // Suppress the default editor for every debug/* property that the custom Debug
    // Visualization controls in parse_begin() already present, so it does not get a
    // second, duplicate editor.
    //
    // History of this guard, because it has now been wrong twice in the same way:
    //
    //   - It was a hand-written list of 11 names that had drifted, missing
    //     debug/overlay_opacity and leaving the "Debug" group holding exactly one
    //     orphan property ~1700 px from its siblings (#836).
    //   - #838 round 1 replaced it with a bare `begins_with("debug/")` prefix check.
    //     That ATE debug/overlay_opacity: the property has no replacement control,
    //     so suppressing it removed the only inspector-side way to tune the
    //     performance/LOD overlay blend.
    //   - #838 round 2 patched that by special-casing debug/overlay_opacity. That
    //     fixed the instance and left the SHAPE: the predicate still asserted
    //     "suppressed" from the property's NAME, with no connection to whether a
    //     replacement exists, so a 13th debug/* property added later would lose its
    //     inspector UI silently -- and the accompanying test, which encoded the same
    //     name predicate, would still have passed.
    //
    // So the predicate is no longer about names at all. `built_debug_replacements`
    // is written by parse_begin() as it CONSTRUCTS each replacement control (see
    // _add_debug_toggle / _add_debug_option_button, which take the replaced property
    // as a required argument), and this suppresses exactly that set. The default is
    // therefore VISIBLE: a debug/* property with no control keeps its own editor.
    // debug/overlay_opacity is no longer a special case -- it simply has no entry,
    // for the same reason as any future property that has not grown a control yet.
    //
    // Whoever does give overlay_opacity a slider gets the suppression for free, and
    // must then also hide the possibly-memberless "Debug" group: EditorInspector only
    // prunes empty sections inside `if (!current_favorites.is_empty())`
    // (editor/inspector/editor_inspector.cpp:4500, :4623), so with no favorites set the
    // group header survives with nothing under it. Measured: suppressing all 12 left a
    // Debug section with zero EditorProperty children in the inspector tree.
    //
    // The object check matters: EditorInspector::instantiate_property_editor()
    // (editor_inspector.cpp:3435) calls parse_property() with NO preceding
    // parse_begin(), so without it a set left over from a previously inspected node
    // would suppress editors on a node whose block was never built.
    if (p_object && built_debug_replacements_for == p_object->get_instance_id() &&
            built_debug_replacements.has(p_path)) {
        return true;
    }

    return false;
}

#endif // TOOLS_ENABLED
