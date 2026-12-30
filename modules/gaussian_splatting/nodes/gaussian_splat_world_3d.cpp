#include "gaussian_splat_world_3d.h"

#include "core/config/engine.h"
#include "gaussian_splat_node_3d.h"

#include "../core/gaussian_splat_hlod_runtime_data.h"
#include "../core/gaussian_splat_scene_director.h"
#include "../core/gs_project_settings.h"
#include "../core/gs_world_transform_bake.h"
#include "../core/quality_tier_config.h"
#include "../lod/hlod_auto_route.h"
#include "../lod/hlod_runtime_edit_state.h"
#include "../renderer/gaussian_splat_renderer.h"
#include "../renderer/gs_wind_bounds.h"
#include "../renderer/hlod_world_placement.h"
#include "../renderer/quantization_config.h"
#include "../logger/gs_logger.h"
#include "../io/gaussian_import_source_guard.h"
#include "../io/gaussian_splat_world_io.h"

#include "core/config/project_settings.h"
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/math/math_funcs.h"
#include "core/templates/hash_map.h"
// #862: the world-resource resubmit is posted to the MAIN message queue
// explicitly, never to the thread-local override a threaded load installs.
#include "core/object/message_queue.h"
#include "core/os/os.h"
#include "core/os/thread.h"
#include "scene/3d/camera_3d.h"
#include "scene/main/viewport.h"
#include "servers/rendering/renderer_rd/storage_rd/gaussian_splat_storage.h"
#include "servers/rendering/rendering_server_default.h"
#include "servers/rendering_server.h"

namespace {

static bool _is_world_debug_enabled() {
    // Canonical gate: all_debug || frame || data, honoring GS_SILENCE_LOGS.
    return gs::settings::is_any_debug_log_enabled();
}

static uint32_t _world_row_wind_mode(GaussianSplatWorld3D::WindMode p_mode) {
    switch (p_mode) {
        case GaussianSplatWorld3D::WIND_MODE_ON: return GaussianSplatSceneDirector::INSTANCE_WIND_INHERIT;
        case GaussianSplatWorld3D::WIND_MODE_OFF: return GaussianSplatSceneDirector::INSTANCE_WIND_FORCE_DISABLED;
        default: return GaussianSplatSceneDirector::INSTANCE_WIND_SEMANTIC_INHERIT;
    }
}

struct IslandPlacement {
    String name;
    String asset_path;
    Transform3D rest_transform;
    int index = 0;
};

static bool _island_vector(const Variant &p_value, Vector3 &r_vector) {
    if (p_value.get_type() == Variant::VECTOR3) {
        r_vector = p_value;
        return r_vector.is_finite();
    }
    if (p_value.get_type() != Variant::ARRAY) { return false; }
    const Array values = p_value;
    if (values.size() != 3) { return false; }
    for (int i = 0; i < 3; ++i) {
        if (values[i].get_type() != Variant::INT && values[i].get_type() != Variant::FLOAT) { return false; }
        r_vector[i] = double(values[i]);
    }
    return r_vector.is_finite();
}

static String _island_entry(const Dictionary &p_entry, const String &p_world_path, IslandPlacement &r_island) {
    if (r_island.name.is_empty() || r_island.name == "." || r_island.name == ".." ||
            r_island.name.validate_node_name() != r_island.name || r_island.name.strip_edges() != r_island.name) {
        return "island_name";
    }
    const Variant bounds_value = p_entry.get("bounds", Variant());
    if (bounds_value.get_type() != Variant::DICTIONARY) { return "island_bounds"; }
    const Dictionary bounds = bounds_value;
    Vector3 position, size;
    if (!_island_vector(bounds.get("position", Variant()), position) || !_island_vector(bounds.get("size", Variant()), size) ||
            size.x < 0 || size.y < 0 || size.z < 0 || !(position + size).is_finite()) { return "island_bounds"; }

    const Variant rest_value = p_entry.get("rest_transform", Variant());
    if (rest_value.get_type() != Variant::ARRAY) { return "island_rest_transform"; }
    const Array rest = rest_value;
    if (rest.size() != 12) { return "island_rest_transform"; }
    for (int i = 0; i < 12; ++i) {
        if (rest[i].get_type() != Variant::INT && rest[i].get_type() != Variant::FLOAT) { return "island_rest_transform"; }
        if (i < 9) { r_island.rest_transform.basis[i / 3][i % 3] = double(rest[i]); }
        else { r_island.rest_transform.origin[i - 9] = double(rest[i]); }
    }
    if (!r_island.rest_transform.is_finite()) { return "island_rest_transform"; }

    const Variant path_value = p_entry.get("asset_path", Variant());
    if (path_value.get_type() != Variant::STRING || String(path_value).is_empty()) { return "island_asset_path"; }
    const String path = String(path_value).replace("\\", "/");
    // B2 writes output_dir.path_join(name + ".gsplatworld"), including absolute
    // filesystem / res:// / user:// paths. Keep those; never interpret relative
    // traversal against the process cwd or outside the world file's directory.
    for (const String &component : path.split("/", false)) {
        if (component == "..") { return "island_asset_path_escape"; }
    }
    if (path.is_absolute_path()) {
        r_island.asset_path = path.simplify_path();
    } else {
        if (p_world_path.is_empty()) { return "island_world_path_missing"; }
        r_island.asset_path = p_world_path.get_base_dir().path_join(path).simplify_path();
    }
    return String();
}

static String _island_error(const IslandPlacement &p_island, const String &p_reason) {
    return vformat("islands[%d] '%s': %s", p_island.index, p_island.name, p_reason);
}

static Vector<IslandPlacement> _read_island_manifest(const Ref<GaussianSplatWorld> &p_world, PackedStringArray &r_errors) {
    r_errors.clear();
    Vector<IslandPlacement> result;
    if (p_world.is_null()) { r_errors.push_back("world: island_world_missing"); return result; }
    const Dictionary metadata = p_world->get_metadata();
    if (!metadata.has("islands")) { return result; }
    const Variant manifest_value = metadata["islands"];
    if (manifest_value.get_type() != Variant::ARRAY) { r_errors.push_back("islands: island_manifest_type"); return result; }
    const Array manifest = manifest_value;
    HashMap<String, int> names;
    // Count before placing anything: neither occurrence of a duplicate may create a node.
    for (const Variant &value : manifest) {
        if (value.get_type() != Variant::DICTIONARY) { continue; }
        const Dictionary entry = value;
        const Variant name = entry.get("name", Variant());
        if (name.get_type() == Variant::STRING) { ++names[String(name)]; }
    }
    for (int i = 0; i < manifest.size(); ++i) {
        IslandPlacement island;
        island.index = i;
        if (manifest[i].get_type() != Variant::DICTIONARY) {
            r_errors.push_back(_island_error(island, "island_entry_type"));
            continue;
        }
        const Dictionary entry = manifest[i];
        const Variant name = entry.get("name", Variant());
        if (name.get_type() == Variant::STRING) { island.name = name; }
        String reason;
        if (name.get_type() != Variant::STRING) { reason = "island_name"; }
        else if (names[island.name] > 1) { reason = "island_duplicate_name"; }
        else { reason = _island_entry(entry, p_world->get_path(), island); }
        if (!reason.is_empty()) { r_errors.push_back(_island_error(island, reason)); continue; }
        result.push_back(island);
    }
    return result;
}

static Error _load_island_asset(const String &p_path, Ref<GaussianSplatAsset> &r_asset) {
    ResourceFormatLoaderGaussianSplatWorld loader;
    Error error = OK;
    const Ref<GaussianSplatWorld> island_world = loader.load_resident(p_path, &error);
    if (error != OK || island_world.is_null()) { return error != OK ? error : ERR_INVALID_DATA; }
    const Ref<::GaussianData> data = island_world->get_gaussian_data();
    if (data.is_null() || data->get_count() == 0) { return ERR_INVALID_DATA; }
    if (!data->all_render_fields_finite()) { return ERR_INVALID_DATA; }
    // GaussianSplatAsset's existing semantic side schema is named gs_ply_semantics
    // for its first producer. Populate that same schema from the v3 payload so the
    // normal asset/node path retains the word, including after scene serialization.
    PackedInt32Array words;
    if (words.resize(data->get_count()) != OK) { return ERR_OUT_OF_MEMORY; }
    for (int i = 0; i < data->get_count(); ++i) { words.set(i, int32_t(data->get_gaussian(i).semantic)); }
    Dictionary side;
    side["semantic_words"] = words;
    data->set_meta("gs_ply_semantics", side);
    Ref<GaussianSplatAsset> asset;
    asset.instantiate();
    error = asset->populate_from_gaussian_data(data);
    if (error != OK) { return error; }
    Dictionary import_metadata = asset->get_import_metadata();
    const Dictionary island_metadata = island_world->get_metadata();
    if (island_metadata.has("regions")) { import_metadata["regions"] = island_metadata["regions"]; }
    asset->set_import_metadata(import_metadata);
    r_asset = asset;
    return OK;
}

} // namespace

GaussianSplatWorld3D::GaussianSplatWorld3D() { region_overrides.instantiate(); }
GaussianSplatWorld3D::~GaussianSplatWorld3D() = default;

Ref<GaussianSplatRenderer> GaussianSplatWorld3D::get_renderer() const {
    return renderer;
}

PackedStringArray GaussianSplatWorld3D::get_island_names() {
    const Vector<IslandPlacement> islands = _read_island_manifest(get_world(), island_errors);
    PackedStringArray names;
    for (const IslandPlacement &island : islands) { names.push_back(island.name); }
    return names;
}

Array GaussianSplatWorld3D::create_island_nodes(Node *p_parent) {
    Array created;
    ERR_FAIL_COND_V_MSG(!Thread::is_main_thread(), created, "Island nodes must be created on the main thread.");
    const Vector<IslandPlacement> islands = _read_island_manifest(get_world(), island_errors);
    Node *parent = p_parent ? p_parent : this;
    for (const IslandPlacement &island : islands) {
        bool exists = false;
        for (int i = 0; i < parent->get_child_count(true); ++i) {
            if (parent->get_child(i, true)->get_name() == StringName(island.name)) { exists = true; break; }
        }
        if (exists) { continue; } // Idempotent; never rename, modify or replace a pre-existing child.
        if (!FileAccess::exists(island.asset_path)) {
            island_errors.push_back(_island_error(island, "island_asset_missing: " + island.asset_path));
            continue;
        }
        Ref<GaussianSplatAsset> asset;
        const Error error = _load_island_asset(island.asset_path, asset);
        if (error != OK) {
            island_errors.push_back(_island_error(island, vformat("island_asset_unreadable: %s (Error %d)", island.asset_path, int(error))));
            continue;
        }
        GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
        node->set_name(island.name);
        node->set_transform(island.rest_transform);
        node->set_splat_asset(asset);
        // The ordinary node enter-tree path owns instance-tail registration and ledger admission.
        parent->add_child(node);
        if (node->get_parent() != parent) {
            island_errors.push_back(_island_error(island, "island_parent_rejected"));
            memdelete(node);
            continue;
        }
        created.push_back(node);
    }
    return created;
}

void GaussianSplatWorld3D::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_region_id", "name"), &GaussianSplatWorld3D::get_region_id);
    ClassDB::bind_method(D_METHOD("get_region_names"), &GaussianSplatWorld3D::get_region_names);
    ClassDB::bind_method(D_METHOD("set_region_override", "region", "override"), &GaussianSplatWorld3D::set_region_override);
    ClassDB::bind_method(D_METHOD("clear_region_override", "region"), &GaussianSplatWorld3D::clear_region_override);
    ClassDB::bind_method(D_METHOD("clear_all_region_overrides"), &GaussianSplatWorld3D::clear_all_region_overrides);
    ClassDB::bind_method(D_METHOD("set_tint", "color", "strength"), &GaussianSplatWorld3D::set_tint);
    ClassDB::bind_method(D_METHOD("set_emissive", "color"), &GaussianSplatWorld3D::set_emissive);
    ClassDB::bind_method(D_METHOD("set_hidden", "hidden"), &GaussianSplatWorld3D::set_hidden);

    ClassDB::bind_method(D_METHOD("set_world", "world"), &GaussianSplatWorld3D::set_world);
    ClassDB::bind_method(D_METHOD("get_world"), &GaussianSplatWorld3D::get_world);
    ClassDB::bind_method(D_METHOD("set_auto_apply_on_ready", "enabled"), &GaussianSplatWorld3D::set_auto_apply_on_ready);
    ClassDB::bind_method(D_METHOD("is_auto_apply_on_ready"), &GaussianSplatWorld3D::is_auto_apply_on_ready);
    ClassDB::bind_method(D_METHOD("set_cast_shadow", "enabled"), &GaussianSplatWorld3D::set_cast_shadow);
    ClassDB::bind_method(D_METHOD("is_cast_shadow"), &GaussianSplatWorld3D::is_cast_shadow);
    ClassDB::bind_method(D_METHOD("set_wind_mode", "mode"), &GaussianSplatWorld3D::set_wind_mode);
    ClassDB::bind_method(D_METHOD("get_wind_mode"), &GaussianSplatWorld3D::get_wind_mode);
    ClassDB::bind_method(D_METHOD("get_edit_status"), &GaussianSplatWorld3D::get_edit_status);
    ADD_SIGNAL(MethodInfo("edit_status_changed", PropertyInfo(Variant::INT, "status", PROPERTY_HINT_ENUM, "Not Tracked,Shown,Updating,Failed,Needs Bake")));
    BIND_ENUM_CONSTANT(EDIT_STATUS_NOT_TRACKED);
    BIND_ENUM_CONSTANT(EDIT_STATUS_SHOWN);
    BIND_ENUM_CONSTANT(EDIT_STATUS_UPDATING);
    BIND_ENUM_CONSTANT(EDIT_STATUS_FAILED);
    BIND_ENUM_CONSTANT(EDIT_STATUS_NEEDS_BAKE);
    BIND_ENUM_CONSTANT(WIND_MODE_AUTO);
    BIND_ENUM_CONSTANT(WIND_MODE_ON);
    BIND_ENUM_CONSTANT(WIND_MODE_OFF);
    ClassDB::bind_method(D_METHOD("set_wind_intensity", "intensity"), &GaussianSplatWorld3D::set_wind_intensity);
    ClassDB::bind_method(D_METHOD("get_wind_intensity"), &GaussianSplatWorld3D::get_wind_intensity);
    ClassDB::bind_method(D_METHOD("set_effectors_enabled", "enabled"), &GaussianSplatWorld3D::set_effectors_enabled);
    ClassDB::bind_method(D_METHOD("is_effectors_enabled"), &GaussianSplatWorld3D::is_effectors_enabled);
    ClassDB::bind_method(D_METHOD("set_lod_enabled", "enabled"), &GaussianSplatWorld3D::set_lod_enabled);
    ClassDB::bind_method(D_METHOD("is_lod_enabled"), &GaussianSplatWorld3D::is_lod_enabled);
    ClassDB::bind_method(D_METHOD("set_hlod_tau_px", "tau"), &GaussianSplatWorld3D::set_hlod_tau_px);
    ClassDB::bind_method(D_METHOD("get_hlod_tau_px"), &GaussianSplatWorld3D::get_hlod_tau_px);
#ifdef TESTS_ENABLED
    // One-route PR-6: the private auto-tree candidate (null when none), for the isolated centre-snap comparison. Test builds only.
    ClassDB::bind_method(D_METHOD("test_get_hlod_auto_tree_world"), &GaussianSplatWorld3D::get_hlod_auto_tree_world_for_testing);
#endif
    ClassDB::bind_method(D_METHOD("set_lod_bias", "bias"), &GaussianSplatWorld3D::set_lod_bias);
    ClassDB::bind_method(D_METHOD("get_lod_bias"), &GaussianSplatWorld3D::get_lod_bias);
    ClassDB::bind_method(D_METHOD("set_max_render_distance", "distance"), &GaussianSplatWorld3D::set_max_render_distance);
    ClassDB::bind_method(D_METHOD("get_max_render_distance"), &GaussianSplatWorld3D::get_max_render_distance);
    ClassDB::bind_method(D_METHOD("set_max_splat_count", "count"), &GaussianSplatWorld3D::set_max_splat_count);
    ClassDB::bind_method(D_METHOD("get_max_splat_count"), &GaussianSplatWorld3D::get_max_splat_count);
    ClassDB::bind_method(D_METHOD("set_use_frustum_culling", "enabled"), &GaussianSplatWorld3D::set_use_frustum_culling);
    ClassDB::bind_method(D_METHOD("is_frustum_culling_enabled"), &GaussianSplatWorld3D::is_frustum_culling_enabled);
    ClassDB::bind_method(D_METHOD("set_async_upload_enabled", "enabled"), &GaussianSplatWorld3D::set_async_upload_enabled);
    ClassDB::bind_method(D_METHOD("is_async_upload_enabled"), &GaussianSplatWorld3D::is_async_upload_enabled);
    ClassDB::bind_method(D_METHOD("set_opacity", "opacity"), &GaussianSplatWorld3D::set_opacity);
    ClassDB::bind_method(D_METHOD("get_opacity"), &GaussianSplatWorld3D::get_opacity);
    ClassDB::bind_method(D_METHOD("set_color_grading", "grading"), &GaussianSplatWorld3D::set_color_grading);
    ClassDB::bind_method(D_METHOD("get_color_grading"), &GaussianSplatWorld3D::get_color_grading);
    ClassDB::bind_method(D_METHOD("apply_world"), &GaussianSplatWorld3D::apply_world);
    ClassDB::bind_method(D_METHOD("clear_world"), &GaussianSplatWorld3D::clear_world);
    ClassDB::bind_method(D_METHOD("bake_transform", "path"), &GaussianSplatWorld3D::bake_transform, DEFVAL(String()));
    ClassDB::bind_static_method("GaussianSplatWorld3D", D_METHOD("create_transformed_world", "world", "transform", "path"), &GaussianSplatWorld3D::_create_transformed_world_bind, DEFVAL(String()));
    ClassDB::bind_method(D_METHOD("create_island_nodes", "parent"), &GaussianSplatWorld3D::create_island_nodes, DEFVAL(Variant()));
    ClassDB::bind_method(D_METHOD("get_island_names"), &GaussianSplatWorld3D::get_island_names);
    ClassDB::bind_method(D_METHOD("get_island_errors"), &GaussianSplatWorld3D::get_island_errors);
    ClassDB::bind_method(D_METHOD("get_renderer"), &GaussianSplatWorld3D::get_renderer);

    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "world", PROPERTY_HINT_RESOURCE_TYPE, "GaussianSplatWorld"),
            "set_world", "get_world");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "auto_apply_on_ready"), "set_auto_apply_on_ready", "is_auto_apply_on_ready");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "cast_shadow"), "set_cast_shadow", "is_cast_shadow");
    ClassDB::bind_method(D_METHOD("set_pick_layer", "layer"), &GaussianSplatWorld3D::set_pick_layer);
    ClassDB::bind_method(D_METHOD("get_pick_layer"), &GaussianSplatWorld3D::get_pick_layer);
    ADD_PROPERTY(PropertyInfo(Variant::INT, "pick_layer", PROPERTY_HINT_LAYERS_3D_RENDER), "set_pick_layer", "get_pick_layer");
    ADD_PROPERTY(PropertyInfo(Variant::INT, gs::settings::WORLD_WIND_MODE_PROPERTY, PROPERTY_HINT_ENUM, "Auto,On,Off"), "set_wind_mode", "get_wind_mode");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, gs::settings::WORLD_WIND_INTENSITY_PROPERTY, PROPERTY_HINT_RANGE, "0,4,0.01,or_greater"),
            "set_wind_intensity", "get_wind_intensity");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "effectors_enabled"), "set_effectors_enabled", "is_effectors_enabled");

    ADD_GROUP("Quality", "quality/");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "quality/hlod_tau_px", PROPERTY_HINT_RANGE, "0,100,0.01,or_greater"),
            "set_hlod_tau_px", "get_hlod_tau_px");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "quality/lod_enabled"), "set_lod_enabled", "is_lod_enabled");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "quality/lod_bias", PROPERTY_HINT_RANGE, GS_LOD_BIAS_HINT_RANGE),
            "set_lod_bias", "get_lod_bias");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "quality/max_render_distance", PROPERTY_HINT_RANGE, "0.0,10000.0,1.0,or_greater,suffix:m"),
            "set_max_render_distance", "get_max_render_distance");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "quality/max_splat_count", PROPERTY_HINT_RANGE, "1000,10000000,1000"),
            "set_max_splat_count", "get_max_splat_count");

    ADD_GROUP("Rendering", "rendering/");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "rendering/frustum_culling"),
            "set_use_frustum_culling", "is_frustum_culling_enabled");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "rendering/async_upload_enabled"),
            "set_async_upload_enabled", "is_async_upload_enabled");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "rendering/opacity", PROPERTY_HINT_RANGE, "0.0,8.0,0.01"),
            "set_opacity", "get_opacity");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "rendering/color_grading", PROPERTY_HINT_RESOURCE_TYPE, "ColorGradingResource"),
            "set_color_grading", "get_color_grading");

    ADD_GROUP("Recolor", "");
    ClassDB::bind_method(D_METHOD("set_tint_color", "color"), &GaussianSplatWorld3D::set_tint_color);
    ClassDB::bind_method(D_METHOD("get_tint_color"), &GaussianSplatWorld3D::get_tint_color);
    ClassDB::bind_method(D_METHOD("set_tint_strength", "strength"), &GaussianSplatWorld3D::set_tint_strength);
    ClassDB::bind_method(D_METHOD("get_tint_strength"), &GaussianSplatWorld3D::get_tint_strength);
    ClassDB::bind_method(D_METHOD("get_emissive"), &GaussianSplatWorld3D::get_emissive);
    ADD_PROPERTY(PropertyInfo(Variant::COLOR, "tint", PROPERTY_HINT_COLOR_NO_ALPHA), "set_tint_color", "get_tint_color");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "tint_strength", PROPERTY_HINT_RANGE, "0,1,0.01"), "set_tint_strength", "get_tint_strength");
    ADD_PROPERTY(PropertyInfo(Variant::COLOR, GSRegionOverrideState::EMISSION_PROPERTY, PROPERTY_HINT_COLOR_NO_ALPHA), "set_emissive", "get_emissive");
}

void GaussianSplatWorld3D::_notification(int p_what) {
    const bool log_enabled = _is_world_debug_enabled();
    if (log_enabled) {
        GS_LOG_RENDERER_DEBUG(vformat("[GSWORLD-DBG] _notification p_what=%d", p_what));
    }
    switch (p_what) {
        case NOTIFICATION_ENTER_TREE: {
            // One-route PR-8: the HLOD route places the world by this node's transform, so it follows every change
            // (NOTIFICATION_TRANSFORM_CHANGED below).
            set_notify_transform(true);
            drawn_pose.set(get_global_transform());
            // PR-11a-3c3 review K-M2: an admission decided at the first RenderingDevice frame (after the submission) updates
            // the editor's configuration warning; only the editor shows them.
            if (Engine::get_singleton()->is_editor_hint()) { set_process_internal(true); }
            if (RenderingServer *rs = RS::get_singleton()) {
                const Callable callback = callable_mp(this, &GaussianSplatWorld3D::_on_frame_pre_draw);
                if (!rs->is_connected(SNAME("frame_pre_draw"), callback)) { rs->connect(SNAME("frame_pre_draw"), callback); }
                GaussianSplatSceneDirector::keep_publication_last();
            }
            // NOTIFICATION_READY only fires once per node lifetime, so a node
            // that is removed and re-added (reparenting is exit+enter) never
            // sees READY again. NOTIFICATION_EXIT_TREE below unregisters the
            // world submission and frees render_instance/gaussian_base, so
            // without this the node stays dark after re-entry until someone
            // calls apply_world() or a property setter runs -- see #517.
            //
            // Gated on was_world_submission_active (not unconditional) so a
            // node's *first* entry still respects auto_apply_on_ready exactly
            // as before: was_world_submission_active only becomes true after
            // a successful _register_shared_renderer(), which on first entry
            // only happens via NOTIFICATION_READY below. Re-entries after a
            // prior successful apply restore that state unconditionally,
            // independent of auto_apply_on_ready -- that flag governs whether
            // to *start* showing the world automatically, not whether an
            // already-active world survives a reparent.
            if (was_world_submission_active) {
                apply_world();
            }
        } break;
        case NOTIFICATION_READY: {
            if (log_enabled) {
                GS_LOG_RENDERER_DEBUG("[GSWORLD-DBG] NOTIFICATION_READY received!");
            }
            _ensure_renderer();
            if (log_enabled) {
                GS_LOG_RENDERER_DEBUG("[GSWORLD-DBG] _ensure_renderer done");
            }
            if (auto_apply_on_ready) {
                if (log_enabled) {
                    GS_LOG_RENDERER_DEBUG("[GSWORLD-DBG] auto_apply_on_ready=true, calling apply_world");
                }
                apply_world();
            }
            if (log_enabled) {
                GS_LOG_RENDERER_DEBUG("[GSWORLD-DBG] About to call _update_render_instance");
            }
            _update_render_instance();
            if (log_enabled) {
                GS_LOG_RENDERER_DEBUG("[GSWORLD-DBG] _update_render_instance returned");
            }
        } break;
        case NOTIFICATION_EXIT_TREE: {
            if (RenderingServer *rs = RS::get_singleton()) {
                const Callable callback = callable_mp(this, &GaussianSplatWorld3D::_on_frame_pre_draw);
                if (rs->is_connected(SNAME("frame_pre_draw"), callback)) { rs->disconnect(SNAME("frame_pre_draw"), callback); }
            }
            _take_over_next_world(); // Back in the tree, the node shows the world it has.
            _unregister_shared_renderer();
            if (waiting_for_world_slot) {
                // Back in the tree, perhaps in another World3D, it asks again like a world that was drawn.
                waiting_for_world_slot = false;
                was_world_submission_active = true;
            }
            _release_gaussian_base();
            if (render_instance.is_valid()) {
                RS::get_singleton()->free(render_instance);
                render_instance = RID();
            }
        } break;
        case NOTIFICATION_PREDELETE: {
            // Per-instance PREDELETE drops *this* world node's references only.
            // It intentionally does NOT call teardown_world_for_scenario():
            // that is a scenario-wide nuclear teardown which would wipe the
            // SharedWorld entry (instances, world-submission, renderer ref)
            // even when THIS world node is not the active world-submission
            // owner -- e.g. a duplicate/secondary GaussianSplatWorld3D in the
            // same scenario whose submit_world_submission() was rejected by
            // the director's ownership arbitration. In that case the active
            // owner is a still-live peer, and the scenario-wide teardown
            // would drop renderer/submission state for that peer and break
            // rendering until it fully rebuilds state. Codex review comment
            // #3294053937 on PR #387 (the WORLD-node analog of the per-NODE
            // PREDELETE bug fixed in commit d939d11b27).
            //
            // release_world_submission(owner_id) is the per-instance,
            // ownership-aware release path: the director's
            // _find_world_for_world_submission only matches when this
            // instance is the actual owner, so non-owners are a no-op and
            // the active owner's SharedWorld is preserved. When this node
            // IS the owner, release_world_submission restores the renderer
            // and calls _prune_world_if_unused, which checks the renderer's
            // reference count -- combined with the renderer.unref() above,
            // the SharedWorld is reclaimed exactly when the last external
            // Ref-holder leaves (the F6 reload intent that motivated the
            // scenario-wide teardown originally; see PR 4 of #352).
            //
            // last_known_scenario is no longer needed for teardown
            // (release_world_submission resolves the scenario from the
            // owner id), but cleared for parity with the node-side fix.
            //
            // Ordering matters here, and PREDELETE can come on either side of
            // NOTIFICATION_EXIT_TREE:
            //   * remove_child() first, then memdelete()/queue_free(): EXIT_TREE
            //     already ran _unregister_shared_renderer() ->
            //     release_world_submission(), which cleared the
            //     world_submission record and called _prune_world_if_unused
            //     while this node still held its `renderer` member Ref, so the
            //     prune saw refcount>1 and skipped. EXIT_TREE also released the
            //     gaussian base. The second _unregister_shared_renderer() call
            //     is a no-op for prune purposes -- the owner record is gone, so
            //     _find_world_for_world_submission() returns null and never
            //     reaches _prune_world_if_unused (Codex review comment
            //     #3294797697 on PR #387) -- hence the explicit
            //     try_prune_world_if_unused() below.
            //   * queue_free()/memdelete() of a node that is still inside the
            //     tree: Object::_predelete() notifies the derived class first
            //     (core/object/object.cpp), so this handler runs BEFORE Node
            //     takes the node out of the tree and EXIT_TREE runs. The
            //     storage slot behind gaussian_base still holds a second
            //     renderer Ref (gaussian_set_renderer); without releasing it
            //     here the prune saw refcount>1, EXIT_TREE dropped that Ref
            //     afterwards and nobody pruned again (#1700).
            // So both Refs go before the prune: the gaussian base first (its
            // #1161 order -- unset base, clear the slot's renderer, free through
            // the RenderingServer -- lives in _release_gaussian_base()), then the
            // member. On the EXIT_TREE-first path the release is a no-op, and on
            // the PREDELETE-first path the later EXIT_TREE release is one.
            // Without the explicit prune the SharedWorld lingers across reload
            // cycles holding the renderer/data lifetime anchor, defeating the
            // F6-reload-leak fix that motivated the scenario-wide teardown
            // originally.
            //
            // #862: drop the `changed` connection to the assigned resource.
            //
            // REDUNDANT WITH ~Object(), which tears down every connection this
            // object participates in, and therefore NOT pinned by any test -- the
            // lifecycle case in test_gaussian_splat_node.h says so explicitly
            // rather than pretending to cover it. It is kept for the one window
            // ~Object() does not cover: between this notification and the
            // destructor the node is still in ObjectDB and still reachable from
            // the resource, so a `changed` emitted in that window (a threaded load
            // finishing on a worker thread, which calls connected callables
            // synchronously -- core/io/resource_loader.cpp:965-974) would reach a
            // node that has already released its director submission below.
            //
            // A resubmit already queued on the main MessageQueue needs no such
            // care: flush() skips a call whose target object is gone
            // (core/object/message_queue.cpp:260-270).
            _drop_next_world();
            _set_world_resource_changed_connection(world, false);
            _release_gaussian_base();
            renderer.unref();
            _unregister_shared_renderer();
            if (GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton()) {
                director->try_prune_world_if_unused(last_known_scenario);
            }
            last_known_scenario = RID();
        } break;
        // One-route PR-8 (CLN-RT03-1) changed the #516 contract for the HLOD route: there the world is placed by this
        // node's global transform when it is rigid with a positive uniform scale (renderer/hlod_world_placement.h), and a
        // move updates only the world's row (no bundle rebuild). The other routes still draw the world at its authored
        // world-space positions; for them a non-identity transform stays the compat-warned (or, under
        // rendering/gaussian_splatting/world/strict_identity_transform, hard-rejected) misconfiguration it was.
        case NOTIFICATION_TRANSFORM_CHANGED: {
            _on_global_transform_changed();
        } break;
        case NOTIFICATION_VISIBILITY_CHANGED: {
            if (SceneTree::is_fti_enabled() && is_inside_world() && is_visible_in_tree()) {
                _push_drawn_transform(get_global_transform()); // Hidden nodes get no interpolated poses.
            }
            if (next_world.active && is_inside_tree() && !is_visible_in_tree()) {
                next_world.at_once = true;
                _withdraw_next_world();
            }
            _update_render_instance();
            // #1719: the render instance alone does not hide the world: the renderer it shares with visible node instances
            // still draws. The HLOD route reads the world's own flag from its submission. Updated in place, like
            // cast_shadow: no resubmission, no bundle rebuild. Reached for the node's own `visible` and, through
            // Node3D::_propagate_visibility_changed, for a hidden or shown Node3D ancestor.
            if (GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton()) {
                director->set_world_submission_visible(get_instance_id(), is_visible_in_tree());
            }
            if (waiting_for_world_slot && is_visible_in_tree()) { callable_mp(this, &GaussianSplatWorld3D::_warn_waiting_for_world_slot).call_deferred(); }
        } break;
        case NOTIFICATION_INTERNAL_PROCESS: {
            const Ref<GaussianSplatRenderer> current = get_renderer();
            const String reason = current.is_valid() ? current->get_hlod_world_admission_reason() : String();
            if (reason != admission_warning_reason) {
                admission_warning_reason = reason;
                update_configuration_warnings();
            }
        } break;
        default:
            break;
    }
}

void GaussianSplatWorld3D::set_world(const Ref<GaussianSplatWorld> &p_world) {
    if (p_world.is_valid() && p_world == next_world.world) {
        return; // It is on its way.
    }
    if (p_world.is_valid() && next_world.world.is_valid() && p_world == world) {
        // Back to the world that is still drawn.
        const NextWorld dropped = next_world;
        _drop_next_world();
        if (dropped.drawn_changed || world_resource_resubmit_pending.load()) {
            _set_world_now(p_world); // Drawn as it was before the change.
            return;
        }
        if (hlod_submitted_snapshot.is_valid()) { hlod_submitted_snapshot->keep_until_replaced.store(dropped.drawn_kept); }
        _regions_may_have_changed();
        update_configuration_warnings();
        return;
    }
    if (!_prepare_next_world(p_world)) {
        _set_world_now(p_world);
    }
}

void GaussianSplatWorld3D::_set_world_now(const Ref<GaussianSplatWorld> &p_world) {
    if (p_world == world) {
        _take_over_next_world(); // The tree after an edit.
    } else {
        _drop_next_world();
    }
    _assign_world(p_world);
    if (is_inside_tree()) {
        apply_world();
    }
    update_configuration_warnings(); // The new world's format; a cleared world submits nothing that would update them.
}

void GaussianSplatWorld3D::_assign_world(const Ref<GaussianSplatWorld> &p_world) {
    // #862: the director stores a *snapshot* of the resource's payload. The Refs
    // this node hands to submit_world_submission() in _register_shared_renderer()
    // below are copied into the SharedWorld's WorldSubmissionRecord by
    // SubmissionStore::store_submission()
    // (../core/gaussian_splat_scene_director.cpp:828-841), and every consumer --
    // record_has_renderable_payload() at :843-851, the route gate
    // get_submission_residency_hint_for_renderer() at :2811-2827 -- reads that
    // record, never the resource. So a mutation of a resource that is already
    // assigned and already applied is invisible until something re-registers.
    // Tracking `changed` is what makes it visible; the connection lives exactly as
    // long as this resource is the assigned one.
    if (world != p_world) {
        _set_world_resource_changed_connection(world, false);
        hlod_transform_warned = false;
        hlod_uncommitted_warned = false;
        hlod_auto_route_warned_reason = String();
        hlod_route_problem_warned = gs_hlod_world_route_check::Problem::NONE;
    }
    world = p_world;
    _set_world_resource_changed_connection(world, true);
    _regions_may_have_changed();
    bounds_dirty = true;
}

bool GaussianSplatWorld3D::_can_prepare() const {
    // In the editor an assignment is undone, saved and inspected as a whole, and there is no game to stutter.
    return is_inside_tree() && !Engine::get_singleton()->is_editor_hint() && is_visible_in_tree() && world.is_valid() && hlod_world_placed &&
            hlod_submitted_snapshot.is_valid() && !waiting_for_world_slot && renderer.is_valid() && renderer->draws_hlod_world() &&
            gs_hlod_world_placement::transform_supported(get_global_transform());
}

bool GaussianSplatWorld3D::_prepare_next_world(const Ref<GaussianSplatWorld> &p_world) {
    // One without a tree has to be baked before (#1933).
    if (p_world.is_null() || p_world == world || !_can_prepare() || !p_world->has_hlod_tree()) {
        return false;
    }
    // A paged world has nothing to pack: the renderer reads what the views show of it beside the drawn world (#1683).
    const bool paged = !p_world->has_resident_gaussian_data() && p_world->get_hlod_paged_source().is_valid();
    if (!paged && (!p_world->has_resident_gaussian_data() || !p_world->is_hlod_payload_current() ||
                          p_world->get_gaussian_data()->get_animation_state_machine().is_valid())) {
        return false;
    }
    if (!get_global_transform().is_equal_approx(Transform3D()) &&
            gs::settings::get_bool(ProjectSettings::get_singleton(), "rendering/gaussian_splatting/world/strict_identity_transform", false)) {
        return false; // apply_world() refuses it.
    }
    // Refused for its size or its tree: at once and by the submission, as ever.
    Ref<GaussianSplatHlodRuntimeData> header;
    if (paged) {
        String reason;
        if (p_world->capture_hlod_runtime_snapshot(header, reason) != OK) { return false; }
    } else {
        header = gs_hlod_world_preparation::header_of(p_world);
    }
    if (!renderer->would_show_world(header)) {
        return false;
    }
    const NextWorld replaced = next_world;
    const bool waited = replaced.world.is_valid();
    _drop_next_world();
    hlod_rebuild.cancel(); // The drawn world goes: its edits are not shown any more.
    next_world.active = true;
    next_world.drawn_changed = waited && replaced.drawn_changed;
    next_world.drawn_kept = waited ? replaced.drawn_kept : hlod_submitted_snapshot->keep_until_replaced.load();
    // The game may clear or change the world that goes. It is drawn as it was until the next one is there.
    hlod_submitted_snapshot->keep_until_replaced.store(true);
    next_world.world = p_world;
    next_world.metadata = p_world->get_metadata();
    if (paged) { next_world.prepared.snapshot = header; }
    _update_hlod_edit_state();
    return true;
}

bool GaussianSplatWorld3D::_prepare_edited_world(const gs_hlod_resident_auto_tree::Build &p_edit) {
    if (next_world.active || p_edit.snapshot.is_null() || Engine::get_singleton()->is_editor_hint() || !_can_prepare()) {
        return false;
    }
    next_world.active = true;
    next_world.edit = p_edit;
    return true;
}

// Once a frame, before it is drawn.
void GaussianSplatWorld3D::_advance_next_world() {
    using State = GaussianSplatRenderer::IncomingWorldState;
    world_disposal.collect();
    if (!next_world.active) {
        // Shown in the last frame, which took it over. What is left, after a refusal, goes now.
        if (renderer_has_next_world) { _withdraw_next_world(); }
        gs_hlod_world_preparation::Preparation::Result dropped;
        world_preparation.take(dropped);
        _retry_refused_handoff();
        if (!next_world.active) { return; }
    }
    if (!next_world.started) {
        gs_hlod_world_preparation::Preparation::Result dropped;
        world_preparation.take(dropped); // Of a world that was replaced before it was ready.
        gs_hlod_pack::Params params;
        params.relative = true;
        params.quantized = g_quantization_config.per_chunk_quantization;
        params.position_bits = MIN(g_quantization_config.position_bits, GS_QUANTIZED_BITS_MAX);
        params.scale_bits = MIN(g_quantization_config.scale_bits, GS_QUANTIZED_BITS_MAX);
        if (next_world.prepared.snapshot.is_valid()) { // Paged.
            if (next_world.at_once || !_can_prepare()) {
                _show_next_world();
                return;
            }
            std::shared_ptr<gs_hlod_pack::PackedWorld> header = std::make_shared<gs_hlod_pack::PackedWorld>();
            header->data = next_world.prepared.snapshot;
            header->params = params;
            next_world.prepared.packed = header;
            next_world.started = next_world.uploading = renderer_has_next_world = true;
            renderer->set_incoming_world(header);
            return;
        }
        next_world.started = world_preparation.start(next_world.world, next_world.edit.snapshot, params);
        return;
    }
    if (!next_world.uploading) {
        if (!world_preparation.take(next_world.prepared)) { return; }
        if (next_world.prepared.packed && !next_world.at_once && _can_prepare()) {
            next_world.uploading = renderer_has_next_world = true;
            renderer->set_incoming_world(next_world.prepared.packed);
            return;
        }
        _show_next_world(); // Also a refused world: its submission reports it.
        return;
    }
    if (!next_world.at_once && renderer->get_incoming_world_state() == State::LOADING) {
        renderer->request_incoming_world_upload();
    } else {
        _show_next_world();
    }
}

void GaussianSplatWorld3D::_retry_refused_handoff() {
    const HandoffRetry retry = handoff_retry;
    handoff_retry = HandoffRetry();
    if (!retry.refused || world.is_null()) { return; }
    const Ref<GaussianSplatWorld> wanted = world;
    if (renderer.is_valid()) { renderer->set_incoming_world(nullptr); } // Ends the hold too: a plain submission is accepted again.
    if (retry.retries < HANDOFF_RETRIES && retry.drawn.is_valid()) {
        _assign_world(retry.drawn);
        if (_prepare_next_world(wanted)) {
            next_world.handoff_retries = retry.retries + 1;
            next_world.drawn_changed = retry.drawn_changed;
            next_world.drawn_kept = retry.drawn_kept;
            return;
        }
    }
    _set_world_now(wanted);
}

void GaussianSplatWorld3D::_show_next_world() {
    gs_hlod_world_preparation::Disposal::Load old;
    Ref<GaussianSplatWorld> old_tree = hlod_auto_tree_world;
    Ref<GaussianSplatHlodRuntimeData> old_snapshot = hlod_submitted_snapshot;
    old.packed = next_world.prepared.packed;
    const bool edited = next_world.world.is_null();
    old.kept.push_back(world);
    if (!_take_over_next_world()) { return; }
    if (edited) {
        _flush_world_resource_resubmit();
    } else {
        apply_world();
    }
    update_configuration_warnings();
    if (old.packed && old.packed->data->source_world != hlod_auto_tree_world) {
        // The new world too: the node may be cleared before the packed records are freed, and they would be its last owner.
        old.kept.push_back(old.packed->data->source_world);
        old.kept.push_back(old.packed->data->source_data);
    }
    if (old_snapshot.is_valid() && !old_snapshot->is_paged() && old_snapshot != hlod_submitted_snapshot) {
        // A tree of this node's own making is known to nobody else, and neither are its splats.
        if (old_tree.is_valid() && old_snapshot->source_world == old_tree) {
            if (old_tree != hlod_auto_tree_world) { old.data.push_back(old_tree); }
        } else {
            old.kept.push_back(old_snapshot->source_world);
            old.kept.push_back(old_snapshot->source_data);
        }
        old.data.push_back(old_snapshot);
    }
    old_snapshot.unref(); // Not the last one to let go.
    old_tree.unref();
    world_disposal.add(std::move(old));
}

bool GaussianSplatWorld3D::_take_over_next_world() {
    if (!next_world.active) { return false; }
    const NextWorld next = next_world;
    next_world = NextWorld();
    if (!next.uploading) { world_preparation.cancel(); }
    if (next.world.is_valid()) {
        handoff_retry = { false, next.handoff_retries, world, next.drawn_changed, next.drawn_kept };
        _assign_world(next.world);
        hlod_next_snapshot = next.prepared.snapshot;
    } else {
        _accept_hlod_rebuild(next.edit);
    }
    return true;
}

void GaussianSplatWorld3D::_drop_next_world() {
    hlod_next_snapshot.unref();
    handoff_retry = HandoffRetry();
    if (!next_world.active) { return; }
    next_world = NextWorld();
    world_preparation.cancel();
    _withdraw_next_world();
}

void GaussianSplatWorld3D::_withdraw_next_world() {
    if (renderer_has_next_world && renderer.is_valid()) { renderer->set_incoming_world(nullptr); }
    renderer_has_next_world = false;
}

void GaussianSplatWorld3D::_set_world_resource_changed_connection(const Ref<GaussianSplatWorld> &p_world, bool p_connect) {
    if (p_world.is_null()) {
        return;
    }
    // Resource::connect_changed / disconnect_changed rather than a bare
    // connect("changed", ...): they are idempotent, and they route the call
    // through ResourceLoader when a threaded load is in progress on a worker
    // thread (core/io/resource.cpp:199-219), which is exactly the load-order case
    // a GaussianSplatWorld deserialized off the main thread hits.
    const Callable changed_callable = callable_mp(this, &GaussianSplatWorld3D::_on_world_resource_changed);
    if (p_connect) {
        p_world->connect_changed(changed_callable);
    } else {
        p_world->disconnect_changed(changed_callable);
    }
}

void GaussianSplatWorld3D::_on_world_resource_changed() {
#ifdef TOOLS_ENABLED
    // Object::set() marks a resource as edited, a call of set_metadata() or bake_hlod() does not. For an imported world the
    // mark is what tells the user at the next scene save that the change cannot be saved (io/gaussian_import_source_guard.h).
    // Only here, on the signal itself: _check_hlod_auto_tree_source() asks for the same resubmit every frame it needs one.
    // Whoever emits `changed` without a change of the user takes the mark back: the editor plugin after a reload, and
    // _register_shared_renderer() after it loaded a paged world into memory.
    if (Engine::get_singleton()->is_editor_hint() && world.is_valid() && gs_import_source_guard::is_import_source(world->get_path())) {
        world->set_edited(true);
    }
#endif
    _queue_world_resource_resubmit();
}

void GaussianSplatWorld3D::_queue_world_resource_resubmit() {
    // DEFERRED AND COALESCED, deliberately. Three reasons, in order of weight:
    //
    // 1. Consecutive content writes in one frame (e.g. set_gaussian_data() then
    //    set_bounds()) each emit `changed`. set_gaussian_data() itself emits once
    //    since #1280 (it assigns the payload and its metadata under
    //    render_input_mutex). A synchronous handler would run the whole
    //    registration once per write, and the first run would read the resource
    //    midway through the caller's sequence of writes.
    // 2. submit_world_submission()'s phase 2 is a blocking render-thread dispatch
    //    (../core/gaussian_splat_scene_director.cpp:2425-2430). Running it inline
    //    from inside a property setter puts a render-thread round trip at an
    //    arbitrary point in the writer's code, once per emission.
    // 3. `changed` can arrive off the main thread. Resource::emit_changed()
    //    (core/io/resource.cpp:44-51) hands the emission to
    //    ResourceLoader::resource_changed_emit() while a threaded load is running
    //    on a worker thread, and that calls the connected callable SYNCHRONOUSLY
    //    on the loader thread (core/io/resource_loader.cpp:965-974).
    //
    // MessageQueue::get_main_singleton(), NOT Callable::call_deferred(). The
    // latter posts to MessageQueue::get_singleton(), which is a `thread_local`
    // override (core/object/message_queue.h:161-166) that
    // ResourceLoader::_run_load_task installs for a loader thread and flushes on
    // THAT thread before the load returns (core/io/resource_loader.cpp:380-398).
    // Deferring through it would therefore run the whole registration -- and its
    // blocking render-thread dispatch -- on a loader thread. Posting to the main
    // queue explicitly is what actually makes point 3 true.
    //
    // WHICH EMISSIONS RESUBMIT: all of them, because filtering buys nothing here.
    // Six of the resource's seven emitters -- set_gaussian_data (:120), set_bounds
    // (:129), set_metadata (:135), set_static_chunks (:141),
    // set_chunk_payload_source (:158) and clear() (:321, once, after it has reset
    // all five fields; #1002) -- write a field that store_submission()
    // copies into the record (gaussian_data/payload_source/static_chunks/bounds/
    // metadata, ../core/gaussian_splat_scene_director.cpp:831-835). The seventh,
    // set_payload_metadata(), writes only the resource's scalar metadata
    // mirrors; it can now fire on its own (set_gaussian_data() no longer calls
    // it), so a redundant resubmit is possible. With the coalescing
    // below, the redundant emission costs one latch test.
    //
    // KNOWN GAP, not covered by this: get_metadata() hands script the resource's
    // own Dictionary, so mutating it in place emits nothing and the director keeps
    // the previous metadata until something else re-registers.
    // Detached resource inspection can run without scene services. Do not arm
    // the coalescing latch when there is no queue to clear it later. A later
    // apply_world() captures the resource's current metadata. This callback can
    // run on a loader thread, so leave scene-tree inspection to the flush.
    CallQueue *queue = MessageQueue::get_main_singleton();
    if (!queue) {
        return;
    }
    if (world_resource_resubmit_pending.exchange(true)) {
        return;
    }
    queue->push_callable(
            callable_mp(this, &GaussianSplatWorld3D::_flush_world_resource_resubmit));
}

void GaussianSplatWorld3D::_flush_world_resource_resubmit() {
    // Cleared first so a `changed` emitted by anything below re-arms rather than
    // being swallowed. MessageQueue::flush() skips a queued call whose target has
    // been freed (core/object/message_queue.cpp:260-270), so a node deleted with a
    // resubmit in flight is not a hazard.
    world_resource_resubmit_pending.store(false);
    if (next_world.world.is_valid()) {
        next_world.drawn_changed = true; // The drawn world goes. set_world() submits it if it stays after all.
        return;
    }

    // Only touch this node's cached bounds and render instance when a resubmit
    // actually happened. A node that was never applied (auto_apply_on_ready =
    // false), was explicitly cleared, or is out of the tree must be left exactly
    // as it is: this handler reacts to content changes on behalf of a live
    // submission, it is not an implicit apply_world().
    if (!_resubmit_world_submission_if_registered()) {
        return;
    }
#ifdef TESTS_ENABLED
    // Past the guard deliberately: this counts resubmits, not flushes. See the
    // member's declaration.
    world_resource_resubmit_run_count++;
#endif

    // The payload moved, so the cached AABB derived from it
    // (world->get_bounds(), else the GaussianData's own AABB) is stale. Without
    // this the render instance keeps the AABB it was given at apply time -- for
    // the empty-then-filled case that is a zero AABB, which clears the custom
    // AABB and leaves the instance culled even though the director now has the
    // payload. Same tail as _apply_world_internal() below.
    bounds_dirty = true;
    _update_bounds();
    _update_render_instance();
}

void GaussianSplatWorld3D::set_auto_apply_on_ready(bool p_enabled) {
    auto_apply_on_ready = p_enabled;
}

void GaussianSplatWorld3D::set_cast_shadow(bool p_enabled) {
    cast_shadow = p_enabled;
    _update_render_instance();
    // Godot's per-instance caster list cannot tell the world from its node instances (one shared renderer), so the HLOD
    // shadow casters read the world's own flag from its submission. Updated in place: no resubmission, no rebuild.
    if (GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton()) {
        director->set_world_submission_casts_shadow(get_instance_id(), p_enabled);
    }
}

void GaussianSplatWorld3D::set_lod_enabled(bool p_enabled) {
    lod_enabled = p_enabled;
    _resubmit_world_submission_if_registered();
}

void GaussianSplatWorld3D::set_wind_mode(WindMode p_mode) {
    ERR_FAIL_COND(p_mode < WIND_MODE_AUTO || p_mode > WIND_MODE_OFF);
    if (wind_mode == p_mode) { return; }
    wind_mode = p_mode;
    _settings_changed();
}

void GaussianSplatWorld3D::set_wind_intensity(float p_intensity) {
    const float intensity = MAX(0.0f, p_intensity);
    if (Math::is_equal_approx(wind_intensity, intensity)) { return; }
    wind_intensity = intensity;
    _settings_changed();
}

void GaussianSplatWorld3D::set_effectors_enabled(bool p_enabled) {
    if (effectors_enabled == p_enabled) { return; }
    effectors_enabled = p_enabled;
    _settings_changed();
}

void GaussianSplatWorld3D::set_lod_bias(float p_bias) {
    lod_bias = CLAMP(p_bias, gs::GS_LOD_BIAS_MIN, gs::GS_LOD_BIAS_MAX);
    _settings_changed();
}

void GaussianSplatWorld3D::set_max_render_distance(float p_distance) {
    max_render_distance = MAX(0.0f, p_distance);
    _settings_changed();
}

void GaussianSplatWorld3D::set_max_splat_count(int p_count) {
    max_splat_count = MAX(gs::GS_MIN_MAX_SPLAT_COUNT, p_count);
    _resubmit_world_submission_if_registered();
}

void GaussianSplatWorld3D::set_use_frustum_culling(bool p_enabled) {
    use_frustum_culling = p_enabled;
    _settings_changed();
}

void GaussianSplatWorld3D::set_async_upload_enabled(bool p_enabled) {
    async_upload_enabled = p_enabled;
    _settings_changed();
}

void GaussianSplatWorld3D::set_opacity(float p_opacity) {
    opacity = CLAMP(p_opacity, 0.0f, 8.0f);
    _settings_changed();
}

void GaussianSplatWorld3D::set_color_grading(const Ref<ColorGradingResource> &p_grading) {
    if (color_grading == p_grading) {
        return;
    }
    const Callable callback = callable_mp(this, &GaussianSplatWorld3D::_on_color_grading_changed);
    if (color_grading.is_valid()) {
        color_grading->disconnect(SNAME("changed"), callback);
    }
    color_grading = p_grading;
    if (color_grading.is_valid()) {
        color_grading->connect(SNAME("changed"), callback);
    }
    _on_color_grading_changed();
}

void GaussianSplatWorld3D::_on_color_grading_changed() {
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (is_inside_tree() && director && director->update_world_submission_color_grading(get_instance_id(), color_grading)) {
        RenderingServerDefault::redraw_request();
    }
}

void GaussianSplatWorld3D::apply_world() {
    _take_over_next_world();
    // Applying the world again is what bakes the automatic in-core tree again after a refusal (one-route PR-6).
    low_pass_world_answer = gs_low_pass::WorldAnswer(); // Decided again as well (#1737).
    // A candidate still current for its source is kept (a reparent re-applies without a second bake).
    if (hlod_auto_tree_refusal != gs_hlod_resident_auto_tree::Refusal::NONE) {
        hlod_auto_tree_key = gs_hlod_resident_auto_tree::SourceKey();
        hlod_auto_tree_refusal = gs_hlod_resident_auto_tree::Refusal::NONE;
    }
    hlod_rebuild_refused = gs_hlod_resident_auto_tree::SourceKey();
    _ensure_renderer();
    _apply_world_internal();
}

void GaussianSplatWorld3D::clear_world() {
    _take_over_next_world();
    hlod_next_snapshot.unref();
    _unregister_shared_renderer();
    // Explicit user intent to deactivate: unlike EXIT_TREE's teardown (which
    // must be transparently restored on tree re-entry, see #517), this is a
    // deliberate "stop showing a world" call and must NOT be auto-resumed on
    // the next NOTIFICATION_ENTER_TREE.
    was_world_submission_active = false;
    if (waiting_for_world_slot) {
        waiting_for_world_slot = false;
        update_configuration_warnings();
    }
    // One-route PR-6: the auto-tree candidate (a whole baked copy of the payload) is not kept for a world no longer shown.
    _forget_hlod_auto_tree();
    hlod_auto_tree_key = gs_hlod_resident_auto_tree::SourceKey();
    hlod_auto_tree_refusal = gs_hlod_resident_auto_tree::Refusal::NONE;
    hlod_submitted_snapshot.unref();
    hlod_edited_snapshot.unref();
    local_aabb = AABB();
    world_aabb = AABB();
    bounds_dirty = false;
    _update_render_instance();
}

Ref<GaussianSplatWorld> GaussianSplatWorld3D::create_transformed_world(const Ref<GaussianSplatWorld> &p_world, const Transform3D &p_transform, const String &p_path, bool p_load) {
    const auto refuse = [&](const String &p_reason) {
        ERR_PRINT(vformat("[GaussianSplatWorld3D] The transform could not be baked into '%s': %s.",
                p_world.is_valid() ? p_world->get_path() : String(), p_reason));
        return Ref<GaussianSplatWorld>();
    };
    if (!p_path.is_empty()) {
        if (p_path.get_extension().to_lower() != "gsplatworld") {
            return refuse(vformat("'%s' is not a .gsplatworld path", p_path));
        }
        // Not only the same path: an imported or paged world reads its splats from a file while this writes.
        if (FileAccess::exists(p_path)) {
            return refuse(vformat("'%s' exists already; choose a new file, the original world is kept", p_path));
        }
    }
    String reason;
    Ref<GaussianSplatWorld> baked;
    const uint64_t budget = gs::settings::get_hlod_paged_materialize_ram_budget_bytes(ProjectSettings::get_singleton());
    const bool memory_first = p_path.is_empty() || gs_world_transform_bake::bakes_in_memory(p_world, budget);
    // With a file there are two ways, and one may work where the other does not: in memory no splat may be non-finite, and the
    // disk may lack the room for the temporary files.
    bool try_other_way = false;
    const auto bake = [&](bool p_in_memory, String &r_reason) {
        if (!p_in_memory) {
            return gs_world_transform_bake::bake_to_file(p_world, p_transform, p_path, r_reason, &try_other_way);
        }
        const Ref<GaussianSplatWorld> world_in_memory = gs_world_transform_bake::bake(p_world, p_transform, budget, r_reason, &try_other_way);
        return world_in_memory.is_null() || p_path.is_empty() || gs_world_transform_bake::save_new_file(world_in_memory, p_path, r_reason)
                ? world_in_memory
                : Ref<GaussianSplatWorld>();
    };
    baked = bake(memory_first, reason);
    if (baked.is_null() && try_other_way && !p_path.is_empty()) {
        print_line(vformat("[GaussianSplatWorld3D] The transform could not be baked %s: %s. Trying it %s, which takes its own time.",
                memory_first ? "in memory" : "on the disk", reason, memory_first ? "on the disk" : "in memory"));
        String other_reason;
        baked = bake(!memory_first, other_reason);
        reason = vformat("%s: %s; %s: %s", memory_first ? "in memory" : "on the disk", reason, memory_first ? "on the disk" : "in memory", other_reason);
    }
    if (baked.is_null()) {
        return refuse(reason);
    }
    if (p_path.is_empty()) {
        return baked;
    }
    if (!p_load) {
        return baked;
    }
    baked = ResourceLoader::load(p_path, "GaussianSplatWorld", ResourceFormatLoader::CACHE_MODE_REPLACE);
    return baked.is_valid() ? baked : refuse(vformat("'%s' was written but does not load", p_path));
}

Error GaussianSplatWorld3D::bake_transform(const String &p_path) {
    ERR_FAIL_COND_V_MSG(world.is_null(), ERR_UNCONFIGURED, "GaussianSplatWorld3D.bake_transform(): the node has no world.");
    const bool in_tree = is_inside_tree();
    const Transform3D transform = in_tree ? get_global_transform() : get_transform();
    const Ref<GaussianSplatWorld> baked = create_transformed_world(get_world(), transform, p_path);
    if (baked.is_null()) {
        return FAILED;
    }
    // The children stay where they are, island nodes included.
    LocalVector<Node3D *> children;
    LocalVector<Transform3D> placements;
    for (int i = 0; i < get_child_count(); ++i) {
        Node3D *child = Object::cast_to<Node3D>(get_child(i));
        if (child && !child->is_set_as_top_level()) {
            children.push_back(child);
            placements.push_back(transform * child->get_transform());
        }
    }
    if (in_tree) {
        set_global_transform(Transform3D());
    } else {
        set_transform(Transform3D());
    }
    for (uint32_t i = 0; i < children.size(); ++i) {
        children[i]->set_transform(placements[i]);
    }
    // The jump is no motion: with physics interpolation the node would otherwise glide from its old transform to the identity,
    // and the baked splats with it.
    if (in_tree) {
        reset_physics_interpolation();
    }
    // After the transform, so the new world is submitted once and in its place.
    _set_world_now(baked); // The old world would be in the wrong place while the new one is prepared.
    return OK;
}

void GaussianSplatWorld3D::_ensure_renderer() {
    if (renderer.is_valid() && is_inside_world() && get_world_3d()->get_scenario() != renderer_scenario) {
        // Moved to another World3D, which has a renderer of its own. The old one would draw the old World3D's world here.
        _release_gaussian_base(); // It holds the renderer, too.
        renderer.unref();
        if (GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton()) {
            director->try_prune_world_if_unused(renderer_scenario);
        }
    }
    _ensure_gaussian_base();

    // Cache the scenario for PREDELETE. get_world_3d() typically returns null
    // by the time PREDELETE fires (the node has left its world ancestor), so
    // we record the scenario at the first opportunity we have a valid one.
    // See last_known_scenario in the header for rationale.
    Ref<World3D> resolved_world = get_world_3d();
    if (resolved_world.is_valid()) {
        last_known_scenario = resolved_world->get_scenario();
    }

    if (!renderer.is_valid()) {
        GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
        if (director) {
            renderer = director->get_shared_renderer(resolved_world.ptr());
            renderer_scenario = last_known_scenario;
        }
    }

    _sync_gaussian_storage();
}

Dictionary GaussianSplatWorld3D::_build_desired_renderer_overrides() const {
    Dictionary overrides;
    overrides[StringName("lod_enabled")] = lod_enabled;
    overrides[StringName("lod_bias")] = lod_bias;
    overrides[StringName("lod_max_distance")] = max_render_distance;
    overrides[StringName("max_splats")] = int64_t(max_splat_count);
    overrides[StringName("frustum_culling")] = use_frustum_culling;
    overrides[StringName("async_upload_enabled")] = async_upload_enabled;
    overrides[StringName("opacity_multiplier")] = (double)opacity;

    ProjectSettings *ps = ProjectSettings::get_singleton();
    if (!ps) {
        return overrides;
    }

    const String tier_preset = ps->get_setting("rendering/gaussian_splatting/quality/tier_preset", "custom");
    const bool apply_tier_budgets = ps->get_setting("rendering/gaussian_splatting/quality/tier_apply_streaming_budgets", true);
    if (!apply_tier_budgets) {
        return overrides;
    }

    QualityTierConfig tier_config;
    if (!get_quality_tier_config(tier_preset, tier_config)) {
        return overrides;
    }

    const int desired_max_splats = max_splat_count > 0 ? max_splat_count : int(tier_config.max_splats);
    overrides[StringName("max_splats")] = int64_t(MAX(gs::GS_MIN_MAX_SPLAT_COUNT, MIN(int(tier_config.max_splats), desired_max_splats)));

    return overrides;
}

// The world stays installed (#1817). Submitting it again would build a new snapshot, and the renderer would take that for another
// world: it releases and uploads everything, and the shadow is missing until that is done.
void GaussianSplatWorld3D::_settings_changed() {
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!is_inside_tree() || world.is_null() || !director) { return; }
    GaussianSplatSceneDirector::WorldSettings settings;
    settings.renderer_overrides = _build_desired_renderer_overrides();
    settings.hlod_tau_px = hlod_tau_px;
    settings.wind_intensity = wind_intensity;
    settings.wind_mode = _world_row_wind_mode(wind_mode);
    settings.scene_effectors_enabled = effectors_enabled;
    const bool asked = bool(settings.renderer_overrides["lod_enabled"]) == asked_lod_enabled &&
            int64_t(settings.renderer_overrides["max_splats"]) == asked_max_splats;
    if (asked && director->update_world_submission_settings(get_instance_id(), settings)) {
        RenderingServerDefault::redraw_request(); // Not a RenderingServer command: the editor would not draw the change.
    } else {
        _resubmit_world_submission_if_registered();
    }
}

bool GaussianSplatWorld3D::_resubmit_world_submission_if_registered() {
    if (!is_inside_tree() || world.is_null()) {
        return false;
    }

    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!director) {
        return false;
    }

    // Keyed on THIS node's instance id, so a resource shared by several world
    // nodes fans `changed` out to all of them and each one re-registers only its
    // own submission. A peer that lost scenario arbitration holds no record and
    // stops here: it reads the resource again when it is its turn (_on_world_slot_free()). The owner's re-registration goes straight through
    // submit_world_submission() as a same-owner overwrite
    // (../core/gaussian_splat_scene_director.cpp:2391-2401) -- never a
    // release-then-resubmit, so the scenario slot is not surrendered for a peer
    // to take.
    GaussianSplatSceneDirector::WorldSubmission active_submission;
    if (!director->get_world_submission(get_instance_id(), &active_submission)) {
        return false;
    }

    _take_over_next_world();
    _register_shared_renderer();
    return true;
}

void GaussianSplatWorld3D::_apply_world_internal() {
    const bool log_enabled = _is_world_debug_enabled();
    if (log_enabled) {
        GS_LOG_RENDERER_DEBUG("[GSWORLD-DBG] _apply_world_internal ENTER");
    }
    if (world.is_null()) {
        clear_world();
        return;
    }

    // GaussianSplatWorld assets are authored in world space, so any non-identity
    // transform on this node silently misplaces splats. The default policy is a
    // one-shot warning (compat). Setting
    // `rendering/gaussian_splatting/world/strict_identity_transform` to true
    // promotes the check to a hard-fail and skips registration entirely.
    const bool has_non_identity_transform =
            !get_global_transform().is_equal_approx(Transform3D());
    if (has_non_identity_transform) {
        const bool strict_identity = gs::settings::get_bool(
                ProjectSettings::get_singleton(),
                "rendering/gaussian_splatting/world/strict_identity_transform",
                false);
        if (strict_identity) {
            ERR_PRINT("GaussianSplatWorld3D: non-identity transform rejected under "
                      "'rendering/gaussian_splatting/world/strict_identity_transform'. "
                      "World assets are authored in world space; apply the transform "
                      "to the world resource instead. Skipping submission.");
            clear_world();
            return;
        }
    }

    if (log_enabled) {
        GS_LOG_RENDERER_DEBUG("[GSWORLD-DBG] _apply_world_internal: calling _register_shared_renderer");
    }
	_register_shared_renderer();
	if (log_enabled) {
		GS_LOG_RENDERER_DEBUG("[GSWORLD-DBG] _apply_world_internal: _register_shared_renderer done");
	}
	// clear_world() resets bounds_dirty=false; force a fresh bounds rebuild when
	// re-applying world data so the render instance AABB is restored correctly.
	bounds_dirty = true;
	_update_bounds();
	if (log_enabled) {
		GS_LOG_RENDERER_DEBUG("[GSWORLD-DBG] _apply_world_internal: _update_bounds done, calling _update_render_instance");
	}
    _update_render_instance();
    if (log_enabled) {
        GS_LOG_RENDERER_DEBUG("[GSWORLD-DBG] _apply_world_internal: _update_render_instance done");
    }

    if (!warned_non_identity_transform && has_non_identity_transform && !hlod_world_placed && !hlod_transform_warned) {
        warned_non_identity_transform = true;
        GS_LOG_WARN_DEFAULT("GaussianSplatWorld3D: non-identity transform detected. Only the HLOD route places a world by its node "
                            "transform (rigid, positive uniform scale); this world is not on it (render stat hlod_reason), so its "
                            "splats draw at their authored world-space positions.");
    }
}

bool GaussianSplatWorld3D::_hlod_auto_tree_wanted(bool p_rigid_transform) const {
#ifdef TESTS_ENABLED
    // One-route PR-6 base-behaviour switch (red proof): without the auto tree a resident world without a tree submits
    // exactly as on the base (no snapshot, no reason), so the C2b gates must turn red.
    if (OS::get_singleton()->get_environment("GODOTGS_TEST_RESIDENT_AUTO_TREE_OFF") == "1") {
        return false;
    }
#endif
    // Only where the automatic route would take the world once it has a tree: no bake for a transform the route cannot place.
    return world.is_valid() && p_rigid_transform && gs_hlod_resident_auto_tree::applies(**world);
}

void GaussianSplatWorld3D::_forget_hlod_auto_tree() {
    hlod_auto_tree_world.unref();
    hlod_rebuild_snapshot.unref();
    hlod_rebuild.cancel(); // Its result would be for a tree that is not drawn any more.
    hlod_rebuild_refused = gs_hlod_resident_auto_tree::SourceKey();
}

void GaussianSplatWorld3D::_refuse_hlod_auto_tree(gs_hlod_resident_auto_tree::Refusal p_refusal, const String &p_detail) {
    _forget_hlod_auto_tree();
    hlod_auto_tree_refusal = p_refusal;
    ++gs_hlod_resident_auto_tree::refusals(); // The counted refusal (render stat hlod_auto_tree_refusals_total).
    const String key = gs_hlod_resident_auto_tree::refusal_reason(p_refusal);
    if (hlod_auto_tree_warned != key) {
        hlod_auto_tree_warned = key;
        WARN_PRINT(vformat("[GaussianSplatWorld3D] '%s' has no HLOD tree, and its automatic in-core tree was refused (%s: %s). It "
                           "draws on the route it has without a tree (render stat hlod_reason). Bake the tree offline "
                           "(GaussianSplatWorld.bake_hlod()) to take the HLOD route.",
                String(get_path()), key, p_detail));
    }
}

Ref<GaussianSplatWorld> GaussianSplatWorld3D::_resolve_hlod_auto_tree(gs_hlod_resident_auto_tree::Refusal &r_refusal) {
    using gs_hlod_resident_auto_tree::Refusal;
    const gs_hlod_resident_auto_tree::SourceKey key = gs_hlod_resident_auto_tree::source_key(**world);
    const bool same_payload = key.data.is_valid() && hlod_auto_tree_key.world == key.world && hlod_auto_tree_key.data == key.data;
    if (same_payload && hlod_auto_tree_world.is_valid() && world->get_gaussian_data()->get_animation_state_machine().is_null()) {
        // Also when the splats were edited in place since: _check_hlod_auto_tree_source() has a worker bake the edited state,
        // and until that is complete the world before the edit is drawn. An animation is refused by the bake below.
        r_refusal = Refusal::NONE;
        return hlod_auto_tree_world;
    }
    if (key == hlod_auto_tree_key && hlod_auto_tree_refusal != Refusal::NONE) {
        r_refusal = hlod_auto_tree_refusal; // Refused for this source already: no second bake, no second count.
        return world;
    }
    // A new source (or the first submission): bake it.
    _forget_hlod_auto_tree();
    hlod_auto_tree_key = key;
    hlod_auto_tree_refusal = Refusal::NONE;
    const gs_hlod_resident_auto_tree::Build build = gs_hlod_resident_auto_tree::build(world, gs_hlod_resident_auto_tree::effective_budget(),
            gs_hlod_resident_auto_tree::effective_options());
    if (build.world.is_null()) {
        _refuse_hlod_auto_tree(build.refusal, build.detail);
        r_refusal = build.refusal;
        return world;
    }
    hlod_auto_tree_world = build.world;
    hlod_auto_tree_warned = String();
    ++gs_hlod_resident_auto_tree::builds();
    gs_hlod_resident_auto_tree::last_build_usec().store(build.wall_usec, std::memory_order_relaxed);
    print_verbose(vformat("[GaussianSplatWorld3D] '%s': automatic in-core HLOD tree baked in %d ms (%d splats, reservation %d MiB, "
                          "%d centres snapped, max %f ulp).",
            String(get_path()), int64_t(build.wall_usec / 1000u), int64_t(world->get_gaussian_data()->get_count()),
            int64_t(build.reserved_bytes >> 20), int64_t(build.snapped_splats), build.max_snap_ulps));
    r_refusal = Refusal::NONE;
    return hlod_auto_tree_world;
}

void GaussianSplatWorld3D::_check_hlod_auto_tree_source() {
    // One-route PR-6: the candidate shows the payload it was baked from. An animation, a replaced payload or a tree baked into
    // the source resubmits (deferred and coalesced like a `changed` emission), which leaves or rebuilds the candidate. An
    // in-place edit of the splats (a new content revision) starts a bake on a worker instead. This runs once a frame, so all
    // edits of a frame, and all that come while a bake runs, are in one bake.
    if (next_world.active && next_world.world.is_valid()) {
        return; // The drawn world goes.
    }
    _take_hlod_rebuild();
    if (hlod_auto_tree_world.is_null() || world.is_null()) {
        return;
    }
    const Ref<GaussianData> data = world->get_gaussian_data();
    const gs_hlod_resident_auto_tree::SourceKey key = gs_hlod_resident_auto_tree::source_key(**world);
    if (data.is_null() || data->get_animation_state_machine().is_valid() || !gs_hlod_resident_auto_tree::applies(**world) ||
            key.world != hlod_auto_tree_key.world || key.data != hlod_auto_tree_key.data) {
        _queue_world_resource_resubmit();
    } else if (key != (next_world.active ? next_world.edit.key : hlod_auto_tree_key) && key != hlod_rebuild_refused && !hlod_rebuild.is_running()) {
        hlod_rebuild.start(world, gs_hlod_resident_auto_tree::effective_background_budget(), gs_hlod_resident_auto_tree::effective_options());
    }
}

void GaussianSplatWorld3D::_take_hlod_rebuild() {
    gs_hlod_resident_auto_tree::Build build;
    if (next_world.active) {
        return; // One after the other: the state before is shown first.
    }
    if (!hlod_rebuild.take(build) || build.cancelled || hlod_auto_tree_world.is_null() ||
            build.key.world != hlod_auto_tree_key.world || build.key.data != hlod_auto_tree_key.data) {
        return;
    }
    if (build.world.is_null()) {
        hlod_rebuild_refused = build.key;
        ++gs_hlod_resident_auto_tree::refusals(); // The counted refusal (render stat hlod_auto_tree_refusals_total).
        WARN_PRINT(vformat("[GaussianSplatWorld3D] '%s': the splats were edited, and baking a new HLOD tree for them was refused (%s: %s). "
                           "The world is drawn as it was before the edit (render stat hlod_outdated_worlds) until the next edit or "
                           "apply_world() tries it again.",
                String(get_path()), gs_hlod_resident_auto_tree::refusal_reason(build.refusal), build.detail));
        return;
    }
    // Newer than what is drawn, even if the splats changed again meanwhile: then the next bake follows, and under steady edits
    // the picture lags behind them but never stands still.
    if (!_prepare_edited_world(build)) {
        _accept_hlod_rebuild(build);
        _queue_world_resource_resubmit();
    }
}

void GaussianSplatWorld3D::_accept_hlod_rebuild(const gs_hlod_resident_auto_tree::Build &build) {
    hlod_auto_tree_world = build.world;
    hlod_auto_tree_key = build.key;
    hlod_auto_tree_warned = String();
    hlod_rebuild_snapshot = build.snapshot;
    ++gs_hlod_resident_auto_tree::builds();
    ++gs_hlod_resident_auto_tree::background_builds();
    gs_hlod_resident_auto_tree::last_build_usec().store(build.wall_usec, std::memory_order_relaxed);
    print_verbose(vformat("[GaussianSplatWorld3D] '%s': HLOD tree after an edit baked on a worker in %d ms.", String(get_path()),
            int64_t(build.wall_usec / 1000u)));
}

void GaussianSplatWorld3D::_set_hlod_submitted_snapshot(const Ref<GaussianSplatHlodRuntimeData> &p_snapshot) {
    // Off the route a baked world in memory keeps its last snapshot, edited or not: once it is edited, its tree cannot be captured
    // any more, and without the snapshot the world could not come back before bake_hlod().
    if (p_snapshot.is_valid()) {
        hlod_edited_snapshot.unref();
    } else if (hlod_submitted_snapshot.is_valid() && !hlod_submitted_snapshot->is_paged() && world.is_valid() && world->has_hlod_tree() &&
            world->has_resident_gaussian_data() && hlod_submitted_snapshot->source_world == world) {
        hlod_edited_snapshot = hlod_submitted_snapshot;
    } else if (hlod_edited_snapshot.is_valid() && hlod_edited_snapshot->source_world != world) {
        hlod_edited_snapshot.unref();
    }
    hlod_submitted_snapshot = p_snapshot;
}

GaussianSplatWorld3D::EditStatus GaussianSplatWorld3D::get_edit_status() const {
    return next_world.world.is_valid() || handoff_retry.refused ? EDIT_STATUS_UPDATING : _get_drawn_edit_status();
}

GaussianSplatWorld3D::EditStatus GaussianSplatWorld3D::_get_drawn_edit_status() const {
    const Ref<GaussianData> data = hlod_world_placed && world.is_valid() ? world->get_gaussian_data() : Ref<GaussianData>();
    if (data.is_null()) {
        return EDIT_STATUS_NOT_TRACKED;
    }
    const gs_hlod_resident_auto_tree::SourceKey key = gs_hlod_resident_auto_tree::source_key(**world);
    const auto submitted_status = [&](bool p_submitted) {
        if (p_submitted) {
            return EDIT_STATUS_SHOWN; // Also if a later submission of the same splats was refused, for example with another setting.
        }
        return key == hlod_submission_refused && hlod_submission_refused_frames >= SUBMISSION_RETRY_FRAMES ? EDIT_STATUS_FAILED : EDIT_STATUS_UPDATING;
    };
    if (hlod_auto_tree_world.is_null()) {
        if (!world->has_hlod_tree()) {
            return EDIT_STATUS_NOT_TRACKED;
        }
        if (!world->is_hlod_payload_current()) {
            return EDIT_STATUS_NEEDS_BAKE;
        }
        // Directly after bake_hlod() the renderer still has the tree from before.
        const bool submitted = hlod_submitted_snapshot.is_valid() && hlod_submitted_snapshot->source_data == data &&
                hlod_submitted_snapshot->source_revision == data->get_content_revision();
        return submitted_status(submitted);
    }
    if (key == hlod_rebuild_refused) {
        return EDIT_STATUS_FAILED;
    }
    const bool submitted = hlod_submitted_snapshot.is_valid() && hlod_submitted_snapshot->source_world == hlod_auto_tree_world;
    return key == hlod_auto_tree_key ? submitted_status(submitted) : EDIT_STATUS_UPDATING;
}

void GaussianSplatWorld3D::_update_hlod_edit_state() {
    // Once a frame and after every submission: an edit of the splats sends no signal.
    namespace edits = gs_hlod_runtime_edit_state;
    const Ref<GaussianData> data = hlod_world_placed && world.is_valid() ? world->get_gaussian_data() : Ref<GaussianData>();
    const bool uncommitted = data.is_valid() && data->has_modifications();
    edits::uncommitted.set(hlod_uncommitted_counted, uncommitted);
    if (uncommitted && !hlod_uncommitted_warned) {
        hlod_uncommitted_warned = true; // Once per world: a brush may start and end such edits many times a second.
        WARN_PRINT(vformat("[GaussianSplatWorld3D] '%s': the splats have edits that are not committed (set_runtime_*, "
                           "apply_brush_stroke()). They are not drawn (render stat hlod_uncommitted_edit_worlds) until "
                           "GaussianData.commit_runtime_changes().",
                String(get_path())));
    }
    const bool own_tree = data.is_valid() && hlod_auto_tree_world.is_null() && world->has_hlod_tree();
    const bool baked = own_tree && !world->is_hlod_payload_current();
    const bool outdated = baked || (own_tree && _get_drawn_edit_status() != EDIT_STATUS_SHOWN) ||
            (data.is_valid() && hlod_auto_tree_world.is_valid() && (gs_hlod_resident_auto_tree::source_key(**world) != hlod_auto_tree_key ||
                    hlod_submitted_snapshot.is_null() || hlod_submitted_snapshot->source_world != hlod_auto_tree_world));
    if (outdated && !hlod_outdated_counted) {
        hlod_outdated_since_usec = OS::get_singleton()->get_ticks_usec();
        if (baked) {
            WARN_PRINT(vformat("[GaussianSplatWorld3D] '%s': the splats were edited after the HLOD tree of the world was baked. The "
                               "world is drawn as it was before the edit (render stat hlod_outdated_worlds) until "
                               "GaussianSplatWorld.bake_hlod() bakes a new tree.",
                    String(get_path())));
        }
    } else if (!outdated && hlod_outdated_counted && data.is_valid()) {
        edits::last_outdated_usec.store(OS::get_singleton()->get_ticks_usec() - hlod_outdated_since_usec, std::memory_order_relaxed);
    }
    edits::outdated.set(hlod_outdated_counted, outdated);
    const int status = get_edit_status();
    if (status != hlod_edit_status) {
        hlod_edit_status = status;
        // Deferred: this runs right before a frame is drawn, and a script may free the node or show another world.
        call_deferred(SNAME("emit_signal"), SNAME("edit_status_changed"), status);
    }
}

void GaussianSplatWorld3D::_on_frame_pre_draw() {
    if (drawn_pose.outdated()) { _push_drawn_transform(get_global_transform()); }
    if (hlod_submission_refused_frames < SUBMISSION_RETRY_FRAMES && ++hlod_submission_refused_frames == SUBMISSION_RETRY_FRAMES &&
            hlod_edit_status == EDIT_STATUS_UPDATING && get_edit_status() == EDIT_STATUS_FAILED) {
        WARN_PRINT(vformat("[GaussianSplatWorld3D] '%s': the renderer refused the world with its new HLOD tree%s. The world is drawn as it was "
                           "before the edit until the next edit, bake or apply_world() tries it again.",
                String(get_path()), hlod_submission_refused_reason.is_empty() ? String() : vformat(" (%s)", hlod_submission_refused_reason)));
    }
    _advance_next_world();
    _check_hlod_auto_tree_source();
    _update_hlod_edit_state();
    _update_deformation_visibility_margin();
}

// Everything is read again now: the world resource, the visibility and the transform may have changed during the wait.
void GaussianSplatWorld3D::_on_world_slot_free() {
    const GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    // Drawn already: the renderer was busy when it submitted something new.
    if (is_inside_tree() && (waiting_for_world_slot || (director && director->get_world_submission(get_instance_id())))) { _apply_world_internal(); }
}

// It was hidden and made way for a visible world.
void GaussianSplatWorld3D::_on_world_slot_lost() {
    const GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!director || !director->is_world_waiting(get_instance_id())) { return; }
    _take_over_next_world(); // It asks for its turn with the world it has.
    hlod_next_snapshot.unref();
    _withdraw_next_world();
    waiting_for_world_slot = true;
    hlod_world_placed = false;
    _refresh_render_instance_placement();
    update_configuration_warnings();
}

// At the end of the frame's messages, so that the order in which a script shows one world and hides or frees another does not
// matter. A hidden world waits in silence: that is how a level is loaded ahead.
void GaussianSplatWorld3D::_warn_waiting_for_world_slot() {
    const GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!waiting_for_world_slot || warned_waiting_for_world_slot || !is_inside_tree() || !is_visible_in_tree() || !director) { return; }
    GaussianSplatSceneDirector::WorldSubmission drawn;
    const Node *other = director->get_world_submission_for_scenario(get_world_3d()->get_scenario(), &drawn) && drawn.visible ?
            ObjectDB::get_instance<Node>(drawn.owner_id) : nullptr;
    if (!other || other == this) { return; }
    warned_waiting_for_world_slot = true;
    WARN_PRINT(vformat("[GaussianSplatWorld3D] '%s' is not drawn yet: a World3D draws one splat world at a time, and '%s' came first. "
                       "'%s' is drawn as soon as that one is hidden, freed, leaves the tree or calls clear_world(); several waiting worlds "
                       "take turns in the order they came. To draw two worlds at once, put one into a SubViewport with its own World3D.",
            String(get_path()), other->is_inside_tree() ? String(other->get_path()) : String("another world"), get_name()));
}

void GaussianSplatWorld3D::_register_shared_renderer() {
    if (!is_inside_tree()) {
        return;
    }
    if (world.is_null()) {
        return;
    }
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!director) {
        return;
    }

    _regions_may_have_changed(); // Submitted again after a change of the resource, too.
    GaussianSplatSceneDirector::WorldSubmission submission;
    submission.region_overrides = region_overrides;
    submission.color_grading = color_grading;
    submission.owner_id = get_instance_id();
    submission.casts_shadow = cast_shadow; // Row 0 of the HLOD shadow casters (#1095); see set_cast_shadow().
    submission.visible = is_visible_in_tree(); // #1719: row 0 is drawn only while the node is; see NOTIFICATION_VISIBILITY_CHANGED.
    submission.wind_intensity = wind_intensity;
    submission.wind_mode = _world_row_wind_mode(wind_mode);
    submission.scene_effectors_enabled = effectors_enabled;
    submission.scenario = get_world_3d().is_valid() ? get_world_3d()->get_scenario() : RID();
    // Refresh the cached scenario so PREDELETE can teardown even after the
    // node has left its world ancestor. See last_known_scenario in the header.
    if (submission.scenario.is_valid()) {
        last_known_scenario = submission.scenario;
    }
    const Transform3D world_transform = get_global_transform(); // The route follows the node's own pose, never one between two ticks.
    bool rigid_transform = gs_hlod_world_placement::transform_supported(world_transform);
#ifdef TESTS_ENABLED
    // PR-8 base-behaviour switch (route-neutral red proof): the pre-PR-8 predicate, identity only. A placed world then
    // refuses with hlod_world_transform_unsupported exactly as on the base, so the placed-world gate must turn red.
    if (OS::get_singleton()->get_environment("GODOTGS_TEST_WORLD_TRANSFORM_IDENTITY_ONLY") == "1") {
        rigid_transform = world_transform == Transform3D();
    }
#endif
    // One-route PR-6 (OD-1, lod/hlod_resident_auto_tree.h): a resident world without a tree (case C2b) submits a private
    // candidate with an in-core rule-1 tree, so the automatic route below takes it. Over the budget, or when the bake
    // fails, the world itself is submitted with the refusal as its hlod_reason (counted and warned once).
    Ref<GaussianSplatWorld> route_world = world;
    gs_hlod_resident_auto_tree::Refusal auto_tree_refusal = gs_hlod_resident_auto_tree::Refusal::NONE;
    if (_hlod_auto_tree_wanted(rigid_transform)) {
        route_world = _resolve_hlod_auto_tree(auto_tree_refusal);
    } else {
        _forget_hlod_auto_tree(); // Kept key: returning to C2b with the same source bakes again.
    }
    if (auto_tree_refusal != gs_hlod_resident_auto_tree::Refusal::NONE && submission.hlod_reason.is_empty()) {
        submission.hlod_reason = gs_hlod_resident_auto_tree::refusal_reason(auto_tree_refusal);
    }
    const uint64_t source_epoch = route_world->capture_render_input(submission.gaussian_data, submission.payload_source,
            submission.static_chunks, submission.bounds, submission.metadata);
    if (!rigid_transform) {
        // Nothing can place the world, and drawn at its authored positions it would stand in the wrong place. It keeps its
        // World3D's slot without splats, and the node says what to do.
        submission.gaussian_data.unref();
        submission.payload_source.unref();
        submission.static_chunks.clear();
    }
    submission.hlod_tau_px = hlod_tau_px;
    submission.hlod_world_key = uint64_t(route_world->get_instance_id());
    // The automatic HLOD route (lod/hlod_auto_route.h, ADR one-route-many-producers 4.7): a world that can carry an HLOD
    // snapshot takes the HLOD route with its node instances.
    gs_hlod_auto_route::WorldInputs route_inputs;
    route_inputs.import_failed = gs_hlod_world_route_check::import_failure(**world).failed;
    route_inputs.has_hlod_tree = route_world->has_hlod_tree();
    route_inputs.resident_payload = route_world->has_resident_gaussian_data();
    route_inputs.paged = route_world->has_hlod_paged_source();
    route_inputs.file_backed = route_world->has_chunk_payload_source() && !route_world->has_resident_gaussian_data();
    route_inputs.rigid_transform = rigid_transform;
    submission.transform = _get_drawn_transform();
    gs_hlod_auto_route::WorldPlan route_plan = gs_hlod_auto_route::plan_world(route_inputs);
    if (!rigid_transform && route_plan.reason.is_empty()) { // A world without a tree: the plan names no transform for it.
        route_plan.reason = "hlod_world_transform_unsupported";
    }
    if (route_plan.reason == "hlod_world_transform_unsupported") {
        ++gs_hlod_world_placement::transform_refusals(); // The counted refusal (render stat hlod_world_transform_refusals_total).
    }
    if (route_plan.reason == gs_hlod_auto_route::FILE_BACKED_TREE_REASON) {
        ++gs_hlod_auto_route::file_backed_tree_refusals(); // The counted refusal (render stat hlod_file_backed_tree_refusals_total).
    }
    const bool file_backed_without_tree = route_plan.reason == gs_hlod_auto_route::FILE_BACKED_WORLD_REASON;
    if (file_backed_without_tree) {
        ++gs_hlod_auto_route::file_backed_world_refusals(); // Warned below by its cause (gs_hlod_world_route_check).
    }
    if (submission.hlod_reason.is_empty()) {
        submission.hlod_reason = route_plan.reason; // A refused automatic tree keeps its own, more specific reason.
    }
    if (route_plan.capture_snapshot) {
        Error snapshot_error = OK;
        const Ref<GaussianSplatHlodRuntimeData> &drawn = hlod_submitted_snapshot.is_valid() ? hlod_submitted_snapshot : hlod_edited_snapshot;
        if (route_world != world && hlod_rebuild_snapshot.is_valid()) {
            submission.hlod_snapshot = hlod_rebuild_snapshot; // Captured on the worker that baked the tree.
        } else if (route_world == world && hlod_next_snapshot.is_valid() && hlod_next_snapshot->source_world == world &&
                world->is_hlod_runtime_snapshot_current(**hlod_next_snapshot)) {
            submission.hlod_snapshot = hlod_next_snapshot; // Captured on the worker that prepared this world.
        } else if (route_world == world && world->has_hlod_tree() && world->has_resident_gaussian_data() && !world->is_hlod_payload_current() &&
                world->get_gaussian_data()->get_animation_state_machine().is_null() && drawn.is_valid() && !drawn->is_paged() &&
                drawn->source_world == world) {
            submission.hlod_snapshot = drawn; // Edited after the bake: the world before the edit, until bake_hlod().
            if (drawn->source_epoch != source_epoch) {
                // The world changed since, for example baked and edited again before this submission.
                drawn->keep_until_replaced.store(true);
                if (submission.gaussian_data != drawn->source_data) {
                    submission.gaussian_data = drawn->source_data;
                    submission.static_chunks.clear(); // They index the new splats.
                }
            }
        } else {
            snapshot_error = route_world->capture_hlod_runtime_snapshot(submission.hlod_snapshot, submission.hlod_reason);
        }
        if (snapshot_error == OK && !submission.hlod_snapshot->keep_until_replaced.load() && (submission.hlod_snapshot->source_epoch != source_epoch ||
                submission.hlod_snapshot->source_data != submission.gaussian_data)) {
            submission.hlod_snapshot.unref();
            submission.hlod_reason = "hlod_submission_generation_changed";
        }
        if (snapshot_error != OK) {
            submission.hlod_snapshot.unref();
        }
    }
    if (route_world != world && submission.hlod_snapshot.is_null()) {
        // The candidate's snapshot was refused (its reason is the detail): refuse the auto tree for this source, counted,
        // and submit the world itself.
        _refuse_hlod_auto_tree(gs_hlod_resident_auto_tree::Refusal::SNAPSHOT_REFUSED, submission.hlod_reason);
        _register_shared_renderer();
        return;
    }
    // The transform is the one cause the user removes on this node, so it has a text of its own, for every kind of world.
    const bool transform_problem = !rigid_transform;
    if (transform_problem && !hlod_transform_warned) {
        ERR_PRINT(vformat("[GaussianSplatWorld3D] '%s' (hlod_world_transform_unsupported): %s", String(get_path()),
                gs_hlod_world_route_check::describe(gs_hlod_world_route_check::Problem::TRANSFORM)));
    }
    hlod_transform_warned = hlod_transform_warned || transform_problem; // Once per world: an animation may pass through such transforms.
    // The node and the file: a node may get another world, and several nodes may show one.
    const auto named = [&]() {
        return world->get_path().is_empty() ? String(get_path()) : vformat("%s, %s", String(get_path()), world->get_path());
    };
    // True if the import, or another node with this world, already said in the log why the world is in the old format. Reads a
    // file, so only a due warning asks.
    gs_hlod_world_route_check::ImportNote import_note;
    const auto import_refusal_logged = [&]() {
        import_note = gs_hlod_world_route_check::import_note(**world);
        return !import_note.refusal.is_empty() && !gs_hlod_world_route_check::first_log_of_import_refusal(world->get_path(), import_note.refusal);
    };
    // A world the automatic route concerns but that does not take it says so once per cause (an auto-tree refusal
    // warned in _refuse_hlod_auto_tree()). The reason is also the render stat hlod_reason.
    if (submission.hlod_snapshot.is_null() && !submission.hlod_reason.is_empty() && !submission.hlod_reason.begins_with("hlod_paged_") &&
            submission.hlod_reason != "hlod_world_transform_unsupported" && !file_backed_without_tree && !route_inputs.import_failed &&
            !submission.hlod_reason.begins_with("hlod_auto_tree_") &&
            submission.hlod_reason != hlod_auto_route_warned_reason) {
        hlod_auto_route_warned_reason = submission.hlod_reason;
        if (submission.hlod_reason == gs_hlod_auto_route::FILE_BACKED_TREE_REASON) {
            // N1 (#1549, #1503): a tree over a file-backed payload is what the importer wrote by default up to format version 7,
            // so a game exported before then has it. Name the way onto the route, not only the refusal.
            if (!import_refusal_logged()) {
                ERR_PRINT(vformat("[GaussianSplatWorld3D] '%s' (%s): %s See docs/features/large-worlds.md.",
                        named(), submission.hlod_reason,
                        gs_hlod_world_route_check::describe(gs_hlod_world_route_check::Problem::FILE_BACKED_TREE, import_note)));
            }
        } else {
            WARN_PRINT(vformat("[GaussianSplatWorld3D] '%s' has an HLOD tree but does not take the HLOD route (%s); it is drawn from memory while no splat object is visible, thinned if it does not fit.",
                    String(get_path()), submission.hlod_reason));
        }
    }
    // The same for a file-backed world without a tree, which the block above leaves to this one, and for an animated payload,
    // which the plan does not name.
    gs_hlod_world_route_check::Problem route_problem = submission.hlod_snapshot.is_null()
            ? gs_hlod_world_route_check::find(**world)
            : gs_hlod_world_route_check::Problem::NONE;
    if (route_problem != hlod_route_problem_warned && (route_problem == gs_hlod_world_route_check::Problem::ANIMATED_PAYLOAD ||
            (route_problem == gs_hlod_world_route_check::Problem::FILE_BACKED_NO_TREE && !import_refusal_logged()))) {
        const String text = vformat("[GaussianSplatWorld3D] '%s': %s", named(), gs_hlod_world_route_check::describe(route_problem, import_note));
        if (gs_hlod_world_route_check::never_drawn(route_problem)) {
            ERR_PRINT(text);
        } else {
            WARN_PRINT(text);
        }
    }
    if (route_problem != hlod_route_problem_warned && route_problem == gs_hlod_world_route_check::Problem::IMPORT_FAILED) {
        // An error, as in the import. Once per file: in the editor the import said it already, and several nodes may show one world.
        import_note = gs_hlod_world_route_check::import_note(**world);
        if (gs_hlod_world_route_check::first_log_of_import_refusal(import_note.failure.source, import_note.failure.reason)) {
            ERR_PRINT(vformat("[GaussianSplatWorld3D] '%s' (%s): %s", named(), submission.hlod_reason, gs_hlod_world_route_check::describe(route_problem, import_note)));
        }
    }
    hlod_route_problem_warned = route_problem;
    const Ref<GaussianData> low_pass_payload = world->get_gaussian_data();
    submission.has_merged_levels = low_pass_world_answer.resolve(world->get_instance_id(),
            low_pass_payload.is_valid() ? low_pass_payload->get_instance_id() : ObjectID(), route_world->get_hlod_tree());
    const String world_path = world->get_path();
    if (!world_path.is_empty()) {
        submission.metadata[StringName("world_path")] = world_path;
    }
    // There is one backend: every world asks for it, with or without a snapshot.
    submission.has_desired_residency_hint = true;
    submission.desired_residency_hint = GaussianSplatSceneDirector::SUBMISSION_RESIDENCY_HINT_RESIDENT;
    submission.desired_renderer_overrides = _build_desired_renderer_overrides();
    asked_lod_enabled = submission.desired_renderer_overrides["lod_enabled"];
    asked_max_splats = submission.desired_renderer_overrides["max_splats"];
    submission.slot_free_callback = callable_mp(this, &GaussianSplatWorld3D::_on_world_slot_free);
    submission.slot_lost_callback = callable_mp(this, &GaussianSplatWorld3D::_on_world_slot_lost);
    // What a later move needs to know (_on_global_transform_changed): whether this submission places the world, and
    // whether its transform could be placed at all.
    hlod_world_placed = submission.hlod_snapshot.is_valid();
    submitted_transform_supported = route_inputs.rigid_transform;
    const bool submitted = director->submit_world_submission(submission);
    const bool handoff_refused = renderer.is_valid() && renderer->take_world_handoff_refusal();
    if (!submitted) {
        handoff_retry.refused = handoff_refused;
        // Refused, but what this node submitted before can still be drawn: it goes on following the node.
        hlod_submission_refused = route_world == world ? gs_hlod_resident_auto_tree::source_key(**world) : hlod_auto_tree_key;
        hlod_submission_refused_reason = submission.hlod_reason;
        hlod_submission_refused_frames = 0;
        GaussianSplatSceneDirector::WorldSubmission drawn;
        hlod_world_placed = director->get_world_submission(get_instance_id(), &drawn) && drawn.hlod_snapshot.is_valid();
        if (drawn.hlod_snapshot.is_valid()) {
            // Also when bake_hlod() replaced its tree, but only for the world this node still has. The snapshot of a world it had
            // before is current as long as that world does not change, and an earlier mark must not outlive the change of worlds.
            // Only a refused draw handoff keeps that mark: the exchange is tried again before the next frame, and the game may have
            // cleared the drawn world meanwhile.
            const bool held = handoff_refused && drawn.hlod_snapshot == hlod_submitted_snapshot && drawn.hlod_snapshot->keep_until_replaced.load();
            drawn.hlod_snapshot->keep_until_replaced.store(held || drawn.hlod_snapshot->source_world == world);
        }
        _set_hlod_submitted_snapshot(drawn.hlod_snapshot);
        _update_hlod_edit_state();
        _refresh_render_instance_placement();
        const bool waited = waiting_for_world_slot;
        waiting_for_world_slot = director->is_world_waiting(get_instance_id());
        if (waiting_for_world_slot && !waited) { callable_mp(this, &GaussianSplatWorld3D::_warn_waiting_for_world_slot).call_deferred(); }
        if (waiting_for_world_slot != waited) { update_configuration_warnings(); }
        return;
    }

    handoff_retry = HandoffRetry();
    _sync_region_overrides(); // More regions move the tables of the splat objects behind the world's: their rows have to follow.
    waiting_for_world_slot = warned_waiting_for_world_slot = false;
    was_world_submission_active = true;
    _set_hlod_submitted_snapshot(submission.hlod_snapshot); // The renderer has the same one.
    if (submission.hlod_snapshot.is_valid()) {
        hlod_next_snapshot.unref();
        hlod_rebuild_snapshot.unref(); // Only now: after a refusal the next submission takes it, and does not copy the splats here.
    }
    _update_hlod_edit_state();
    // A route switch (a rigidity flip) moves the culling bounds between the node's placement
    // and the authored payload.
    _refresh_render_instance_placement();
    _ensure_renderer();
    admission_warning_reason = renderer.is_valid() ? renderer->get_hlod_world_admission_reason() : String();
    update_configuration_warnings(); // PR-11a-3c3: the route budget's admission of this submission.
}

PackedStringArray GaussianSplatWorld3D::get_configuration_warnings() const {
    PackedStringArray warnings = Node3D::get_configuration_warnings();
    if (waiting_for_world_slot) {
        warnings.push_back(RTR("Another GaussianSplatWorld3D is drawn in this World3D, and a World3D draws one at a time. This one is drawn as "
                               "soon as it is visible and the other is hidden, freed, leaves the tree or is cleared."));
    }
    const Ref<GaussianSplatRenderer> renderer = get_renderer();
    const String reason = renderer.is_valid() ? renderer->get_hlod_world_admission_reason() : String();
    if (!reason.is_empty()) {
        warnings.push_back(vformat(RTR("This world does not fit the HLOD route's memory budget (%s), so only its objects are drawn. "
                                       "Bake it as a paged world, raise rendering/gaussian_splatting/hlod/route_vram_budget_mb, or raise max_splats."),
                reason));
    }
    const PackedStringArray unresolved_regions = region_overrides->unresolved_regions();
    if (!unresolved_regions.is_empty()) {
        warnings.push_back(vformat(RTR("Values are set for regions this world does not have, so they have no effect: %s. They are kept and "
                                       "apply as soon as the world has a region of that name."),
                String(", ").join(unresolved_regions)));
    }
    const gs_hlod_world_route_check::Problem problem = world.is_valid() ? gs_hlod_world_route_check::find(**world) : gs_hlod_world_route_check::Problem::NONE;
    if (gs_hlod_world_route_check::never_drawn(problem)) {
        warnings.push_back(gs_hlod_world_route_check::describe(problem, gs_hlod_world_route_check::import_note(**world)));
    } else if (world.is_valid()) {
        if (is_inside_tree() && !gs_hlod_world_placement::transform_supported(get_global_transform())) {
            warnings.push_back(gs_hlod_world_route_check::describe(gs_hlod_world_route_check::Problem::TRANSFORM));
        }
        if (problem != gs_hlod_world_route_check::Problem::NONE) {
            warnings.push_back(gs_hlod_world_route_check::describe(problem, gs_hlod_world_route_check::import_note(**world)));
        } else if (hlod_auto_tree_refusal != gs_hlod_resident_auto_tree::Refusal::NONE) {
            // The world has no tree and building one failed for a cause only the attempt shows.
            warnings.push_back(vformat(RTR("This world has no HLOD tree and building one failed (%s), so the HLOD route cannot draw it: it "
                                           "disappears as soon as a splat object is visible in the same scene. Save it as a .gsplatworld file "
                                           "and import it, or bake a tree with GaussianSplatWorld.bake_hlod()."),
                    gs_hlod_resident_auto_tree::refusal_reason(hlod_auto_tree_refusal)));
        }
    }
    if (has_world_without_file()) {
        warnings.push_back(vformat(RTR("The world of this node has no file, and a scene cannot store its %d splats: it will be empty after loading the "
                                       "scene. Use \"Save World as File\" in the inspector, or write it with GaussianSplatWorld.save_to_file() and "
                                       "assign the loaded file."),
                world->get_splat_count()));
    }
    return warnings;
}

Transform3D GaussianSplatWorld3D::_render_instance_transform() const {
    // PR-8 review (Codex P2 on #1579): only the HLOD route places the world by this node's transform. Every other route
    // draws the payload at its authored world-space positions, so its culling bounds stay there: placing them by the node
    // would let RendererSceneCull cull splats the camera sees.
    return hlod_world_placed && is_inside_tree() ? _get_drawn_transform() : Transform3D();
}

void GaussianSplatWorld3D::_refresh_render_instance_placement() {
    if (!is_inside_tree()) {
        return;
    }
    bounds_dirty = true;
    _update_bounds();
    if (!render_instance.is_valid()) {
        return;
    }
    if (RenderingServer *rs = RS::get_singleton()) {
        rs->instance_set_transform(render_instance, _render_instance_transform());
    }
    _sync_gaussian_storage();
    _update_deformation_visibility_margin();
}

void GaussianSplatWorld3D::_on_global_transform_changed() {
    if (!is_inside_tree()) {
        return;
    }
    const bool transform_ok = gs_hlod_world_placement::transform_supported(get_global_transform());
    if (transform_ok != configuration_transform_supported) {
        configuration_transform_supported = transform_ok;
        update_configuration_warnings(); // Also for a world that is not applied.
    }
    if (was_world_submission_active && world.is_valid() && GaussianSplatSceneDirector::get_singleton() &&
            transform_ok != submitted_transform_supported) {
        // The route decision changes (a placeable transform became non-rigid, or the reverse): submit again, which
        // captures a snapshot or refuses with hlod_world_transform_unsupported (counted), and moves the bounds.
        _resubmit_world_submission_if_registered();
    }
    if (!SceneTree::is_fti_enabled()) { _push_drawn_transform(get_global_transform()); }
    // Otherwise this was a tick's pose, and fti_update_servers_xform() delivers the one to draw.
}

// The pose of the world's row, its bounds and its margin. Not the ray query: it uses the tick's pose, as for splat objects.
// Between the rigid poses of two ticks there can be one that the route cannot place (a chain of scaled parents): then the
// world stays at its own pose, rather than change its route in the middle of a movement.
Transform3D GaussianSplatWorld3D::_get_drawn_transform() const {
    const Transform3D drawn = drawn_pose.get(this);
    return gs_hlod_world_placement::transform_supported(drawn) ? drawn : get_global_transform();
}

void GaussianSplatWorld3D::_push_drawn_transform(const Transform3D &p_transform) {
    drawn_pose.set(p_transform);
    if (!is_inside_tree()) {
        return;
    }
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (was_world_submission_active && world.is_valid() && director && hlod_world_placed &&
            !director->update_world_submission_transform(get_instance_id(), _get_drawn_transform())) {
        _resubmit_world_submission_if_registered();
    }
    // The bounds follow the node only while the HLOD route places the world (_render_instance_transform()).
    _refresh_render_instance_placement();
}

// SceneTreeFTI calls this in every frame in which the node or an ancestor moves, once more when it comes to rest, and
// after a reset (teleport).
void GaussianSplatWorld3D::fti_update_servers_xform() {
    Node3D::fti_update_servers_xform();
    _push_drawn_transform(_get_cached_global_transform_interpolated());
}

void GaussianSplatWorld3D::_unregister_shared_renderer() {
    hlod_rebuild.cancel(); // Nothing asks for the result, or for a turn, while the node draws nothing.
    handoff_retry = HandoffRetry();
    hlod_world_placed = false;
    _update_hlod_edit_state(); // It draws nothing, so nothing of it is outdated.
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!director) {
        return;
    }
    director->release_world_submission(get_instance_id());
}

void GaussianSplatWorld3D::_update_bounds() {
    if (!bounds_dirty) {
        return;
    }

    local_aabb = AABB();
    // One-route PR-6: the submitted world's bounds; an auto-tree candidate's enclose its root's support.
    const Ref<GaussianSplatWorld> bounds_world = _route_world();
    if (bounds_world.is_valid()) {
        local_aabb = bounds_world->get_bounds();
        if (!local_aabb.has_volume()) {
            Ref<GaussianData> splat_data = bounds_world->get_gaussian_data();
            if (splat_data.is_valid()) {
                local_aabb = splat_data->get_aabb();
            }
        }
    }

    const Transform3D xform = _render_instance_transform();
    world_aabb = local_aabb.has_volume() ? xform.xform(local_aabb) : AABB();
    bounds_dirty = false;
}

void GaussianSplatWorld3D::_update_render_instance() {
    static int update_call_count = 0;
    const bool log_enabled = _is_world_debug_enabled();
    if (log_enabled) {
        GS_LOG_RENDERER_DEBUG(vformat("[GSWORLD-DBG] _update_render_instance CALLED #%d render_instance=%s",
                ++update_call_count, render_instance.is_valid() ? "valid" : "invalid"));
    } else {
        ++update_call_count;
    }
    RenderingServer *rs = RS::get_singleton();
    if (!rs) {
        if (log_enabled) {
            GS_LOG_RENDERER_DEBUG("[GSWORLD-DBG] RenderingServer is null");
        }
        return;
    }

    if (!render_instance.is_valid()) {
        render_instance = rs->instance_create();
        deformation_visibility_margin = -1.0;
        rs->instance_attach_object_instance_id(render_instance, get_instance_id());
    }

    if (is_inside_tree()) {
        Ref<World3D> world_3d = get_world_3d();
        if (world_3d.is_valid()) {
            rs->instance_set_scenario(render_instance, world_3d->get_scenario());
        }

        rs->instance_set_transform(render_instance, _render_instance_transform());
        rs->instance_set_visible(render_instance, is_visible_in_tree());
    }

    rs->instance_set_custom_aabb(render_instance, local_aabb);
    rs->instance_geometry_set_cast_shadows_setting(render_instance,
            cast_shadow ? RS::SHADOW_CASTING_SETTING_ON : RS::SHADOW_CASTING_SETTING_OFF);

    _ensure_gaussian_base();
    _set_instance_base(gaussian_base);
    _sync_gaussian_storage();
    _update_deformation_visibility_margin();
}

void GaussianSplatWorld3D::_update_deformation_visibility_margin() {
    // RenderingServerDefault::draw emits frame_pre_draw on the main thread BEFORE queueing its cull/draw. A direct
    // callback sees this frame's settings and row/effector edits, even when the static rest AABB is wholly off-screen.
    RenderingServer *rs = RS::get_singleton();
    if (!rs || !is_inside_tree() || !render_instance.is_valid()) { return; }
    InstanceDataGPU row = {};
    row.params[2] = wind_intensity;
    row.params[3] = float(_world_row_wind_mode(wind_mode));
    row.effect_params[0] = effectors_enabled ? 1.0f : 0.0f;
    const double scene_margin = GaussianSplatSceneDirector::deformation_visibility_margin_for_renderer(renderer.ptr(), row);
    const real_t local_margin = gs_wind::local_visibility_margin(scene_margin, _render_instance_transform().basis);
    if (deformation_visibility_margin != local_margin) {
        rs->instance_set_extra_visibility_margin(render_instance, local_margin);
        deformation_visibility_margin = local_margin;
    }
    const real_t scene_visibility_margin = gs_wind::local_visibility_margin(scene_margin, Basis());
    if (deformation_scene_visibility_margin != scene_visibility_margin) {
        deformation_scene_visibility_margin = scene_visibility_margin;
        RendererRD::GaussianSplatStorage *storage = RendererRD::GaussianSplatStorage::get_singleton();
        if (storage && gaussian_base.is_valid()) { storage->gaussian_set_world_margin(gaussian_base, scene_visibility_margin); }
    }
}

void GaussianSplatWorld3D::_ensure_gaussian_base() {
    if (gaussian_base.is_valid()) {
        return;
    }

    RendererRD::GaussianSplatStorage *storage = RendererRD::GaussianSplatStorage::get_singleton();
    if (!storage) {
        return;
    }

    gaussian_base = storage->gaussian_allocate();
    storage->gaussian_initialize(gaussian_base);
#ifdef MODULE_GAUSSIAN_SPLATTING_ENABLED
    storage->gaussian_set_renderer(gaussian_base, renderer);
#endif
    // Local bounds for the scene cull, which applies the instance transform; world bounds for
    // the HLOD shadow refresh, which holds only the slot (#1548).
    storage->gaussian_set_aabb(gaussian_base, local_aabb);
    storage->gaussian_set_world_aabb(gaussian_base, world_aabb);
    storage->gaussian_set_world_margin(gaussian_base, deformation_scene_visibility_margin);
    slot_shadow.init(gaussian_base, cast_shadow);
}

void GaussianSplatWorld3D::_release_gaussian_base() {
    if (!gaussian_base.is_valid()) {
        return;
    }

    // #1161: same order and routing as GaussianSplatNode3D::_release_gaussian_base
    // (unset base -> clear renderer -> RenderingServer::free). This node used to
    // free the slot while render_instance still named it as its base.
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

void GaussianSplatWorld3D::_sync_gaussian_storage() {
    if (!gaussian_base.is_valid()) {
        return;
    }

    RendererRD::GaussianSplatStorage *storage = RendererRD::GaussianSplatStorage::get_singleton();
    if (!storage) {
        return;
    }

#ifdef MODULE_GAUSSIAN_SPLATTING_ENABLED
    // Only a change: it asks the renderer for bounds, which reads every splat of the world, and the node sets its own below.
    if (storage->gaussian_get_renderer(gaussian_base) != renderer) {
        storage->gaussian_set_renderer(gaussian_base, renderer);
    }
#endif
    // Local bounds for the scene cull, which applies the instance transform; world bounds for
    // the HLOD shadow refresh, which holds only the slot (#1548).
    storage->gaussian_set_aabb(gaussian_base, local_aabb);
    storage->gaussian_set_world_aabb(gaussian_base, world_aabb);
    slot_shadow.set(gaussian_base, cast_shadow);
}

void GaussianSplatWorld3D::_set_instance_base(const RID &p_base) {
    const bool log_enabled = _is_world_debug_enabled();
    if (log_enabled) {
        GS_LOG_RENDERER_DEBUG(vformat("[GSWORLD-DBG] _set_instance_base: render_instance=%s p_base=%s",
                render_instance.is_valid() ? "valid" : "invalid",
                p_base.is_valid() ? "valid" : "invalid"));
    }
    if (!render_instance.is_valid()) {
        return;
    }

    RenderingServer *rs = RS::get_singleton();
    if (!rs) {
        return;
    }

    rs->instance_set_base(render_instance, p_base);
    if (log_enabled) {
        GS_LOG_RENDERER_DEBUG("[GSWORLD-DBG] instance_set_base called successfully");
    }
}

void GaussianSplatWorld3D::set_hlod_tau_px(float p_tau) {
    ERR_FAIL_COND_MSG(!Math::is_finite(p_tau) || p_tau < 0.0f, "HLOD pixel threshold must be finite and nonnegative.");
    if (hlod_tau_px == p_tau) {
        return;
    }
    hlod_tau_px = p_tau;
    _settings_changed();
}

int GaussianSplatWorld3D::get_region_id(const StringName &p_name) const { return GSRegionOverrideState::region_id(_assigned_metadata(), p_name); }
PackedStringArray GaussianSplatWorld3D::get_region_names() const { return GSRegionOverrideState::region_names(_assigned_metadata()); }
void GaussianSplatWorld3D::_sync_region_overrides() {
    region_overrides->set_manifest(world.is_valid() ? world->get_metadata() : Dictionary());
    if (auto *director = GaussianSplatSceneDirector::get_singleton()) { director->update_region_overrides(get_instance_id(), region_overrides); }
}
void GaussianSplatWorld3D::set_region_override(int p_region, const Ref<GaussianSplatRegionOverride> &p_override) {
    ERR_FAIL_COND(p_region < 0 || p_region > 65535 || p_override.is_null());
    region_overrides->set_override(p_region, p_override); _sync_region_overrides();
}
void GaussianSplatWorld3D::clear_region_override(int p_region) { region_overrides->clear_override(p_region); _sync_region_overrides(); }
void GaussianSplatWorld3D::clear_all_region_overrides() { region_overrides->clear_all(); _sync_region_overrides(); }
void GaussianSplatWorld3D::_regions_may_have_changed() {
    const PackedStringArray before = region_overrides->region_property_names();
    region_overrides->set_manifest(world.is_valid() ? world->get_metadata() : Dictionary());
    if (region_overrides->region_property_names() != before) { notify_property_list_changed(); }
}
// As GaussianSplatNode3D::_write_region_field(): a changed value alone is picked up by the next frame.
bool GaussianSplatWorld3D::_write_region_field(const StringName &p_region, const StringName &p_field, const Variant &p_value) {
    bool layout_changed = false;
    if (!region_overrides->set_field(p_region, p_field, p_value, layout_changed)) { return false; }
    RenderingServerDefault::redraw_request(); // Not a RenderingServer command: the editor would not draw the change.
    if (!layout_changed) { return true; }
    _sync_region_overrides();
    if (p_region != StringName()) {
        if (world.is_valid() && p_value.get_type() != Variant::NIL && region_overrides->unresolved_regions().has(p_region) &&
                (next_world.world.is_null() || GSRegionOverrideState::region_id(next_world.metadata, p_region) < 0)) {
            WARN_PRINT(vformat("[GaussianSplatWorld3D] '%s': the world has no region named '%s'; the value is kept but has no effect.", get_name(), p_region));
        }
        update_configuration_warnings();
    }
    return true;
}
Variant GaussianSplatWorld3D::_read_whole_field(const StringName &p_field) const {
    Variant value;
    region_overrides->get_field(StringName(), p_field, value);
    return value;
}
bool GaussianSplatWorld3D::_set(const StringName &p_name, const Variant &p_value) {
    StringName region, field;
    if (p_name == StringName(GSRegionOverrideState::GIVEN_BACK_PROPERTY)) {
        for (const String &name : PackedStringArray(p_value)) {
            if (GSRegionOverrideState::split_property(name, region, field)) { _write_region_field(region, field, Variant()); }
        }
        return true;
    }
    return GSRegionOverrideState::split_property(p_name, region, field) && _write_region_field(region, field, p_value);
}
bool GaussianSplatWorld3D::_get(const StringName &p_name, Variant &r_ret) const {
    StringName region, field;
    if (p_name == StringName(GSRegionOverrideState::GIVEN_BACK_PROPERTY)) {
        r_ret = region_overrides->given_back(this);
        return true;
    }
    return GSRegionOverrideState::split_property(p_name, region, field) && region_overrides->get_field(region, field, r_ret);
}
void GaussianSplatWorld3D::_get_property_list(List<PropertyInfo> *p_list) const { region_overrides->get_property_list(p_list, this); }
bool GaussianSplatWorld3D::_property_can_revert(const StringName &p_name) const { return region_overrides->owns_property(p_name); }
bool GaussianSplatWorld3D::_property_get_revert(const StringName &p_name, Variant &r_property) const {
    if (!_property_can_revert(p_name)) { return false; }
    r_property = Variant(); // null: the region follows the world again, instead of keeping today's value.
    return true;
}
void GaussianSplatWorld3D::set_tint(const Color &p_color, float p_strength) { set_tint_color(p_color); set_tint_strength(p_strength); }
void GaussianSplatWorld3D::set_tint_color(const Color &p_color) { _write_region_field(StringName(), SNAME("tint"), p_color); }
Color GaussianSplatWorld3D::get_tint_color() const { return _read_whole_field(SNAME("tint")); }
void GaussianSplatWorld3D::set_tint_strength(float p_strength) { _write_region_field(StringName(), SNAME("tint_strength"), p_strength); }
float GaussianSplatWorld3D::get_tint_strength() const { return _read_whole_field(SNAME("tint_strength")); }
void GaussianSplatWorld3D::set_emissive(const Color &p_color) { _write_region_field(StringName(), SNAME("emissive"), p_color); }
Color GaussianSplatWorld3D::get_emissive() const { return _read_whole_field(SNAME("emissive")); }
void GaussianSplatWorld3D::set_hidden(bool p_hidden) { region_overrides->set_hidden(p_hidden); _sync_region_overrides(); }
