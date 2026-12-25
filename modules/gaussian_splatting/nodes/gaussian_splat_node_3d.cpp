#include "gaussian_splat_node_3d.h"
#include "../core/effective_config_snapshot.h"
#include "../core/gs_low_pass_compensation.h"
#include "../core/gs_project_settings.h"
#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_manager.h"
#include "../core/gaussian_splat_settings_manager.h"
#include "../core/gaussian_splat_scene_director.h"
#include "../core/gaussian_splat_source_path.h"
#include "../core/gs_vector_alloc.h"
#include "../core/quality_tier_config.h"
#include "../renderer/gaussian_gpu_layout.h"
#include "../renderer/gaussian_splat_renderer.h"
#include "../renderer/gs_wind_bounds.h"
#include "../renderer/painterly_refusal.h"
#include "../logger/gs_debug_trace.h"
#include "../renderer/gpu_debug_utils.h"
#include "../resources/color_grading_resource.h"
#include "gaussian_splat_debug_hud.h"
#include "core/error/error_macros.h"
#include "core/config/project_settings.h"
#include "core/math/math_funcs.h"
#include "core/os/os.h"
#include "core/io/resource_loader.h"
#include "core/object/callable_method_pointer.h"
#include "core/object/object.h"
#include "core/templates/list.h"
#include "scene/3d/camera_3d.h"
#include "scene/main/node.h"
#include "scene/main/canvas_layer.h"
#include "scene/main/viewport.h"
#include "scene/resources/3d/world_3d.h"
#include "scene/resources/packed_scene.h"
#include "servers/rendering/renderer_scene_cull.h"
#include "servers/rendering/renderer_rd/storage_rd/gaussian_splat_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/texture_storage.h"
#include "servers/rendering/rendering_server_default.h"
#include "servers/rendering_server.h"
#include <cstdint>

#include "../logger/gs_logger.h"
#include "../logger/startup_trace.h"

// Project settings helpers provided by gs_project_settings.h (gs::settings namespace).
namespace {
static bool _is_frame_log_enabled() { return gs::settings::is_frame_log_enabled(); }

static bool _is_renderer_shared_with_other_content(const Ref<GaussianSplatRenderer> &p_renderer) {
    if (!p_renderer.is_valid()) {
        return false;
    }
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!director) {
        return false;
    }
    // Shared if multiple instances use this renderer...
    if (director->get_instance_count_for_renderer(p_renderer.ptr()) > 1u) {
        return true;
    }
    // ...or if a world submission is active on this renderer.
    if (director->has_world_submission_for_renderer(p_renderer.ptr())) {
        return true;
    }
    return false;
}

static void _collect_scene_tree_ancestor_ids(const Node *p_node, LocalVector<ObjectID> &r_ids) {
    r_ids.clear();
    const Node *cursor = p_node;
    while (cursor) {
        r_ids.push_back(cursor->get_instance_id());
        cursor = cursor->get_parent();
    }
}

// The properties are named as users of BaseMaterial3D expect; GaussianSplatRegionOverride and set_emissive() had their name before.
static const char *EMISSION_PROPERTY = "emission";
static const char *EMISSION_FIELD = "emissive";

// "regions/<region>/<field>". A region name may itself contain slashes, so the field is what follows the last one.
static bool _split_region_property(const StringName &p_name, StringName &r_region, StringName &r_field) {
    const String name = p_name;
    if (!name.begins_with("regions/")) {
        return false;
    }
    const int region_start = 8;
    const int field_slash = name.rfind_char('/');
    if (field_slash <= region_start) {
        return false;
    }
    r_region = name.substr(region_start, field_slash - region_start);
    const String field = name.substr(field_slash + 1);
    r_field = field == EMISSION_PROPERTY ? String(EMISSION_FIELD) : field;
    return field != EMISSION_FIELD && GaussianSplatRegionOverride::field_bit(r_field) != 0;
}
} // namespace

void GaussianSplatNode3D::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_region_id", "name"), &GaussianSplatNode3D::get_region_id);
    ClassDB::bind_method(D_METHOD("get_region_names"), &GaussianSplatNode3D::get_region_names);
    ClassDB::bind_method(D_METHOD("set_region_override", "region", "override"), &GaussianSplatNode3D::set_region_override);
    ClassDB::bind_method(D_METHOD("clear_region_override", "region"), &GaussianSplatNode3D::clear_region_override);
    ClassDB::bind_method(D_METHOD("clear_all_region_overrides"), &GaussianSplatNode3D::clear_all_region_overrides);
    ClassDB::bind_method(D_METHOD("set_tint", "color", "strength"), &GaussianSplatNode3D::set_tint);
    ClassDB::bind_method(D_METHOD("set_emissive", "color"), &GaussianSplatNode3D::set_emissive);
    ClassDB::bind_method(D_METHOD("set_hidden", "hidden"), &GaussianSplatNode3D::set_hidden);

    // Asset management
    ADD_GROUP("Asset", "");
    ClassDB::bind_method(D_METHOD("set_splat_asset", "asset"), &GaussianSplatNode3D::set_splat_asset);
    ClassDB::bind_method(D_METHOD("get_splat_asset"), &GaussianSplatNode3D::get_splat_asset);
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "splat_asset", PROPERTY_HINT_RESOURCE_TYPE, "GaussianSplatAsset"), "set_splat_asset", "get_splat_asset");

    ClassDB::bind_method(D_METHOD("reload_asset"), &GaussianSplatNode3D::reload_asset);
    ClassDB::bind_method(D_METHOD("is_asset_loading"), &GaussianSplatNode3D::is_asset_loading);

    ClassDB::bind_method(D_METHOD("set_splat_data", "positions", "colors", "scales", "opacities", "rotations",
                               "spherical_harmonics", "palette_ids", "painterly_flags", "normals", "brush_axes",
                               "stroke_ages", "is_2d_mode"),
            &GaussianSplatNode3D::set_splat_data,
            DEFVAL(PackedColorArray()),
            DEFVAL(PackedVector3Array()),
            DEFVAL(PackedFloat32Array()),
            DEFVAL(TypedArray<Quaternion>()),
            DEFVAL(PackedFloat32Array()),
            DEFVAL(PackedInt32Array()),
            DEFVAL(PackedInt32Array()),
            DEFVAL(PackedVector3Array()),
            DEFVAL(PackedVector2Array()),
            DEFVAL(PackedFloat32Array()),
            DEFVAL(false));

    // Quality settings
    ADD_GROUP("Quality", "quality/");
    ClassDB::bind_method(D_METHOD("set_quality_preset", "preset"), &GaussianSplatNode3D::set_quality_preset);
    ClassDB::bind_method(D_METHOD("get_quality_preset"), &GaussianSplatNode3D::get_quality_preset);
    ADD_PROPERTY(PropertyInfo(Variant::INT, "quality/preset", PROPERTY_HINT_ENUM, "Performance,Balanced,Quality,Custom"), "set_quality_preset", "get_quality_preset");

    ClassDB::bind_method(D_METHOD("set_lod_bias", "bias"), &GaussianSplatNode3D::set_lod_bias);
    ClassDB::bind_method(D_METHOD("get_lod_bias"), &GaussianSplatNode3D::get_lod_bias);
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "quality/lod_bias", PROPERTY_HINT_RANGE, GS_LOD_BIAS_HINT_RANGE), "set_lod_bias", "get_lod_bias");

    ClassDB::bind_method(D_METHOD("set_max_render_distance", "distance"), &GaussianSplatNode3D::set_max_render_distance);
    ClassDB::bind_method(D_METHOD("get_max_render_distance"), &GaussianSplatNode3D::get_max_render_distance);
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "quality/max_render_distance", PROPERTY_HINT_RANGE, "0.0,10000.0,1.0,or_greater,suffix:m"), "set_max_render_distance", "get_max_render_distance");

    ClassDB::bind_method(D_METHOD("set_max_splat_count", "count"), &GaussianSplatNode3D::set_max_splat_count);
    ClassDB::bind_method(D_METHOD("get_max_splat_count"), &GaussianSplatNode3D::get_max_splat_count);
    ADD_PROPERTY(PropertyInfo(Variant::INT, "quality/max_splat_count", PROPERTY_HINT_RANGE, "1000,10000000,1000"), "set_max_splat_count", "get_max_splat_count");

    // Painterly settings
    ADD_GROUP("Painterly", "painterly/");
    ClassDB::bind_method(D_METHOD("set_enable_painterly", "enabled"), &GaussianSplatNode3D::set_enable_painterly);
    ClassDB::bind_method(D_METHOD("is_painterly_enabled"), &GaussianSplatNode3D::is_painterly_enabled);
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "painterly/enabled"), "set_enable_painterly", "is_painterly_enabled");

    ClassDB::bind_method(D_METHOD("set_edge_threshold", "threshold"), &GaussianSplatNode3D::set_edge_threshold);
    ClassDB::bind_method(D_METHOD("get_edge_threshold"), &GaussianSplatNode3D::get_edge_threshold);
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "painterly/edge_threshold", PROPERTY_HINT_RANGE, "0.0,1.0,0.01"), "set_edge_threshold", "get_edge_threshold");

    ClassDB::bind_method(D_METHOD("set_stroke_opacity", "opacity"), &GaussianSplatNode3D::set_stroke_opacity);
    ClassDB::bind_method(D_METHOD("get_stroke_opacity"), &GaussianSplatNode3D::get_stroke_opacity);
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "painterly/stroke_opacity", PROPERTY_HINT_RANGE, "0.0,1.0,0.01"), "set_stroke_opacity", "get_stroke_opacity");

    ClassDB::bind_method(D_METHOD("set_stroke_width", "width"), &GaussianSplatNode3D::set_stroke_width);
    ClassDB::bind_method(D_METHOD("get_stroke_width"), &GaussianSplatNode3D::get_stroke_width);
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "painterly/stroke_width", PROPERTY_HINT_RANGE, "0.1,5.0,0.1"), "set_stroke_width", "get_stroke_width");

    // Legacy method retained for existing scenes/scripts.
    ClassDB::bind_method(D_METHOD("set_color_variation", "variation"), &GaussianSplatNode3D::set_color_variation);
    ClassDB::bind_method(D_METHOD("get_color_variation"), &GaussianSplatNode3D::get_color_variation);

    ClassDB::bind_method(D_METHOD("set_temporal_blend", "blend"), &GaussianSplatNode3D::set_temporal_blend);
    ClassDB::bind_method(D_METHOD("get_temporal_blend"), &GaussianSplatNode3D::get_temporal_blend);
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "painterly/temporal_blend", PROPERTY_HINT_RANGE, "0.01,1.0,0.01"), "set_temporal_blend", "get_temporal_blend");

    ClassDB::bind_method(D_METHOD("set_painterly_seed", "seed"), &GaussianSplatNode3D::set_painterly_seed);
    ClassDB::bind_method(D_METHOD("get_painterly_seed"), &GaussianSplatNode3D::get_painterly_seed);
    ADD_PROPERTY(PropertyInfo(Variant::INT, "painterly/seed", PROPERTY_HINT_RANGE, "0,65535,1"), "set_painterly_seed", "get_painterly_seed");

    // #997/#851: `painterly/material` was authored in four places across the
    // shipped demo scenes (tests/examples/godot/test_project/scenes/
    // testlevel.tscn:405,553,558 and ancient_corinth.tscn:116) against a
    // property that was never bound, so Godot discarded it at scene load and
    // painterly silently rendered the baseline. Binding it repairs
    // already-authored intent; it is not new API surface.
    //
    // Only ancient_corinth.tscn starts rendering painterly as a result.
    // testlevel.tscn's three GaussianSplatNode3D share one World3D, so
    // _is_renderer_shared_with_other_content() is true there and
    // apply_renderer_settings() forces painterly off and skips the material
    // push entirely. That is #329's P2 contract, not a defect of this binding,
    // and it is unchanged here.
    ClassDB::bind_method(D_METHOD("set_painterly_material", "material"), &GaussianSplatNode3D::set_painterly_material);
    ClassDB::bind_method(D_METHOD("get_painterly_material"), &GaussianSplatNode3D::get_painterly_material);
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "painterly/material", PROPERTY_HINT_RESOURCE_TYPE, "PainterlyMaterial"),
            "set_painterly_material", "get_painterly_material");

    // Rendering settings
    ADD_GROUP("Rendering", "rendering/");
    ClassDB::bind_method(D_METHOD("set_update_mode", "mode"), &GaussianSplatNode3D::set_update_mode);
    ClassDB::bind_method(D_METHOD("get_update_mode"), &GaussianSplatNode3D::get_update_mode);
    ADD_PROPERTY(PropertyInfo(Variant::INT, "rendering/update_mode", PROPERTY_HINT_ENUM, "Always,When Visible,When Parent Visible,Manual"), "set_update_mode", "get_update_mode");

    ClassDB::bind_method(D_METHOD("set_cast_shadow", "enabled"), &GaussianSplatNode3D::set_cast_shadow);
    ClassDB::bind_method(D_METHOD("get_cast_shadow"), &GaussianSplatNode3D::get_cast_shadow);
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "rendering/cast_shadow"), "set_cast_shadow", "get_cast_shadow");

    ClassDB::bind_method(D_METHOD("set_antialiasing_compensation", "mode"), &GaussianSplatNode3D::set_antialiasing_compensation);
    ClassDB::bind_method(D_METHOD("get_antialiasing_compensation"), &GaussianSplatNode3D::get_antialiasing_compensation);
    ADD_PROPERTY(PropertyInfo(Variant::INT, "rendering/antialiasing_compensation", PROPERTY_HINT_ENUM, "Auto,Off,On"),
            "set_antialiasing_compensation", "get_antialiasing_compensation");

    ClassDB::bind_method(D_METHOD("set_use_frustum_culling", "enabled"), &GaussianSplatNode3D::set_use_frustum_culling);
    ClassDB::bind_method(D_METHOD("is_frustum_culling_enabled"), &GaussianSplatNode3D::is_frustum_culling_enabled);
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "rendering/frustum_culling"), "set_use_frustum_culling", "is_frustum_culling_enabled");

    // Legacy method retained for existing scenes/scripts.
    ClassDB::bind_method(D_METHOD("set_use_occlusion_culling", "enabled"), &GaussianSplatNode3D::set_use_occlusion_culling);
    ClassDB::bind_method(D_METHOD("is_occlusion_culling_enabled"), &GaussianSplatNode3D::is_occlusion_culling_enabled);

    // Legacy render-thread path deprecated; no longer exposed as a property.

    ClassDB::bind_method(D_METHOD("set_opacity", "opacity"), &GaussianSplatNode3D::set_opacity);
    ClassDB::bind_method(D_METHOD("get_opacity"), &GaussianSplatNode3D::get_opacity);
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "rendering/opacity", PROPERTY_HINT_RANGE, "0.0,8.0,0.01"), "set_opacity", "get_opacity");

    ClassDB::bind_method(D_METHOD("set_effect_position_scale", "scale"), &GaussianSplatNode3D::set_effect_position_scale);
    ClassDB::bind_method(D_METHOD("get_effect_position_scale"), &GaussianSplatNode3D::get_effect_position_scale);
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "rendering/effect_position_scale", PROPERTY_HINT_RANGE, "0.0,4.0,0.01,or_greater"), "set_effect_position_scale", "get_effect_position_scale");

    ClassDB::bind_method(D_METHOD("set_effect_opacity_scale", "scale"), &GaussianSplatNode3D::set_effect_opacity_scale);
    ClassDB::bind_method(D_METHOD("get_effect_opacity_scale"), &GaussianSplatNode3D::get_effect_opacity_scale);
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "rendering/effect_opacity_scale", PROPERTY_HINT_RANGE, "0.0,4.0,0.01,or_greater"), "set_effect_opacity_scale", "get_effect_opacity_scale");

    ClassDB::bind_method(D_METHOD("set_scene_effectors_enabled", "enabled"), &GaussianSplatNode3D::set_scene_effectors_enabled);
    ClassDB::bind_method(D_METHOD("is_scene_effectors_enabled"), &GaussianSplatNode3D::is_scene_effectors_enabled);
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "rendering/scene_effectors_enabled"), "set_scene_effectors_enabled", "is_scene_effectors_enabled");

    ClassDB::bind_method(D_METHOD("set_scene_effector_layer_mask", "mask"), &GaussianSplatNode3D::set_scene_effector_layer_mask);
    ClassDB::bind_method(D_METHOD("get_scene_effector_layer_mask"), &GaussianSplatNode3D::get_scene_effector_layer_mask);
    // PROPERTY_HINT_LAYERS_3D_RENDER renders the compact 4x5 layer grid used by
    // VisualInstance3D::layers (scene/3d/visual_instance_3d.cpp:188) instead of the
    // ~700 px vertical checkbox list PROPERTY_HINT_FLAGS produces. Bit semantics are
    // unchanged: bit N still means "layer N+1".
    ADD_PROPERTY(PropertyInfo(Variant::INT, "rendering/scene_effector_layer_mask", PROPERTY_HINT_LAYERS_3D_RENDER),
            "set_scene_effector_layer_mask", "get_scene_effector_layer_mask");

    ClassDB::bind_method(D_METHOD("set_scene_effector_scope_root", "scope_root"), &GaussianSplatNode3D::set_scene_effector_scope_root);
    ClassDB::bind_method(D_METHOD("get_scene_effector_scope_root"), &GaussianSplatNode3D::get_scene_effector_scope_root);
    ADD_PROPERTY(PropertyInfo(Variant::NODE_PATH, "rendering/scene_effector_scope_root", PROPERTY_HINT_NODE_PATH_VALID_TYPES, "Node"),
            "set_scene_effector_scope_root", "get_scene_effector_scope_root");
    ClassDB::bind_method(D_METHOD("get_last_matched_scene_effector_count"), &GaussianSplatNode3D::get_last_matched_scene_effector_count);
    ClassDB::bind_method(D_METHOD("get_scene_effector_debug_state"), &GaussianSplatNode3D::get_scene_effector_debug_state);
    ClassDB::bind_method(D_METHOD("is_scene_effector_position_active"), &GaussianSplatNode3D::is_scene_effector_position_active);
    ClassDB::bind_method(D_METHOD("is_scene_effector_opacity_active"), &GaussianSplatNode3D::is_scene_effector_opacity_active);

    ClassDB::bind_method(D_METHOD("set_wind_override_enabled", "enabled"), &GaussianSplatNode3D::set_wind_override_enabled);
    ClassDB::bind_method(D_METHOD("is_wind_override_enabled"), &GaussianSplatNode3D::is_wind_override_enabled);
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "rendering/wind_override_enabled"), "set_wind_override_enabled", "is_wind_override_enabled");

    ClassDB::bind_method(D_METHOD("set_wind_enabled", "enabled"), &GaussianSplatNode3D::set_wind_enabled);
    ClassDB::bind_method(D_METHOD("is_wind_enabled"), &GaussianSplatNode3D::is_wind_enabled);
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "rendering/wind_enabled"), "set_wind_enabled", "is_wind_enabled");

    ClassDB::bind_method(D_METHOD("set_wind_strength", "strength"), &GaussianSplatNode3D::set_wind_strength);
    ClassDB::bind_method(D_METHOD("get_wind_strength"), &GaussianSplatNode3D::get_wind_strength);
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "rendering/wind_strength", PROPERTY_HINT_RANGE, "0.0,10.0,0.01,or_greater"), "set_wind_strength", "get_wind_strength");

    ClassDB::bind_method(D_METHOD("set_wind_direction", "direction"), &GaussianSplatNode3D::set_wind_direction);
    ClassDB::bind_method(D_METHOD("get_wind_direction"), &GaussianSplatNode3D::get_wind_direction);
    ADD_PROPERTY(PropertyInfo(Variant::VECTOR3, "rendering/wind_direction"), "set_wind_direction", "get_wind_direction");

    ClassDB::bind_method(D_METHOD("set_wind_frequency", "frequency"), &GaussianSplatNode3D::set_wind_frequency);
    ClassDB::bind_method(D_METHOD("get_wind_frequency"), &GaussianSplatNode3D::get_wind_frequency);
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "rendering/wind_frequency", PROPERTY_HINT_RANGE, "0.0,8.0,0.01,or_greater"), "set_wind_frequency", "get_wind_frequency");

    ClassDB::bind_method(D_METHOD("set_color_grading", "grading"), &GaussianSplatNode3D::set_color_grading);
    ClassDB::bind_method(D_METHOD("get_color_grading"), &GaussianSplatNode3D::get_color_grading);
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "rendering/color_grading", PROPERTY_HINT_RESOURCE_TYPE, "ColorGradingResource"), "set_color_grading", "get_color_grading");

    ClassDB::bind_method(D_METHOD("bake_color_grading"), &GaussianSplatNode3D::bake_color_grading);
    ClassDB::bind_method(D_METHOD("bake_color_grading_snapshot", "grading_snapshot"), &GaussianSplatNode3D::bake_color_grading_snapshot);
    ClassDB::bind_method(D_METHOD("restore_color_grading"), &GaussianSplatNode3D::restore_color_grading);
    ClassDB::bind_method(D_METHOD("is_color_grading_baked"), &GaussianSplatNode3D::is_color_grading_baked);

    ADD_GROUP("Recolor", "");
    ClassDB::bind_method(D_METHOD("set_tint_color", "color"), &GaussianSplatNode3D::set_tint_color);
    ClassDB::bind_method(D_METHOD("get_tint_color"), &GaussianSplatNode3D::get_tint_color);
    ClassDB::bind_method(D_METHOD("set_tint_strength", "strength"), &GaussianSplatNode3D::set_tint_strength);
    ClassDB::bind_method(D_METHOD("get_tint_strength"), &GaussianSplatNode3D::get_tint_strength);
    ClassDB::bind_method(D_METHOD("get_emissive"), &GaussianSplatNode3D::get_emissive);
    ADD_PROPERTY(PropertyInfo(Variant::COLOR, "tint", PROPERTY_HINT_COLOR_NO_ALPHA), "set_tint_color", "get_tint_color");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "tint_strength", PROPERTY_HINT_RANGE, "0,1,0.01"), "set_tint_strength", "get_tint_strength");
    ADD_PROPERTY(PropertyInfo(Variant::COLOR, EMISSION_PROPERTY, PROPERTY_HINT_COLOR_NO_ALPHA), "set_emissive", "get_emissive");

    ADD_GROUP("Picking", "");
    ClassDB::bind_method(D_METHOD("set_pick_layer", "layer"), &GaussianSplatNode3D::set_pick_layer);
    ClassDB::bind_method(D_METHOD("get_pick_layer"), &GaussianSplatNode3D::get_pick_layer);
    ADD_PROPERTY(PropertyInfo(Variant::INT, "pick_layer", PROPERTY_HINT_LAYERS_3D_RENDER), "set_pick_layer", "get_pick_layer");

    // Performance monitoring
    ClassDB::bind_method(D_METHOD("get_visible_splat_count"), &GaussianSplatNode3D::get_visible_splat_count);
    ClassDB::bind_method(D_METHOD("get_total_splat_count"), &GaussianSplatNode3D::get_total_splat_count);
    ClassDB::bind_method(D_METHOD("get_last_update_time_ms"), &GaussianSplatNode3D::get_last_update_time_ms);
    ClassDB::bind_method(D_METHOD("get_gpu_memory_mb"), &GaussianSplatNode3D::get_gpu_memory_mb);
    ClassDB::bind_method(D_METHOD("get_statistics"), &GaussianSplatNode3D::get_statistics);
    ClassDB::bind_method(D_METHOD("get_configuration_warnings"), &GaussianSplatNode3D::get_configuration_warnings);

    // Editor helpers
    ADD_GROUP("Debug", "debug/");
    ClassDB::bind_method(D_METHOD("set_preview_enabled", "enabled"), &GaussianSplatNode3D::set_preview_enabled);
    ClassDB::bind_method(D_METHOD("is_preview_enabled"), &GaussianSplatNode3D::is_preview_enabled);
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "debug/preview_enabled"), "set_preview_enabled", "is_preview_enabled");

    ClassDB::bind_method(D_METHOD("set_show_bounds", "show"), &GaussianSplatNode3D::set_show_bounds);
    ClassDB::bind_method(D_METHOD("is_showing_bounds"), &GaussianSplatNode3D::is_showing_bounds);
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "debug/show_bounds"), "set_show_bounds", "is_showing_bounds");

    ClassDB::bind_method(D_METHOD("set_show_statistics", "show"), &GaussianSplatNode3D::set_show_statistics);
    ClassDB::bind_method(D_METHOD("is_showing_statistics"), &GaussianSplatNode3D::is_showing_statistics);
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "debug/show_statistics"), "set_show_statistics", "is_showing_statistics");

    // Debug overlay methods from PR #145
    ClassDB::bind_method(D_METHOD("set_show_tile_grid", "show"), &GaussianSplatNode3D::set_show_tile_grid);
    ClassDB::bind_method(D_METHOD("is_showing_tile_grid"), &GaussianSplatNode3D::is_showing_tile_grid);
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "debug/show_tile_grid"), "set_show_tile_grid", "is_showing_tile_grid");

    ClassDB::bind_method(D_METHOD("set_show_density_heatmap", "show"), &GaussianSplatNode3D::set_show_density_heatmap);
    ClassDB::bind_method(D_METHOD("is_showing_density_heatmap"), &GaussianSplatNode3D::is_showing_density_heatmap);
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "debug/show_density_heatmap"), "set_show_density_heatmap", "is_showing_density_heatmap");

    ClassDB::bind_method(D_METHOD("set_show_performance_hud", "show"), &GaussianSplatNode3D::set_show_performance_hud);
    ClassDB::bind_method(D_METHOD("is_showing_performance_hud"), &GaussianSplatNode3D::is_showing_performance_hud);
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "debug/show_performance_hud"), "set_show_performance_hud", "is_showing_performance_hud");

    ClassDB::bind_method(D_METHOD("set_show_lod_spheres", "show"), &GaussianSplatNode3D::set_show_lod_spheres);
    ClassDB::bind_method(D_METHOD("is_showing_lod_spheres"), &GaussianSplatNode3D::is_showing_lod_spheres);
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "debug/show_lod_spheres"), "set_show_lod_spheres", "is_showing_lod_spheres");

    ClassDB::bind_method(D_METHOD("set_show_timing_gizmo", "show"), &GaussianSplatNode3D::set_show_timing_gizmo);
    ClassDB::bind_method(D_METHOD("is_showing_timing_gizmo"), &GaussianSplatNode3D::is_showing_timing_gizmo);
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "debug/show_timing_gizmo"), "set_show_timing_gizmo", "is_showing_timing_gizmo");

    ClassDB::bind_method(D_METHOD("set_debug_overlay_opacity", "opacity"), &GaussianSplatNode3D::set_debug_overlay_opacity);
    ClassDB::bind_method(D_METHOD("get_debug_overlay_opacity"), &GaussianSplatNode3D::get_debug_overlay_opacity);
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "debug/overlay_opacity", PROPERTY_HINT_RANGE, "0.0,1.0,0.01"), "set_debug_overlay_opacity", "get_debug_overlay_opacity");

    ClassDB::bind_method(D_METHOD("set_debug_draw_mode", "mode"), &GaussianSplatNode3D::set_debug_draw_mode);
    ClassDB::bind_method(D_METHOD("get_debug_draw_mode"), &GaussianSplatNode3D::get_debug_draw_mode);
    ADD_PROPERTY(PropertyInfo(Variant::INT, "debug/debug_draw_mode", PROPERTY_HINT_ENUM, "Off,Wireframe,Points,Heatmap"), "set_debug_draw_mode", "get_debug_draw_mode");

    ClassDB::bind_method(D_METHOD("set_runtime_preview_enabled", "enabled"), &GaussianSplatNode3D::set_runtime_preview_enabled);
    ClassDB::bind_method(D_METHOD("is_runtime_preview_enabled"), &GaussianSplatNode3D::is_runtime_preview_enabled);
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "debug/runtime_preview"), "set_runtime_preview_enabled", "is_runtime_preview_enabled");

    ClassDB::bind_method(D_METHOD("set_show_residency_hud", "show"), &GaussianSplatNode3D::set_show_residency_hud);
    ClassDB::bind_method(D_METHOD("is_showing_residency_hud"), &GaussianSplatNode3D::is_showing_residency_hud);
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "debug/show_residency_hud"), "set_show_residency_hud", "is_showing_residency_hud");

    // Get renderer method from master
    ClassDB::bind_method(D_METHOD("get_renderer"), &GaussianSplatNode3D::get_renderer);

    // Manual update
    ClassDB::bind_method(D_METHOD("update_splats"), &GaussianSplatNode3D::update_splats);
    ClassDB::bind_method(D_METHOD("force_update"), &GaussianSplatNode3D::force_update);

    // Enums
    BIND_ENUM_CONSTANT(QUALITY_PERFORMANCE);
    BIND_ENUM_CONSTANT(QUALITY_BALANCED);
    BIND_ENUM_CONSTANT(QUALITY_QUALITY);
    BIND_ENUM_CONSTANT(QUALITY_CUSTOM);

    BIND_ENUM_CONSTANT(UPDATE_MODE_ALWAYS);
    BIND_ENUM_CONSTANT(UPDATE_MODE_WHEN_VISIBLE);
    BIND_ENUM_CONSTANT(UPDATE_MODE_WHEN_PARENT_VISIBLE);
    BIND_ENUM_CONSTANT(UPDATE_MODE_MANUAL);

    BIND_ENUM_CONSTANT(DEBUG_DRAW_OFF);
    BIND_ENUM_CONSTANT(DEBUG_DRAW_WIREFRAME);
    BIND_ENUM_CONSTANT(DEBUG_DRAW_POINTS);
    BIND_ENUM_CONSTANT(DEBUG_DRAW_HEATMAP);

    BIND_ENUM_CONSTANT(ANTIALIASING_COMPENSATION_AUTO);
    BIND_ENUM_CONSTANT(ANTIALIASING_COMPENSATION_OFF);
    BIND_ENUM_CONSTANT(ANTIALIASING_COMPENSATION_ON);

    // Signals
    ADD_SIGNAL(MethodInfo("asset_loaded"));
    ADD_SIGNAL(MethodInfo("asset_loading_failed", PropertyInfo(Variant::STRING, "error")));
    ADD_SIGNAL(MethodInfo("viewport_visibility_changed", PropertyInfo(Variant::BOOL, "visible")));
}

GaussianSplatNode3D::GaussianSplatNode3D() :
        asset_helper(*this),
        viewport_helper(*this),
        debug_helper(*this),
        quality_helper(*this),
        visibility_helper(*this),
        renderer_helper(*this) {
    region_overrides.instantiate();
    set_notify_transform(true);

    // Initialize default bounds
    local_aabb = AABB(Vector3(-1, -1, -1), Vector3(2, 2, 2));
    world_aabb = local_aabb;
    _ensure_gaussian_base();

    GaussianSplatSettingsManager::DebugOverlaySettings debug_settings =
            GaussianSplatSettingsManager::load_debug_overlay_settings();
    show_tile_grid = debug_settings.show_tile_grid;
    show_density_heatmap = debug_settings.show_density_heatmap;
    show_performance_hud = debug_settings.show_performance_hud;
    show_residency_hud = debug_settings.show_residency_hud;

    // Apply default quality preset
    _apply_quality_preset();
}

GaussianSplatNode3D::~GaussianSplatNode3D() {
    _disconnect_viewport_observers();
    _clear_asset();
    _release_gaussian_base();
    _clear_parent_visibility_tracking();

    render_instance.free_instance();
}

// Valid inside one pass of run_frame_pass(), in which nothing moves a camera but a handler of
// viewport_visibility_changed: _update_visibility() then calls forget().
struct GaussianSplatNode3D::FrameView {
    const Viewport *viewport = nullptr;
    const Camera3D *camera = nullptr;
    Transform3D camera_transform;
    bool has_frustum = false;
    RendererSceneCull::Frustum frustum;
    const GaussianSplatRenderer *camera_pushed_to = nullptr;

    void look_through(const Viewport *p_viewport, const Camera3D *p_camera) {
        if (viewport == p_viewport && camera == p_camera && camera) { return; }
        viewport = p_viewport;
        camera = p_camera;
        camera_transform = camera ? camera->get_camera_transform() : Transform3D();
        has_frustum = false;
        camera_pushed_to = nullptr;
    }
    const RendererSceneCull::Frustum &get_frustum() {
        if (!has_frustum) {
            frustum = RendererSceneCull::Frustum(camera->get_frustum());
            has_frustum = true;
            frustums_built.fetch_add(1, std::memory_order_relaxed);
        }
        return frustum;
    }
    void forget() { *this = FrameView(); }
};

void GaussianSplatNode3D::_notification_enter_tree() {
    // When GaussianSplatManager exists, it drives updates via frame_pre_draw.
    // Only enable NOTIFICATION_PROCESS and an own frame_pre_draw connection as fallback when manager is unavailable.
    GaussianSplatManager *manager = GaussianSplatManager::get_singleton();
    if (RenderingServer *rs = manager ? nullptr : RS::get_singleton()) {
        const Callable callback = callable_mp(this, &GaussianSplatNode3D::_on_frame_pre_draw_without_manager);
        if (!rs->is_connected(SNAME("frame_pre_draw"), callback)) { rs->connect(SNAME("frame_pre_draw"), callback); }
        GaussianSplatSceneDirector::keep_publication_last();
    }
    if (manager) {
        set_update_mode(update_mode);
        // Manager handles updates - disable node processing to avoid double updates.
        set_process(false);
        manager->register_node(this);
    } else {
        // Fallback: no manager, enable process-based updates.
        set_update_mode(update_mode);
    }

    _update_bounds();
    _update_visibility();
    Viewport *initial_viewport = Engine::get_singleton()->is_editor_hint() ? _find_editor_scene_viewport() : get_viewport();
    _update_cached_render_target(initial_viewport);

    // Ensure renderer exists and has correct instance transform before first render.
    // This is critical for editor viewport rendering which may happen before
    // NOTIFICATION_PROCESS fires.
    _ensure_renderer();
    _update_render_instance();
    _register_shared_renderer();
    _update_debug_hud_visibility();
}

void GaussianSplatNode3D::_notification_enter_world() {
    drawn_pose.set(get_global_transform()); // The registration below runs before the first interpolated update.
    _ensure_renderer();
    _update_render_instance();
    _register_shared_renderer();
    _replay_color_grading_if_pending();
    debug_helper.apply_renderer_debug_settings();
    _update_debug_hud_visibility();
    notify_property_list_changed();
}

void GaussianSplatNode3D::_notification_exit_tree() {
    if (RenderingServer *rs = RS::get_singleton()) {
        const Callable callback = callable_mp(this, &GaussianSplatNode3D::_on_frame_pre_draw_without_manager);
        if (rs->is_connected(SNAME("frame_pre_draw"), callback)) { rs->disconnect(SNAME("frame_pre_draw"), callback); }
    }
    _destroy_debug_hud_control();
    visible_in_viewport = false;
    _update_visibility();
    _clear_parent_visibility_tracking();
    _update_cached_render_target(nullptr);
    renderer_helper.release_renderer_settings_ownership();
    // #839 round 8: leaving the tree is a genuine unbind, so drop the binding
    // record here -- before the recompute inside _unregister_shared_renderer(),
    // which must not see this node.
    _unbind_renderer_binding_record();
    _unregister_shared_renderer();

    // NOTE: do NOT reset grading_pushed_for_current_data here. The
    // owner.renderer reference is not cleared on tree-exit (only
    // fetched when null in ensure_renderer), so the data-ready window
    // for this renderer reference continues across exit/re-enter.
    // Resetting here would let _update_asset re-clobber a peer's
    // grading on a shared renderer after a transient detach. The flag
    // is cleared in the right places: _clear_asset (data going away)
    // and ensure_renderer (new renderer reference).

    // Release GPU storage when detached to avoid keeping allocations alive.
    // Storage will be reallocated on re-enter if needed.
    _release_gaussian_base();

    render_instance.free_instance();

    if (GaussianSplatManager *manager = GaussianSplatManager::get_singleton()) {
        manager->unregister_node(this);
    }
}

void GaussianSplatNode3D::_notification_process() {
    if (OS::get_singleton()->has_feature("headless")) {
        process_gaussian_render();
        return;
    }

    // Only process here if GaussianSplatManager is unavailable.
    // When the manager exists, it calls process_gaussian_render() from frame_pre_draw.
    if (!GaussianSplatManager::get_singleton()) {
        process_gaussian_render();
    }
}

void GaussianSplatNode3D::_notification(int p_what) {
    switch (p_what) {
        case NOTIFICATION_ENTER_TREE: {
            _notification_enter_tree();
        } break;

        case NOTIFICATION_ENTER_WORLD: {
            _notification_enter_world();
        } break;

        case NOTIFICATION_EXIT_WORLD: {
            // World-switch lifecycle: Godot emits EXIT_WORLD when a Node3D's
            // resolved World3D changes without a tree removal. Unregister from
            // the scene director so the instance doesn't linger in the old
            // SharedWorld. ENTER_WORLD will re-register in the new world. A
            // belt-and-braces safety against stale records — `register_instance`
            // also migrates on its own, but an unregister here keeps the
            // lifecycle deterministic for tooling and diagnostics.
            //
            // #839 round 8: leaving the world is a genuine unbind too (the node
            // stops resolving this World3D's shared renderer), so drop the
            // binding record first -- ENTER_WORLD re-runs ensure_renderer() and
            // re-registers it.
            _unbind_renderer_binding_record();
            _unregister_shared_renderer();
        } break;

        case NOTIFICATION_READY: {
        } break;

        case NOTIFICATION_EXIT_TREE: {
            _notification_exit_tree();
        } break;

        case NOTIFICATION_PREDELETE: {
            // Per-node PREDELETE drops *this* node's references only. It
            // intentionally does NOT call teardown_world_for_scenario(): that
            // is a scenario-wide nuclear teardown which would wipe the
            // SharedWorld (instances, world-submission, renderer ref) shared
            // by sibling nodes in the same scenario, breaking their rendering
            // until they happen to re-register.
            //
            // The director already handles correct lifetime: unregister_instance
            // calls _prune_world_if_unused which checks the renderer's
            // reference count, so the SharedWorld is reclaimed exactly when
            // the LAST node leaves (matching the prior per-instance contract
            // from NOTIFICATION_EXIT_TREE).
            //
            // Scenario-wide teardown is the responsibility of
            // GaussianSplatWorld3D::NOTIFICATION_PREDELETE (the World3D
            // container surface) -- see PR 4 of #352 and the F6 reload path
            // in gaussian_splat_world_3d.cpp.
            //
            // Ordering matters here, and PREDELETE can come on either side of
            // NOTIFICATION_EXIT_TREE:
            //   * remove_child() first, then memdelete()/queue_free(): EXIT_TREE
            //     already ran _unregister_shared_renderer() ->
            //     unregister_instance() -> _prune_world_if_unused() while this
            //     node still held its `renderer` member Ref, so the prune saw
            //     refcount>1 and skipped. EXIT_TREE also released the gaussian
            //     base, so the member is the last Ref this node holds. The
            //     second _unregister_shared_renderer() is a no-op for prune
            //     purposes (the instance record is gone, so unregister_instance
            //     returns before _prune_world_if_unused -- Codex review comment
            //     #3294797692 on PR #387), hence the explicit
            //     try_prune_world_if_unused() below.
            //   * queue_free()/memdelete() of a node that is still inside the
            //     tree: Object::_predelete() notifies the derived class first
            //     (core/object/object.cpp), so this handler runs BEFORE Node
            //     takes the node out of the tree and EXIT_TREE runs. The storage
            //     slot behind gaussian_base still holds a second renderer Ref
            //     (gaussian_set_renderer). Without releasing it here, the prune
            //     below saw refcount>1, and EXIT_TREE then dropped that Ref with
            //     nobody pruning afterwards: the renderer and its SharedWorld
            //     outlived the last node (#1700; a new World3D per level leaked
            //     one renderer per level). EXIT_TREE still follows the prune and
            //     pushes this node's visibility to the director; its update and
            //     unregister paths look worlds up without creating one
            //     (_existing_world_for_instance), or that push would re-create
            //     the pruned SharedWorld with a fresh renderer.
            // So both Refs go before the prune: the gaussian base first (its
            // #1161 order -- unset base, clear the slot's renderer, free through
            // the RenderingServer -- lives in _release_gaussian_base()), then the
            // member. On the EXIT_TREE-first path the release is a no-op, and on
            // the PREDELETE-first path the later EXIT_TREE release is one.
            // Without the explicit prune the SharedWorld lingers across reload
            // cycles holding the renderer/data lifetime anchor, defeating the
            // F6-reload-leak fix that motivated the per-node teardown originally.
            //
            // #839 round 8: dropping the `renderer` Ref IS the unbind, so the
            // binding record goes first -- after the unref() there is no Ref
            // left to name the renderer to forget. Redundant when EXIT_TREE
            // already ran, but the record must not be able to outlive the
            // node's last Ref on either order.
            _unbind_renderer_binding_record();
            _release_gaussian_base();
            renderer.unref();
            _unregister_shared_renderer();
            if (GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton()) {
                director->try_prune_world_if_unused(last_known_scenario);
            }
            last_known_scenario = RID();
        } break;

        case NOTIFICATION_TRANSFORM_CHANGED: {
            _on_transform_changed();
        } break;

        case NOTIFICATION_VISIBILITY_CHANGED: {
            if (SceneTree::is_fti_enabled() && is_inside_world() && is_visible_in_tree()) {
                // Hidden nodes get no interpolated updates. As VisualInstance3D: come back at the current place.
                _push_drawn_transform(get_global_transform());
            }
            _update_visibility();
        } break;

        case NOTIFICATION_PROCESS: {
            _notification_process();
        } break;

    }
}

void GaussianSplatNode3D::_validate_property(PropertyInfo &p_property) const {
    if (_is_renderer_shared_with_other_content(renderer)) {
        // Color grading stays visible on every node even when the renderer is
        // shared: each node pushes its own grading to the renderer (last
        // write wins until per-submission grading lands). Painterly and
        // renderer-wide quality knobs (lod_bias, max_splats) remain
        // renderer-wide and are hidden here on non-owner peers — see
        // gaussian_splat_node_helpers.cpp for the ownership/silent-drop logic
        // these match.
        //
        // The four debug overlay toggles are deliberately NOT in this list
        // since #831: they are pushed as the union over all peers, so they
        // work on a shared renderer and must stay editable. Hiding them was
        // the visible half of a suppression that made them unreachable in
        // every scene with more than one splat node.
        if (p_property.name.begins_with("painterly/") ||
                p_property.name == "quality/lod_bias" ||
                p_property.name == "quality/max_splat_count") {
            p_property.usage = PROPERTY_USAGE_NO_EDITOR;
            return;
        }
    }

    // Hide painterly settings if disabled
    if (!enable_painterly) {
        if (p_property.name.begins_with("painterly/") && p_property.name != "painterly/enabled") {
            p_property.usage = PROPERTY_USAGE_NO_EDITOR;
        }
    }
    // Hide per-instance wind controls unless override is enabled.
    if (!wind_override_enabled) {
        if (p_property.name == "rendering/wind_enabled" ||
                p_property.name == "rendering/wind_strength" ||
                p_property.name == "rendering/wind_direction" ||
                p_property.name == "rendering/wind_frequency") {
            p_property.usage = PROPERTY_USAGE_NO_EDITOR;
        }
    }
    if (!scene_effectors_enabled) {
        if (p_property.name == "rendering/scene_effector_layer_mask" ||
                p_property.name == "rendering/scene_effector_scope_root") {
            p_property.usage = PROPERTY_USAGE_NO_EDITOR;
        }
    }

    // Hide custom quality settings if not in custom mode
    if (quality_preset != QUALITY_CUSTOM) {
        if (p_property.name == "quality/lod_bias" ||
            p_property.name == "quality/max_splat_count") {
            p_property.usage = PROPERTY_USAGE_NO_EDITOR;
        }
    }

    // Hide debug options in release builds
#ifndef DEBUG_ENABLED
    if (p_property.name.begins_with("debug/")) {
        p_property.usage = PROPERTY_USAGE_NO_EDITOR;
    }
#endif
}

bool GaussianSplatNode3D::_set(const StringName &p_name, const Variant &p_value) {
    // Legacy serialized property compatibility after property unbinding.
    if (p_name == StringName("painterly/color_variation")) {
        set_color_variation((float)p_value);
        return true;
    }
    if (p_name == StringName("rendering/occlusion_culling")) {
        set_use_occlusion_culling((bool)p_value);
        return true;
    }
    StringName region, region_field;
    if (_split_region_property(p_name, region, region_field)) {
        return _write_region_field(region, region_field, p_value);
    }
    if (p_name == SNAME("inherited_region_values")) {
        for (const String &name : PackedStringArray(p_value)) {
            if (_split_region_property(name, region, region_field)) { _write_region_field(region, region_field, Variant()); }
        }
        return true;
    }
#ifndef DISABLE_DEPRECATED
    // One-release compatibility for the removed `ply_file_path` property
    // (commit "remove node raw file path surface"). Old `.tscn` files still
    // serialize this property; without an _set hook Godot would silently
    // discard it on load and the node would come up with no asset. Migrate
    // by loading the path into a runtime GaussianSplatAsset and assigning
    // it to splat_asset. The property is intentionally NOT re-bound, so a
    // re-save of the scene drops the legacy field.
    if (p_name == StringName("ply_file_path")) {
        const String path = String(p_value);
        if (path.is_empty()) {
            return true;
        }
        WARN_DEPRECATED_MSG(vformat(
                "GaussianSplatNode3D.ply_file_path is deprecated and will be removed in a "
                "future release. The path '%s' was migrated at scene load to a runtime "
                "GaussianSplatAsset; assign a GaussianSplatAsset resource to `splat_asset` "
                "directly. Re-saving this scene will drop the legacy field.",
                path));
        Ref<GaussianSplatAsset> migrated_asset;
        migrated_asset.instantiate();
        GSStartupTrace::get_singleton()->begin_asset_open();
        const Error err = migrated_asset->load_from_file(path);
        if (err != OK || migrated_asset->get_splat_count() == 0) {
            ERR_PRINT(vformat(
                    "GaussianSplatNode3D: ply_file_path migration failed for '%s' (Error %d).",
                    path, (int)err));
            return true;
        }
        set_splat_asset(migrated_asset);
        return true;
    }
#endif
    return false;
}

// The regions/ values that a scene below this one sets and this node gave back: an instance or an inherited scene has to store that
// they are gone, or loading brings them back. The property itself cannot say it: read, it gives the value in effect.
PackedStringArray GaussianSplatNode3D::_get_inherited_region_values() const {
    PackedStringArray names;
    for (const Node *node = this; node; node = node->get_owner()) {
        // As PropertyUtils::get_node_states_stack(): the root of the scene that is saved has its own old state as the instance state.
        Ref<SceneState> state = node->get_owner() ? node->get_scene_instance_state() : node->get_scene_inherited_state();
        for (; state.is_valid(); state = state->get_base_scene_state()) {
            const int index = state->find_node_by_path(node->get_path_to(this));
            if (index < 0 || index >= state->get_node_count()) { continue; }
            for (int i = 0; i < state->get_node_property_count(index); ++i) {
                const String name = state->get_node_property_name(index, i);
                StringName region, field;
                if (_split_region_property(name, region, field) && !names.has(name) &&
                        !(region_overrides->own_fields(region) & GaussianSplatRegionOverride::field_bit(field))) {
                    names.push_back(name);
                }
            }
        }
    }
    return names;
}

bool GaussianSplatNode3D::_property_can_revert(const StringName &p_name) const {
    StringName region, region_field;
    return _split_region_property(p_name, region, region_field) &&
            (region_overrides->own_fields(region) & GaussianSplatRegionOverride::field_bit(region_field)) != 0;
}

bool GaussianSplatNode3D::_property_get_revert(const StringName &p_name, Variant &r_property) const {
    // null, not a colour: reverting makes the region follow the object again instead of freezing today's value.
    if (!_property_can_revert(p_name)) {
        return false;
    }
    r_property = Variant();
    return true;
}

bool GaussianSplatNode3D::_get(const StringName &p_name, Variant &r_ret) const {
    if (p_name == StringName("painterly/color_variation")) {
        r_ret = color_variation;
        return true;
    }
    if (p_name == StringName("rendering/occlusion_culling")) {
        r_ret = use_occlusion_culling;
        return true;
    }
    StringName region, region_field;
    if (_split_region_property(p_name, region, region_field)) {
        return region_overrides->get_field(region, region_field, r_ret);
    }
    if (p_name == SNAME("inherited_region_values")) {
        r_ret = _get_inherited_region_values();
        return true;
    }
    if (p_name == StringName("stats/visible_splats")) {
        r_ret = (int64_t)visible_splat_count;
        return true;
    }
    if (p_name == StringName("stats/total_splats")) {
        r_ret = (int64_t)total_splat_count;
        return true;
    }
    if (p_name == StringName("stats/update_time_ms")) {
        r_ret = last_update_time_ms;
        return true;
    }
    if (p_name == StringName("stats/gpu_memory_mb")) {
        r_ret = gpu_memory_mb;
        return true;
    }
    const Dictionary scene_effector_debug_state = get_scene_effector_debug_state();
    if (p_name == StringName("stats/matched_scene_effectors")) {
        r_ret = int64_t(scene_effector_debug_state.get(StringName("matched_count"), 0));
        return true;
    }
    if (p_name == StringName("stats/bound_scene_effectors")) {
        r_ret = int64_t(scene_effector_debug_state.get(StringName("bound_count"), 0));
        return true;
    }
    if (p_name == StringName("stats/scene_effector_truncated")) {
        r_ret = bool(scene_effector_debug_state.get(StringName("truncated"), false));
        return true;
    }
    if (p_name == StringName("stats/scene_effector_position_active")) {
        r_ret = bool(scene_effector_debug_state.get(StringName("position_active"), false));
        return true;
    }
    if (p_name == StringName("stats/scene_effector_opacity_active")) {
        r_ret = bool(scene_effector_debug_state.get(StringName("opacity_active"), false));
        return true;
    }
    return false;
}

void GaussianSplatNode3D::_get_property_list(List<PropertyInfo> *p_list) const {
    // regions/<name>/<field>. A scene stores only what a region owns: an inherited value keeps following the object, and
    // a scene without overrides stores nothing.
    LocalVector<GSRegionOverrideState::RegionProperties> regions;
    region_overrides->list_regions(regions);
    if (!regions.is_empty()) {
        List<PropertyInfo> fields;
        ClassDB::get_property_list(GaussianSplatRegionOverride::get_class_static(), &fields, true);
        for (const GSRegionOverrideState::RegionProperties &region : regions) {
            for (const PropertyInfo &field : fields) {
                const uint32_t bit = GaussianSplatRegionOverride::field_bit(field.name);
                if (bit == 0) {
                    continue;
                }
                PropertyInfo property = field;
                property.name = "regions/" + String(region.region) + "/" + (field.name == EMISSION_FIELD ? String(EMISSION_PROPERTY) : field.name);
                property.usage = PROPERTY_USAGE_EDITOR | ((region.own_fields & bit) ? PROPERTY_USAGE_STORAGE : PROPERTY_USAGE_NONE);
                p_list->push_back(property);
            }
        }
    }

    if (!_get_inherited_region_values().is_empty()) {
        p_list->push_back(PropertyInfo(Variant::PACKED_STRING_ARRAY, "inherited_region_values", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_STORAGE));
    }

    // Add performance statistics as read-only properties
    if (show_statistics) {
        p_list->push_back(PropertyInfo(Variant::INT, "stats/visible_splats", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_EDITOR | PROPERTY_USAGE_READ_ONLY));
        p_list->push_back(PropertyInfo(Variant::INT, "stats/total_splats", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_EDITOR | PROPERTY_USAGE_READ_ONLY));
        p_list->push_back(PropertyInfo(Variant::FLOAT, "stats/update_time_ms", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_EDITOR | PROPERTY_USAGE_READ_ONLY));
        p_list->push_back(PropertyInfo(Variant::FLOAT, "stats/gpu_memory_mb", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_EDITOR | PROPERTY_USAGE_READ_ONLY));
        p_list->push_back(PropertyInfo(Variant::INT, "stats/matched_scene_effectors", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_EDITOR | PROPERTY_USAGE_READ_ONLY));
        p_list->push_back(PropertyInfo(Variant::INT, "stats/bound_scene_effectors", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_EDITOR | PROPERTY_USAGE_READ_ONLY));
        p_list->push_back(PropertyInfo(Variant::BOOL, "stats/scene_effector_truncated", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_EDITOR | PROPERTY_USAGE_READ_ONLY));
        p_list->push_back(PropertyInfo(Variant::BOOL, "stats/scene_effector_position_active", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_EDITOR | PROPERTY_USAGE_READ_ONLY));
        p_list->push_back(PropertyInfo(Variant::BOOL, "stats/scene_effector_opacity_active", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_EDITOR | PROPERTY_USAGE_READ_ONLY));
    }
}

void GaussianSplatNode3D::set_splat_asset(const Ref<GaussianSplatAsset> &p_asset) {
    if (splat_asset == p_asset) {
        return;
    }

    // Arm the startup trace only when this assignment will drive a render
    // pipeline. Out-of-tree assignment (e.g. tests, programmatic builders that
    // configure the node before adding to a scene) and the three existing arm
    // sites (_load_asset, _set ply_file_path migration, drop handler) already
    // fire their own begin_asset_open() before this point - the asset_loading
    // flag guards against double-arming on the reload path.
    if (p_asset.is_valid() && is_inside_tree() && is_inside_world() && !asset_loading) {
        GSStartupTrace::get_singleton()->begin_asset_open();
    }

    if (splat_asset.is_valid() && splat_asset->is_connected("changed", callable_mp(this, &GaussianSplatNode3D::_on_asset_changed))) {
        splat_asset->disconnect("changed", callable_mp(this, &GaussianSplatNode3D::_on_asset_changed));
    }

    _clear_asset();
    splat_asset = p_asset;

    if (splat_asset.is_valid()) {
        if (!splat_asset->is_connected("changed", callable_mp(this, &GaussianSplatNode3D::_on_asset_changed))) {
            splat_asset->connect("changed", callable_mp(this, &GaussianSplatNode3D::_on_asset_changed));
        }
        _update_asset();
    }
    // Outside a world no registration does this, and the names decide which regions/ properties exist.
    region_overrides->set_manifest(splat_asset.is_valid() ? splat_asset->get_import_metadata() : Dictionary());

    notify_property_list_changed();
    // Already notified unconditionally; keep the eligibility cache in step (#1128 review).
    bake_eligibility_last_notified = can_bake_color_grading();
    update_configuration_warnings();
}

void GaussianSplatNode3D::reload_asset() {
    _load_asset();
}

void GaussianSplatNode3D::set_splat_data(const PackedVector3Array &p_positions,
        const PackedColorArray &p_colors,
        const PackedVector3Array &p_scales,
        const PackedFloat32Array &p_opacities,
        const TypedArray<Quaternion> &p_rotations,
        const PackedFloat32Array &p_spherical_harmonics,
        const PackedInt32Array &p_palette_ids,
        const PackedInt32Array &p_painterly_flags,
        const PackedVector3Array &p_normals,
        const PackedVector2Array &p_brush_axes,
        const PackedFloat32Array &p_stroke_ages,
        bool p_is_2d_mode) {
    int splat_count = p_positions.size();
    if (!_validate_splat_data_inputs(splat_count, p_positions, p_colors, p_scales, p_opacities, p_rotations,
                p_spherical_harmonics, p_palette_ids, p_painterly_flags, p_normals, p_brush_axes, p_stroke_ages)) {
        return;
    }

    if (!_ensure_renderer_for_manual_data()) {
        return;
    }

    _reset_manual_splat_state();
    _ensure_renderer_data_for_splats(splat_count, p_positions);
    // #798: stop before _populate_runtime_asset_from_renderer_data() /
    // _finalize_manual_splat_setup(), which are what publish, upload and cache this data,
    // rather than rendering splats whose opacity or SH silently failed to allocate.
    //
    // #798 review correction: a bare `return` here is NOT enough, and an earlier revision of
    // this comment wrongly claimed it left the node with "no splats rendered".
    // _reset_manual_splat_state() only unrefs splat_asset and disconnects its `changed`
    // signal -- it does NOT unregister the renderer. By this point
    // _ensure_renderer_data_for_splats() has already resized the REUSABLE renderer_data and
    // written the new positions into it, so on an already-registered node the previous render
    // registration would stay live alongside half-overwritten CPU data: stale splats or a
    // count mismatch, not an empty node. Clear the partial data and drop the registration.
    if (!_apply_optional_splat_arrays(splat_count, p_colors, p_scales, p_opacities, p_rotations,
                p_spherical_harmonics, p_palette_ids, p_painterly_flags, p_normals, p_brush_axes, p_stroke_ages)) {
        if (renderer_data.is_valid()) {
            renderer_data->resize(0);
        }
        // #798 review round 2: clearing renderer_data and dropping the registration is still not
        // failed-closed. runtime_asset keeps the PREVIOUS payload, and
        // _register_instance_in_director() (~:2451-2461) re-populates from renderer_data,
        // CONTINUES past the resulting error, and then assigns `asset = runtime_asset` regardless
        // -- so on the next tree/world re-entry the old splats reappear on a node whose
        // set_splat_data() failed. Drop the cached asset too, so a later registration has nothing
        // stale to fall back to.
        runtime_asset.unref();
        // #798 review round 3: resize(0) + runtime_asset.unref() STILL is not failed-closed,
        // and the test that was supposed to prove otherwise never reached this branch (it
        // submitted arrays that allocate fine, so it passed with the whole branch deleted).
        // With renderer_data left as a valid-but-empty Ref, the node keeps a source:
        //   * _register_shared_renderer() (:2643) early-returns only when ALL THREE of
        //     splat_asset / renderer_data / runtime_asset are null, so it proceeds;
        //   * _register_instance_in_director() (:2460) then sees `renderer_data.is_valid()`,
        //     instantiates a FRESH runtime_asset, populates it from the empty data, logs the
        //     error, CONTINUES, and hands that empty asset to register_instance();
        //   * _has_local_source_data() (:1915) and get_configuration_warnings() (:1761) both
        //     stay "has data", so the editor shows no no-data warning for a node that has none.
        // MEASURED with this line mutated out (RTX 3090, --gs-gpu-test): the director itself
        // rejects the empty asset ("[GaussianSplatSceneDirector] Failed to build GaussianData
        // from asset"), so no submission survives -- the visible damage is not a rendered
        // zero-splat instance but a node that lies about having data and re-attempts, and
        // re-logs, that failed population on every tree/world re-entry. That is what the
        // configuration-warning assertion in the test catches, and it is RED without this
        // line. Unref the source too: with all three null the re-entry path early-returns
        // before any of it, and the warning tells the truth again. resize(0) above
        // is kept deliberately -- it clears the half-overwritten payload for any other holder
        // of this GaussianData before we drop our own reference.
        renderer_data.unref();
        // The counters and bounds are the last thing still describing the PREVIOUS payload:
        // _finalize_manual_splat_setup() (:1017-1020) is what maintains them, and it is
        // exactly what this branch skips. Leaving them would report "5 splats, N MB" on a
        // node that now has no data at all -- the stats/* inspector rows and
        // get_total_splat_count() read these fields directly.
        total_splat_count = 0;
        visible_splat_count = 0;
        gpu_memory_mb = 0.0f;
        local_aabb = AABB();
        bounds_dirty = true;
        _unregister_shared_renderer();
        update_configuration_warnings();
        _notify_if_bake_eligibility_changed();
        return;
    }
    if (p_is_2d_mode) {
        WARN_PRINT_ONCE("[GaussianSplatNode3D] set_splat_data(..., is_2d_mode = true): 2D mode is metadata-only: no renderer path reads it, so splats still render as 3D ellipsoids; it only makes save_to_file() write normal columns (#1185).");
    }
    renderer_data->set_2d_mode(p_is_2d_mode);
    _populate_runtime_asset_from_renderer_data();
    _compute_manual_splat_bounds(splat_count, p_positions, p_scales);
    _finalize_manual_splat_setup(splat_count);
    _notify_if_bake_eligibility_changed();
}

bool GaussianSplatNode3D::_ensure_renderer_for_manual_data() {
    _ensure_renderer();
    if (!renderer.is_valid()) {
        GS_LOG_RENDERER_ERROR("[GaussianSplatNode3D] Unable to initialize shared GaussianSplatRenderer for manual splat data.");
        return false;
    }
    return true;
}

bool GaussianSplatNode3D::_validate_splat_data_inputs(int splat_count,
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
        const PackedFloat32Array &p_stroke_ages) const {
    (void)p_positions;

    ERR_FAIL_COND_V_MSG(splat_count <= 0, false,
            "[GaussianSplatNode3D] Positions array must contain at least one splat.");

    if (!p_scales.is_empty()) {
        ERR_FAIL_COND_V_MSG(p_scales.size() != splat_count, false,
                "[GaussianSplatNode3D] Scale array must match positions length.");
    }
    if (p_rotations.size() > 0) {
        ERR_FAIL_COND_V_MSG(p_rotations.size() != splat_count, false,
                "[GaussianSplatNode3D] Rotation array must match positions length.");
    }
    if (!p_opacities.is_empty()) {
        ERR_FAIL_COND_V_MSG(p_opacities.size() != splat_count, false,
                "[GaussianSplatNode3D] Opacity array must match positions length.");
    }
    if (p_spherical_harmonics.is_empty() && !p_colors.is_empty()) {
        ERR_FAIL_COND_V_MSG(p_colors.size() != splat_count, false,
                "[GaussianSplatNode3D] Color array must match positions length.");
    }
    if (!p_palette_ids.is_empty()) {
        ERR_FAIL_COND_V_MSG(p_palette_ids.size() != splat_count, false,
                "[GaussianSplatNode3D] Palette id array must match positions length.");
    }
    if (!p_painterly_flags.is_empty()) {
        ERR_FAIL_COND_V_MSG(p_painterly_flags.size() != splat_count, false,
                "[GaussianSplatNode3D] Painterly flags array must match positions length.");
    }
    if (!p_normals.is_empty()) {
        ERR_FAIL_COND_V_MSG(p_normals.size() != splat_count, false,
                "[GaussianSplatNode3D] Normal array must match positions length.");
    }
    if (!p_brush_axes.is_empty()) {
        ERR_FAIL_COND_V_MSG(p_brush_axes.size() != splat_count, false,
                "[GaussianSplatNode3D] Brush axes array must match positions length.");
    }
    if (!p_stroke_ages.is_empty()) {
        ERR_FAIL_COND_V_MSG(p_stroke_ages.size() != splat_count, false,
                "[GaussianSplatNode3D] Stroke ages array must match positions length.");
    }

    return true;
}

void GaussianSplatNode3D::_reset_manual_splat_state() {
    if (splat_asset.is_valid()) {
        const Callable changed_callable = callable_mp(this, &GaussianSplatNode3D::_on_asset_changed);
        if (splat_asset->is_connected("changed", changed_callable)) {
            splat_asset->disconnect("changed", changed_callable);
        }
    }
    splat_asset.unref();
    asset_loading = false;
}

void GaussianSplatNode3D::_ensure_renderer_data_for_splats(int splat_count, const PackedVector3Array &p_positions) {
    if (renderer_data.is_null()) {
        renderer_data.instantiate();
    }

    renderer_data->resize(splat_count);
    renderer_data->set_positions(p_positions);
}

// #798: returns a status rather than void. Two of the derived arrays below are allocated at
// splat_count and filled through raw ptrw() pointers; failing closed while returning void
// would let set_splat_data() go on to _populate_runtime_asset_from_renderer_data() and
// _finalize_manual_splat_setup(), publishing and caching a node whose opacity or SH is
// silently absent -- indistinguishable from data the caller never supplied.
bool GaussianSplatNode3D::_apply_optional_splat_arrays(int splat_count,
        const PackedColorArray &p_colors,
        const PackedVector3Array &p_scales,
        const PackedFloat32Array &p_opacities,
        const TypedArray<Quaternion> &p_rotations,
        const PackedFloat32Array &p_spherical_harmonics,
        const PackedInt32Array &p_palette_ids,
        const PackedInt32Array &p_painterly_flags,
        const PackedVector3Array &p_normals,
        const PackedVector2Array &p_brush_axes,
        const PackedFloat32Array &p_stroke_ages) {
    if (!p_scales.is_empty()) {
        renderer_data->set_scales(p_scales);
    }

    if (p_rotations.size() > 0) {
        renderer_data->set_rotations(p_rotations);
    }

    if (!p_opacities.is_empty()) {
        renderer_data->set_opacities(p_opacities);
    } else if (p_colors.size() == splat_count) {
        PackedFloat32Array opacity_from_color;
        // #798: the fill loop is bounded by splat_count, not by opacity_from_color.size(),
        // and writes through a raw ptrw() pointer that a failed resize leaves null.
        if (!gs_resize_or_fail(opacity_from_color, splat_count,
                    "GaussianSplatNode3D::set_splat_data opacity_from_color")) {
            return false;
        }
        float *opacity_ptr = opacity_from_color.ptrw();
        for (int i = 0; i < splat_count; i++) {
            opacity_ptr[i] = CLAMP(p_colors[i].a, 0.0f, 1.0f);
        }
        renderer_data->set_opacities(opacity_from_color);
    }

    if (!p_spherical_harmonics.is_empty()) {
        renderer_data->set_spherical_harmonics(p_spherical_harmonics);
    } else if (!p_colors.is_empty()) {
        PackedFloat32Array sh_dc;
        // #798: same shape -- the loop is bounded by splat_count and indexes sh_ptr up to
        // splat_count * 3 - 1, never consulting sh_dc.size(). int64_t so the count expression
        // itself cannot overflow before the check sees it.
        if (!gs_resize_or_fail(sh_dc, int64_t(splat_count) * 3,
                    "GaussianSplatNode3D::set_splat_data sh_dc")) {
            return false;
        }
        float *sh_ptr = sh_dc.ptrw();
        for (int i = 0; i < splat_count; i++) {
            const Color color = p_colors[i];
            sh_ptr[i * 3 + 0] = color.r;
            sh_ptr[i * 3 + 1] = color.g;
            sh_ptr[i * 3 + 2] = color.b;
        }
        renderer_data->set_spherical_harmonics(sh_dc);
    }

    if (!p_palette_ids.is_empty()) {
        renderer_data->set_palette_ids(p_palette_ids);
    }

    if (!p_painterly_flags.is_empty()) {
        renderer_data->set_painterly_flags(p_painterly_flags);
    }

    if (!p_normals.is_empty()) {
        renderer_data->set_normals(p_normals);
    }

    if (!p_brush_axes.is_empty()) {
        renderer_data->set_brush_axes(p_brush_axes);
    }

    if (!p_stroke_ages.is_empty()) {
        renderer_data->set_stroke_ages(p_stroke_ages);
    }

    return true;
}

void GaussianSplatNode3D::_populate_runtime_asset_from_renderer_data() {
    if (runtime_asset.is_null()) {
        runtime_asset.instantiate();
        runtime_asset->set_asset_type(GaussianSplatAsset::ASSET_TYPE_DYNAMIC);
    }
    Error asset_err = runtime_asset->populate_from_gaussian_data(renderer_data);
    if (asset_err != OK) {
        GS_LOG_WARN_DEFAULT(vformat("[GaussianSplatNode3D] Failed to build runtime asset from splat data (err=%d).", asset_err));
    }
}

void GaussianSplatNode3D::_compute_manual_splat_bounds(int splat_count,
        const PackedVector3Array &p_positions,
        const PackedVector3Array &p_scales) {
    Vector3 min_pos = Vector3(INFINITY, INFINITY, INFINITY);
    Vector3 max_pos = Vector3(-INFINITY, -INFINITY, -INFINITY);
    float max_scale_extent = 0.0f;
    const bool has_scales = !p_scales.is_empty() && p_scales.size() == splat_count;

    for (int i = 0; i < splat_count; i++) {
        const Vector3 pos = p_positions[i];
        min_pos = min_pos.min(pos);
        max_pos = max_pos.max(pos);

        if (has_scales) {
            const Vector3 &scale = p_scales[i];
            float local_max = MAX(Math::abs(scale.x), MAX(Math::abs(scale.y), Math::abs(scale.z)));
            max_scale_extent = MAX(max_scale_extent, local_max);
        }
    }

    if (splat_count > 0) {
        const float scale_multiplier = 3.0f;
        Vector3 inflation(max_scale_extent * scale_multiplier, max_scale_extent * scale_multiplier, max_scale_extent * scale_multiplier);
        min_pos -= inflation;
        max_pos += inflation;

        Vector3 size = max_pos - min_pos;
        local_aabb = AABB(min_pos, size);
    } else {
        local_aabb = AABB();
    }
}

void GaussianSplatNode3D::_finalize_manual_splat_setup(int splat_count) {
    total_splat_count = splat_count;
    visible_splat_count = 0;
    gpu_memory_mb = renderer_data->get_memory_usage() / (1024.0f * 1024.0f);

    bounds_dirty = true;
    _update_bounds();
    _update_render_instance();
    _sync_gaussian_storage();
    _register_shared_renderer();
    _mark_render_state_dirty();
    update_gizmos();
    update_configuration_warnings();

    // Procedural data path: set_splat_data bypasses set_splat_asset and
    // _update_asset, so the cached color_grading would never reach the
    // renderer for this node. Same first-data-ready replay as
    // _update_asset. (Bot P1 on PR #245.)
    _replay_color_grading_if_pending();
}

void GaussianSplatNode3D::set_quality_preset(QualityPreset p_preset) {
    if (quality_preset == p_preset) {
        return;
    }

    quality_preset = p_preset;
    _apply_quality_preset();
    _update_quality_settings();
    _mark_render_state_dirty();
    _update_instance_params_in_director();

    notify_property_list_changed();
}

void GaussianSplatNode3D::set_lod_bias(float p_bias) {
    lod_bias = CLAMP(p_bias, gs::GS_LOD_BIAS_MIN, gs::GS_LOD_BIAS_MAX);
    _update_quality_settings();
    _mark_render_state_dirty();
    _update_instance_params_in_director();
}

void GaussianSplatNode3D::set_max_render_distance(float p_distance) {
    max_render_distance = MAX(0.0f, p_distance);
    _update_visibility();
    _update_quality_settings();
    _mark_render_state_dirty();
}

void GaussianSplatNode3D::set_max_splat_count(int p_count) {
    max_splat_count = MAX(gs::GS_MIN_MAX_SPLAT_COUNT, p_count);
    _update_quality_settings();
    if (renderer.is_valid()) {
        _apply_renderer_settings();
    }
    _mark_render_state_dirty();
    _update_instance_params_in_director();
}

void GaussianSplatNode3D::set_enable_painterly(bool p_enabled) {
    if (p_enabled && !painterly_refusal_warned) {
        painterly_refusal_warned = true;
        WARN_PRINT(vformat("[GaussianSplatNode3D] painterly/enabled has no effect (%s): the screen-space painterly pass was "
                           "removed (OD-4a) and per-splat stylisation is not ported yet. The node renders normally, without "
                           "the effect.", GaussianSplatting::PAINTERLY_REFUSAL_REASON));
    }
    if (enable_painterly == p_enabled) {
        return;
    }

    enable_painterly = p_enabled;
    _apply_painterly_settings();
    _update_quality_settings();
    if (renderer.is_valid()) {
        _apply_renderer_settings();
    }
    _mark_render_state_dirty();
    notify_property_list_changed();
}

void GaussianSplatNode3D::set_edge_threshold(float p_threshold) {
    if (_is_renderer_shared_with_other_content(renderer)) {
        return;
    }
    edge_threshold = CLAMP(p_threshold, 0.0f, 1.0f);
    _apply_painterly_settings();
    _update_quality_settings();
    if (renderer.is_valid()) {
        _apply_renderer_settings();
    }
    _mark_render_state_dirty();
}

void GaussianSplatNode3D::set_stroke_opacity(float p_opacity) {
    if (_is_renderer_shared_with_other_content(renderer)) {
        return;
    }
    stroke_opacity = CLAMP(p_opacity, 0.0f, 1.0f);
    _apply_painterly_settings();
    if (renderer.is_valid()) {
        _apply_renderer_settings();
    }
    _mark_render_state_dirty();
}

void GaussianSplatNode3D::set_stroke_width(float p_width) {
    if (_is_renderer_shared_with_other_content(renderer)) {
        return;
    }
    stroke_width = CLAMP(p_width, 0.1f, 5.0f);
    _apply_painterly_settings();
    if (renderer.is_valid()) {
        _apply_renderer_settings();
    }
    _mark_render_state_dirty();
}

void GaussianSplatNode3D::set_color_variation(float p_variation) {
    // Compatibility-only placeholder: renderer currently has no color-variation control.
    color_variation = CLAMP(p_variation, 0.0f, 0.5f);
}

void GaussianSplatNode3D::set_temporal_blend(float p_blend) {
    if (_is_renderer_shared_with_other_content(renderer)) {
        return;
    }
    temporal_blend = CLAMP(p_blend, 0.01f, 1.0f);
    _apply_painterly_settings();
    _update_quality_settings();
    if (renderer.is_valid()) {
        _apply_renderer_settings();
    }
    _mark_render_state_dirty();
}

void GaussianSplatNode3D::set_painterly_seed(uint32_t p_seed) {
    if (_is_renderer_shared_with_other_content(renderer)) {
        return;
    }
    painterly_seed = MIN(p_seed, (uint32_t)65535);
    _apply_painterly_settings();
    _update_quality_settings();
    _mark_render_state_dirty();
}

void GaussianSplatNode3D::set_painterly_material(const Ref<PainterlyMaterial> &p_material) {
    // Same P2 gate as every other painterly setter (set_edge_threshold,
    // set_stroke_opacity, set_stroke_width, set_temporal_blend,
    // set_painterly_seed): painterly is a RENDERER-WIDE effect, so a non-owner
    // peer of a shared renderer must not write it.
    //
    // Note what this means, because it differs from set_enable_painterly():
    // the assignment is dropped ENTIRELY while shared, node-local state
    // included. get_painterly_material() keeps returning the previous value,
    // and there is nothing for the peer-set convergence hook to re-apply when
    // the node is alone again -- the user has to assign it a second time.
    // That is the existing contract for the five painterly scalars and is
    // matched deliberately rather than quietly diverged from; the inspector
    // hides `painterly/*` on a shared renderer (_validate_property) so the
    // editor path cannot hit it silently. Widening this is a separate change
    // that should move all six together.
    if (_is_renderer_shared_with_other_content(renderer)) {
        return;
    }
    // An unchanged value still counts as an explicit node-side assignment: it
    // is how a user takes authority back after a script wrote the renderer
    // directly. It therefore arms AND delivers on exactly the same path as a
    // changed value.
    //
    // Delivering matters, not just arming. An earlier revision armed the flag
    // and returned, leaving delivery to the next apply_renderer_settings() --
    // which UPDATE_MODE_MANUAL never runs, because it does not call
    // update_splats(). "Take authority back" was then permanently a no-op in
    // that mode until someone called force_update(). Found by Codex review.
    const bool material_changed = painterly_material != p_material;
    if (material_changed) {
        painterly_material = p_material;
    }
    painterly_material_push_pending = true;
    if (renderer.is_valid()) {
        _apply_renderer_settings();
    }
    if (material_changed) {
        _mark_render_state_dirty();
    }
}

void GaussianSplatNode3D::set_update_mode(ViewportUpdateMode p_mode) {
    ViewportUpdateMode previous_mode = update_mode;
    update_mode = p_mode;

    if (update_mode == UPDATE_MODE_WHEN_PARENT_VISIBLE) {
        if (is_inside_tree()) {
            _update_parent_visibility_tracking();
        } else {
            parent_visible = true;
        }
    } else if (previous_mode == UPDATE_MODE_WHEN_PARENT_VISIBLE) {
        _clear_parent_visibility_tracking();
    }

    // Enable or disable process based on update mode.
    // Only enable if manager is unavailable (manager handles updates via frame_pre_draw).
    if (is_inside_tree() && !GaussianSplatManager::get_singleton()) {
        set_process(update_mode != UPDATE_MODE_MANUAL);
    }
}

void GaussianSplatNode3D::set_cast_shadow(bool p_enabled) {
    if (cast_shadow == p_enabled) {
        return;
    }

    cast_shadow = p_enabled;
    render_instance.set_cast_shadow(cast_shadow);
    _sync_gaussian_storage();
    _update_instance_params_in_director();
}

void GaussianSplatNode3D::set_antialiasing_compensation(AntialiasingCompensation p_mode) {
    ERR_FAIL_INDEX((int)p_mode, (int)ANTIALIASING_COMPENSATION_ON + 1);
    if (antialiasing_compensation == p_mode) {
        return;
    }
    antialiasing_compensation = p_mode;
    _update_instance_params_in_director();
}

void GaussianSplatNode3D::set_use_frustum_culling(bool p_enabled) {
    use_frustum_culling = p_enabled;
    _update_visibility();
    if (renderer.is_valid()) {
        _apply_renderer_settings();
    }
    _mark_render_state_dirty();
}

void GaussianSplatNode3D::set_use_occlusion_culling(bool p_enabled) {
    // Compatibility-only placeholder: renderer currently has no dedicated occlusion-culling toggle.
    use_occlusion_culling = p_enabled;
}

void GaussianSplatNode3D::set_opacity(float p_opacity) {
    float next_opacity = p_opacity;
    if (!Math::is_finite(next_opacity)) {
        WARN_PRINT("[GaussianSplatNode3D] Ignoring non-finite opacity; resetting to 1.0.");
        next_opacity = 1.0f;
    }
    // Allow >1.0 for SuperSplat-style "overfill" — boost weak splats so dense
    // regions cover more aggressively. Per-splat alpha is still capped at 0.99
    // in tile_binning.glsl so back-to-front compositing stays well-defined.
    opacity = CLAMP(next_opacity, 0.0f, 8.0f);
    _mark_render_state_dirty();
    _update_instance_params_in_director();
}

void GaussianSplatNode3D::set_effect_position_scale(float p_scale) {
    float next_scale = p_scale;
    if (!Math::is_finite(next_scale)) {
        WARN_PRINT("[GaussianSplatNode3D] Ignoring non-finite effect_position_scale; resetting to 1.0.");
        next_scale = 1.0f;
    }
    effect_position_scale = MAX(next_scale, 0.0f);
    _mark_render_state_dirty();
    _update_instance_params_in_director();
}

void GaussianSplatNode3D::set_effect_opacity_scale(float p_scale) {
    float next_scale = p_scale;
    if (!Math::is_finite(next_scale)) {
        WARN_PRINT("[GaussianSplatNode3D] Ignoring non-finite effect_opacity_scale; resetting to 1.0.");
        next_scale = 1.0f;
    }
    effect_opacity_scale = MAX(next_scale, 0.0f);
    _mark_render_state_dirty();
    _update_instance_params_in_director();
}

void GaussianSplatNode3D::set_scene_effectors_enabled(bool p_enabled) {
    if (scene_effectors_enabled == p_enabled) {
        return;
    }
    scene_effectors_enabled = p_enabled;
    notify_property_list_changed();
    update_configuration_warnings();
    _mark_render_state_dirty();
    _update_instance_params_in_director();
}

void GaussianSplatNode3D::set_scene_effector_layer_mask(uint32_t p_mask) {
    if (scene_effector_layer_mask == p_mask) {
        return;
    }
    scene_effector_layer_mask = p_mask;
    update_configuration_warnings();
    _mark_render_state_dirty();
    _update_instance_params_in_director();
}

void GaussianSplatNode3D::set_scene_effector_scope_root(const NodePath &p_scope_root) {
    if (scene_effector_scope_root == p_scope_root) {
        return;
    }
    scene_effector_scope_root = p_scope_root;
    update_configuration_warnings();
    _mark_render_state_dirty();
    _update_instance_params_in_director();
}

uint32_t GaussianSplatNode3D::get_last_matched_scene_effector_count() const {
    const Dictionary debug_state = get_scene_effector_debug_state();
    return uint32_t(int64_t(debug_state.get(StringName("matched_count"), 0)));
}

Dictionary GaussianSplatNode3D::get_scene_effector_debug_state() const {
    Dictionary state;
    state["matched_count"] = 0;
    state["bound_count"] = 0;
    state["truncated"] = false;
    state["position_active"] = false;
    state["opacity_active"] = false;
    state["selected_effector_ids"] = Array();
    state["selected_effector_names"] = PackedStringArray();
    state["effective_layer_mask"] = int64_t(scene_effector_layer_mask);
    state["scope_filter_present"] = !scene_effector_scope_root.is_empty();
    state["scope_filter_valid"] = true;
    state["effective_scope_root_id"] = int64_t(0);

    if (!scene_effectors_enabled || !is_inside_tree() || !is_inside_world()) {
        return state;
    }

    const GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!director) {
        return state;
    }

    return director->get_scene_effector_debug_state_for_instance(get_instance_id());
}

bool GaussianSplatNode3D::is_scene_effector_position_active() const {
    const Dictionary debug_state = get_scene_effector_debug_state();
    return bool(debug_state.get(StringName("position_active"), false));
}

bool GaussianSplatNode3D::is_scene_effector_opacity_active() const {
    const Dictionary debug_state = get_scene_effector_debug_state();
    return bool(debug_state.get(StringName("opacity_active"), false));
}

void GaussianSplatNode3D::set_wind_override_enabled(bool p_enabled) {
    if (wind_override_enabled == p_enabled) {
        return;
    }
    wind_override_enabled = p_enabled;
    notify_property_list_changed();
    _update_instance_params_in_director();
}

void GaussianSplatNode3D::set_wind_enabled(bool p_enabled) {
    if (wind_enabled == p_enabled) {
        return;
    }
    wind_enabled = p_enabled;
    _update_instance_params_in_director();
}

void GaussianSplatNode3D::set_wind_strength(float p_strength) {
    const float clamped_strength = MAX(0.0f, p_strength);
    if (Math::is_equal_approx(wind_strength, clamped_strength)) {
        return;
    }
    wind_strength = clamped_strength;
    _update_instance_params_in_director();
}

void GaussianSplatNode3D::set_wind_direction(const Vector3 &p_direction) {
    if (wind_direction.is_equal_approx(p_direction)) {
        return;
    }
    wind_direction = p_direction;
    _update_instance_params_in_director();
}

void GaussianSplatNode3D::set_wind_frequency(float p_frequency) {
    const float clamped_frequency = MAX(0.0f, p_frequency);
    if (Math::is_equal_approx(wind_frequency, clamped_frequency)) {
        return;
    }
    wind_frequency = clamped_frequency;
    _update_instance_params_in_director();
}

void GaussianSplatNode3D::set_preview_enabled(bool p_enabled) {
    preview_enabled = p_enabled;
    _update_visibility();
    update_gizmos();
}

void GaussianSplatNode3D::set_show_bounds(bool p_show) {
    show_bounds = p_show;
    update_gizmos();
}

void GaussianSplatNode3D::set_show_statistics(bool p_show) {
    show_statistics = p_show;
    last_stats_inspector_refresh_usec = 0;
    notify_property_list_changed();
    update_gizmos();
}

void GaussianSplatNode3D::set_show_tile_grid(bool p_show) {
    debug_helper.set_show_tile_grid(p_show);
}

void GaussianSplatNode3D::set_show_density_heatmap(bool p_show) {
    debug_helper.set_show_density_heatmap(p_show);
}

void GaussianSplatNode3D::set_show_performance_hud(bool p_show) {
    debug_helper.set_show_performance_hud(p_show);
}

void GaussianSplatNode3D::set_show_lod_spheres(bool p_show) {
    debug_helper.set_show_lod_spheres(p_show);
}

void GaussianSplatNode3D::set_show_timing_gizmo(bool p_show) {
    debug_helper.set_show_timing_gizmo(p_show);
}

void GaussianSplatNode3D::set_debug_overlay_opacity(float p_opacity) {
    debug_helper.set_debug_overlay_opacity(p_opacity);
}

void GaussianSplatNode3D::set_debug_draw_mode(DebugDrawMode p_mode) {
    debug_helper.set_debug_draw_mode(static_cast<int>(p_mode));
}

void GaussianSplatNode3D::set_runtime_preview_enabled(bool p_enabled) {
    debug_helper.set_runtime_preview_enabled(p_enabled);
}

void GaussianSplatNode3D::set_show_residency_hud(bool p_show) {
    debug_helper.set_show_residency_hud(p_show);
}

Dictionary GaussianSplatNode3D::get_effective_config_snapshot() const {
    Dictionary composed_effective_config = effective_config_snapshot.duplicate(true);
    if (renderer.is_valid()) {
        Dictionary render_stats = renderer->get_render_stats();
        if (render_stats.has(StringName("effective_config_snapshot"))) {
            const Variant &snapshot_variant = render_stats[StringName("effective_config_snapshot")];
            if (snapshot_variant.get_type() == Variant::DICTIONARY) {
                GaussianEffectiveConfig::merge_into(composed_effective_config, snapshot_variant);
            }
        }
    }
    return composed_effective_config;
}

Dictionary GaussianSplatNode3D::get_statistics() const {
    Dictionary stats;
    Dictionary composed_effective_config = get_effective_config_snapshot();
    stats["update_time_ms"] = last_update_time_ms;
    stats["gpu_memory_mb"] = gpu_memory_mb;
    stats["bounds"] = local_aabb;
    stats["debug_draw_mode"] = debug_draw_mode;
    stats["debug_preview_mode"] = debug_draw_mode;
    stats["show_lod_spheres"] = show_lod_spheres;
    stats["show_timing_gizmo"] = show_timing_gizmo;
    stats["preview_enabled"] = preview_enabled;

    if (renderer.is_valid()) {
        Dictionary render_stats = renderer->get_render_stats();
        if (render_stats.has("visible_splats")) {
            stats["renderer_visible_splats"] = render_stats["visible_splats"];
        }
        if (render_stats.has("total_splats")) {
            stats["renderer_total_splats"] = render_stats["total_splats"];
        }
        Array keys = render_stats.keys();
        for (int i = 0; i < keys.size(); i++) {
            const Variant &key = keys[i];
            stats[key] = render_stats[key];
        }
    }

    // Keep node-level counters authoritative for this API even when a shared renderer
    // reports aggregate world metrics.
    stats["visible_splats"] = visible_splat_count;
    stats["total_splats"] = total_splat_count;
    const Dictionary scene_effector_debug_state = get_scene_effector_debug_state();
    stats["matched_scene_effectors"] = scene_effector_debug_state.get(StringName("matched_count"), 0);
    stats["bound_scene_effectors"] = scene_effector_debug_state.get(StringName("bound_count"), 0);
    stats["scene_effector_truncated"] = scene_effector_debug_state.get(StringName("truncated"), false);
    stats["scene_effector_position_active"] = scene_effector_debug_state.get(StringName("position_active"), false);
    stats["scene_effector_opacity_active"] = scene_effector_debug_state.get(StringName("opacity_active"), false);
    stats["scene_effector_selected_ids"] = scene_effector_debug_state.get(StringName("selected_effector_ids"), Array());
    stats["scene_effector_selected_names"] = scene_effector_debug_state.get(StringName("selected_effector_names"), PackedStringArray());
    stats["effective_config_snapshot"] = composed_effective_config;

    return stats;
}

AABB GaussianSplatNode3D::get_aabb() const {
    return local_aabb;
}

void GaussianSplatNode3D::update_splats() {
    _update_splats(nullptr);
}

void GaussianSplatNode3D::_update_splats(FrameView *p_view) {
    static int update_call_count = 0;
    update_call_count++;

    if (!is_inside_tree()) {
#ifndef GS_SILENCE_LOGS
        if (update_call_count <= 10 && _is_frame_log_enabled()) {
            GS_LOG_RENDERER_DEBUG("[update_splats] Not in tree, returning");
        }
#endif
        return;
    }

    uint64_t start_time = OS::get_singleton()->get_ticks_usec();
    RenderingServer *rs = RS::get_singleton();

    if (!p_view) {
        _update_visibility(); // In a pass, _process_gaussian_render() has just done it.
    }
    _update_render_instance(p_view);

    const int asset_splat_count = splat_asset.is_valid() ? splat_asset->get_splat_count() : 0;
    const int procedural_splat_count = renderer_data.is_valid() ? renderer_data->get_count() : 0;

    _log_update_splats_call(update_call_count, asset_splat_count, procedural_splat_count);
    if (_handle_empty_splat_frame(rs, start_time, asset_splat_count, procedural_splat_count)) {
        return;
    }

    _ensure_renderer();
    _apply_renderer_settings();

    // DEBUG: Check render_state_dirty before upload
#ifndef GS_SILENCE_LOGS
    if (update_call_count <= 10 && _is_frame_log_enabled()) {
        GS_LOG_RENDERER_DEBUG(vformat("[update_splats] render_state_dirty=%s before upload check", render_state_dirty ? "true" : "false"));
    }
#endif

    if (render_state_dirty) {
        _upload_asset_to_renderer();
        render_state_dirty = false;
    }

    _sync_renderer_splat_counts(asset_splat_count, procedural_splat_count);
    _update_renderer_gpu_memory();
    _update_viewport_render_state(rs, update_call_count, p_view);
    _apply_render_instance_state();
    _sync_gaussian_storage();
    _finalize_update_splats(start_time);
}

void GaussianSplatNode3D::_log_update_splats_call(int update_call_count, int asset_splat_count, int procedural_splat_count) const {
#ifndef GS_SILENCE_LOGS
    if (update_call_count <= 10 && _is_frame_log_enabled()) {
        GS_LOG_RENDERER_DEBUG(vformat("[update_splats] Call #%d: asset_splats=%d, procedural_splats=%d",
            update_call_count, asset_splat_count, procedural_splat_count));
    }
#else
    (void)update_call_count;
    (void)asset_splat_count;
    (void)procedural_splat_count;
#endif
}

bool GaussianSplatNode3D::_handle_empty_splat_frame(RenderingServer *rs, uint64_t start_time,
        int asset_splat_count, int procedural_splat_count) {
    if (asset_splat_count != 0 || procedural_splat_count != 0) {
        return false;
    }

    visible_splat_count = 0;
    total_splat_count = 0;

    render_instance.set_visible(false);

    _finalize_update_splats(start_time);
    return true;
}

void GaussianSplatNode3D::_sync_renderer_splat_counts(int asset_splat_count, int procedural_splat_count) {
    if (!renderer.is_valid()) {
        return;
    }

    const int expected_total = asset_splat_count > 0 ? asset_splat_count : procedural_splat_count;
    total_splat_count = expected_total > 0 ? (uint32_t)expected_total : 0;

    // Item 1 (perf): do NOT build the full multi-subsystem render-stats Dictionary every frame
    // per node just to read one integer. get_render_stats() allocated a large Dictionary x active
    // nodes/frame (a measured CPU-bound hotspot). The atomic visible-splat counter is the
    // authoritative, allocation-free source (it was already the fallback path here).
    uint32_t renderer_visible = renderer->get_visible_splat_count();

    if (total_splat_count == 0) {
        visible_splat_count = 0;
    } else {
        visible_splat_count = MIN(renderer_visible, total_splat_count);
    }
}

void GaussianSplatNode3D::_update_renderer_gpu_memory() {
    if (renderer_data.is_valid()) {
        gpu_memory_mb = renderer_data->get_memory_usage() / (1024.0f * 1024.0f);
    }
}

void GaussianSplatNode3D::_update_viewport_render_state(RenderingServer *rs, int update_call_count, FrameView *p_view) {
    (void)update_call_count;
    if (!renderer.is_valid()) {
        return;
    }

    Viewport *viewport = Engine::get_singleton()->is_editor_hint() ? _find_editor_scene_viewport() : get_viewport();
    _update_cached_render_target(viewport);

    if (!viewport || !rs) {
        return;
    }

    Size2i viewport_size = Size2i(cached_viewport_size.x, cached_viewport_size.y);
    if (viewport_size.x <= 16 || viewport_size.y <= 16) {
        Size2i fallback_size = viewport->get_visible_rect().size;
        if (fallback_size.x <= 16 || fallback_size.y <= 16) {
            if (DisplayServer::get_singleton()) {
                fallback_size = DisplayServer::get_singleton()->window_get_size();
            }
            if (fallback_size.x <= 16 || fallback_size.y <= 16) {
                fallback_size = Size2i(1280, 720);
            }
        }
        viewport_size = fallback_size;
        cached_viewport_size = Vector2i(fallback_size.x, fallback_size.y);
    }

    if (!cached_viewport_render_target.is_valid()) {
        RID viewport_rid = viewport->get_viewport_rid();
#ifndef GS_SILENCE_LOGS
        if (update_call_count <= 10 && _is_frame_log_enabled()) {
            GS_LOG_RENDERER_DEBUG(vformat("[update_splats] viewport_rid valid=%s", viewport_rid.is_valid() ? "true" : "false"));
        }
#endif
        if (viewport_rid.is_valid()) {
            // Reached only while the render target is unresolved, never in steady
            // state (#1092: each getter is a main/render-thread sync under thread_model=2).
            viewport_helper.query_viewport_render_target(rs, viewport_rid, cached_viewport_render_target, cached_viewport_render_texture);
#ifndef GS_SILENCE_LOGS
            if (update_call_count <= 10 && _is_frame_log_enabled()) {
                GS_LOG_RENDERER_DEBUG(vformat("[update_splats] Got render_target valid=%s, texture valid=%s",
                    cached_viewport_render_target.is_valid() ? "true" : "false",
                    cached_viewport_render_texture.is_valid() ? "true" : "false"));
            }
#endif
            if (cached_viewport_render_target.is_valid()) {
                viewport_texture_state = ViewportTextureState::READY;
            }
        }
    }

#ifndef GS_SILENCE_LOGS
    if (update_call_count <= 10 && _is_frame_log_enabled()) {
        GS_LOG_RENDERER_DEBUG(vformat("[update_splats] viewport_texture_state=%d (READY=%d), cached_render_target valid=%s",
            (int)viewport_texture_state, (int)ViewportTextureState::READY,
            cached_viewport_render_target.is_valid() ? "true" : "false"));
    }
#endif

    // Always update the renderer's camera even when the viewport texture
    // is not ready yet.  Without this, viewport size changes or bootstrap
    // delays leave the renderer with stale camera data, causing the GPU
    // culler to use an outdated frustum and cull all splats.
    Camera3D *camera = viewport->get_camera_3d();
    static const bool headless = OS::get_singleton()->has_feature("headless"); // Of the process; a lookup by string.
    if (p_view) {
        p_view->look_through(viewport, camera);
    }
    // The camera is the renderer's, not the node's: one node per pass hands it over for all that share both.
    const bool camera_pushed = p_view && camera && !headless && p_view->camera_pushed_to == renderer.ptr();
    Transform3D camera_to_world_transform;
    Projection camera_projection;
    if (!camera_pushed) {
        camera_to_world_transform = camera ? camera->get_camera_transform() : get_global_transform();
        if (camera) {
            camera_projection = camera->get_camera_projection();
        } else {
            float aspect = viewport_size.y > 0 ? viewport_size.x / (float)viewport_size.y : 1.0f;
            float far_plane = max_render_distance > 0.0f ? max_render_distance : 1000.0f;
            camera_projection.set_perspective(60.0f, aspect, 0.1f, far_plane);
        }

        renderer->set_camera_transform(camera_to_world_transform);
        renderer->set_camera_projection(camera_projection);
        if (p_view) {
            p_view->camera_pushed_to = renderer.ptr();
        }
    }

    if (viewport_texture_state != ViewportTextureState::READY || !cached_viewport_render_target.is_valid()) {
#ifndef GS_SILENCE_LOGS
        if (update_call_count <= 10 && _is_frame_log_enabled()) {
            GS_LOG_RENDERER_DEBUG("[update_splats] Queueing viewport bootstrap...");
        }
#endif
        _queue_viewport_bootstrap();
        return;
    }


    if (headless) {
        renderer->tick_streaming_only(camera_to_world_transform, camera_projection);
    }
}

void GaussianSplatNode3D::_apply_render_instance_state() {
    if (render_instance.is_valid()) {
        render_instance.set_visible(parent_visible && visible_in_viewport && is_visible_in_tree());
        render_instance.set_custom_aabb(local_aabb);
        render_instance.set_transform(_get_drawn_transform());
    }
}

void GaussianSplatNode3D::_finalize_update_splats(uint64_t start_time) {
    const uint64_t now_usec = OS::get_singleton()->get_ticks_usec();
    last_update_time_ms = (now_usec - start_time) / 1000.0f;

#ifdef TOOLS_ENABLED
    if (Engine::get_singleton()->is_editor_hint() && show_statistics && splat_asset.is_valid()) {
        static constexpr uint64_t STATS_INSPECTOR_REFRESH_INTERVAL_USEC = 250000;
        if (last_stats_inspector_refresh_usec == 0 ||
                now_usec - last_stats_inspector_refresh_usec >= STATS_INSPECTOR_REFRESH_INTERVAL_USEC) {
            last_stats_inspector_refresh_usec = now_usec;
            notify_property_list_changed();
        }
    }
#endif
}

void GaussianSplatNode3D::run_frame_pass(FramePass p_pass, const LocalVector<ObjectID> &p_nodes, LocalVector<ObjectID> &r_stale) {
    FrameView view;
    for (const ObjectID &id : p_nodes) {
        // Looked up for each: a signal handler of an earlier node may have freed this one.
        GaussianSplatNode3D *node = ObjectDB::get_instance<GaussianSplatNode3D>(id);
        if (!node) {
            r_stale.push_back(id);
        } else if (p_pass == FRAME_PASS_PRE_DRAW) {
            node->_update_deformation_visibility_margin(&view);
        } else {
            node->_process_gaussian_render(&view);
        }
    }
}

void GaussianSplatNode3D::process_gaussian_render() {
    FrameView view;
    _process_gaussian_render(&view);
}

void GaussianSplatNode3D::_process_gaussian_render(FrameView *p_view) {
    if (!is_inside_tree()) {
        return;
    }

    _update_visibility(p_view);

    // In low-processor mode, and so in the editor, a frame is drawn only on request. A renderer that draws splats asks for
    // the next one itself. When only the shadow of an object that wind or an effector moves is in view, nobody does, and
    // the shadow would stop. Not on frame_pre_draw: the request would be cleared by the draw that follows.
    if (cast_shadow && deformation_scene_visibility_margin > 0.0 && parent_visible && is_visible_in_tree() &&
            (visible_in_viewport || viewport_frustum_culled)) {
        RenderingServerDefault::redraw_request();
    }

    // PR #352: skip the per-frame render path when no RenderingDevice is
    // reachable through either the manager OR the RenderingServer
    // (e.g. headless module tests with no engine RenderingServer + failed
    // local-device fallback). update_splats() ->
    // streaming_system->update_streaming() would otherwise reenter the
    // failed-init runtime every tick and (pre-fix) produce a 602-event SEH
    // crash cascade in run_module_tests.py. The streaming layer also has
    // its own early-return, but bailing here avoids touching the render
    // instance / shared-renderer fan-out from a known-bad device state.
    // RS::instance_set_visible is still honored if a render_instance was
    // set up before the device dropped, so editor previews don't go dark
    // on a transient device loss.
    //
    // When the GaussianSplatManager singleton is absent we are running the
    // manager-unavailable fallback path (see _notification_enter_tree and
    // _notification_process: node-driven set_process(true) instead of
    // manager-driven frame_pre_draw). In that mode probing the manager
    // would always fail and starve update_splats() of every frame, so we
    // fall back to RenderingServer::get_rendering_device() and only skip
    // when BOTH probes report no device.
    GaussianSplatManager *gs_manager_no_device_probe = GaussianSplatManager::get_singleton();
    bool device_available = gs_manager_no_device_probe != nullptr
            && gs_manager_no_device_probe->get_primary_rendering_device() != nullptr;
    if (!device_available) {
        if (RenderingServer *rs_device_probe = RS::get_singleton()) {
            device_available = rs_device_probe->get_rendering_device() != nullptr;
        }
    }
    if (!device_available) {
        render_instance.set_visible(parent_visible && visible_in_viewport && is_visible_in_tree());
        return;
    }

    _converge_shared_renderer_state();

    bool should_update = false;
    switch (update_mode) {
        case UPDATE_MODE_ALWAYS:
            should_update = true;
            break;
        case UPDATE_MODE_WHEN_VISIBLE:
            should_update = visible_in_viewport;
            break;
        case UPDATE_MODE_WHEN_PARENT_VISIBLE:
            should_update = parent_visible && is_visible_in_tree();
            break;
        case UPDATE_MODE_MANUAL:
            should_update = false;
            break;
    }

    if (should_update) {
        _update_splats(p_view);
        return;
    }

    render_instance.set_visible(parent_visible && visible_in_viewport && is_visible_in_tree());
}

void GaussianSplatNode3D::force_update() {
    update_splats();
    emit_signal("viewport_visibility_changed", visible_in_viewport);
}

PackedStringArray GaussianSplatNode3D::get_configuration_warnings() const {
    PackedStringArray warnings = Node3D::get_configuration_warnings();

    if (splat_asset.is_null() && renderer_data.is_null() && runtime_asset.is_null()) {
        warnings.push_back("No Gaussian splat asset or runtime data assigned. Assign a GaussianSplatAsset or call set_splat_data().");
    }

    if (max_render_distance <= 0.0f) {
        warnings.push_back("Max render distance is 0. Splats will not be visible.");
    }

    if (scene_effectors_enabled) {
        if (effect_position_scale <= 0.0f && effect_opacity_scale <= 0.0f) {
            warnings.push_back("Scene effectors are enabled, but both effect response scales are 0. This node will ignore all scene-driven sphere effectors.");
        }
        if (scene_effector_layer_mask == 0u) {
            warnings.push_back("Scene effectors are enabled, but scene_effector_layer_mask is 0. No scene-driven sphere effectors will match this node.");
        }
        if (effect_opacity_scale > 0.0f && opacity <= 0.0f) {
            warnings.push_back("Opacity modulation is enabled, but rendering/opacity is 0. Scene-driven opacity effects will remain fully invisible.");
        }
        if (!scene_effector_scope_root.is_empty()) {
            if (!is_inside_tree()) {
                warnings.push_back("scene_effector_scope_root is set, but the node is not inside the tree yet. Scope validation is deferred until runtime.");
            } else {
                Node *scope_root = _resolve_scene_effector_scope_root();
                if (!scope_root) {
                    warnings.push_back(vformat("scene_effector_scope_root must resolve to this node or one of its ancestors: %s", scene_effector_scope_root));
                }
            }
        }
    }

    const PackedStringArray unresolved_regions = region_overrides->unresolved_regions();
    if (!unresolved_regions.is_empty()) {
        warnings.push_back(vformat("Values are set for regions this asset does not have, so they have no effect: %s. They are kept and apply as soon as the asset has a region of that name.", String(", ").join(unresolved_regions)));
    }

    const Vector3 scale = get_global_transform().basis.get_scale();
    const float sx = Math::abs(scale.x);
    const float sy = Math::abs(scale.y);
    const float sz = Math::abs(scale.z);
    if (!Math::is_equal_approx(sx, sy) || !Math::is_equal_approx(sx, sz) || !Math::is_equal_approx(sy, sz)) {
        warnings.push_back("Non-uniform scale detected. Instance pipeline uses uniform scale for splats.");
    }

    return warnings;
}

String GaussianSplatNode3D::get_asset_origin_label() const {
    if (splat_asset.is_valid()) {
        PackedStringArray details;
        const String asset_source_path = GaussianSplatSourcePath::get_asset_source_path(splat_asset);
        const String asset_resource_path = splat_asset->get_path();

        if (!asset_source_path.is_empty()) {
            details.push_back(vformat("source: %s", asset_source_path));
        } else if (!asset_resource_path.is_empty()) {
            details.push_back(vformat("resource: %s", asset_resource_path));
        } else {
            details.push_back("embedded resource");
        }

        String label = "Assigned GaussianSplatAsset";
        if (!details.is_empty()) {
            label += " (" + String("; ").join(details) + ")";
        }
        return label;
    }

    if (renderer_data.is_valid() || runtime_asset.is_valid()) {
        return "Runtime/generated data";
    }

    return "No asset assigned";
}

void GaussianSplatNode3D::_load_asset() {
    if (splat_asset.is_null()) {
        emit_signal("asset_loading_failed", "No GaussianSplatAsset assigned.");
        return;
    }

    const String asset_source_path = GaussianSplatSourcePath::get_asset_source_path(splat_asset);
    const String asset_resource_path = splat_asset->get_path();

    if (_is_frame_log_enabled()) {
        GS_LOG_RENDERER_DEBUG(vformat("[NODE] _load_asset called, source=%s resource=%s",
                asset_source_path, asset_resource_path));
    }

    asset_loading = true;

    // Arm the startup trace once at the function entry so both code paths
    // (ResourceLoader::load -> ResourceFormatLoaderGaussianSplat::load ->
    // asset->load_from_file, AND the direct asset->load_from_file fallback)
    // are covered. Arming inside only the fallback would miss the common
    // successful ResourceLoader path.
    GSStartupTrace::get_singleton()->begin_asset_open();

    Ref<GaussianSplatAsset> reloaded_asset;
    String load_error_message;

    if (!asset_resource_path.is_empty()) {
        // Use the Error* overload because CACHE_MODE_REPLACE's disk-read
        // failure path can return the previously cached resource (non-null)
        // with a non-OK error code. Without inspecting r_load_error, a
        // corrupt or missing .gaussiansplat would look like a successful
        // reload of stale cached data.
        Error r_load_error = OK;
        reloaded_asset = ResourceLoader::load(asset_resource_path, "GaussianSplatAsset",
                ResourceFormatLoader::CACHE_MODE_REPLACE, &r_load_error);
        // Three failure cases the engine returns as "non-null but useless":
        //   1. Disk read failure under CACHE_MODE_REPLACE returns the
        //      previously cached resource (core/io/resource_loader.cpp
        //      ~471-484), so a corrupt/missing .gaussiansplat looks like
        //      a successful reload of stale cached data.
        //   2. The load itself reports non-OK even though the resource
        //      object is non-null.
        //   3. A successfully-parsed but empty asset (splat_count == 0)
        //      can happen for stale or partially-imported resources.
        // Treat both as reload failure so the asset_source_path fallback
        // below can re-import from .ply/.spz instead of silently swapping
        // the node payload to empty/stale data and emitting `asset_loaded`.
        if (reloaded_asset.is_null() || r_load_error != OK || reloaded_asset->get_splat_count() == 0) {
            load_error_message = vformat("Failed to reload GaussianSplatAsset resource: %s (Error %d)",
                    asset_resource_path, (int)r_load_error);
            reloaded_asset.unref();
        }
    }

    if (reloaded_asset.is_null() && !asset_source_path.is_empty()) {
        reloaded_asset.instantiate();
        const Error load_error = reloaded_asset->load_from_file(asset_source_path);
        if (load_error != OK || reloaded_asset->get_splat_count() == 0) {
            load_error_message = vformat("Failed to reload GaussianSplatAsset source: %s (Error %d)",
                    asset_source_path, (int)load_error);
            reloaded_asset.unref();
        }
    }

    if (reloaded_asset.is_null() && asset_resource_path.is_empty() && asset_source_path.is_empty()) {
        load_error_message = "Assigned GaussianSplatAsset has no resource path or recorded source path to reload.";
    }

    if (reloaded_asset.is_valid()) {
        set_splat_asset(reloaded_asset);
        emit_signal("asset_loaded");
    } else {
        emit_signal("asset_loading_failed", load_error_message);
    }

    asset_loading = false;
}

void GaussianSplatNode3D::_update_asset() {
    asset_helper.update_asset();
    update_gizmos();
    _replay_color_grading_if_pending();
}

bool GaussianSplatNode3D::_has_local_source_data() const {
    return renderer_data.is_valid() || splat_asset.is_valid() || runtime_asset.is_valid();
}

bool GaussianSplatNode3D::_can_push_color_grading_to_renderer() const {
    return renderer.is_valid() && is_inside_tree() && is_inside_world() && _has_local_source_data();
}

bool GaussianSplatNode3D::_push_color_grading_to_renderer(bool p_allow_null, bool p_force_refresh) {
    if (!_can_push_color_grading_to_renderer()) {
        return false;
    }
    if (!p_allow_null && color_grading.is_null()) {
        return false;
    }

    // Per-instance routing: write the grading into the director record for this node
    // instead of stomping the renderer's single-slot RenderConfig::color_grading.
    // The director's build step walks all records and produces one InstanceGradingGPU
    // row per instance, so peer nodes no longer clobber each other.
    bool pushed = false;
    if (GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton()) {
        pushed = director->update_instance_color_grading(get_instance_id(), color_grading, p_force_refresh);
    }
    if (!pushed) {
        // Director does not know this node yet (registration runs later in the
        // node lifecycle). Leave the pushed/pending flags alone so replay
        // re-tries once register_instance_in_director has landed.
        return false;
    }
    renderer->invalidate_cached_render();
    grading_pushed_for_current_data = true;
    // The push satisfies any pending explicit edit too; clear so a later
    // replay does not re-fire and clobber a peer that wrote in between.
    grading_explicit_pending = false;
    return true;
}

void GaussianSplatNode3D::_replay_color_grading_if_pending() {
    // First-safe replay. Pushes the cached color_grading to the renderer
    // exactly once per renderer/data window, gated on the
    // grading_pushed_for_current_data flag and active-content checks.
    //
    // Why the flag matters: _update_asset (and the procedural
    // _finalize_manual_splat_setup) can fire repeatedly — hot-reload /
    // reimport via _on_asset_changed → _update_asset, multiple
    // set_splat_data calls, etc. On a shared renderer, an unguarded push
    // here would let node A's refresh overwrite node B's grading even
    // though no grading setter ran on either. The flag fires this push
    // exactly once per data-ready window:
    //  - cleared by _clear_asset (data going away)
    //  - cleared inside ensure_renderer when a NEW renderer reference is
    //    fetched (the old window ends)
    //  - set by every push site (this helper, ensure_renderer initial-
    //    sync, setter, signal handler) so subsequent implicit refreshes
    //    don't re-push
    //
    // NOT cleared on NOTIFICATION_EXIT_TREE: owner.renderer reference
    // persists across exit/re-enter, so the renderer/data window persists
    // too. Resetting here would let _update_asset re-clobber a peer after a
    // transient detach. Detached edits re-arm the replay by explicitly
    // clearing the flag in the setter/signal paths instead.
    //
    // Two-track replay:
    //   - grading_explicit_pending: a user setter/signal call could not
    //     push immediately (detached, or no data yet). User intent must
    //     reach the renderer once the node activates, INCLUDING null
    //     grading — last-writer-wins applies to explicit edits.
    //   - grading_pushed_for_current_data: implicit init replay. Only
    //     fires for non-null grading because pushing null implicitly
    //     would wipe a peer's already-pushed grading on a shared
    //     renderer (the original "empty node hijacks renderer" P1).
    if (grading_explicit_pending) {
        _push_color_grading_to_renderer(true);
    } else if (!grading_pushed_for_current_data) {
        _push_color_grading_to_renderer(false);
    }
}

void GaussianSplatNode3D::_clear_asset() {
    asset_helper.clear_asset();
    // Data is going away — next data-ready transition (new asset, async load
    // completion, or hot-reload after a reset) should push grading once again.
    grading_pushed_for_current_data = false;
}

void GaussianSplatNode3D::_update_bounds() {
    if (!is_inside_tree()) {
        return;
    }

    world_aabb = _get_drawn_transform().xform(local_aabb);
    bounds_dirty = false;
    _ensure_gaussian_base();
    _sync_gaussian_storage();
}

void GaussianSplatNode3D::_update_visibility(FrameView *p_view) {
    FrameView own_view;
    FrameView &view = p_view ? *p_view : own_view;
    const bool previous_visibility = visible_in_viewport;
    const bool previous_frustum_culled = viewport_frustum_culled;
    bool new_visibility = false;
    bool new_frustum_culled = false;

    // In editor, preview_enabled controls actual rendering visibility (not just gizmos).
    // At runtime, preview_enabled is ignored so splats always render when visible.
#ifdef TOOLS_ENABLED
    const bool preview_blocked = Engine::get_singleton()->is_editor_hint() && !preview_enabled;
#else
    const bool preview_blocked = false;
#endif

    if (is_inside_tree() && parent_visible && is_visible_in_tree() && !preview_blocked) {
        if (bounds_dirty) {
            _update_bounds();
        }

        // Match RenderingServer's outer envelope. Otherwise this node's earlier software cull would mark an
        // off-screen rest row invisible before the wind-inflated RenderingServer AABB could admit it.
        const AABB visibility_bounds = world_aabb.grow(deformation_scene_visibility_margin);

        // Use the same viewport as rendering for consistent culling.
        // In editor, use _find_editor_scene_viewport() to match update_splats() behavior.
        Viewport *viewport = Engine::get_singleton()->is_editor_hint() ? _find_editor_scene_viewport() : get_viewport();
        if (!viewport) {
            viewport = get_viewport();
        }

        if (viewport) {
            Camera3D *camera = viewport->get_camera_3d();
            if (!camera) {
                new_visibility = true;
            } else {
                new_visibility = true;
                // In editor, viewport->get_camera_3d() returns a scene
                // Camera3D node rather than the editor navigation camera,
                // so CPU-side distance and frustum culling would use the
                // wrong position.  Skip both checks in editor; the GPU
                // cull shader uses the correct camera.
                const bool is_editor = Engine::get_singleton()->is_editor_hint();
                view.look_through(viewport, camera);
                if (!is_editor && max_render_distance > 0.0f) {
                    const Vector3 camera_position = view.camera_transform.origin;
                    const Vector3 center = visibility_bounds.get_center();
                    const float radius = visibility_bounds.get_longest_axis_size() * 0.5f;
                    const float distance_to_center = camera_position.distance_to(center);

                    if (distance_to_center - radius > max_render_distance) {
                        new_visibility = false;
                    }
                }

                if (new_visibility && use_frustum_culling && !is_editor) {
                    RendererSceneCull::InstanceBounds bounds(visibility_bounds);
                    if (!bounds.in_frustum(view.get_frustum())) {
                        new_visibility = false;
                        new_frustum_culled = true;
                    }
                }
            }
        }
    }

    visible_in_viewport = new_visibility;
    viewport_frustum_culled = new_frustum_culled;

    if (render_instance.is_valid()) {
        render_instance.set_visible(parent_visible && visible_in_viewport && is_visible_in_tree());
    }

    if (previous_visibility != visible_in_viewport || previous_frustum_culled != viewport_frustum_culled) {
        _update_instance_params_in_director();
    }
    if (previous_visibility != visible_in_viewport) {
        emit_signal("viewport_visibility_changed", visible_in_viewport);
        view.forget(); // The handler is user code: it may have moved the camera or made another one current.
    }
}

void GaussianSplatNode3D::_update_quality_settings() {
    quality_helper.update_quality_settings();
}

void GaussianSplatNode3D::_apply_quality_tier_limits(int &effective_max_splats, int &effective_max_gpu_mb,
        int &effective_target_gpu_mb, float &effective_load_ahead, float &effective_unload,
        int &effective_concurrent_loads, int &effective_stream_budget_ms) const {
    quality_helper.apply_quality_tier_limits(effective_max_splats, effective_max_gpu_mb, effective_target_gpu_mb,
            effective_load_ahead, effective_unload, effective_concurrent_loads, effective_stream_budget_ms);
}

void GaussianSplatNode3D::_apply_quality_lod_config(float lod0_distance, float lod1_distance, float lod2_distance, float lod3_distance,
        float effective_distance, uint32_t max_budget, uint32_t min_budget, float importance_threshold, float size_cull_threshold,
        bool smooth_transitions, float transition_time, float target_fps, float quality_rate,
        bool temporal_coherence) {
    quality_helper.apply_quality_lod_config(lod0_distance, lod1_distance, lod2_distance, lod3_distance,
            effective_distance, max_budget, min_budget, importance_threshold, size_cull_threshold,
            smooth_transitions, transition_time, target_fps, quality_rate, temporal_coherence);
}

void GaussianSplatNode3D::_apply_streaming_config_values(int effective_max_gpu_mb, int effective_target_gpu_mb,
        float effective_distance, float effective_load_ahead, float effective_unload, int effective_concurrent_loads,
        bool predictive_loading, float prediction_time, int lod_level_count, float lod_distance_multiplier,
        bool adaptive_quality, int effective_stream_budget_ms, bool async_loading, bool compression) {
    quality_helper.apply_streaming_config_values(effective_max_gpu_mb, effective_target_gpu_mb, effective_distance,
            effective_load_ahead, effective_unload, effective_concurrent_loads, predictive_loading,
            prediction_time, lod_level_count, lod_distance_multiplier, adaptive_quality,
            effective_stream_budget_ms, async_loading, compression);
}

void GaussianSplatNode3D::_apply_painterly_settings() {
    if (!enable_painterly || !splat_asset.is_valid()) {
        return;
    }

    // Configure painterly manager
    GaussianSplatting::PainterlyManager::Settings settings;
    settings.base_seed = painterly_seed;
    const float safe_blend = MAX(temporal_blend, 0.01f);
    settings.blend_rate = 1.0f / safe_blend;
    settings.hold_strength = edge_threshold;
    settings.jitter_amplitude = stroke_width * 0.1f;

    painterly_manager.configure(settings);
}

void GaussianSplatNode3D::_ensure_renderer() {
    renderer_helper.ensure_renderer();
}

// #839 round 10 (finding 1): never memdelete a debug-HUD node whose parent
// refused to unparent it.
//
// Node::remove_child() ERR_FAIL_CONDs while the parent has data.blocked > 0
// (scene/main/node.cpp), and so does the remove_child() that
// NOTIFICATION_PREDELETE performs on memdelete()'s behalf -- so freeing anyway
// leaves the parent's data.children holding a pointer to freed memory, which the
// rest of the teardown can traverse (_propagate_exit_tree walks that same map) or
// memdelete a second time (PREDELETE's "kill children as cleanly as possible"
// loop). That is a use-after-free, and it is silent.
//
// The node's own HUD layer is parented to the node itself, so the refusal is
// REACHABLE: _destroy_debug_hud_control() runs from a peer's exit-time reconcile
// fan-out (_notify_debug_hud_dirty_for_renderer ->
// GaussianSplatNodeDebugHelper::reconcile_debug_overlay_union_for_renderer ->
// peer->_update_debug_hud_visibility()), and the departing peer may be a
// descendant of this node -- Node::remove_child() blocks the parent for the whole
// of the child's _propagate_exit_tree(). This is the fail-safe that keeps that a
// loud, recoverable refusal instead of a use-after-free.
//
// #839 round 11: `false` means "still parented, still yours". EVERY caller keeps
// its pointer on false, so the refused node is reused by the next enable and the
// next unblocked teardown frees it. Dropping the pointer instead would strand a
// node nobody owns and grow the residue once per blocked teardown.
static bool _detach_and_free_debug_hud_node(Node *p_node) {
    if (!p_node) {
        return false;
    }
    if (Node *parent = p_node->get_parent()) {
        parent->remove_child(p_node);
        if (p_node->get_parent() != nullptr) {
            ERR_PRINT("GaussianSplatNode3D: a debug HUD node could not be unparented (parent is blocked); "
                      "keeping it parented and retained for a later retry rather than leaving a dangling "
                      "child entry behind.");
            return false;
        }
    }
    memdelete(p_node);
    return true;
}

void GaussianSplatNode3D::_ensure_debug_hud_control() {
    if (debug_hud_control) {
        return;
    }
    if (!is_inside_tree()) {
        return;
    }

    if (!debug_hud_layer) {
        debug_hud_layer = memnew(CanvasLayer);
        debug_hud_layer->set_name("GaussianSplatDebugHUDLayer");
        add_child(debug_hud_layer);
    }

    debug_hud_control = memnew(GaussianSplatDebugHUD);
    debug_hud_control->set_name("GaussianSplatDebugHUD");
    debug_hud_control->set_splat_node(this);
    debug_hud_control->set_anchors_and_offsets_preset(Control::PRESET_FULL_RECT);
    debug_hud_layer->add_child(debug_hud_control);
}

void GaussianSplatNode3D::_destroy_debug_hud_control() {
    if (debug_hud_control) {
        debug_hud_control->set_splat_node(nullptr);
        debug_hud_control->set_visible(false);
        debug_hud_control->set_process(false);
        // #839 round 10 (finding 1): this path is also reached from a PEER's
        // exit-time reconcile fan-out (_notify_debug_hud_dirty_for_renderer,
        // GaussianSplatNodeDebugHelper::reconcile_debug_overlay_union_for_renderer),
        // where `this` can be a strict ancestor of the peer that is leaving and is
        // therefore blocked. The layer's own parent is `this`, so the free must
        // not proceed on a refused unparent.
        //
        // #839 round 11: and the pointer is KEPT when it is refused. Dropping it
        // strands a still-parented node with no owner: _ensure_debug_hud_control() then
        // builds a second one on the next enable, Node::_validate_child_name()
        // silently renames it, and every blocked teardown adds one more. Keeping
        // it makes the residue a single reusable node instead, and the next
        // reconcile that runs unblocked retries the free.
        if (_detach_and_free_debug_hud_node(debug_hud_control)) {
            debug_hud_control = nullptr;
        }
    }

    // Strictly after the control is gone: the control is parented UNDER the
    // layer, so freeing the layer while a refused control is still its child
    // would free that control through NOTIFICATION_PREDELETE's kill-children loop
    // and leave debug_hud_control dangling. Retaining a pointer is only safe if
    // nothing above it in the tree is freed out from under it.
    if (debug_hud_layer && !debug_hud_control) {
        if (_detach_and_free_debug_hud_node(debug_hud_layer)) {
            debug_hud_layer = nullptr;
        }
    }
}

void GaussianSplatNode3D::_update_debug_hud_visibility() {
    bool should_show_hud = show_performance_hud || show_residency_hud;
    if (renderer.is_valid()) {
        // #831: the HUD flags themselves are now the union over all peers (see
        // GaussianSplatNodeDebugHelper::push_debug_overlay_union), so every node
        // bound to a shared renderer would otherwise spawn its own control and
        // stack N identical overlays in the same corner. The renderer's HUD is
        // renderer-wide state, so exactly one node draws it.
        //
        // #839 round 4, thread 1: that "one node" used to be the settings-owner
        // lease holder. On a renderer that a GaussianSplatWorld3D submission also
        // feeds there is no such holder -- the world installs its own GaussianData
        // as the renderer's scene data, so can_apply_renderer_settings() rejects
        // every node -- and the HUD flags then went true on the renderer with no
        // node willing to draw them, permanently. The uniqueness now comes from a
        // HUD-specific election that does not require owning the scene data; see
        // GaussianSplatNodeDebugHelper::can_own_debug_hud().
        //
        // #832: show_device_boundaries / show_texture_states emit their own HUD
        // sections now that they are no longer nested inside the performance-HUD
        // block, so they also have to be able to bring the control up — without
        // this they would still render nothing when enabled on their own.
        //
        // #839 round 3: the OR is not spelled out here any more. It lives in
        // GaussianSplatRenderer::is_debug_hud_source_active(), which the four
        // renderer-side setters also use to decide when to notify this node
        // (thread C). One predicate, so "renderer thinks a HUD is wanted" and
        // "node draws a HUD" cannot disagree.
        // Short-circuit order matters: can_own_debug_hud() walks the renderer's
        // node set, so it must not run on the (overwhelmingly common) frame where
        // no HUD source is active at all.
        should_show_hud = renderer->is_debug_hud_source_active() &&
                debug_helper.can_own_debug_hud();
    }
    if (!should_show_hud) {
        _destroy_debug_hud_control();
        return;
    }

    _ensure_debug_hud_control();
    if (!debug_hud_control) {
        return;
    }

    debug_hud_control->set_visible(true);
    debug_hud_control->set_process(true);
    debug_hud_control->set_splat_node(this);
    debug_hud_control->refresh_stats();
}

void GaussianSplatNode3D::_apply_renderer_settings() {
    renderer_helper.apply_renderer_settings();
}

void GaussianSplatNode3D::_update_render_instance(FrameView *p_view) {
    RenderingServer *rs = RS::get_singleton();
    if (!rs) {
        return;
    }

    render_instance.create(get_instance_id()); // Does nothing when there is one.

    if (is_inside_tree() && is_inside_world()) {
        Ref<World3D> world = get_world_3d();
        render_instance.set_scenario(world->get_scenario());

        render_instance.set_transform(_get_drawn_transform());
        render_instance.set_visible(parent_visible && visible_in_viewport && is_visible_in_tree());

        // Instance pipeline uses per-instance transforms; no global instance transform is required.
    }

    render_instance.set_custom_aabb(local_aabb);
    render_instance.set_cast_shadow(cast_shadow);

    _ensure_gaussian_base();
    _set_instance_base(gaussian_base);
    _sync_gaussian_storage();
    _update_deformation_visibility_margin(p_view);
}

void GaussianSplatNode3D::_update_deformation_visibility_margin(FrameView *p_view) {
    // Independent of the render update mode: manual and currently culled instances still need this frame's envelope.
    // frame_pre_draw is emitted synchronously on the main thread before RenderingServer queues its scene cull.
    RenderingServer *rs = RS::get_singleton();
    if (!rs || !is_inside_tree() || !render_instance.is_valid()) { return; }
    if (drawn_pose.outdated()) { _push_drawn_transform(get_global_transform()); }
    InstanceDataGPU row = {};
    row.params[2] = _get_instance_wind_intensity();
    row.params[3] = float(_get_instance_wind_mode());
    // Existing instance semantics: scene_effectors_enabled filters scene masks; the project fallback still uses scale.
    row.effect_params[0] = effect_position_scale;
    const double scene_margin = GaussianSplatSceneDirector::deformation_visibility_margin_for_renderer(renderer.ptr(), row);
    // Identity converts the scene scalar with outward rounding, without instance-scale conversion.
    deformation_scene_visibility_margin = gs_wind::local_visibility_margin(scene_margin, Basis());
    const real_t local_margin = gs_wind::local_visibility_margin(scene_margin, _get_drawn_transform().basis);
    render_instance.set_extra_visibility_margin(local_margin);
    _update_visibility(p_view);
}

void GaussianSplatNode3D::_ensure_gaussian_base() {
    if (gaussian_base.is_valid()) {
        return;
    }

    RendererRD::GaussianSplatStorage *storage = RendererRD::GaussianSplatStorage::get_singleton();
    if (!storage) {
        return;
    }

	// #1161: allocation and the field setters (here and in _sync_gaussian_storage)
	// stay on the scene thread. The owner is thread-safe and every field access is
	// guarded, and the render thread cannot reach the slot before the queued
	// instance_set_base() names it. Only the free is ordered through the server
	// queue (_release_gaussian_base).
	gaussian_base = storage->gaussian_allocate();
	storage->gaussian_initialize(gaussian_base);
#ifdef MODULE_GAUSSIAN_SPLATTING_ENABLED
	storage->gaussian_set_renderer(gaussian_base, renderer);
#endif
	// Local bounds for the scene cull, which applies the instance transform; world bounds for
	// the HLOD shadow refresh, which holds only the slot (#1548).
	storage->gaussian_set_aabb(gaussian_base, local_aabb);
	storage->gaussian_set_world_aabb(gaussian_base, world_aabb);
	slot_shadow.init(gaussian_base, cast_shadow);
	_set_instance_base(gaussian_base);
}

void GaussianSplatNode3D::_release_gaussian_base() {
    if (!gaussian_base.is_valid()) {
        return;
    }

    // #1161: unset base -> clear renderer -> free, and the free must go through
    // the RenderingServer. Under thread_model=2 instance_set_base() is queued, so
    // a direct gaussian_free() ran before it and the render thread's cull list
    // could still name a freed slot. RenderingServer::free() is queued behind the
    // unset (it reaches GaussianSplatStorage::gaussian_free via
    // RendererRD::Utilities::free on the render thread); under thread_model=1
    // both run synchronously in the same order. The renderer Ref is cleared here,
    // on the scene thread, through the storage's guarded swap: the scene
    // director's prune decides by the renderer's reference count in this same
    // frame (_world_renderer_unshared), so the drop must not wait for the queue.
    _set_instance_base(RID());

    RendererRD::GaussianSplatStorage *storage = RendererRD::GaussianSplatStorage::get_singleton();
    if (storage) {
#ifdef MODULE_GAUSSIAN_SPLATTING_ENABLED
        storage->gaussian_set_renderer(gaussian_base, Ref<GaussianSplatRenderer>());
#endif
        if (RenderingServer *rs = RS::get_singleton()) {
            rs->free(gaussian_base);
        } else {
            storage->gaussian_free(gaussian_base);
        }
    }

    gaussian_base = RID();
}

void GaussianSplatNode3D::_sync_gaussian_storage() {
    if (!gaussian_base.is_valid()) {
        return;
    }

    RendererRD::GaussianSplatStorage *storage = RendererRD::GaussianSplatStorage::get_singleton();
    if (!storage) {
        return;
    }

#ifdef MODULE_GAUSSIAN_SPLATTING_ENABLED
	storage->gaussian_set_renderer(gaussian_base, renderer);
#endif
	// Local bounds for the scene cull, which applies the instance transform; world bounds for
	// the HLOD shadow refresh, which holds only the slot (#1548).
	storage->gaussian_set_aabb(gaussian_base, local_aabb);
	storage->gaussian_set_world_aabb(gaussian_base, world_aabb);
	slot_shadow.set(gaussian_base, cast_shadow);
}

Viewport *GaussianSplatNode3D::_find_editor_scene_viewport() const {
    return viewport_helper.find_editor_scene_viewport();
}

void GaussianSplatNode3D::_update_cached_render_target(Viewport *p_viewport) {
    viewport_helper.update_cached_render_target(p_viewport);
}

bool GaussianSplatNode3D::_acquire_viewport_render_target(Viewport *p_viewport) {
    return viewport_helper.acquire_viewport_render_target(p_viewport);
}

void GaussianSplatNode3D::_connect_viewport_observers(Viewport *p_viewport) {
    viewport_helper.connect_viewport_observers(p_viewport);
}

void GaussianSplatNode3D::_disconnect_viewport_observers() {
    viewport_helper.disconnect_viewport_observers();
}

void GaussianSplatNode3D::_ensure_viewport_texture_binding(Viewport *p_viewport) {
    viewport_helper.ensure_viewport_texture_binding(p_viewport);
}

void GaussianSplatNode3D::_queue_viewport_bootstrap() {
    viewport_helper.queue_viewport_bootstrap();
}

void GaussianSplatNode3D::_deferred_viewport_bootstrap() {
    viewport_helper.deferred_viewport_bootstrap();
}

void GaussianSplatNode3D::_queue_first_frame_render() {
    if (first_frame_render_deferred || !is_inside_tree()) {
        return;
    }

    first_frame_render_deferred = true;
    callable_mp(this, &GaussianSplatNode3D::_dispatch_first_frame_render).call_deferred();
}

void GaussianSplatNode3D::_dispatch_first_frame_render() {
    first_frame_render_deferred = false;

    if (!is_inside_tree()) {
        return;
    }

    if (viewport_texture_state != ViewportTextureState::READY || !cached_viewport_render_target.is_valid()) {
        _queue_viewport_bootstrap();
        return;
    }

    _mark_render_state_dirty();
    force_update();
}

#ifdef TESTS_ENABLED
void GaussianSplatNode3D::test_update_viewport_render_target() {
    // Same viewport resolution as _update_viewport_render_state().
    _update_cached_render_target(Engine::get_singleton()->is_editor_hint() ? _find_editor_scene_viewport() : get_viewport());
}

void GaussianSplatNode3D::test_mark_viewport_render_target_acquired(const RID &p_render_target, const RID &p_render_texture) {
    Viewport *viewport = observed_viewport;
    if (!viewport) {
        return;
    }
    Size2i viewport_size = viewport->get_visible_rect().size;
    if (viewport_size.x <= 0 || viewport_size.y <= 0) {
        viewport_size = Size2i(1, 1);
    }
    viewport_helper.commit_acquired_render_target(viewport, Vector2i(viewport_size.x, viewport_size.y), p_render_target, p_render_texture);
}

bool GaussianSplatNode3D::test_is_viewport_render_target_ready() const {
    return viewport_texture_state == ViewportTextureState::READY && cached_viewport_render_target.is_valid();
}
#endif

void GaussianSplatNode3D::_on_viewport_texture_ready() {
    viewport_helper.on_viewport_texture_ready();
}

void GaussianSplatNode3D::_on_viewport_size_changed() {
    viewport_helper.on_viewport_size_changed();
}

void GaussianSplatNode3D::_on_observed_viewport_exited() {
    viewport_helper.on_observed_viewport_exited();
}

void GaussianSplatNode3D::_set_instance_base(const RID &p_base) {
    render_instance.set_base(p_base);
}

void GaussianSplatNode3D::_upload_asset_to_renderer() {
    renderer_helper.upload_asset_to_renderer();
}

void GaussianSplatNode3D::_mark_render_state_dirty() {
    renderer_helper.mark_render_state_dirty();
}

bool GaussianSplatNode3D::_resolve_is_2d_mode() const {
    if (renderer_data.is_valid()) {
        return renderer_data->get_2d_mode();
    }
    if (splat_asset.is_valid()) {
        Dictionary import_metadata = splat_asset->get_import_metadata();
        if (import_metadata.has(StringName("gaussian_2d_mode"))) {
            return (bool)import_metadata[StringName("gaussian_2d_mode")];
        }
    }
    return false;
}

// #1173, #1737: whether this scan's opacity is compensated for the low-pass. Precedence: the node's explicit mode, then
// antialiased training recorded by the asset (SPZ header flag 0x1, GSF v3), then the project mode. A node draws original
// splats, never merged HLOD levels, also beside a world that has them.
bool GaussianSplatNode3D::_resolve_antialiasing_compensation() const {
    if (antialiasing_compensation == ANTIALIASING_COMPENSATION_ON) {
        return true;
    }
    if (antialiasing_compensation == ANTIALIASING_COMPENSATION_OFF) {
        return false;
    }
    gs_low_pass::Training training = gs_low_pass::TRAINING_UNRECORDED;
    const Dictionary import_metadata = splat_asset.is_valid() ? splat_asset->get_import_metadata() : Dictionary();
    if (import_metadata.has(StringName("gaussian_antialiased")) || import_metadata.has(StringName("spz_antialiased"))) {
        // The canonical gaussian_antialiased key (GSF v3, populate_from_gaussian_data) wins
        // over the legacy spz_antialiased import key; both resolve through the asset's rule.
        training = GaussianSplatAsset::resolve_antialiased_from_metadata(import_metadata) ? gs_low_pass::TRAINING_ANTIALIASED
                                                                                            : gs_low_pass::TRAINING_CLASSIC;
    } else if (renderer_data.is_valid() && renderer_data->get_antialiased()) {
        // Directly assigned data records antialiased training only as a positive flag.
        training = gs_low_pass::TRAINING_ANTIALIASED;
    }
    return gs_low_pass::compensates(gs::settings::get_antialiasing_compensation_mode(ProjectSettings::get_singleton()), training, false);
}

uint32_t GaussianSplatNode3D::_get_instance_flags() const {
    uint32_t flags = _resolve_is_2d_mode() ? GS_INSTANCE_FLAG_IS_2D : 0u;
    if (_resolve_antialiasing_compensation()) {
        flags |= GS_INSTANCE_FLAG_ANTIALIASED;
    }
    return flags;
}

float GaussianSplatNode3D::_get_instance_wind_intensity() const {
    if (!wind_override_enabled) {
        return 1.0f;
    }
    return MAX(0.0f, wind_strength);
}

uint32_t GaussianSplatNode3D::_get_instance_wind_mode() const {
    if (!wind_override_enabled) {
        return GaussianSplatSceneDirector::INSTANCE_WIND_INHERIT;
    }
    return wind_enabled ?
            GaussianSplatSceneDirector::INSTANCE_WIND_FORCE_ENABLED :
            GaussianSplatSceneDirector::INSTANCE_WIND_FORCE_DISABLED;
}

Vector3 GaussianSplatNode3D::_get_instance_wind_direction() const {
    if (!wind_override_enabled) {
        return Vector3();
    }
    return wind_direction;
}

float GaussianSplatNode3D::_get_instance_wind_frequency() const {
    if (!wind_override_enabled) {
        return 1.0f;
    }
    return MAX(0.0f, wind_frequency);
}

Node *GaussianSplatNode3D::_resolve_scene_effector_scope_root() const {
    if (scene_effector_scope_root.is_empty() || !is_inside_tree()) {
        return nullptr;
    }
    Node *scope_root = get_node_or_null(scene_effector_scope_root);
    if (!scope_root) {
        return nullptr;
    }
    if (!(scope_root == this || scope_root->is_ancestor_of(this))) {
        return nullptr;
    }
    return scope_root;
}

void GaussianSplatNode3D::_register_instance_in_director() {
    const bool in_tree = is_inside_tree();
    const bool in_world = is_inside_world();
    const bool has_asset = splat_asset.is_valid();
    const bool has_runtime_asset = runtime_asset.is_valid();
    if (GaussianSplatting::debug_trace_is_enabled()) {
        GaussianSplatting::debug_trace_record_event("instance_reg",
                vformat("node=%s in_tree=%s in_world=%s has_asset=%s runtime_asset=%s",
                        get_name(), in_tree ? "Y" : "N",
                        in_world ? "Y" : "N", has_asset ? "Y" : "N",
                        has_runtime_asset ? "Y" : "N"),
                false);
    }
    if (!in_tree || !in_world) {
        return;
    }
    Ref<GaussianSplatAsset> asset = splat_asset;
    if (asset.is_null() && renderer_data.is_valid()) {
        if (runtime_asset.is_null()) {
            runtime_asset.instantiate();
            runtime_asset->set_asset_type(GaussianSplatAsset::ASSET_TYPE_DYNAMIC);
        }
        Error asset_err = runtime_asset->populate_from_gaussian_data(renderer_data);
        if (asset_err != OK) {
            GS_LOG_WARN_DEFAULT(vformat("[GaussianSplatNode3D] Failed to build runtime asset for instance pipeline (err=%d).", asset_err));
        }
        asset = runtime_asset;
    } else if (asset.is_null()) {
        asset = runtime_asset;
    }
    if (asset.is_null()) {
        WARN_PRINT_ONCE("[GaussianSplatNode3D] Instance pipeline requires a GaussianSplatAsset; skipping instance registration.");
        return;
    }
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!director) {
        return;
    }
    // Cache the scenario so NOTIFICATION_PREDELETE can call
    // GaussianSplatSceneDirector::try_prune_world_if_unused(). PREDELETE may fire
    // after the node has been removed from its tree, at which point get_world_3d()
    // returns null. PR 4 of #352 -- the F6 reload teardown path.
    //
    // NOT teardown_world_for_scenario(): see the PREDELETE handler above, which
    // explains why a per-node PREDELETE must never run a scenario-wide teardown.
    Ref<World3D> resolved_world = get_world_3d();
    if (resolved_world.is_valid()) {
        last_known_scenario = resolved_world->get_scenario();
    }
    // Direct single-asset nodes are resident-only by contract. The streaming
    // backend is opt-in via GaussianSplatWorld3D, which is the only surface
    // that honors `rendering/gaussian_splatting/streaming/route_policy` when
    // publishing its WorldSubmission residency hint. Direct-node instances
    // always pin SUBMISSION_RESIDENCY_HINT_RESIDENT; route_policy is
    // deliberately ignored here to keep backend selection world-scoped.
    director->register_instance(get_instance_id(), asset, _get_drawn_transform(),
            opacity, lod_bias, _get_instance_flags(), cast_shadow,
            _get_instance_wind_intensity(), _get_instance_wind_mode(),
            _get_instance_wind_direction(), _get_instance_wind_frequency(),
            parent_visible && visible_in_viewport && is_visible_in_tree(),
            /*has_desired_residency_hint=*/true,
            GaussianSplatSceneDirector::SUBMISSION_RESIDENCY_HINT_RESIDENT,
            effect_position_scale, effect_opacity_scale);
    // One-route PR-4: registered with the pre-split visibility, so no consumer ever sees an off-screen node as drawable;
    // then the frustum flag, then the scene visibility the HLOD rows follow (_update_instance_params_in_director).
    director->set_instance_frustum_culled(get_instance_id(), viewport_frustum_culled);
    _update_instance_params_in_director();
    // Push color grading to the freshly-registered director record so it lands
    // in the InstanceGradingGPU row on the next buffer rebuild. Without this,
    // the earlier setter/signal attempts that fired before registration were
    // lost (director returned NO WORLD) and the record stayed at null grading.
    director->update_instance_color_grading(get_instance_id(), color_grading);
    _sync_region_overrides();

    // Seed the cached scene-effector filter state. The render thread reads this
    // from the InstanceRecord instead of the live Node3D, so it must be fresh
    // before the first buffer rebuild.
    const bool scope_filter_present = !scene_effector_scope_root.is_empty();
    Node *resolved_scope = scope_filter_present ? _resolve_scene_effector_scope_root() : nullptr;
    const bool scope_filter_valid = !scope_filter_present || resolved_scope != nullptr;
    const ObjectID scope_root_id = resolved_scope ? resolved_scope->get_instance_id() : ObjectID();
    LocalVector<ObjectID> ancestor_ids;
    _collect_scene_tree_ancestor_ids(this, ancestor_ids);
    director->update_instance_scene_effector_filter(get_instance_id(), scene_effectors_enabled,
            scene_effector_layer_mask, scope_filter_present, scope_filter_valid, scope_root_id, ancestor_ids);
}

void GaussianSplatNode3D::_unregister_instance_in_director() {
    if (GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton()) {
        director->unregister_instance(get_instance_id());
    }
}

String GaussianSplatNode3D::get_hlod_instance_refusal_reason() const {
    const GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    return director ? director->get_hlod_instance_refusal_for_node(get_instance_id()) : String();
}

void GaussianSplatNode3D::_update_instance_transform_in_director() {
    if (!is_inside_tree() || !is_inside_world()) {
        return;
    }
    if (GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton()) {
        director->update_instance_transform(get_instance_id(), _get_drawn_transform());
    }
}

void GaussianSplatNode3D::_update_instance_params_in_director() {
    if (!is_inside_tree() || !is_inside_world()) {
        return;
    }
    if (GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton()) {
        // One-route PR-4: scene visibility (parent, tree, max distance) and the camera-frustum cull travel apart. The
        // director's canonical consumers draw visible && !frustum_culled, which is the old visibility exactly; the HLOD
        // rows follow `visible` alone. Ordered so that no consumer sees an off-screen node as drawable in between: the
        // cull flag is raised before, and lowered after, the visibility update.
        const bool scene_visible = parent_visible && (visible_in_viewport || viewport_frustum_culled) && is_visible_in_tree();
        if (viewport_frustum_culled) { director->set_instance_frustum_culled(get_instance_id(), true); }
        director->update_instance_params(get_instance_id(), opacity, lod_bias, _get_instance_flags(), cast_shadow,
                _get_instance_wind_intensity(), _get_instance_wind_mode(),
                _get_instance_wind_direction(), _get_instance_wind_frequency(),
                scene_visible,
                /*has_desired_residency_hint=*/true,
                GaussianSplatSceneDirector::SUBMISSION_RESIDENCY_HINT_RESIDENT,
                effect_position_scale, effect_opacity_scale);
        if (!viewport_frustum_culled) { director->set_instance_frustum_culled(get_instance_id(), false); }

        // Cache the scene-effector filter state on the InstanceRecord so the
        // render thread never has to read these properties back from the live
        // Node3D. Resolution of `scene_effector_scope_root` (NodePath → Node)
        // happens here on the main thread.
        const bool scope_filter_present = !scene_effector_scope_root.is_empty();
        Node *resolved_scope = scope_filter_present ? _resolve_scene_effector_scope_root() : nullptr;
        const bool scope_filter_valid = !scope_filter_present || resolved_scope != nullptr;
        const ObjectID scope_root_id = resolved_scope ? resolved_scope->get_instance_id() : ObjectID();
        LocalVector<ObjectID> ancestor_ids;
        _collect_scene_tree_ancestor_ids(this, ancestor_ids);
        director->update_instance_scene_effector_filter(get_instance_id(), scene_effectors_enabled,
                scene_effector_layer_mask, scope_filter_present, scope_filter_valid, scope_root_id, ancestor_ids);
        RenderingServerDefault::redraw_request(); // The director's records are not the RenderingServer's: it does not see the change.
    }
    if (renderer.is_valid()) {
        renderer->invalidate_cached_render();
    }
}

// #329: re-evaluate the P2 "renderer is shared" gate for THIS node and re-apply
// settings when it flipped.
//
// Edge-triggered on purpose. `shared_renderer_multi_instance_state` caches the
// last observed value, so calling this from a lifecycle path that fires more
// than once (or from the per-frame path, which is where it used to live
// exclusively) costs one predicate evaluation and nothing else. Only a genuine
// change re-applies.
void GaussianSplatNode3D::_converge_shared_renderer_state() {
    if (!renderer.is_valid()) {
        shared_renderer_multi_instance_state = false;
        return;
    }
    const bool shared_renderer_multi_instance = _is_renderer_shared_with_other_content(renderer);
    if (shared_renderer_multi_instance_state == shared_renderer_multi_instance) {
        return;
    }
    // Update the cached state BEFORE re-applying: _apply_renderer_settings can
    // re-enter this node through the director, and the updated cache makes that
    // re-entry a no-op instead of unbounded recursion.
    shared_renderer_multi_instance_state = shared_renderer_multi_instance;
    // #839 round 4, thread 2: this used to drop the per-renderer edge-trigger
    // memo. It must not. The overlay union is a function of the NODE SET only, and
    // a shared-ness flip here is a GaussianSplatWorld3D submission appearing or
    // disappearing — which does not change that set, so there is nothing stale to
    // recompute. Dropping the memo did have an effect, just not a wanted one: it
    // turned the re-apply below into an UNCONDITIONAL write of the node-only
    // union, silently reverting any GaussianSplatRenderer::set_debug_show_*()
    // call made through the bound script API. That is the same clobber #831
    // part 2 removed from the per-frame path, re-entered through the world hook.
    // The memo compare in push_debug_overlay_union() writes when (and only when)
    // the union actually moves, which is the correct trigger here too.
    //
    // Painterly material: this node has just stopped being a non-owner peer, so
    // it may write renderer-wide painterly state again. Its authored material
    // was never pushed while shared (the P2 gate in apply_renderer_settings
    // skipped it), so re-arm the edge-triggered push -- but only when the node
    // holds one, so a node with no material does not clear a material a script
    // set while this node was shared.
    if (!shared_renderer_multi_instance && painterly_material.is_valid()) {
        painterly_material_push_pending = true;
    }
    _apply_renderer_settings();
    notify_property_list_changed();
}

// #329: tell every OTHER node bound to this node's renderer to re-run the
// convergence check.
//
// The forced-false P2 writes in apply_renderer_debug_settings() / the painterly
// block of apply_renderer_settings() sit behind the P1 settings-owner lease, so
// a node that is not the lease holder never reaches them. When the peer set
// changes it is therefore the OTHER nodes — not the joining/leaving one — that
// hold stale renderer-wide state: the node that was alone wrote its node-local
// debug overlay / painterly flag legally, and nothing re-evaluates that write
// once a peer appears.
//
// Must run OUTSIDE any director lock: collect_instance_node_ids_for_renderer
// takes world_mutex, and the re-apply it drives takes it again through
// update_instance_color_grading. Both call sites below run after the director
// call they follow has already returned and released the lock.
void GaussianSplatNode3D::_notify_renderer_peers_shared_state_changed(const Ref<GaussianSplatRenderer> &p_renderer) {
    if (!p_renderer.is_valid()) {
        return;
    }
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!director) {
        return;
    }
    LocalVector<ObjectID> peer_ids;
    director->collect_instance_node_ids_for_renderer(p_renderer.ptr(), peer_ids);
    const ObjectID self_id = get_instance_id();
    // #1081: the overlay union is a function of the renderer's node set only, so
    // every peer that pushes it computes the same value; after the first push
    // the rest were memo-compare no-ops that each re-collected and re-unioned
    // the whole set -- O(k^2) per registration here, O(N^3) for N adds, on top
    // of the O(k^2) collection each push did before #1081. Push it once, from
    // the first peer that can (push_debug_overlay_union() is a no-op on a node
    // without a renderer or outside the tree/world), and give every other peer
    // on the same renderer the per-node half of the reconcile only: its HUD
    // control. The per-peer shared-state convergence is untouched.
    bool overlay_union_pushed = false;
    for (uint32_t i = 0; i < peer_ids.size(); i++) {
        GS_COUNT_PEER_WALK_STEP();
        if (peer_ids[i] == self_id) {
            continue;
        }
        GaussianSplatNode3D *peer = Object::cast_to<GaussianSplatNode3D>(ObjectDB::get_instance(peer_ids[i]));
        if (!peer) {
            continue;
        }
        peer->_converge_shared_renderer_state();
        // #839 round 2, finding 2: `_converge_shared_renderer_state` is
        // edge-triggered on the shared/not-shared BOOLEAN, so a peer set that
        // shrinks 3 -> 2 (or grows 2 -> 3) returns early there and never
        // recomputes the overlay union — even though the union is a function of
        // the peer SET, not of that boolean. If the node that just left was the
        // sole requester of an overlay, the renderer keeps rendering it. The
        // per-frame apply would eventually correct it, but only on a node whose
        // update mode actually runs update_splats(): under UPDATE_MODE_MANUAL
        // (or while a visibility-gated mode skips the node) nothing ever does,
        // so the stale overlay is permanent. Reconcile unconditionally.
        const bool pushes_this_renderer = peer->renderer == p_renderer;
        if (overlay_union_pushed && pushes_this_renderer) {
            peer->_update_debug_hud_visibility();
            continue;
        }
        peer->_reconcile_debug_overlay_state();
        if (pushes_this_renderer && peer->is_inside_tree() && peer->is_inside_world()) {
            overlay_union_pushed = true;
        }
    }
}

// #839 round 2: the ONE place that reacts to "the node set bound to p_renderer
// changed". Every peer recomputes; the first one to do so writes the fresh union
// and the rest memoize against it, so this costs exactly one renderer write.
//
// #839 round 4, thread 2: this used to drop the per-renderer edge-trigger memo
// first. That was wrong and it is what made renderer-side writes disappear. The
// memo is not a cache of "the union we think is current" — it is the record of
// what the union machinery last AUTHORED on this renderer, and that record stays
// true across a peer-set change. Dropping it turned the recompute below into an
// unconditional write, so a bound-API GaussianSplatRenderer::set_debug_show_*()
// call was overwritten by the node-only union the next time any node joined or
// left. Concretely: a world-held renderer with set_debug_show_density_heatmap(true)
// lost the overlay when its last false-requesting node exited, although the
// renderer and the world submission stayed alive and nobody disabled the flag.
//
// Keeping the memo does not weaken the round-2 (3 -> 2) or round-3 (1 -> 0)
// convergence: in both of those the recomputed union genuinely DIFFERS from the
// authored record, so the compare still writes. It only suppresses the writes
// that would have re-asserted an UNCHANGED union over somebody else's value.
void GaussianSplatNode3D::_on_renderer_peer_set_changed(const Ref<GaussianSplatRenderer> &p_renderer, bool p_include_self) {
    if (!p_renderer.is_valid()) {
        return;
    }
    if (p_include_self) {
        // Cheap and edge-triggered; only a genuine shared/not-shared flip
        // re-applies the renderer-wide settings this node owns.
        _converge_shared_renderer_state();
    }
    _notify_renderer_peers_shared_state_changed(p_renderer);
    if (p_include_self) {
        _reconcile_debug_overlay_state();
        return;
    }
    // #839 round 3, thread B: this node is LEAVING, so it may not push (its own
    // flags are no longer part of the union and push_debug_overlay_union() would
    // refuse it anyway, being out of tree). The peer walk above covers every
    // remaining node -- but when there is none left it walked nothing, and the
    // renderer can still be alive on a GaussianSplatWorld3D submission. In that
    // 1 -> 0 case no later push is coming at all, so the departed node's overlay
    // request would stay rendered on the world submission indefinitely. Write the
    // empty union from the renderer's own (now empty) node set. Memoized against
    // the authored record, so when peers DO remain and have already pushed the
    // identical union this costs one comparison -- and when the record already
    // matches the empty union (nobody ever asked for an overlay) it writes
    // nothing, which is what leaves a renderer-side write alone (round 4,
    // thread 2).
    GaussianSplatNodeDebugHelper::reconcile_debug_overlay_union_for_renderer(p_renderer.ptr());
}

void GaussianSplatNode3D::_reconcile_debug_overlay_state() {
    debug_helper.push_debug_overlay_union();
    _update_debug_hud_visibility();
}

void GaussianSplatNode3D::_notify_renderer_peers_debug_hud_dirty() {
    _update_debug_hud_visibility();
    if (!renderer.is_valid()) {
        return;
    }
    // The renderer-addressed walk covers this node too; reconciling it twice is
    // idempotent, and doing it up front keeps the notifier correct even for a
    // node that is not (yet) registered with the director.
    _notify_debug_hud_dirty_for_renderer(renderer.ptr());
}

// #839 round 3, thread C: the callback the renderer layer reaches this node
// layer through. Installed on GaussianSplatSceneDirector at module init
// (register_types.cpp) and cleared at shutdown.
//
// Renderer-addressed rather than node-addressed because the trigger is a write
// to the RENDERER (GaussianSplatRenderer::set_debug_show_device_boundaries and
// its three siblings), which has no node to speak of. Every node bound to the
// renderer re-evaluates; the elected HUD owner among them is the one that
// actually ends up with the control, so this stays "exactly one HUD per
// renderer" (see _update_debug_hud_visibility and
// GaussianSplatNodeDebugHelper::can_own_debug_hud).
void GaussianSplatNode3D::_notify_debug_hud_dirty_for_renderer(GaussianSplatRenderer *p_renderer) {
    if (!p_renderer) {
        return;
    }
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!director) {
        return;
    }
    // Same locking contract as _notify_renderer_peers_shared_state_changed:
    // collect_instance_node_ids_for_renderer takes world_mutex and returns
    // ObjectIDs, and this runs with no director lock held.
    LocalVector<ObjectID> peer_ids;
    director->collect_instance_node_ids_for_renderer(p_renderer, peer_ids);
    for (uint32_t i = 0; i < peer_ids.size(); i++) {
        GS_COUNT_PEER_WALK_STEP();
        GaussianSplatNode3D *peer = Object::cast_to<GaussianSplatNode3D>(ObjectDB::get_instance(peer_ids[i]));
        if (!peer) {
            continue;
        }
        peer->_update_debug_hud_visibility();
    }
}

void GaussianSplatNode3D::_register_shared_renderer() {
    const bool debug_logs_enabled = GaussianSplatting::is_debug_frame_logging_enabled();
    if (debug_logs_enabled) {
        GS_LOG_RENDERER_DEBUG(vformat("[NODE-REG] _register_shared_renderer: in_tree=%s in_world=%s",
                is_inside_tree() ? "yes" : "no", is_inside_world() ? "yes" : "no"));
    }
    if (!is_inside_tree() || !is_inside_world()) {
        return;
    }
    if (splat_asset.is_null() && renderer_data.is_null() && runtime_asset.is_null()) {
        if (debug_logs_enabled) {
            GS_LOG_RENDERER_DEBUG("[NODE-REG] Early return: no data");
        }
        return;
    }
    _register_instance_in_director();
    // The instance set for this renderer just grew. Converge self first (cheap,
    // edge-triggered), then the peers whose forced-false P2 writes are now owed,
    // and recompute the overlay union for the new set regardless of whether the
    // shared/not-shared boolean moved (#839 round 2, finding 2).
    _on_renderer_peer_set_changed(renderer, /*p_include_self=*/true);
}

void GaussianSplatNode3D::_unregister_shared_renderer() {
    // Capture the renderer before unregistering: this node keeps its own `renderer`
    // reference across a detach, but reading it after the fact would still be
    // correct only by accident. The peers we must notify are the ones bound to the
    // renderer this node is leaving.
    const Ref<GaussianSplatRenderer> departing_renderer = renderer;
    _unregister_instance_in_director();
    // #839 round 8: this function removes the director's CONTENT record ONLY. It
    // deliberately does NOT touch the node-layer binding record (round 7 did, and
    // that was the bug): `_unregister_shared_renderer()` is reached from
    // content-lifecycle paths -- GaussianSplatNodeAssetHelper::clear_asset() and
    // GaussianSplatNodeRendererHelper::upload_asset_to_renderer() with nothing to
    // upload, i.e. `set_splat_asset(null)` on an in-tree node -- after which the
    // node still holds the same `renderer` Ref and is still in the tree and the
    // world. Dropping the binding record there removed the node from BOTH halves
    // of the overlay union while it was still a legitimate requester. The record
    // is dropped by `_unbind_renderer_binding_record()` at the three sites where
    // the node actually unbinds; see the invariant at `g_renderer_bound_nodes`.
    // The set just shrank; a remaining node may now be alone again and is owed
    // the restore of its node-local debug / painterly state. It is also owed the
    // recomputed overlay union whether or not it is alone again: if the node
    // that just left was the sole requester of an overlay, nothing else drops it
    // (#839 round 2, finding 2). `p_include_self` is false — this node is no
    // longer part of the set and must not push to the renderer it is leaving.
    _on_renderer_peer_set_changed(departing_renderer, /*p_include_self=*/false);
}

// #839 round 8: the UNBIND half of the binding-record invariant (stated in full
// at `g_renderer_bound_nodes` in gaussian_splat_node_helpers.cpp). Reached from
// NOTIFICATION_EXIT_TREE, NOTIFICATION_EXIT_WORLD and NOTIFICATION_PREDELETE and
// from nowhere else -- those are the only transitions after which this node no
// longer holds a live binding to `renderer`.
//
// It has to be explicit rather than derived: during NOTIFICATION_EXIT_TREE the
// departing node still reports is_inside_tree() == true, because
// Node::_propagate_exit_tree clears that flag only after the notification
// returns, so the eligibility filter in _collect_overlay_union_peer_ids() cannot
// recognise it on its own -- exactly the reason the director's own walk removes
// the instance record explicitly too.
//
// Every call site must run this BEFORE the peer-set recompute that follows it,
// so the recompute does not see this node, and in PREDELETE before
// `renderer.unref()`, while the Ref still names the renderer to forget.
void GaussianSplatNode3D::_unbind_renderer_binding_record() {
    if (!renderer.is_valid()) {
        return;
    }
    GaussianSplatNodeDebugHelper::unregister_renderer_bound_node(renderer.ptr(), this);
}

void GaussianSplatNode3D::_update_shared_transform() {
    _update_instance_transform_in_director();
}

void GaussianSplatNode3D::_on_asset_changed() {
    const PackedStringArray previous_regions = region_overrides->region_property_names();
    _update_asset();
    _register_shared_renderer();
    _mark_render_state_dirty();
    _sync_region_overrides(); // A re-import can rename regions or give a name another id.
    if (region_overrides->region_property_names() != previous_regions) {
        notify_property_list_changed();
    }
    update_configuration_warnings();
}

void GaussianSplatNode3D::_on_color_grading_changed() {
    // `changed` fires when slider values mutate on the same resource ref.
    // Tell the director to bump the instance generation unconditionally so
    // the grading SSBO re-uploads with the fresh values next frame.
    if (!_push_color_grading_to_renderer(true, /*p_force_refresh=*/true)) {
        // Detached or data-less resource mutation: queue an explicit
        // replay so the user's change (including null) reaches the
        // renderer when this node next becomes active content. Arming
        // the implicit-replay flag too keeps both replay tracks in
        // sync; the explicit track wins because the replay helper
        // checks it first.
        grading_explicit_pending = true;
        grading_pushed_for_current_data = false;
    }
}

// The one pose behind everything drawn from this node: the scene cull, the bounds, and the director record, from which the
// instance rows (image, shadow, wind) are made. Not the ray query: like Godot's physics queries it uses the tick's pose.
Transform3D GaussianSplatNode3D::_get_drawn_transform() const {
    return drawn_pose.get(this);
}

void GaussianSplatNode3D::_push_drawn_transform(const Transform3D &p_transform) {
    drawn_pose.set(p_transform);
    if (!render_instance.is_valid()) {
        return; // Still entering the tree: the registration reads drawn_pose.
    }
    bounds_dirty = true;
    _update_bounds();
    render_instance.set_transform(p_transform);
    _update_shared_transform();
}

// The visibility and its margin follow a new pose in the same frame, on frame_pre_draw.
//
// SceneTreeFTI calls this in every frame in which the node or an ancestor moves, once more when it comes to rest, and
// after a reset (teleport).
void GaussianSplatNode3D::fti_update_servers_xform() {
    Node3D::fti_update_servers_xform();
    _push_drawn_transform(_get_cached_global_transform_interpolated());
}

void GaussianSplatNode3D::_on_transform_changed() {
    if (SceneTree::is_fti_enabled()) {
        return; // A tick's pose. fti_update_servers_xform() delivers the one to draw.
    }
    _push_drawn_transform(get_global_transform());
}

void GaussianSplatNode3D::_clear_parent_visibility_tracking() {
    visibility_helper.clear_parent_visibility_tracking();
}

void GaussianSplatNode3D::_update_parent_visibility_tracking() {
    visibility_helper.update_parent_visibility_tracking();
}

void GaussianSplatNode3D::_update_parent_visibility_state() {
    visibility_helper.update_parent_visibility_state();
}

void GaussianSplatNode3D::_on_parent_visibility_changed_with_bool(bool p_visible) {
    visibility_helper.on_parent_visibility_changed_with_bool(p_visible);
}

void GaussianSplatNode3D::_on_parent_visibility_changed() {
    visibility_helper.on_parent_visibility_changed();
}

void GaussianSplatNode3D::_apply_quality_preset() {
    quality_helper.apply_quality_preset();
}

Dictionary GaussianSplatNode3D::_get_preset_config(QualityPreset p_preset) const {
    Dictionary config;

    _fill_preset_config(p_preset, config);

    return config;
}

void GaussianSplatNode3D::_fill_preset_config(QualityPreset p_preset, Dictionary &config) const {
    quality_helper.fill_preset_config(p_preset, config);
}

Ref<GaussianSplatRenderer> GaussianSplatNode3D::get_renderer() {
    _ensure_renderer();
    return renderer;
}

Ref<GaussianSplatRenderer> GaussianSplatNode3D::get_existing_renderer() const {
    return renderer;
}

// ============================================================================
// Color Grading
// ============================================================================

void GaussianSplatNode3D::set_color_grading(const Ref<ColorGradingResource> &p_grading) {
    const Callable grading_changed = callable_mp(this, &GaussianSplatNode3D::_on_color_grading_changed);
    if (color_grading.is_valid() && color_grading->is_connected("changed", grading_changed)) {
        color_grading->disconnect("changed", grading_changed);
    }

    color_grading = p_grading;
    if (color_grading.is_valid() && !color_grading->is_connected("changed", grading_changed)) {
        color_grading->connect("changed", grading_changed);
    }

    if (!_push_color_grading_to_renderer(true)) {
        // Detached or data-less setter: queue an explicit replay so the
        // user's edit (including null) reaches the renderer once this
        // node becomes active content. Without this, an explicit
        // set_color_grading(null) made while detached would never reach
        // the renderer because the implicit replay path rejects null
        // (to protect peers from passive-init clobbering). Arming the
        // implicit-replay flag too keeps both replay tracks in sync;
        // the explicit track wins because the replay helper checks it
        // first.
        grading_explicit_pending = true;
        grading_pushed_for_current_data = false;
    }

    _mark_render_state_dirty();
    notify_property_list_changed();
}

Error GaussianSplatNode3D::bake_color_grading() {
    return bake_color_grading_snapshot(color_grading);
}

// #1105: baking rewrites the node's own CPU-side GaussianData (renderer_data), which only
// set_splat_data() creates. A node that renders a splat_asset has none: its splats reach
// the GPU through the director from the (shared, sealed-after-handout) asset, and its live
// ColorGradingResource is already applied per instance (InstanceGradingGPU). Baking is
// therefore unsupported there, and says so instead of reporting "no data".
static const char *GS_BAKE_UNSUPPORTED_ON_ASSET_MSG =
        "baking is not supported on a GaussianSplatNode3D that renders a splat_asset (#1105). "
        "Live color grading already applies to this node; keep the ColorGradingResource enabled. "
        "Only data supplied through set_splat_data() can be baked. "
        "See docs/features/color-grading-quick-start.md (Baking limitation).";
static const char *GS_BAKE_NO_DATA_MSG =
        "this node has no splat data. Only data supplied through set_splat_data() can be baked.";

// A value copy of a grading resource. The bake keeps one so the grade it applied stays
// knowable after bake_color_grading_snapshot() disables the node's own resource -- which,
// for bake_color_grading(), is the very object that was baked (#1128 review).
static Ref<ColorGradingResource> gs_copy_color_grading(const Ref<ColorGradingResource> &p_grading) {
    if (p_grading.is_null()) {
        return Ref<ColorGradingResource>();
    }
    Ref<ColorGradingResource> copy;
    copy.instantiate();
    copy->set_enabled(p_grading->get_enabled());
    copy->set_exposure(p_grading->get_exposure());
    copy->set_contrast(p_grading->get_contrast());
    copy->set_saturation(p_grading->get_saturation());
    copy->set_temperature(p_grading->get_temperature());
    copy->set_tint(p_grading->get_tint());
    copy->set_hue_shift(p_grading->get_hue_shift());
    return copy;
}

bool GaussianSplatNode3D::_is_bake_unsupported_asset_node() const {
    return renderer_data.is_null() && splat_asset.is_valid();
}

Error GaussianSplatNode3D::bake_color_grading_snapshot(const Ref<ColorGradingResource> &p_grading_snapshot) {
    if (_is_bake_unsupported_asset_node()) {
        ERR_PRINT(vformat("Cannot bake color grading: %s", GS_BAKE_UNSUPPORTED_ON_ASSET_MSG));
        return ERR_UNAVAILABLE;
    }

    if (!p_grading_snapshot.is_valid()) {
        ERR_PRINT("Cannot bake color grading: no ColorGradingResource assigned");
        return ERR_UNCONFIGURED;
    }

    if (!renderer_data.is_valid()) {
        ERR_PRINT(vformat("Cannot bake color grading: %s", GS_BAKE_NO_DATA_MSG));
        return ERR_UNCONFIGURED;
    }

    Error err = renderer_data->bake_color_grading(gs_copy_color_grading(p_grading_snapshot));
    if (err != OK) {
        ERR_PRINT("Failed to bake color grading");
        return err;
    }

    // Disable color grading to prevent double application
    // (grading is now baked into the SH DC coefficients)
    if (color_grading.is_valid()) {
        color_grading->set_enabled(false);
    }

    render_state_dirty = true;
    return OK;
}

Error GaussianSplatNode3D::restore_color_grading() {
    if (_is_bake_unsupported_asset_node()) {
        ERR_PRINT(vformat("Cannot restore color grading: %s", GS_BAKE_UNSUPPORTED_ON_ASSET_MSG));
        return ERR_UNAVAILABLE;
    }

    if (!renderer_data.is_valid()) {
        ERR_PRINT(vformat("Cannot restore color grading: %s", GS_BAKE_NO_DATA_MSG));
        return ERR_UNCONFIGURED;
    }

    const Error restore_err = renderer_data->restore_original_colors();
    if (restore_err != OK) {
        // Nothing was restored: leave grading disabled (the baked colors are still in
        // the data) rather than double-applying it, and tell the caller.
        return restore_err;
    }

    // Re-enable color grading so it can be applied in real-time again
    if (color_grading.is_valid()) {
        color_grading->set_enabled(true);
    }

    render_state_dirty = true;
    return OK;
}

bool GaussianSplatNode3D::can_bake_color_grading() const {
    return renderer_data.is_valid() && renderer_data->get_count() > 0;
}

Ref<ColorGradingResource> GaussianSplatNode3D::get_baked_color_grading() const {
    if (!renderer_data.is_valid() || !renderer_data->is_color_grading_baked()) {
        return Ref<ColorGradingResource>();
    }
    return gs_copy_color_grading(renderer_data->get_baked_grading());
}

void GaussianSplatNode3D::_notify_if_bake_eligibility_changed() {
    // #1128 review: the inspector builds its Bake section in parse_begin(), which only
    // reruns on property_list_changed. set_splat_data() (e.g. from an @tool script) can
    // make a selected node bake-eligible, and a failed one can make it ineligible, without
    // anything else telling the inspector.
    const bool eligible = can_bake_color_grading();
    if (eligible != bake_eligibility_last_notified) {
        bake_eligibility_last_notified = eligible;
        notify_property_list_changed();
    }
}

bool GaussianSplatNode3D::is_color_grading_baked() const {
    if (!renderer_data.is_valid()) {
        return false;
    }
    return renderer_data->is_color_grading_baked();
}

#ifdef TOOLS_ENABLED
bool GaussianSplatNode3D::_can_drop_data_fw(const Point2 &p_point, const Variant &p_data, Control *p_from) const {
    Dictionary d = p_data;
    if (!d.has("type") || !d.has("files")) {
        return false;
    }

    if (String(d["type"]) != "files") {
        return false;
    }

    Vector<String> files = d["files"];
    if (files.size() != 1) {
        return false;
    }

    const String file_lower = files[0].to_lower();
    return file_lower.ends_with(".ply") || file_lower.ends_with(".spz");
}

void GaussianSplatNode3D::_drop_data_fw(const Point2 &p_point, const Variant &p_data, Control *p_from) {
    Dictionary d = p_data;
    Vector<String> files = d["files"];

    if (!files.is_empty()) {
        const String file_lower = files[0].to_lower();
        if (file_lower.ends_with(".ply") || file_lower.ends_with(".spz")) {
            const String file_path = files[0];
            // Arm the trace before ResourceLoader::load so the common
            // successful path (which routes through
            // ResourceFormatLoaderGaussianSplat::load and ultimately calls
            // asset->load_from_file) is covered alongside the fallback.
            GSStartupTrace::get_singleton()->begin_asset_open();
            Ref<GaussianSplatAsset> dropped_asset = ResourceLoader::load(file_path, "GaussianSplatAsset");
            if (dropped_asset.is_null()) {
                dropped_asset.instantiate();
                if (dropped_asset->load_from_file(file_path) != OK) {
                    ERR_PRINT(vformat("Failed to load dropped Gaussian splat asset: %s", file_path));
                    return;
                }
            }
            set_splat_asset(dropped_asset);
        }
    }
}
#endif

int GaussianSplatNode3D::get_region_id(const StringName &p_name) const { return GSRegionOverrideState::region_id(splat_asset.is_valid() ? splat_asset->get_import_metadata() : Dictionary(), p_name); }
PackedStringArray GaussianSplatNode3D::get_region_names() const { return GSRegionOverrideState::region_names(splat_asset.is_valid() ? splat_asset->get_import_metadata() : Dictionary()); }
void GaussianSplatNode3D::_sync_region_overrides() {
    region_overrides->set_manifest(splat_asset.is_valid() ? splat_asset->get_import_metadata() : Dictionary());
    if (auto *director = GaussianSplatSceneDirector::get_singleton()) { director->update_region_overrides(get_instance_id(), region_overrides); }
}
void GaussianSplatNode3D::set_region_override(int p_region, const Ref<GaussianSplatRegionOverride> &p_override) {
    ERR_FAIL_COND(p_region < 0 || p_region > 65535 || p_override.is_null());
    region_overrides->set_override(p_region, p_override); _sync_region_overrides();
}
void GaussianSplatNode3D::clear_region_override(int p_region) { region_overrides->clear_override(p_region); _sync_region_overrides(); }
void GaussianSplatNode3D::clear_all_region_overrides() { region_overrides->clear_all(); _sync_region_overrides(); }
// An AnimationPlayer writes these every frame. The renderer snapshots the values once per frame anyway, so only a new or
// a removed entry (it can move the table's segments) goes through the director and costs an instance-row rebuild.
bool GaussianSplatNode3D::_write_region_field(const StringName &p_region, const StringName &p_field, const Variant &p_value) {
    bool layout_changed = false;
    if (!region_overrides->set_field(p_region, p_field, p_value, layout_changed)) { return false; }
    if (!layout_changed) { return true; }
    _sync_region_overrides();
    if (p_region != StringName()) {
        if (splat_asset.is_valid() && p_value.get_type() != Variant::NIL && region_overrides->unresolved_regions().has(p_region)) {
            WARN_PRINT(vformat("[GaussianSplatNode3D] '%s': the asset has no region named '%s'; the value is kept but has no effect.", get_name(), p_region));
        }
        update_configuration_warnings();
    }
    return true;
}
Variant GaussianSplatNode3D::_read_whole_field(const StringName &p_field) const {
    Variant value;
    region_overrides->get_field(StringName(), p_field, value);
    return value;
}
void GaussianSplatNode3D::set_tint(const Color &p_color, float p_strength) { set_tint_color(p_color); set_tint_strength(p_strength); }
void GaussianSplatNode3D::set_tint_color(const Color &p_color) { _write_region_field(StringName(), SNAME("tint"), p_color); }
Color GaussianSplatNode3D::get_tint_color() const { return _read_whole_field(SNAME("tint")); }
void GaussianSplatNode3D::set_tint_strength(float p_strength) { _write_region_field(StringName(), SNAME("tint_strength"), p_strength); }
float GaussianSplatNode3D::get_tint_strength() const { return _read_whole_field(SNAME("tint_strength")); }
void GaussianSplatNode3D::set_emissive(const Color &p_color) { _write_region_field(StringName(), SNAME("emissive"), p_color); }
Color GaussianSplatNode3D::get_emissive() const { return _read_whole_field(SNAME("emissive")); }
void GaussianSplatNode3D::set_hidden(bool p_hidden) {
    if (region_overrides->is_hidden() == p_hidden) { return; }
    region_overrides->set_hidden(p_hidden); _sync_region_overrides();
}
