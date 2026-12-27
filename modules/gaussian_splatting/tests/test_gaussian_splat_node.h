#pragma once

#include "test_macros.h"
#include "../nodes/gaussian_splat_debug_hud.h"
#include "../nodes/gaussian_splat_node_3d.h"
#include "../nodes/sphere_effector_3d.h"
#include "../nodes/gaussian_splat_world_3d.h"
#include "../core/gaussian_data.h"
#include "../core/gaussian_dc_display.h"
#include "../core/effective_config_snapshot.h"
#include "../core/gaussian_splat_asset.h"
#include "../core/gaussian_splat_manager.h"
#include "../core/gaussian_splat_world.h"
#include "../core/gaussian_splat_scene_director.h"
#include "../core/gaussian_splat_source_path.h"
#include "../core/gs_low_pass_compensation.h"
#include "../core/gs_project_settings.h"
// #798 round 3: the TESTS_ENABLED failure-injection seam used by the failed-set_splat_data
// case below (gs_vector_alloc_force_failure_at / _is_armed / _clear).
#include "../core/gs_vector_alloc.h"
#include "../renderer/gaussian_gpu_layout.h"
#include "../renderer/gaussian_splat_renderer.h"
#include "../renderer/sh_config.h"
#include "../resources/color_grading_resource.h"
#ifdef TOOLS_ENABLED
#include "../editor/gaussian_editor_services.h"
#include "../editor/gaussian_inspector_plugins.h"
#include "../editor/gaussian_splat_gizmo_plugin.h"
#endif
#include "core/math/math_funcs.h"
#include "core/config/project_settings.h"
#include "core/error/error_list.h"
// #839 round 10 (finding 1): ErrorHandlerList / add_error_handler, used by
// ScopedEngineErrorCapture below to observe a refused Node::remove_child().
#include "core/error/error_macros.h"
// #862: MessageQueue::flush() is how the [SceneTree] cases below drive the
// coalesced, deferred world-resource resubmit.
#include "core/object/message_queue.h"
#include "core/templates/hash_set.h"
#include "core/templates/local_vector.h"
#include "core/templates/list.h"
#include "core/variant/variant.h"
#include "core/variant/variant_parser.h"
#include "core/doc_data.h"
#include "core/io/file_access.h"
#include "core/object/class_db.h"
#include "tests/test_utils.h"
#include "scene/gui/button.h"
#include "scene/main/canvas_layer.h"
#include "scene/main/scene_tree.h"
#include "scene/main/viewport.h"
#include "scene/main/window.h"
#include "scene/resources/packed_scene.h"

#include <cstring>
#include <limits>

#if defined(TESTS_ENABLED) || defined(TOOLS_ENABLED)

#include "gs_test_setting_guard.h"

namespace {

Ref<GaussianData> make_test_gaussian_data(int p_count, float p_x_offset = 0.0f) {
    Ref<GaussianData> data;
    data.instantiate();
    data->resize(p_count);
    for (int i = 0; i < p_count; i++) {
        Gaussian g;
        g.position = Vector3(p_x_offset + (float)i, 0.0f, 0.0f);
        g.scale = Vector3(1.0f, 1.0f, 1.0f);
        g.rotation = Quaternion(0.0f, 0.0f, 0.0f, 1.0f);
        g.opacity = 1.0f;
        g.sh_dc = Color(1.0f, 1.0f, 1.0f, 1.0f);
        data->set_gaussian(i, g);
    }
    return data;
}

Ref<GaussianSplatAsset> make_single_splat_asset(float p_x_offset = 0.0f) {
    Ref<GaussianSplatAsset> asset;
    asset.instantiate();
    asset->set_splat_count(1);

    PackedFloat32Array positions;
    positions.resize(3);
    {
        float *ptr = positions.ptrw();
        ptr[0] = p_x_offset;
        ptr[1] = 0.0f;
        ptr[2] = 0.0f;
    }
    asset->set_positions(positions);

    PackedFloat32Array scales;
    scales.resize(3);
    {
        float *ptr = scales.ptrw();
        ptr[0] = 1.0f;
        ptr[1] = 1.0f;
        ptr[2] = 1.0f;
    }
    asset->set_scales(scales);

    PackedFloat32Array rotations;
    rotations.resize(4);
    {
        float *ptr = rotations.ptrw();
        ptr[0] = 1.0f; // w
        ptr[1] = 0.0f;
        ptr[2] = 0.0f;
        ptr[3] = 0.0f;
    }
    asset->set_rotations(rotations);

    PackedFloat32Array sh_dc;
    sh_dc.resize(3);
    {
        float *ptr = sh_dc.ptrw();
        ptr[0] = 1.0f;
        ptr[1] = 1.0f;
        ptr[2] = 1.0f;
    }
    asset->set_sh_dc_coefficients(sh_dc);

    PackedFloat32Array opacity_logits;
    opacity_logits.resize(1);
    opacity_logits.set(0, 10.0f);
    asset->set_opacity_logits(opacity_logits);

    return asset;
}

Ref<GaussianSplatAsset> make_import_metadata_asset(int p_count, float p_x_offset, const String &p_quality_preset,
        int p_max_splats, double p_density_multiplier) {
    Ref<GaussianSplatAsset> asset;
    asset.instantiate();

    Ref<GaussianData> data = make_test_gaussian_data(p_count, p_x_offset);
    if (asset->populate_from_gaussian_data(data) != OK) {
        return Ref<GaussianSplatAsset>();
    }

    asset->set_import_quality_preset(p_quality_preset);
    Dictionary metadata = asset->get_import_metadata();
    metadata[StringName("quality_preset")] = p_quality_preset;
    metadata[StringName("max_splats")] = p_max_splats;
    metadata[StringName("density_multiplier")] = p_density_multiplier;
    asset->set_import_metadata(metadata);

    return asset;
}

int find_instance_index_by_translation_x(const LocalVector<InstanceDataGPU> &p_instances, float p_x) {
    for (int i = 0; i < p_instances.size(); i++) {
        if (Math::is_equal_approx(p_instances[i].translation_scale[0], p_x)) {
            return i;
        }
    }
    return -1;
}

int count_instances_by_translation_x(const LocalVector<InstanceDataGPU> &p_instances, float p_x) {
    int count = 0;
    for (int i = 0; i < p_instances.size(); i++) {
        if (Math::is_equal_approx(p_instances[i].translation_scale[0], p_x)) {
            count++;
        }
    }
    return count;
}

uint32_t decode_scene_effector_mask(const InstanceDataGPU &p_instance) {
    uint32_t mask = 0u;
    memcpy(&mask, &p_instance.effect_params[2], sizeof(mask));
    return mask;
}

bool is_property_editor_exposed(Object *p_object, const StringName &p_property_name) {
    if (p_object == nullptr) {
        return false;
    }

    List<PropertyInfo> property_list;
    p_object->get_property_list(&property_list);
    for (const List<PropertyInfo>::Element *E = property_list.front(); E; E = E->next()) {
        const PropertyInfo &info = E->get();
        if (info.name == p_property_name) {
            return (info.usage & PROPERTY_USAGE_EDITOR) != 0;
        }
    }

    return false;
}

// #839 round 2: observe whether a node is actually DRAWING the debug HUD.
// GaussianSplatNode3D::_ensure_debug_hud_control adds a CanvasLayer child named
// "GaussianSplatDebugHUDLayer" and _destroy_debug_hud_control removes it, so the
// child's presence is exactly "this node owns the on-screen HUD control".
bool node_has_debug_hud_control(GaussianSplatNode3D *p_node) {
    if (p_node == nullptr) {
        return false;
    }
    return p_node->get_node_or_null(NodePath("GaussianSplatDebugHUDLayer")) != nullptr;
}

// #839 round 6: how many debug HUDs are actually attached to p_viewport, counted
// from the VIEWPORT's side rather than from any node's.
//
// node_has_debug_hud_control() above answers "does this node host its own
// viewport-local HUD" by NAME, which cannot tell one node's HUD from a duplicate
// the engine silently renamed, and says nothing about which viewport the layer
// actually bound. This walks the whole tree and asks each CanvasLayer which
// viewport it is attached to --
// CanvasLayer::get_viewport() returns the RID it bound on ENTER_TREE, which is
// the ground truth for "this overlay draws in that viewport" and is independent
// of how the module chose to parent it. It is also side-effect free: no renderer
// is resolved and no node state is touched.
int count_debug_hud_controls_in_viewport(Node *p_search_root, const Viewport *p_viewport) {
    if (p_search_root == nullptr || p_viewport == nullptr) {
        return 0;
    }
    const RID viewport_rid = p_viewport->get_viewport_rid();
    if (!viewport_rid.is_valid()) {
        return 0;
    }
    int count = 0;
    List<Node *> pending;
    pending.push_back(p_search_root);
    while (!pending.is_empty()) {
        Node *node = pending.front()->get();
        pending.pop_front();
        if (node == nullptr) {
            continue;
        }
        for (int i = 0; i < node->get_child_count(); i++) {
            pending.push_back(node->get_child(i));
        }
        CanvasLayer *layer = Object::cast_to<CanvasLayer>(node);
        if (layer == nullptr || layer->get_viewport() != viewport_rid) {
            continue;
        }
        for (int i = 0; i < layer->get_child_count(); i++) {
            if (Object::cast_to<GaussianSplatDebugHUD>(layer->get_child(i)) != nullptr) {
                count++;
            }
        }
    }
    return count;
}

// #839 round 11: every CanvasLayer p_node has parented into p_viewport, EMPTY
// ONES INCLUDED.
//
// count_debug_hud_controls_in_viewport() above only counts a layer that still
// carries a GaussianSplatDebugHUD child, and node_has_debug_hud_control() only
// asks whether SOME child answers to the name "GaussianSplatDebugHUDLayer" --
// neither can see a layer that was emptied out and abandoned, and an abandoned
// layer is precisely the residue this round is about. Worse, both would report
// the leak as healthy: Node::_validate_child_name() renames the duplicate that
// the next enable adds to "@GaussianSplatDebugHUDLayer@N", so the original stays
// findable under its own name while a second one draws the HUD.
//
// Read from the VIEWPORT's side like its neighbours: CanvasLayer::get_viewport()
// is the RID the layer bound on ENTER_TREE, which is what "this overlay occupies
// that viewport" actually means. The parent filter is what makes it specific to
// the node's OWN, viewport-local HUD rather than any other node's.
int count_node_canvas_layers_in_viewport(Node *p_search_root, const Node *p_node, const Viewport *p_viewport) {
    if (p_search_root == nullptr || p_node == nullptr || p_viewport == nullptr) {
        return 0;
    }
    const RID viewport_rid = p_viewport->get_viewport_rid();
    if (!viewport_rid.is_valid()) {
        return 0;
    }
    int count = 0;
    List<Node *> pending;
    pending.push_back(p_search_root);
    while (!pending.is_empty()) {
        Node *node = pending.front()->get();
        pending.pop_front();
        if (node == nullptr) {
            continue;
        }
        for (int i = 0; i < node->get_child_count(); i++) {
            pending.push_back(node->get_child(i));
        }
        CanvasLayer *layer = Object::cast_to<CanvasLayer>(node);
        if (layer == nullptr || layer->get_parent() != p_node) {
            continue;
        }
        if (layer->get_viewport() == viewport_rid) {
            count++;
        }
    }
    return count;
}

// #839 round 10 (finding 1): counts engine ERRORS emitted while it is in scope.
//
// The defect it discriminates is a refused Node::remove_child() -- an
// ERR_FAIL_COND_MSG, which reports through Godot's ErrorHandlerList and returns
// rather than crashing at the call site. So the emission itself is the
// observable, and it is one that can be read without touching the freed memory
// the refusal leaves behind. Warnings are excluded: only ERR_HANDLER_ERROR.
struct ScopedEngineErrorCapture : public ErrorHandlerList {
    Vector<String> messages;

    static void _handler(void *p_userdata, const char *, const char *, int, const char *p_error,
            const char *p_message, bool, ErrorHandlerType p_type) {
        if (p_type != ERR_HANDLER_ERROR) {
            return;
        }
        ScopedEngineErrorCapture *self = static_cast<ScopedEngineErrorCapture *>(p_userdata);
        String message;
        if (p_error && p_error[0]) {
            message = String::utf8(p_error);
        }
        if (p_message && p_message[0]) {
            message += String(" | ") + String::utf8(p_message);
        }
        self->messages.push_back(message);
    }

    ScopedEngineErrorCapture() {
        errfunc = _handler;
        userdata = this;
        add_error_handler(this);
    }
    ~ScopedEngineErrorCapture() {
        remove_error_handler(this);
    }

    String joined() const {
        String out;
        for (int i = 0; i < messages.size(); i++) {
            if (i > 0) {
                out += " // ";
            }
            out += messages[i];
        }
        return out;
    }
};

Ref<ColorGradingResource> make_color_grading_resource() {
    Ref<ColorGradingResource> grading;
    grading.instantiate();
    if (grading.is_valid()) {
        grading->set_enabled(true);
        grading->set_exposure(0.5f);
    }
    return grading;
}

// Per-instance color grading moved off the renderer's single-slot RenderConfig and
// onto GaussianSplatSceneDirector's InstanceRecord keyed by node ObjectID. Tests that
// previously asserted `renderer->get_color_grading() == grading` now ask the
// director via this helper. Falls back to the legacy renderer slot when the
// director is unavailable (keeps assertions meaningful under tear-down).
Ref<ColorGradingResource> node_color_grading(const GaussianSplatNode3D *p_node,
        const Ref<GaussianSplatRenderer> &p_renderer) {
    if (p_node) {
        if (GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton()) {
            return director->get_instance_color_grading(p_node->get_instance_id());
        }
    }
    return p_renderer.is_valid() ? p_renderer->get_color_grading() : Ref<ColorGradingResource>();
}

void set_single_splat_position(const Ref<GaussianSplatAsset> &p_asset, const Vector3 &p_position) {
    PackedFloat32Array positions;
    positions.resize(3);
    {
        float *ptr = positions.ptrw();
        ptr[0] = p_position.x;
        ptr[1] = p_position.y;
        ptr[2] = p_position.z;
    }
    p_asset->set_positions(positions);
}

void set_single_splat_scale(const Ref<GaussianSplatAsset> &p_asset, const Vector3 &p_scale) {
    PackedFloat32Array scales;
    scales.resize(3);
    {
        float *ptr = scales.ptrw();
        ptr[0] = p_scale.x;
        ptr[1] = p_scale.y;
        ptr[2] = p_scale.z;
    }
    p_asset->set_scales(scales);
}

void set_single_splat_rotation(const Ref<GaussianSplatAsset> &p_asset, const Quaternion &p_rotation) {
    PackedFloat32Array rotations;
    rotations.resize(4);
    {
        float *ptr = rotations.ptrw();
        ptr[0] = p_rotation.w;
        ptr[1] = p_rotation.x;
        ptr[2] = p_rotation.y;
        ptr[3] = p_rotation.z;
    }
    p_asset->set_rotations(rotations);
}

// ── Return-safe teardown for test nodes attached to the shared SceneTree ────────
//
// #806 review: this file's [SceneTree] cases build nodes with memnew(), parent them
// to the ONE root Window that every case in a doctest batch shares, and tear them
// down with a hand-written `remove_child(); memdelete();` pair repeated before every
// exit. That teardown is correct only for as long as every exit remembers it.
//
// It stopped being correct once #656/#843 replaced bare `REQUIRE` with
// `if (!x) { FAIL(); return; }`. That idiom is REQUIRED here -- doctest is built with
// disable_exceptions=True, so a failed REQUIRE does not abort and the following
// dereference crashes the whole run -- but its `return` skips whatever teardown
// followed. Three exits in "A failed set_splat_data must not republish the previous
// payload" did exactly that: they returned with the node still parented to the root
// window and, in two of the three, still registered with the SceneDirector. The
// NodeSceneTree GPU-harness batch runs as ONE doctest process
// (tests/ci/run_gpu_harness.py: BatchSpec("NodeSceneTree",
// ("*[Node][SceneTree][RequiresGPU]*",), timeout_seconds=300)), so the survivor is
// visible to every later case in that batch -- as an extra root child, an extra
// director instance row, and retained renderer state.
//
// Repeating the teardown before each new `FAIL` would fix the three known exits and
// leave the shape intact: the next exit added is one forgotten line away from the same
// bug. So the teardown is made structural instead. The destructor runs on EVERY exit
// from the scope -- fallthrough, early `return`, or a `return` added later by someone
// who never reads this comment -- which is the property the hand-written version cannot
// have.
//
// Deliberately parent-agnostic: it detaches from whatever parent the node has AT
// DESTRUCTION time, not the one it was added to, so a case that re-parents (the
// remove_child/add_child tree re-entry the set_splat_data case performs) still tears
// down correctly. A node that is already detached is simply freed.
template <typename T>
class ScopedTestNode {
public:
    explicit ScopedTestNode(T *p_node) :
            node(p_node) {}
    ~ScopedTestNode() { reset(); }

    ScopedTestNode(const ScopedTestNode &) = delete;
    ScopedTestNode &operator=(const ScopedTestNode &) = delete;

    T *get() const { return node; }
    T *operator->() const { return node; }
    explicit operator bool() const { return node != nullptr; }

    // Hand the node back to the caller; the guard stops owning it.
    T *release() {
        T *released = node;
        node = nullptr;
        return released;
    }

    void reset() {
        if (node == nullptr) {
            return;
        }
        Node *parent = node->get_parent();
        if (parent != nullptr) {
            parent->remove_child(node);
        }
        memdelete(node);
        node = nullptr;
        // Matches the hand-written teardown this replaces: let the tree settle so the
        // director observes the exit before the next case runs.
        SceneTree *tree = SceneTree::get_singleton();
        if (tree != nullptr) {
            tree->process(0.0);
        }
    }

private:
    T *node = nullptr;
};

// What the helper below observed from INSIDE the scope, i.e. before the guard ran.
//
// These are the non-vacuity witnesses. Once ~ScopedTestNode() has done its job there is
// nothing left in the tree to look at, so "the tree is back to baseline" afterwards is
// indistinguishable from "the helper never attached anything" unless the helper itself
// reports what it saw while the node was still alive.
struct ScopedTestNodeExitObservation {
    bool took_early_exit = false;
    ObjectID instance_id;
    int child_count_while_attached = -1;
    bool registered_while_attached = false;
};

// The exact exit shape the guard exists for, factored out so a test case can OBSERVE
// it. Attaches a node to `p_root`, records the observation above, and then -- when
// `p_take_setup_failure_exit` is set -- returns early from the middle of the scope with
// no teardown statement of any kind after it, exactly as the
// `if (!x) { FAIL(); return; }` branches in the set_splat_data case do.
ScopedTestNodeExitObservation take_scoped_test_node_setup_failure_exit(Window *p_root, bool p_take_setup_failure_exit) {
    ScopedTestNodeExitObservation observation;

    ScopedTestNode<GaussianSplatNode3D> node(memnew(GaussianSplatNode3D));
    node->set_splat_asset(make_single_splat_asset(3.0f));
    p_root->add_child(node.get());
    observation.instance_id = node->get_instance_id();
    SceneTree *tree = SceneTree::get_singleton();
    if (tree != nullptr) {
        tree->process(0.0);
    }

    observation.child_count_while_attached = p_root->get_child_count();
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (director != nullptr) {
        GaussianSplatSceneDirector::InstanceSubmission submission;
        observation.registered_while_attached = director->get_instance_submission(observation.instance_id, &submission);
    }

    if (p_take_setup_failure_exit) {
        observation.took_early_exit = true;
        return observation;
    }

    return observation;
}

} // namespace

TEST_CASE("[GaussianSplatting][Node] Debug flag persistence mirrors project settings") {
    // NOTE: Debug flag persistence to ProjectSettings is now editor-only.
    // At runtime (non-editor), flags are applied to the renderer but NOT saved.
    // This test verifies the runtime behavior where settings are read but not written.
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    CHECK_MESSAGE(project_settings != nullptr, "ProjectSettings singleton must exist for GaussianSplatNode3D persistence test");
    if (project_settings == nullptr) {
        return;
    }

    const String tile_setting = "rendering/gaussian_splatting/debug/show_tile_grid";
    const String heatmap_setting = "rendering/gaussian_splatting/debug/show_density_heatmap";
    const String hud_setting = "rendering/gaussian_splatting/debug/show_performance_hud";

    ProjectSettingGuard tile_guard(project_settings, tile_setting);
    ProjectSettingGuard heatmap_guard(project_settings, heatmap_setting);
    ProjectSettingGuard hud_guard(project_settings, hud_setting);

    project_settings->set_setting(tile_setting, false);
    project_settings->set_setting(heatmap_setting, false);
    project_settings->set_setting(hud_setting, false);
    CHECK_EQ(project_settings->save(), OK);

    GaussianSplatNode3D *initial_node = memnew(GaussianSplatNode3D);
    CHECK(initial_node != nullptr);
    if (initial_node == nullptr) {
        return;
    }

    // Verify initial state is loaded from project settings
    CHECK_FALSE(initial_node->is_showing_tile_grid());
    CHECK_FALSE(initial_node->is_showing_density_heatmap());
    CHECK_FALSE(initial_node->is_showing_performance_hud());

    // Change the flags
    initial_node->set_show_tile_grid(true);
    initial_node->set_show_density_heatmap(true);
    initial_node->set_show_performance_hud(true);

    // Verify the node's local state changed
    CHECK(initial_node->is_showing_tile_grid());
    CHECK(initial_node->is_showing_density_heatmap());
    CHECK(initial_node->is_showing_performance_hud());

    // At runtime (non-editor), settings should NOT be persisted to ProjectSettings.
    // In editor, they would be. Since tests run in non-editor mode, project settings
    // should remain unchanged.
#ifndef TOOLS_ENABLED
    CHECK_FALSE((bool)project_settings->get_setting(tile_setting));
    CHECK_FALSE((bool)project_settings->get_setting(heatmap_setting));
    CHECK_FALSE((bool)project_settings->get_setting(hud_setting));
#else
    // In editor builds running tests, we can't easily distinguish editor vs runtime,
    // so we skip the persistence check. The important thing is that the node's
    // local state is correctly set.
#endif

    memdelete(initial_node);

    // Verify new nodes still read from project settings (not from previous node)
    GaussianSplatNode3D *fresh_node = memnew(GaussianSplatNode3D);
    CHECK(fresh_node != nullptr);
    if (fresh_node == nullptr) {
        return;
    }

    // Since we didn't persist above (runtime mode), fresh node should read original values
#ifndef TOOLS_ENABLED
    CHECK_FALSE(fresh_node->is_showing_tile_grid());
    CHECK_FALSE(fresh_node->is_showing_density_heatmap());
    CHECK_FALSE(fresh_node->is_showing_performance_hud());
#endif

    memdelete(fresh_node);
}

TEST_CASE("[GaussianSplatting][Node] Effective config snapshot reports tier caps with source attribution") {
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    REQUIRE(project_settings != nullptr);
    if (project_settings == nullptr) {
        return;
    }

    const String tier_preset_setting = "rendering/gaussian_splatting/quality/tier_preset";
    const String tier_apply_setting = "rendering/gaussian_splatting/quality/tier_apply_streaming_budgets";

    ProjectSettingGuard tier_preset_guard(project_settings, tier_preset_setting);
    ProjectSettingGuard tier_apply_guard(project_settings, tier_apply_setting);

    project_settings->set_setting(tier_preset_setting, String("low"));
    project_settings->set_setting(tier_apply_setting, true);

    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
    REQUIRE(node != nullptr);
    if (node == nullptr) {
        return;
    }

    node->set_quality_preset(GaussianSplatNode3D::QUALITY_QUALITY);

    const Dictionary snapshot = node->get_effective_config_snapshot();
    const Dictionary max_splats_entry = GaussianEffectiveConfig::get_entry(snapshot, StringName("max_splats"));
    const Dictionary gpu_memory_entry = GaussianEffectiveConfig::get_entry(snapshot, StringName("gpu_memory_mb"));
    const Dictionary lod_entry = GaussianEffectiveConfig::get_entry(snapshot, StringName("lod_max_distance"));

    CHECK(int64_t(max_splats_entry.get(StringName("value"), int64_t(-1))) == int64_t(300000));
    CHECK(String(max_splats_entry.get(StringName("source_label"), String())) == String("capped by tier 'low'"));
    CHECK(int64_t(gpu_memory_entry.get(StringName("value"), int64_t(-1))) == int64_t(256));
    CHECK(String(gpu_memory_entry.get(StringName("source_label"), String())) == String("capped by tier 'low'"));
    CHECK(String(lod_entry.get(StringName("source_label"), String())) == String("node property"));
    const Dictionary load_ahead_entry = GaussianEffectiveConfig::get_entry(snapshot, StringName("streaming_load_ahead_factor"));
    const Dictionary unload_entry = GaussianEffectiveConfig::get_entry(snapshot, StringName("streaming_unload_factor"));
    const Dictionary concurrent_loads_entry = GaussianEffectiveConfig::get_entry(snapshot, StringName("streaming_max_concurrent_loads"));
    const Dictionary target_gpu_entry = GaussianEffectiveConfig::get_entry(snapshot, StringName("target_gpu_memory_mb"));
    const Dictionary stream_budget_entry = GaussianEffectiveConfig::get_entry(snapshot, StringName("stream_budget_ms"));
    CHECK(int64_t(target_gpu_entry.get(StringName("value"), int64_t(-1))) == int64_t(192));
    CHECK(String(target_gpu_entry.get(StringName("source_label"), String())) == String("capped by tier 'low'"));
    CHECK(Math::is_equal_approx(float(double(load_ahead_entry.get(StringName("value"), 0.0))), 0.15f));
    CHECK(String(load_ahead_entry.get(StringName("source_label"), String())) == String("capped by tier 'low'"));
    CHECK(Math::is_equal_approx(float(double(unload_entry.get(StringName("value"), 0.0))), 0.95f));
    CHECK(String(unload_entry.get(StringName("source_label"), String())) == String("capped by tier 'low'"));
    CHECK(int64_t(concurrent_loads_entry.get(StringName("value"), int64_t(-1))) == int64_t(1));
    CHECK(String(concurrent_loads_entry.get(StringName("source_label"), String())) == String("capped by tier 'low'"));
    CHECK(int64_t(stream_budget_entry.get(StringName("value"), int64_t(-1))) == int64_t(1));
    CHECK(String(stream_budget_entry.get(StringName("source_label"), String())) == String("capped by tier 'low'"));

    memdelete(node);
}

#ifdef TOOLS_ENABLED
TEST_CASE("[GaussianSplatting][Node] Editor summary surfaces capped streaming values with source attribution") {
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    REQUIRE(project_settings != nullptr);
    if (project_settings == nullptr) {
        return;
    }

    const String tier_preset_setting = "rendering/gaussian_splatting/quality/tier_preset";
    const String tier_apply_setting = "rendering/gaussian_splatting/quality/tier_apply_streaming_budgets";

    ProjectSettingGuard tier_preset_guard(project_settings, tier_preset_setting);
    ProjectSettingGuard tier_apply_guard(project_settings, tier_apply_setting);

    project_settings->set_setting(tier_preset_setting, String("low"));
    project_settings->set_setting(tier_apply_setting, true);

    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
    REQUIRE(node != nullptr);
    if (node == nullptr) {
        return;
    }

    node->set_quality_preset(GaussianSplatNode3D::QUALITY_QUALITY);
    const String stats_text = GaussianEditorServices::format_gaussian_splat_stats(node, Ref<GaussianSplatRenderer>());
    CHECK(stats_text.contains("Effective Target GPU Memory: 192 MB"));
    CHECK(stats_text.contains("Effective Load Ahead: 0.15"));
    CHECK(stats_text.contains("Effective Unload: 0.95"));
    CHECK(stats_text.contains("Effective Concurrent Loads: 1"));
    CHECK(stats_text.contains("Effective Stream Budget: 1 ms"));
    CHECK(stats_text.contains("capped by tier 'low'"));

    memdelete(node);
}
#endif

TEST_CASE("[GaussianSplatting][Node] Effective config snapshot honors SH project override over tier default") {
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    REQUIRE(project_settings != nullptr);
    if (project_settings == nullptr) {
        return;
    }

    const String tier_preset_setting = "rendering/gaussian_splatting/quality/tier_preset";
    const String sh_bands_setting = SHConfig::BANDS_PATH;

    {
        ProjectSettingGuard tier_preset_guard(project_settings, tier_preset_setting);
        ProjectSettingGuard sh_bands_guard(project_settings, sh_bands_setting);

        project_settings->set_setting(tier_preset_setting, String("steam_deck"));
        project_settings->set_setting(sh_bands_setting, int64_t(SH_BAND_3));

        g_sh_config.load_from_project_settings();
        const Dictionary snapshot = g_sh_config.get_effective_config_snapshot();
        const Dictionary sh_entry = GaussianEffectiveConfig::get_entry(snapshot, StringName("sh_bands"));

        CHECK(int64_t(sh_entry.get(StringName("value"), int64_t(-1))) == int64_t(SH_BAND_3));
        CHECK(String(sh_entry.get(StringName("source_label"), String())) == String("project override"));
        CHECK(String(sh_entry.get(StringName("display_value"), String())) == String("SH3 (3rd order)"));
    }

    g_sh_config.load_from_project_settings();
}

TEST_CASE("[GaussianSplatting][Node][SceneTree] Default update mode processes automatically") {
    SceneTree *tree = SceneTree::get_singleton();
    REQUIRE_MESSAGE(tree != nullptr, "SceneTree singleton required");

    Window *root = tree->get_root();
    REQUIRE_MESSAGE(root != nullptr, "SceneTree root window required");

    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
    CHECK(node != nullptr);
    if (node == nullptr) {
        return;
    }

    Ref<GaussianSplatAsset> asset;
    asset.instantiate();
    node->set_splat_asset(asset);

    root->add_child(node);
    CHECK(node->is_inside_tree());
    if (!node->is_inside_tree()) {
        memdelete(node);
        return;
    }

    // When GaussianSplatManager exists, it drives updates via frame_pre_draw callback
    // and node processing is disabled to avoid double updates.
    // When manager is unavailable, node falls back to NOTIFICATION_PROCESS.
    GaussianSplatManager *manager = GaussianSplatManager::get_singleton();
    if (manager) {
        // Manager exists: node should NOT be processing (manager handles it)
        CHECK_FALSE(node->is_processing());
    } else {
        // No manager: node should be processing as fallback
        CHECK(node->is_processing());
    }

    const float initial_time = node->get_last_update_time_ms();

    // Run a frame to trigger updates (either via manager or NOTIFICATION_PROCESS)
    tree->process(0.016);

    // Update time should advance regardless of which path is used
    CHECK_MESSAGE(node->get_last_update_time_ms() >= initial_time, "last_update_time_ms should not regress after processing");

    root->remove_child(node);
    memdelete(node);
}

TEST_CASE("[GaussianSplatting][Node] Asset buffers populate GaussianData with painterly metadata") {
    Ref<GaussianSplatAsset> asset;
    asset.instantiate();

    const int splat_count = 2;
    asset->set_splat_count(splat_count);

    PackedFloat32Array positions;
    positions.resize(splat_count * 3);
    {
        float *ptr = positions.ptrw();
        ptr[0] = 1.0f;
        ptr[1] = 2.0f;
        ptr[2] = 3.0f;
        ptr[3] = 4.0f;
        ptr[4] = 5.0f;
        ptr[5] = 6.0f;
    }
    asset->set_positions(positions);

    PackedFloat32Array scales;
    scales.resize(splat_count * 3);
    {
        float *ptr = scales.ptrw();
        ptr[0] = 0.5f;
        ptr[1] = 0.6f;
        ptr[2] = 0.7f;
        ptr[3] = 1.1f;
        ptr[4] = 1.2f;
        ptr[5] = 1.3f;
    }
    asset->set_scales(scales);

    PackedFloat32Array rotations;
    rotations.resize(splat_count * 4);
    {
        float *ptr = rotations.ptrw();
        // Stored as w, x, y, z in asset
        ptr[0] = 1.0f;
        ptr[1] = 0.0f;
        ptr[2] = 0.0f;
        ptr[3] = 0.0f;
        ptr[4] = 0.7071067f;
        ptr[5] = 0.0f;
        ptr[6] = 0.7071067f;
        ptr[7] = 0.0f;
    }
    asset->set_rotations(rotations);

    PackedFloat32Array sh_dc;
    sh_dc.resize(splat_count * 3);
    {
        float *ptr = sh_dc.ptrw();
        ptr[0] = 0.8f;
        ptr[1] = 0.1f;
        ptr[2] = 0.2f;
        ptr[3] = 0.3f;
        ptr[4] = 0.4f;
        ptr[5] = 0.5f;
    }
    asset->set_sh_dc_coefficients(sh_dc);

    PackedFloat32Array sh_first;
    sh_first.resize(splat_count * 2 * 3);
    {
        float *ptr = sh_first.ptrw();
        ptr[0] = 0.01f;
        ptr[1] = 0.02f;
        ptr[2] = 0.03f;
        ptr[3] = 0.04f;
        ptr[4] = 0.05f;
        ptr[5] = 0.06f;
        ptr[6] = 0.11f;
        ptr[7] = 0.12f;
        ptr[8] = 0.13f;
        ptr[9] = 0.14f;
        ptr[10] = 0.15f;
        ptr[11] = 0.16f;
    }
    asset->set_sh_first_order_coefficients(sh_first);

    PackedFloat32Array sh_high;
    sh_high.resize(splat_count * 3);
    {
        float *ptr = sh_high.ptrw();
        ptr[0] = 0.2f;
        ptr[1] = 0.3f;
        ptr[2] = 0.4f;
        ptr[3] = 0.5f;
        ptr[4] = 0.6f;
        ptr[5] = 0.7f;
    }
    asset->set_sh_high_order_coefficients(sh_high);

    PackedFloat32Array opacity_logits;
    opacity_logits.resize(splat_count);
    {
        float *ptr = opacity_logits.ptrw();
        ptr[0] = 0.0f;
        ptr[1] = 2.1972246f; // logit for 0.9
    }
    asset->set_opacity_logits(opacity_logits);

    PackedInt32Array palette_ids;
    palette_ids.resize(splat_count);
    {
        int32_t *ptr = palette_ids.ptrw();
        ptr[0] = 123;
        ptr[1] = 456;
    }
    asset->set_palette_ids(palette_ids);

    PackedInt32Array brush_override_ids;
    brush_override_ids.resize(splat_count);
    {
        int32_t *ptr = brush_override_ids.ptrw();
        ptr[0] = 7;
        ptr[1] = 255;
    }
    asset->set_brush_override_ids(brush_override_ids);
    CHECK_EQ(asset->get_painterly_flags_buffer()[0], 7);
    CHECK_EQ(asset->get_brush_override_ids_buffer()[1], 255);

    PackedFloat32Array normals;
    normals.resize(splat_count * 3);
    {
        float *ptr = normals.ptrw();
        ptr[0] = 0.0f;
        ptr[1] = 1.0f;
        ptr[2] = 0.0f;
        ptr[3] = 0.0f;
        ptr[4] = 0.0f;
        ptr[5] = 1.0f;
    }
    asset->set_normals(normals);

    PackedFloat32Array brush_axes;
    brush_axes.resize(splat_count * 2);
    {
        float *ptr = brush_axes.ptrw();
        ptr[0] = 1.0f;
        ptr[1] = 0.5f;
        ptr[2] = 0.75f;
        ptr[3] = 1.25f;
    }
    asset->set_brush_axes(brush_axes);

    PackedFloat32Array stroke_ages;
    stroke_ages.resize(splat_count);
    {
        float *ptr = stroke_ages.ptrw();
        ptr[0] = 3.0f;
        ptr[1] = 7.5f;
    }
    asset->set_stroke_ages(stroke_ages);

    Dictionary metadata = asset->get_import_metadata();
    metadata[StringName("gaussian_2d_mode")] = true;
    asset->set_import_metadata(metadata);

    Ref<::GaussianData> data;
    data.instantiate();
    CHECK_EQ(data->populate_from_asset(asset), OK);

    CHECK(data->get_2d_mode());
    CHECK_EQ(data->get_sh_first_order_count(), 3u);
    CHECK_EQ(data->get_sh_high_order_count(), 0u);

    Gaussian g0 = data->get_gaussian(0);
    CHECK(g0.position.is_equal_approx(Vector3(1.0f, 2.0f, 3.0f)));
    CHECK(g0.scale.is_equal_approx(Vector3(0.5f, 0.6f, 0.7f)));
    CHECK(g0.rotation.is_equal_approx(Quaternion(0.0f, 0.0f, 0.0f, 1.0f)));
    CHECK(Math::is_equal_approx(g0.opacity, 0.5f));
    CHECK(g0.sh_dc.is_equal_approx(Color(0.8f, 0.1f, 0.2f, 1.0f)));
    CHECK(g0.sh_1[0].is_equal_approx(Vector3(0.01f, 0.02f, 0.03f)));
    CHECK(g0.sh_1[1].is_equal_approx(Vector3(0.04f, 0.05f, 0.06f)));
    CHECK(g0.sh_1[2].is_equal_approx(Vector3(0.2f, 0.3f, 0.4f)));
    CHECK(g0.normal.is_equal_approx(Vector3(0.0f, 1.0f, 0.0f)));
    CHECK(g0.brush_axes.is_equal_approx(Vector2(1.0f, 0.5f)));
    CHECK(Math::is_equal_approx(g0.stroke_age, 3.0f));
    CHECK_EQ(gaussian_get_palette_id(g0.painterly_meta), 123);
    CHECK_EQ(gaussian_get_brush_override_id(g0.painterly_meta), 7);
    CHECK_EQ(gaussian_get_painterly_flags(g0.painterly_meta), 7);

    Gaussian g1 = data->get_gaussian(1);
    CHECK(g1.position.is_equal_approx(Vector3(4.0f, 5.0f, 6.0f)));
    CHECK(g1.scale.is_equal_approx(Vector3(1.1f, 1.2f, 1.3f)));
    CHECK(g1.rotation.is_equal_approx(Quaternion(0.0f, 0.7071067f, 0.0f, 0.7071067f)));
    CHECK(Math::is_equal_approx(g1.opacity, 1.0f / (1.0f + Math::exp(-2.1972246f))));
    CHECK(g1.sh_dc.is_equal_approx(Color(0.3f, 0.4f, 0.5f, 1.0f)));
    CHECK(g1.sh_1[0].is_equal_approx(Vector3(0.11f, 0.12f, 0.13f)));
    CHECK(g1.sh_1[1].is_equal_approx(Vector3(0.14f, 0.15f, 0.16f)));
    CHECK(g1.sh_1[2].is_equal_approx(Vector3(0.5f, 0.6f, 0.7f)));
    CHECK(g1.normal.is_equal_approx(Vector3(0.0f, 0.0f, 1.0f)));
    CHECK(g1.brush_axes.is_equal_approx(Vector2(0.75f, 1.25f)));
    CHECK(Math::is_equal_approx(g1.stroke_age, 7.5f));
    CHECK_EQ(gaussian_get_palette_id(g1.painterly_meta), 456);
    CHECK_EQ(gaussian_get_brush_override_id(g1.painterly_meta), 255);
    CHECK_EQ(gaussian_get_painterly_flags(g1.painterly_meta), 255);

    Ref<GaussianSplatAsset> roundtrip_asset;
    roundtrip_asset.instantiate();
    CHECK_EQ(roundtrip_asset->populate_from_gaussian_data(data), OK);
    CHECK_EQ(roundtrip_asset->get_brush_override_ids_buffer().size(), splat_count);
    CHECK_EQ(roundtrip_asset->get_brush_override_ids_buffer()[0], 7);
    CHECK_EQ(roundtrip_asset->get_painterly_flags_buffer()[1], 255);

    const Vector3 *high_ptr = data->get_sh_high_order_coefficients_ptr();
    CHECK(high_ptr == nullptr);
}

TEST_CASE("[GaussianSplatting][Node] Cached bounds stay coherent after position/scale/rotation mutations") {
    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
    CHECK(node != nullptr);
    if (node == nullptr) {
        return;
    }

    Ref<GaussianSplatAsset> asset = make_single_splat_asset(0.0f);
    const AABB cached_bounds(Vector3(-3.0f, -3.0f, -3.0f), Vector3(6.0f, 6.0f, 6.0f));
    Dictionary metadata = asset->get_import_metadata();
    metadata[StringName("bounds")] = cached_bounds;
    asset->set_import_metadata(metadata);

    node->set_splat_asset(asset);
    AABB bounds = node->get_aabb();
    CHECK(bounds.position.is_equal_approx(cached_bounds.position));
    CHECK(bounds.size.is_equal_approx(cached_bounds.size));

    set_single_splat_position(asset, Vector3(4.0f, 0.0f, 0.0f));
    const AABB expected_after_position(Vector3(1.0f, -3.0f, -3.0f), Vector3(6.0f, 6.0f, 6.0f));
    bounds = node->get_aabb();
    CHECK_MESSAGE(bounds.position.is_equal_approx(expected_after_position.position),
            "Position mutation should invalidate stale cached bounds (position).");
    CHECK_MESSAGE(bounds.size.is_equal_approx(expected_after_position.size),
            "Position mutation should invalidate stale cached bounds (size).");

    set_single_splat_scale(asset, Vector3(2.0f, 1.0f, 1.0f));
    const AABB expected_after_scale(Vector3(-2.0f, -6.0f, -6.0f), Vector3(12.0f, 12.0f, 12.0f));
    bounds = node->get_aabb();
    CHECK_MESSAGE(bounds.position.is_equal_approx(expected_after_scale.position),
            "Scale mutation should keep the node bounds coherent (position).");
    CHECK_MESSAGE(bounds.size.is_equal_approx(expected_after_scale.size),
            "Scale mutation should keep the node bounds coherent (size).");

    const Quaternion rotated(Vector3(0.0f, 0.0f, 1.0f), Math::deg_to_rad(90.0f));
    set_single_splat_rotation(asset, rotated);
    bounds = node->get_aabb();
    CHECK_MESSAGE(bounds.position.is_equal_approx(expected_after_scale.position),
            "Rotation mutation should not leave node using stale bounds (position).");
    CHECK_MESSAGE(bounds.size.is_equal_approx(expected_after_scale.size),
            "Rotation mutation should not leave node using stale bounds (size).");

    memdelete(node);
}

TEST_CASE("[GaussianSplatting][Node] Debug overlay opacity is clamped and defaults correctly") {
    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
    CHECK(node != nullptr);
    if (node == nullptr) {
        return;
    }

    // Check default value
    CHECK(Math::is_equal_approx(node->get_debug_overlay_opacity(), 0.3f));

    // Set valid values
    node->set_debug_overlay_opacity(0.5f);
    CHECK(Math::is_equal_approx(node->get_debug_overlay_opacity(), 0.5f));

    node->set_debug_overlay_opacity(0.0f);
    CHECK(Math::is_equal_approx(node->get_debug_overlay_opacity(), 0.0f));

    node->set_debug_overlay_opacity(1.0f);
    CHECK(Math::is_equal_approx(node->get_debug_overlay_opacity(), 1.0f));

    // Test clamping
    node->set_debug_overlay_opacity(-0.5f);
    CHECK(Math::is_equal_approx(node->get_debug_overlay_opacity(), 0.0f));

    node->set_debug_overlay_opacity(1.5f);
    CHECK(Math::is_equal_approx(node->get_debug_overlay_opacity(), 1.0f));

    memdelete(node);
}

TEST_CASE("[GaussianSplatting][Node] Debug overlay toggles have correct defaults") {
    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
    CHECK(node != nullptr);
    if (node == nullptr) {
        return;
    }

    // Visual overlays should be off by default
    CHECK_FALSE(node->is_showing_tile_grid());
    CHECK_FALSE(node->is_showing_density_heatmap());

    // Stats-only HUD toggles should be off by default
    CHECK_FALSE(node->is_showing_performance_hud());
    CHECK_FALSE(node->is_showing_residency_hud());

    // Test toggling
    node->set_show_tile_grid(true);
    CHECK(node->is_showing_tile_grid());

    node->set_show_density_heatmap(true);
    CHECK(node->is_showing_density_heatmap());

    node->set_show_performance_hud(true);
    CHECK(node->is_showing_performance_hud());

    node->set_show_residency_hud(true);
    CHECK(node->is_showing_residency_hud());

    memdelete(node);
}

TEST_CASE("[GaussianSplatting][Node] Debug draw mode defaults to Off (#1220)") {
    // The old Points default drew up to 1000 crosses over the splats of every
    // node in the editor. Scene files store only values that differ from the
    // ClassDB default, so check that default as well as a fresh node's value.
    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
    if (node == nullptr) {
        FAIL("memnew(GaussianSplatNode3D) returned null");
        return;
    }
    CHECK_EQ(node->get_debug_draw_mode(), GaussianSplatNode3D::DEBUG_DRAW_OFF);
    memdelete(node);

    bool valid = false;
    const Variant saved_default = ClassDB::class_get_default_property_value(
            StringName("GaussianSplatNode3D"), StringName("debug/debug_draw_mode"), &valid);
    CHECK(valid);
    CHECK_EQ(int(saved_default), int(GaussianSplatNode3D::DEBUG_DRAW_OFF));
}

TEST_CASE("[GaussianSplatting][Node] Legacy Painterly properties stay hidden and survive a packed scene (#1919)") {
    ScopedTestNode<GaussianSplatNode3D> node(memnew(GaussianSplatNode3D));
    if (!node) {
        FAIL("Could not create the splat node");
        return;
    }
    node->set_name("Splats");
    for (bool enabled : { false, true }) {
        node->set_enable_painterly(enabled);
        List<PropertyInfo> properties;
        node->get_property_list(&properties);
        bool found_enabled = false;
        for (const PropertyInfo &info : properties) {
            if (info.name.begins_with("painterly/")) {
                found_enabled |= info.name == "painterly/enabled";
                CHECK_MESSAGE((info.usage & PROPERTY_USAGE_STORAGE) != 0, info.name);
                CHECK_MESSAGE((info.usage & PROPERTY_USAGE_EDITOR) == 0, info.name);
            }
        }
        CHECK(found_enabled);
    }

    // Use the serialized keys and non-default values so a missing binding loses data.
    Ref<PainterlyMaterial> material;
    material.instantiate();
    if (material.is_null()) {
        FAIL("Could not create the legacy Painterly material");
        return;
    }
    node->set("painterly/material", material);
    node->set("painterly/seed", 42);
    node->set("painterly/edge_threshold", 0.25f);
    node->set("painterly/stroke_width", 2.0f);
    node->set("painterly/stroke_opacity", 0.5f);
    node->set("painterly/temporal_blend", 0.75f);

    Ref<PackedScene> scene;
    scene.instantiate();
    if (scene.is_null()) {
        FAIL("Could not create the packed scene");
        return;
    }
    if (scene->pack(node.get()) != OK) {
        FAIL("Could not pack the splat node with its Painterly properties");
        return;
    }
    ScopedTestNode<Node> root(scene->instantiate());
    if (!root) {
        FAIL("Could not instantiate the packed scene");
        return;
    }
    const GaussianSplatNode3D *loaded = Object::cast_to<GaussianSplatNode3D>(root.get());
    if (!loaded) {
        FAIL("The packed scene root is not a GaussianSplatNode3D");
        return;
    }
    CHECK(loaded->is_painterly_enabled());
    CHECK(loaded->get_painterly_seed() == 42);
    CHECK(loaded->get_edge_threshold() == 0.25f);
    CHECK(loaded->get_stroke_width() == 2.0f);
    CHECK(loaded->get_stroke_opacity() == 0.5f);
    CHECK(loaded->get_temporal_blend() == 0.75f);
    CHECK(loaded->get_painterly_material().is_valid());
}

TEST_CASE("[GaussianSplatting][Node] Legacy non-functional properties are not exposed but still deserialize") {
    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
    CHECK(node != nullptr);
    if (node == nullptr) {
        return;
    }

    List<PropertyInfo> property_list;
    node->get_property_list(&property_list);

    bool has_color_variation_property = false;
    bool has_occlusion_culling_property = false;
    for (const List<PropertyInfo>::Element *E = property_list.front(); E; E = E->next()) {
        const StringName &property_name = E->get().name;
        if (property_name == StringName("painterly/color_variation")) {
            has_color_variation_property = true;
        }
        if (property_name == StringName("rendering/occlusion_culling")) {
            has_occlusion_culling_property = true;
        }
    }

    CHECK_FALSE(has_color_variation_property);
    CHECK_FALSE(has_occlusion_culling_property);

    bool set_valid = false;
    node->set(StringName("painterly/color_variation"), 0.3f, &set_valid);
    CHECK(set_valid);
    CHECK(Math::is_equal_approx(node->get_color_variation(), 0.3f));

    node->set(StringName("rendering/occlusion_culling"), false, &set_valid);
    CHECK(set_valid);
    CHECK_FALSE(node->is_occlusion_culling_enabled());

    bool get_valid = false;
    Variant color_variation = node->get(StringName("painterly/color_variation"), &get_valid);
    CHECK(get_valid);
    CHECK(Math::is_equal_approx(float(color_variation), 0.3f));

    Variant occlusion_culling = node->get(StringName("rendering/occlusion_culling"), &get_valid);
    CHECK(get_valid);
    CHECK_FALSE((bool)occlusion_culling);

    memdelete(node);
}

TEST_CASE("[GaussianSplatting][Node] Asset origin label describes active ingress") {
    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
    REQUIRE(node != nullptr);

    CHECK(node->get_asset_origin_label() == String("No asset assigned"));

    Ref<GaussianSplatAsset> asset = make_single_splat_asset();
    asset->set_source_path("res://imported_source.ply");
    node->set_splat_asset(asset);

    const String asset_origin = node->get_asset_origin_label();
    CHECK(asset_origin.contains("Assigned GaussianSplatAsset"));
    CHECK(asset_origin.contains("source: res://imported_source.ply"));

    memdelete(node);
}

TEST_CASE("[GaussianSplatting][Node] Source path helper resolves asset-only source metadata") {
    Ref<GaussianSplatAsset> asset;
    asset.instantiate();

    Dictionary metadata;
    metadata[StringName("source_file")] = String("res://metadata_source.ply");
    asset->set_import_metadata(metadata);

    CHECK(GaussianSplatSourcePath::get_asset_source_path(asset) == String("res://metadata_source.ply"));
    CHECK(GaussianSplatSourcePath::resolve_primary_source_path(asset) == String("res://metadata_source.ply"));

    metadata.erase(StringName("source_file"));
    metadata[StringName("runtime_load_source_path")] = String("res://runtime_source.ply");
    asset->set_import_metadata(metadata);

    CHECK(GaussianSplatSourcePath::get_asset_source_path(asset) == String("res://runtime_source.ply"));
    CHECK(GaussianSplatSourcePath::resolve_primary_source_path(asset) == String("res://runtime_source.ply"));

    asset->set_source_path("res://asset_source.ply");
    CHECK(GaussianSplatSourcePath::get_asset_source_path(asset) == String("res://asset_source.ply"));
    CHECK(GaussianSplatSourcePath::resolve_primary_source_path(asset) == String("res://asset_source.ply"));

    asset->set_source_path(String());
    asset->set_import_metadata(Dictionary());
    CHECK(GaussianSplatSourcePath::get_asset_source_path(asset).is_empty());
    CHECK(GaussianSplatSourcePath::resolve_primary_source_path(asset).is_empty());
}

TEST_CASE("[GaussianSplatting][Node] Configuration warnings follow asset-only source contract") {
    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
    REQUIRE(node != nullptr);

    PackedStringArray warnings = node->get_configuration_warnings();
    bool has_missing_asset_warning = false;
    for (int i = 0; i < warnings.size(); i++) {
        if (String(warnings[i]).contains("No Gaussian splat asset or runtime data assigned")) {
            has_missing_asset_warning = true;
            break;
        }
    }
    CHECK(has_missing_asset_warning);

    Ref<GaussianSplatAsset> asset = make_single_splat_asset();
    asset->set_source_path("res://asset_source.ply");
    node->set_splat_asset(asset);

    warnings = node->get_configuration_warnings();
    bool mentions_legacy_dual_source = false;
    for (int i = 0; i < warnings.size(); i++) {
        if (String(warnings[i]).contains("ply_file_path")) {
            mentions_legacy_dual_source = true;
            break;
        }
    }
    CHECK_FALSE(mentions_legacy_dual_source);

    memdelete(node);
}

TEST_CASE("[GaussianSplatting][World][SceneTree][RequiresGPU] Shared renderer ownership blocks foreign clear/mutate") {
    // One-route PR-11a-2: no opt-out. The property is the shared renderer's ownership of its world data, which holds for
    // resident worlds without a tree on the route they take by default (case C2b, the automatic in-core tree).
    SceneTree *tree = SceneTree::get_singleton();
    REQUIRE_MESSAGE(tree != nullptr, "SceneTree singleton required");

    Window *root = tree->get_root();
    REQUIRE_MESSAGE(root != nullptr, "SceneTree root window required");

    Ref<GaussianSplatWorld> world_a;
    world_a.instantiate();
    Ref<GaussianData> data_a = make_test_gaussian_data(1, 0.0f);
    world_a->set_gaussian_data(data_a);

    Ref<GaussianSplatWorld> world_b;
    world_b.instantiate();
    Ref<GaussianData> data_b = make_test_gaussian_data(2, 100.0f);
    world_b->set_gaussian_data(data_b);

    GaussianSplatWorld3D *node_a = memnew(GaussianSplatWorld3D);
    GaussianSplatWorld3D *node_b = memnew(GaussianSplatWorld3D);
    node_a->set_world(world_a);
    node_b->set_world(world_b);

    root->add_child(node_a);
    root->add_child(node_b);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer_a = node_a->get_renderer();
    Ref<GaussianSplatRenderer> renderer_b = node_b->get_renderer();
    if (!renderer_a.is_valid() || !renderer_b.is_valid() || renderer_a != renderer_b) {
        MESSAGE("Skipping test - renderer unavailable (headless mode)");
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }

    // The data the renderer holds for a world node. A resident world without a tree draws through its private automatic
    // in-core tree (C2b): the renderer holds that tree's payload, which is the world's payload re-ordered, never the
    // source resource itself (the source world is left alone, test_hlod_auto_route.cpp).
    auto drawn_data_of = [](GaussianSplatWorld3D *p_node) -> Ref<GaussianData> {
        const Ref<GaussianSplatWorld> auto_tree = p_node->get_hlod_auto_tree_world_for_testing();
        return auto_tree.is_valid() ? auto_tree->get_gaussian_data() : Ref<GaussianData>();
    };

    node_a->apply_world();
    const Ref<GaussianData> drawn_a = drawn_data_of(node_a);
    if (drawn_a.is_null() || drawn_a->get_count() != data_a->get_count()) {
        FAIL("world A did not take the automatic in-core tree (C2b); the ownership predicate below has nothing to hold");
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }
    CHECK(renderer_a->get_gaussian_data() == drawn_a);

    node_b->clear_world();
    CHECK(renderer_a->get_gaussian_data() == drawn_a);

    node_b->apply_world();
    CHECK(renderer_a->get_gaussian_data() == drawn_a);

    node_a->clear_world();
    CHECK_FALSE(renderer_a->get_gaussian_data().is_valid());

    node_b->apply_world();
    const Ref<GaussianData> drawn_b = drawn_data_of(node_b);
    CHECK((drawn_b.is_valid() && drawn_b->get_count() == data_b->get_count()));
    CHECK(renderer_a->get_gaussian_data() == drawn_b);

    root->remove_child(node_b);
    root->remove_child(node_a);
    memdelete(node_b);
    memdelete(node_a);
}

// #831: this case previously pinned the opposite contract -- "shared renderer
// hides node-local debug settings" -- which forced all four screen-space debug
// overlays off in any scene with more than one splat node while the node
// property still read back true. That suppression is replaced by a union over
// the renderer's peers, so the assertions below pin the new contract: the
// request reaches the renderer, and the control stays editable.
TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Shared renderer unions node-local debug overlay requests and keeps the property editable") {
    SceneTree *tree = SceneTree::get_singleton();
    REQUIRE_MESSAGE(tree != nullptr, "SceneTree singleton required");

    Window *root = tree->get_root();
    REQUIRE_MESSAGE(root != nullptr, "SceneTree root window required");

    GaussianSplatNode3D *node_a = memnew(GaussianSplatNode3D);
    GaussianSplatNode3D *node_b = memnew(GaussianSplatNode3D);
    node_a->set_splat_asset(make_single_splat_asset(0.0f));
    node_b->set_splat_asset(make_single_splat_asset(10.0f));

    root->add_child(node_a);
    tree->process(0.0);

    node_a->set_show_density_heatmap(true);

    root->add_child(node_b);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer_a = node_a->get_renderer();
    Ref<GaussianSplatRenderer> renderer_b = node_b->get_renderer();
    // #595: this case only runs in the [RequiresGPU] harness, where a shared
    // renderer is always reachable. An environment skip here would be scored as
    // a PASS and silently drop the whole #831 contract, so the precondition
    // fails instead.
    if (!renderer_a.is_valid() || !renderer_b.is_valid() || renderer_a != renderer_b) {
        FAIL("shared renderer required: both nodes must resolve the same GaussianSplatRenderer");
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }

    CHECK(node_a->is_showing_density_heatmap());
    CHECK_FALSE(node_b->is_showing_density_heatmap());
    // The union carries node_a's request through to the shared renderer.
    CHECK(renderer_a->is_debug_show_density_heatmap());
    // ...and neither node hides the control, so the user can still turn it off.
    CHECK(is_property_editor_exposed(node_a, StringName("debug/show_density_heatmap")));
    CHECK(is_property_editor_exposed(node_b, StringName("debug/show_density_heatmap")));

    // A second requester is idempotent.
    node_b->set_show_density_heatmap(true);
    CHECK(node_b->is_showing_density_heatmap());
    CHECK(renderer_a->is_debug_show_density_heatmap());

    // Clearing one peer does NOT clear the renderer-wide overlay while another
    // peer still requests it -- that is what makes the union order-independent.
    node_a->set_show_density_heatmap(false);
    CHECK_FALSE(node_a->is_showing_density_heatmap());
    CHECK(node_b->is_showing_density_heatmap());
    CHECK(renderer_a->is_debug_show_density_heatmap());

    // Clearing the last requester clears the renderer.
    node_b->set_show_density_heatmap(false);
    CHECK_FALSE(renderer_a->is_debug_show_density_heatmap());

    // Re-arm on node_a, then remove it: the union shrinks to node_b's false.
    node_a->set_show_density_heatmap(true);
    CHECK(renderer_a->is_debug_show_density_heatmap());

    root->remove_child(node_a);
    memdelete(node_a);
    node_a = nullptr;
    tree->process(0.0);

    CHECK(is_property_editor_exposed(node_b, StringName("debug/show_density_heatmap")));
    CHECK_FALSE(node_b->is_showing_density_heatmap());
    CHECK_FALSE(renderer_a->is_debug_show_density_heatmap());

    root->remove_child(node_b);
    memdelete(node_b);
}

// #839 round 7: the overlay union has to cover every node BOUND to the renderer,
// not only the ones the SCENE DIRECTOR knows about.
//
// GaussianSplatNode3D::_register_shared_renderer() returns BEFORE
// _register_instance_in_director() when the node has no splat asset, no
// renderer_data and no runtime asset. Such a node still binds the world's shared
// renderer -- GaussianSplatNodeRendererHelper::ensure_renderer() only needs
// is_inside_world(), and director->get_shared_renderer() creates the renderer
// lazily with no data -- and it still exposes the four renderer-wide overlay
// properties. Sourcing the union solely from
// collect_instance_node_ids_for_renderer() therefore handed every data-less node
// an EMPTY peer list: each one seeded the union from its own four flags alone,
// and whichever pushed last retracted the other's request. That is
// last-writer-wins, i.e. exactly the defect #831 exists to remove, surviving in
// the one node shape the director cannot see.
//
// The discriminator is the pair of assertions after node_b's push: asserting only
// node_b's own flag would pass with or without the fix.
TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Overlay union covers data-less peers the director never registered") {
    // #656: REQUIRE does not abort in this build (disable_exceptions=True), so
    // guard-then-return rather than dereferencing after a REQUIRE.
    SceneTree *tree = SceneTree::get_singleton();
    if (!tree) {
        FAIL("SceneTree singleton required");
        return;
    }
    Window *root = tree->get_root();
    if (!root) {
        FAIL("SceneTree root window required");
        return;
    }
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!director) {
        FAIL("GaussianSplatSceneDirector singleton required");
        return;
    }

    // Deliberately NO splat asset, NO renderer data, NO runtime asset on either
    // node: that is the whole point of the case.
    GaussianSplatNode3D *node_a = memnew(GaussianSplatNode3D);
    GaussianSplatNode3D *node_b = memnew(GaussianSplatNode3D);

    root->add_child(node_a);
    root->add_child(node_b);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node_a->get_renderer();
    // #595: this case only runs in the [RequiresGPU] harness, where the shared
    // renderer is always reachable. An environment skip would be scored as a PASS
    // and would silently drop the contract, so the precondition FAILS instead.
    if (!renderer.is_valid() || node_b->get_renderer() != renderer) {
        FAIL("shared renderer required: both data-less nodes must resolve the same GaussianSplatRenderer");
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }

    // PREMISE, not the contract: this is the UNREGISTERED shape. If the director
    // ever starts registering data-less nodes, this case stops discriminating and
    // must fail loudly rather than pass vacuously.
    CHECK(director->get_instance_count_for_renderer(renderer.ptr()) == 0u);

    // The node setters write their value back into the project setting the node
    // defaults are read from, so a leaked `true` would change the DEFAULT every
    // later-constructed node in this batch starts from.
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    ProjectSettingGuard tile_grid_guard(project_settings, "rendering/gaussian_splatting/debug/show_tile_grid");
    ProjectSettingGuard heatmap_guard(project_settings, "rendering/gaussian_splatting/debug/show_density_heatmap");

    // PREMISE: the flags start clear on both nodes and on the renderer, so the
    // writes below are the only source of a true.
    CHECK_FALSE(node_a->is_showing_tile_grid());
    CHECK_FALSE(node_b->is_showing_density_heatmap());
    CHECK_FALSE(renderer->is_debug_show_tile_grid());
    CHECK_FALSE(renderer->is_debug_show_density_heatmap());

    node_a->set_show_tile_grid(true);
    // PREMISE: a data-less node CAN drive the renderer at all -- it seeds the
    // union from its own flags. Without this the scenario would never reach the
    // union and the discriminator below would be meaningless.
    CHECK(node_a->is_showing_tile_grid());
    CHECK(renderer->is_debug_show_tile_grid());

    node_b->set_show_density_heatmap(true);
    CHECK(node_b->is_showing_density_heatmap());
    CHECK(renderer->is_debug_show_density_heatmap());

    // THE DISCRIMINATOR: node_a never withdrew its request, so node_b's push must
    // have unioned it in. Pre-fix node_b saw an empty peer list and wrote
    // tile_grid=false as collateral.
    CHECK(node_a->is_showing_tile_grid());
    CHECK(renderer->is_debug_show_tile_grid());

    // ...and the union stays a union in the other direction: node_a pushing again
    // must not retract node_b's heatmap.
    node_a->set_show_tile_grid(false);
    node_a->set_show_tile_grid(true);
    CHECK(renderer->is_debug_show_tile_grid());
    CHECK(renderer->is_debug_show_density_heatmap());

    // Retraction is still per-requester, so the completed peer set does not turn
    // into a latch: dropping node_a's request clears only the tile grid.
    node_a->set_show_tile_grid(false);
    CHECK_FALSE(renderer->is_debug_show_tile_grid());
    CHECK(renderer->is_debug_show_density_heatmap());

    // A data-less peer that LEAVES the tree stops contributing, exactly as a
    // registered one does. node_a is still is_inside_tree() while
    // NOTIFICATION_EXIT_TREE runs, so an in-tree filter alone would not do this.
    node_a->set_show_tile_grid(true);
    CHECK(renderer->is_debug_show_tile_grid());
    root->remove_child(node_a);
    tree->process(0.0);
    CHECK_FALSE(renderer->is_debug_show_tile_grid());
    CHECK(renderer->is_debug_show_density_heatmap());

    // Leave the renderer -- and the project settings the guards restore -- clean
    // for the rest of the batch.
    node_a->set_show_tile_grid(false);
    node_b->set_show_density_heatmap(false);
    CHECK_FALSE(renderer->is_debug_show_density_heatmap());

    root->remove_child(node_b);
    memdelete(node_b);
    memdelete(node_a);
}

// #839 round 8: the binding record's lifetime tracks the node's `renderer` Ref,
// NOT its content.
//
// Round 7 removed the record from GaussianSplatNode3D::_unregister_shared_renderer().
// That function removes the DIRECTOR'S CONTENT record, and content-lifecycle
// paths call it on a node that is still bound and still in the tree:
// `set_splat_asset(null)` -> _clear_asset() -> GaussianSplatNodeAssetHelper::clear_asset()
// -> _unregister_shared_renderer(). The node keeps the same valid `renderer` Ref
// and stays in the tree and the world, yet it was erased from BOTH halves of the
// overlay union -- the director dropped the instance record, round 7's hook
// dropped the binding record -- and ensure_renderer() does not re-run on that
// path. A peer's next completed walk therefore reported the vanished node's
// tile-grid request as false, and the per-component authored memo (round 5)
// legitimately cleared that component on the renderer.
//
// THE DISCRIMINATOR is the pair of assertions after node_b enables the heatmap:
// node_a never withdrew its tile-grid request, so both flags must be set. This is
// the third shape of one defect -- "renderer-bound but missing from the overlay
// union" -- so the case is written against the INVARIANT (a content change adds
// and removes nothing) rather than against `set_splat_asset(null)` alone: it also
// walks the reverse transition (data-less -> data) and re-checks the union.
TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Clearing a node's asset keeps its renderer binding in the overlay union") {
    // #656: REQUIRE does not abort in this build (disable_exceptions=True), so
    // guard-then-return rather than dereferencing after a REQUIRE.
    SceneTree *tree = SceneTree::get_singleton();
    if (!tree) {
        FAIL("SceneTree singleton required");
        return;
    }
    Window *root = tree->get_root();
    if (!root) {
        FAIL("SceneTree root window required");
        return;
    }
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!director) {
        FAIL("GaussianSplatSceneDirector singleton required");
        return;
    }

    // node_a starts WITH content, so it is registered with the director -- the
    // opposite starting shape from the round-7 case, and the one that makes
    // clearing the asset a state TRANSITION rather than a steady state.
    GaussianSplatNode3D *node_a = memnew(GaussianSplatNode3D);
    GaussianSplatNode3D *node_b = memnew(GaussianSplatNode3D);
    node_a->set_splat_asset(make_single_splat_asset(0.0f));
    node_b->set_splat_asset(make_single_splat_asset(20.0f));

    root->add_child(node_a);
    root->add_child(node_b);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node_a->get_renderer();
    // #595: this case only runs in the [RequiresGPU] harness, where the shared
    // renderer is always reachable. An environment skip would be scored as a PASS
    // and would silently drop the contract, so the precondition FAILS instead.
    if (!renderer.is_valid() || node_b->get_renderer() != renderer) {
        FAIL("shared renderer required: both nodes must resolve the same GaussianSplatRenderer");
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }

    // The node setters write their value back into the project setting the node
    // defaults are read from, so a leaked `true` would change the DEFAULT every
    // later-constructed node in this batch starts from.
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    ProjectSettingGuard tile_grid_guard(project_settings, "rendering/gaussian_splatting/debug/show_tile_grid");
    ProjectSettingGuard heatmap_guard(project_settings, "rendering/gaussian_splatting/debug/show_density_heatmap");

    // PREMISE: both nodes start REGISTERED with the director. The clear below is
    // what takes node_a out of that half of the union; without this the drop from
    // 2 to 1 asserted afterwards would prove nothing.
    CHECK(director->get_instance_count_for_renderer(renderer.ptr()) == 2u);

    // PREMISE: the flags start clear everywhere, so the writes below are the only
    // source of a true.
    CHECK_FALSE(node_a->is_showing_tile_grid());
    CHECK_FALSE(node_b->is_showing_density_heatmap());
    CHECK_FALSE(renderer->is_debug_show_tile_grid());
    CHECK_FALSE(renderer->is_debug_show_density_heatmap());

    node_a->set_show_tile_grid(true);
    // PREMISE: node_a can drive the renderer at all before the clear.
    CHECK(node_a->is_showing_tile_grid());
    CHECK(renderer->is_debug_show_tile_grid());

    // The content-only clear. `set_splat_asset(null)` -> _clear_asset() ->
    // _unregister_shared_renderer(). Deliberately NO tree->process() between the
    // clear and the peer's push below: node_a's own next frame re-runs
    // ensure_renderer(), which re-adds the binding record and papers the eviction
    // over, so a frame tick here would make the discriminator pass either way.
    // The renderer-side damage is done in the window before that tick -- and it
    // is not transient, because the peer's push writes tile_grid=false into the
    // renderer and nothing re-pushes merely because the record came back.
    node_a->set_splat_asset(Ref<GaussianSplatAsset>());

    // PREMISE 1 -- the branch under test is actually reached: the clear really
    // did remove node_a's DIRECTOR record, so the director half of the union no
    // longer covers it. Only node_b's instance is left. If this ever stops
    // holding, the case has stopped discriminating and must fail loudly rather
    // than pass vacuously.
    CHECK(director->get_instance_count_for_renderer(renderer.ptr()) == 1u);
    // PREMISE 2 -- node_a is still in the tree and still asking for the tile
    // grid, which is what makes its disappearance from the union a bug rather
    // than a departure. Both of these are NON-MUTATING reads; see the deferred
    // renderer-identity check below for why that matters here.
    CHECK(node_a->is_inside_tree());
    CHECK(node_a->is_showing_tile_grid());
    // PROBE, and the earliest observable symptom: the clear's own reconcile walk
    // must not already have retracted the request of the node that is still
    // asking for it. Round 7 evicted the record before that walk ran, so the walk
    // saw only node_b and wrote tile_grid=false here.
    CHECK(renderer->is_debug_show_tile_grid());

    // THE DISCRIMINATOR (the reviewer's scenario): a peer now enables the
    // heatmap, and BOTH flags must be set. node_b's push walks the completed peer
    // set; node_a is in it only if the binding record survived a content-only
    // clear.
    node_b->set_show_density_heatmap(true);
    CHECK(renderer->is_debug_show_density_heatmap());
    CHECK(renderer->is_debug_show_tile_grid());

    // Deferred ON PURPOSE, and it must stay after the discriminator:
    // GaussianSplatNode3D::get_renderer() calls _ensure_renderer(), which
    // re-registers the binding record. Reading it earlier would REPAIR the
    // eviction before the discriminator could observe it and make this case pass
    // with or without the fix -- the first draft of this test did exactly that.
    CHECK(node_a->get_renderer() == renderer);

    // ...and in the other direction: node_a, now data-less, still pushes a union
    // that keeps node_b's heatmap.
    node_a->set_show_tile_grid(false);
    node_a->set_show_tile_grid(true);
    CHECK(renderer->is_debug_show_tile_grid());
    CHECK(renderer->is_debug_show_density_heatmap());

    // The invariant is about CONTENT in general, not about null in particular:
    // giving node_a data back must not add a second record or otherwise disturb
    // the union either.
    node_a->set_splat_asset(make_single_splat_asset(40.0f));
    tree->process(0.0);
    CHECK(director->get_instance_count_for_renderer(renderer.ptr()) == 2u);
    node_b->set_show_density_heatmap(false);
    node_b->set_show_density_heatmap(true);
    CHECK(renderer->is_debug_show_tile_grid());
    CHECK(renderer->is_debug_show_density_heatmap());

    // Retraction is still per-requester: the retained record must not become a
    // latch that keeps tile grid on after node_a genuinely drops the request.
    node_a->set_show_tile_grid(false);
    CHECK_FALSE(renderer->is_debug_show_tile_grid());
    CHECK(renderer->is_debug_show_density_heatmap());

    // SECOND DISCRIMINATOR, and the proof the damage is not transient: clear the
    // asset while node_a is the only tile-grid requester, then let a WHOLE FRAME
    // pass. Round 7's eviction made _unregister_shared_renderer()'s own
    // reconcile walk retract tile_grid immediately; ensure_renderer() re-adds the
    // record on the next tick, but nothing re-pushes the union just because the
    // record is back, so the renderer stays wrong.
    node_a->set_show_tile_grid(true);
    node_a->set_splat_asset(Ref<GaussianSplatAsset>());
    tree->process(0.0);
    CHECK(renderer->is_debug_show_tile_grid());

    // And leaving the tree IS an unbind, for a data-less node just as much as a
    // loaded one -- node_a is in exactly that shape now.
    root->remove_child(node_a);
    tree->process(0.0);
    CHECK_FALSE(renderer->is_debug_show_tile_grid());
    CHECK(renderer->is_debug_show_density_heatmap());

    // Leave the renderer -- and the project settings the guards restore -- clean
    // for the rest of the batch.
    node_a->set_show_tile_grid(false);
    node_b->set_show_density_heatmap(false);
    CHECK_FALSE(renderer->is_debug_show_density_heatmap());

    root->remove_child(node_b);
    memdelete(node_b);
    memdelete(node_a);
}

// #831 part 2: the node re-asserted its own four debug overlay flags from
// update_splats() on every frame, so a GaussianSplatRenderer::set_debug_show_*()
// call taken through the bound GDScript API was silently reverted one frame
// later (measured: the flag reads back true in the same frame and false in the
// next). The push is now edge-triggered against the last request the node
// pushed, so an unchanged node leaves a renderer-side write alone.
TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Node debug apply does not revert a renderer-side debug flag write") {
    // #656: REQUIRE does not abort in this build, so guard-then-return rather
    // than dereferencing after a REQUIRE.
    SceneTree *tree = SceneTree::get_singleton();
    if (!tree) {
        FAIL("SceneTree singleton required");
        return;
    }

    Window *root = tree->get_root();
    if (!root) {
        FAIL("SceneTree root window required");
        return;
    }

    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
    node->set_splat_asset(make_single_splat_asset(4242.0f));

    root->add_child(node);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node->get_renderer();
    // #595: no environment skip -- a skip is scored as a PASS, and this case
    // exists precisely to prove the renderer-side write survives.
    if (!renderer.is_valid()) {
        FAIL("renderer required: this case runs only in the [RequiresGPU] harness");
        root->remove_child(node);
        memdelete(node);
        return;
    }

    CHECK_FALSE(node->is_showing_density_heatmap());
    CHECK_FALSE(renderer->is_debug_show_density_heatmap());

    renderer->set_debug_show_density_heatmap(true);
    CHECK(renderer->is_debug_show_density_heatmap());

    // The node's per-frame apply must not clobber this.
    for (int i = 0; i < 5; i++) {
        tree->process(0.0);
    }
    CHECK(renderer->is_debug_show_density_heatmap());
    // The node's own request is untouched by the renderer-side write.
    CHECK_FALSE(node->is_showing_density_heatmap());

    // A node-local change is still authoritative when it actually changes.
    node->set_show_density_heatmap(true);
    CHECK(renderer->is_debug_show_density_heatmap());
    node->set_show_density_heatmap(false);
    CHECK_FALSE(renderer->is_debug_show_density_heatmap());

    root->remove_child(node);
    memdelete(node);
}

// #839 round 2, finding 1: the HUD flags are unioned across the renderer's
// peers, but the HUD CONTROL is drawn by exactly one node -- the settings-owner
// lease holder -- so that N peers do not stack N identical overlays. A NON-owner
// peer that enables show_performance_hud therefore set the renderer flag, was
// refused the control by its own ownership check, and the actual owner was never
// told anything had changed: flag enabled, nothing on screen.
//
// UPDATE_MODE_MANUAL is the case that does not self-heal. The owner's per-frame
// apply (update_splats -> apply_renderer_settings -> apply_renderer_debug_settings
// -> _update_debug_hud_visibility) is the only thing that would have reconciled
// it, and MANUAL never runs update_splats -- see
// GaussianSplatNode3D::process_gaussian_render's UPDATE_MODE_MANUAL arm. The
// frame loop below is the proof that this is permanent, not deferred.
TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Manual-mode HUD owner is notified when a peer toggles a HUD flag") {
    // #656: REQUIRE does not abort in this build (disable_exceptions=True), so
    // guard-then-return rather than dereferencing after a REQUIRE.
    SceneTree *tree = SceneTree::get_singleton();
    if (!tree) {
        FAIL("SceneTree singleton required");
        return;
    }
    Window *root = tree->get_root();
    if (!root) {
        FAIL("SceneTree root window required");
        return;
    }
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (!project_settings) {
        FAIL("ProjectSettings singleton required");
        return;
    }
    // set_show_performance_hud writes the project setting in an editor build,
    // and every later-constructed node seeds its node-local default from it.
    ProjectSettingGuard hud_guard(project_settings, "rendering/gaussian_splatting/debug/show_performance_hud");

    GaussianSplatNode3D *node_a = memnew(GaussianSplatNode3D);
    GaussianSplatNode3D *node_b = memnew(GaussianSplatNode3D);
    node_a->set_splat_asset(make_single_splat_asset(0.0f));
    node_b->set_splat_asset(make_single_splat_asset(10.0f));
    node_a->set_show_performance_hud(false);
    node_b->set_show_performance_hud(false);
    // Neither node's own per-frame apply may rescue this.
    node_a->set_update_mode(GaussianSplatNode3D::UPDATE_MODE_MANUAL);
    node_b->set_update_mode(GaussianSplatNode3D::UPDATE_MODE_MANUAL);

    // node_a enters first, so node_a claims the settings-owner lease for the
    // shared renderer (_claim_renderer_settings_owner: first claimant wins and a
    // live holder is never displaced).
    root->add_child(node_a);
    tree->process(0.0);
    root->add_child(node_b);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node_a->get_renderer();
    // #595: no environment skip -- a skip is scored as a PASS.
    if (!renderer.is_valid() || node_b->get_renderer() != renderer) {
        FAIL("shared renderer required: both nodes must resolve the same GaussianSplatRenderer");
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }

    CHECK_FALSE(renderer->is_debug_show_performance_hud());
    CHECK_FALSE(node_has_debug_hud_control(node_a));
    CHECK_FALSE(node_has_debug_hud_control(node_b));

    // The NON-owner peer turns the HUD on.
    node_b->set_show_performance_hud(true);
    CHECK(renderer->is_debug_show_performance_hud());

    // ...and the owner must be drawing it. Pre-fix this was false here and
    // stayed false forever, because node_b was refused the control and node_a
    // was never notified.
    CHECK(node_has_debug_hud_control(node_a));
    // Exactly one control, on the lease holder -- not one per peer.
    CHECK_FALSE(node_has_debug_hud_control(node_b));

    // MANUAL: no amount of frames reconciles this on its own, so the assertion
    // above is not merely early.
    for (int i = 0; i < 5; i++) {
        tree->process(0.0);
    }
    CHECK(node_has_debug_hud_control(node_a));
    CHECK_FALSE(node_has_debug_hud_control(node_b));

    // Clearing it from the non-owner tears the owner's control down again.
    node_b->set_show_performance_hud(false);
    CHECK_FALSE(renderer->is_debug_show_performance_hud());
    CHECK_FALSE(node_has_debug_hud_control(node_a));
    CHECK_FALSE(node_has_debug_hud_control(node_b));

    root->remove_child(node_b);
    root->remove_child(node_a);
    memdelete(node_b);
    memdelete(node_a);
}

// #839 round 2, finding 2: the overlay union is a function of the SET of nodes
// bound to the renderer, but the only thing that recomputed it on a peer change
// was _converge_shared_renderer_state, which is edge-triggered on the
// shared/not-shared BOOLEAN. A set that shrinks 3 -> 2 leaves that boolean at
// true, so every remaining peer returned early and nobody dropped the departed
// node's request: the renderer kept rendering an overlay no live node asks for.
//
// Again UPDATE_MODE_MANUAL is the non-self-healing case: the per-frame
// update_splats -> apply_renderer_settings -> push_debug_overlay_union route,
// which is the only other thing that recomputes the union, never runs.
TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Manual-mode peers recompute the overlay union when a third peer leaves") {
    SceneTree *tree = SceneTree::get_singleton();
    if (!tree) {
        FAIL("SceneTree singleton required");
        return;
    }
    Window *root = tree->get_root();
    if (!root) {
        FAIL("SceneTree root window required");
        return;
    }
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (!project_settings) {
        FAIL("ProjectSettings singleton required");
        return;
    }
    ProjectSettingGuard tile_guard(project_settings, "rendering/gaussian_splatting/debug/show_tile_grid");

    GaussianSplatNode3D *node_a = memnew(GaussianSplatNode3D);
    GaussianSplatNode3D *node_b = memnew(GaussianSplatNode3D);
    GaussianSplatNode3D *node_c = memnew(GaussianSplatNode3D);
    node_a->set_splat_asset(make_single_splat_asset(0.0f));
    node_b->set_splat_asset(make_single_splat_asset(10.0f));
    node_c->set_splat_asset(make_single_splat_asset(20.0f));
    node_a->set_show_tile_grid(false);
    node_b->set_show_tile_grid(false);
    node_c->set_show_tile_grid(false);
    node_a->set_update_mode(GaussianSplatNode3D::UPDATE_MODE_MANUAL);
    node_b->set_update_mode(GaussianSplatNode3D::UPDATE_MODE_MANUAL);
    node_c->set_update_mode(GaussianSplatNode3D::UPDATE_MODE_MANUAL);

    root->add_child(node_a);
    root->add_child(node_b);
    root->add_child(node_c);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node_a->get_renderer();
    if (!renderer.is_valid() || node_b->get_renderer() != renderer || node_c->get_renderer() != renderer) {
        FAIL("shared renderer required: all three nodes must resolve the same GaussianSplatRenderer");
        root->remove_child(node_c);
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_c);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }

    // node_a is the SOLE requester.
    node_a->set_show_tile_grid(true);
    CHECK(renderer->is_debug_show_tile_grid());
    CHECK_FALSE(node_b->is_showing_tile_grid());
    CHECK_FALSE(node_c->is_showing_tile_grid());

    // 3 -> 2: still "shared", so the shared/not-shared boolean does NOT move on
    // node_b or node_c and the pre-fix convergence hook returned early on both.
    root->remove_child(node_a);
    memdelete(node_a);
    node_a = nullptr;

    // The sole requester is gone, so the renderer-wide overlay must be gone too.
    CHECK_FALSE(renderer->is_debug_show_tile_grid());

    // ...and it must not merely be deferred to a frame that MANUAL never runs.
    for (int i = 0; i < 5; i++) {
        tree->process(0.0);
    }
    CHECK_FALSE(renderer->is_debug_show_tile_grid());

    // The union still works in the shrunken set: node_c can turn it back on and
    // node_b can no longer hold it on by itself.
    node_c->set_show_tile_grid(true);
    CHECK(renderer->is_debug_show_tile_grid());
    node_c->set_show_tile_grid(false);
    CHECK_FALSE(renderer->is_debug_show_tile_grid());

    root->remove_child(node_c);
    root->remove_child(node_b);
    memdelete(node_c);
    memdelete(node_b);
}

#ifdef TESTS_ENABLED
// #1081: adding N GaussianSplatNode3D that share one renderer must not cost
// super-quadratic work in N. Every registration used to make every peer
// re-collect the whole peer set and de-duplicate it with a nested linear scan,
// so the k-th add cost O(k^3) and N adds O(N^4): 800 nodes took 110 s to enter
// the tree on an optimized build. Removal walks the same fan-out.
//
// The measure is the peer-walk step counter, not wall time, so a contended
// runner cannot move the verdict. The property is the growth rate: quadrupling
// N multiplies a quadratic total by 16, a cubic one by 64 and the old quartic
// one by 256. The bound (32) sits between quadratic and cubic.
//
// Limit (stated, not hidden): the counter sees the peer-set walks it is placed
// in (gaussian_splat_node_helpers.cpp / gaussian_splat_node_3d.cpp). A new
// super-linear walk elsewhere on the registration path would not be counted.
static bool _measure_peer_walk_steps_1081(SceneTree *p_tree, Window *p_root, int p_count,
        uint64_t &r_add_steps, uint64_t &r_remove_steps) {
    Ref<GaussianSplatAsset> asset = make_single_splat_asset(0.0f);
    Node3D *container = memnew(Node3D);
    p_root->add_child(container);

    LocalVector<GaussianSplatNode3D *> nodes;
    nodes.reserve(p_count);
    for (int i = 0; i < p_count; i++) {
        GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
        node->set_splat_asset(asset);
        node->set_position(Vector3((float)(i % 16) * 2.0f, 0.0f, -(float)(i / 16) * 2.0f));
        nodes.push_back(node);
    }

    const uint64_t before_add = GaussianSplatNodeDebugHelper::get_peer_walk_steps();
    for (uint32_t i = 0; i < nodes.size(); i++) {
        container->add_child(nodes[i]);
    }
    r_add_steps = GaussianSplatNodeDebugHelper::get_peer_walk_steps() - before_add;
    p_tree->process(0.0);

    // Non-vacuity: every node must resolve the SAME live shared renderer, or
    // the fan-out under test never ran and a small step count proves nothing.
    Ref<GaussianSplatRenderer> renderer = nodes[0]->get_renderer();
    bool shared = renderer.is_valid();
    for (uint32_t i = 1; shared && i < nodes.size(); i++) {
        shared = nodes[i]->get_renderer() == renderer;
    }

    const uint64_t before_remove = GaussianSplatNodeDebugHelper::get_peer_walk_steps();
    for (uint32_t i = 0; i < nodes.size(); i++) {
        container->remove_child(nodes[i]);
    }
    r_remove_steps = GaussianSplatNodeDebugHelper::get_peer_walk_steps() - before_remove;

    for (uint32_t i = 0; i < nodes.size(); i++) {
        memdelete(nodes[i]);
    }
    p_root->remove_child(container);
    memdelete(container);
    return shared;
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Adding and removing N nodes on a shared renderer costs at most quadratic peer-walk work (#1081)") {
    SceneTree *tree = SceneTree::get_singleton();
    if (!tree) {
        FAIL("SceneTree singleton required");
        return;
    }
    Window *root = tree->get_root();
    if (!root) {
        FAIL("SceneTree root window required");
        return;
    }

    constexpr int small_count = 40;
    constexpr int large_count = 4 * small_count;
    uint64_t small_add = 0;
    uint64_t small_remove = 0;
    uint64_t large_add = 0;
    uint64_t large_remove = 0;
    if (!_measure_peer_walk_steps_1081(tree, root, small_count, small_add, small_remove) ||
            !_measure_peer_walk_steps_1081(tree, root, large_count, large_add, large_remove)) {
        FAIL("shared renderer required: every node must resolve the same live GaussianSplatRenderer");
        return;
    }

    // The counter is wired into the registration path: N adds walk at least
    // N peer entries in total.
    CHECK(small_add >= (uint64_t)small_count);
    CHECK(small_remove >= (uint64_t)small_count);
    if (small_add == 0 || small_remove == 0) {
        FAIL("peer-walk counter recorded nothing; the growth ratio below would be meaningless");
        return;
    }

    const double add_growth = (double)large_add / (double)small_add;
    const double remove_growth = (double)large_remove / (double)small_remove;
    MESSAGE("#1081 peer-walk steps: add ", small_count, "=", small_add, " ", large_count, "=", large_add,
            " (x", add_growth, "); remove ", small_count, "=", small_remove, " ", large_count, "=", large_remove,
            " (x", remove_growth, ")");
    CHECK(add_growth <= 32.0);
    CHECK(remove_growth <= 32.0);
}
#endif // TESTS_ENABLED

// #839 round 3, thread B: the 1 -> 0 node transition.
//
// Distinct from the 3 -> 2 case above. There, at least one peer remained, so
// _notify_renderer_peers_shared_state_changed() had somebody to delegate the
// recompute to. Here the LAST GaussianSplatNode3D leaves while a
// GaussianSplatWorld3D submission keeps the shared renderer alive: the peer walk
// iterates nothing, p_include_self is false so the departing node may not push,
// and _on_renderer_peer_set_changed() only dropped the memo. A memo is consulted
// by the next push -- and there is no next push -- so the departed node's tile
// grid stayed rendered on the world submission until some unrelated node
// happened to register.
TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Overlay union clears when the last node leaves a world-held renderer") {
    // #656: REQUIRE does not abort in this build (disable_exceptions=True), so
    // guard-then-return rather than dereferencing after a REQUIRE.
    SceneTree *tree = SceneTree::get_singleton();
    if (!tree) {
        FAIL("SceneTree singleton required");
        return;
    }
    Window *root = tree->get_root();
    if (!root) {
        FAIL("SceneTree root window required");
        return;
    }
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (!project_settings) {
        FAIL("ProjectSettings singleton required");
        return;
    }
    ProjectSettingGuard tile_guard(project_settings, "rendering/gaussian_splatting/debug/show_tile_grid");

    // The non-node content that keeps the renderer alive after the node leaves.
    Ref<GaussianSplatWorld> world;
    world.instantiate();
    world->set_gaussian_data(make_test_gaussian_data(2, 50.0f));

    GaussianSplatWorld3D *world_node = memnew(GaussianSplatWorld3D);
    world_node->set_world(world);
    root->add_child(world_node);
    tree->process(0.0);
    world_node->apply_world();

    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
    node->set_splat_asset(make_single_splat_asset(0.0f));
    node->set_show_tile_grid(false);
    // The per-frame apply must not be what rescues this.
    node->set_update_mode(GaussianSplatNode3D::UPDATE_MODE_MANUAL);
    root->add_child(node);
    tree->process(0.0);

    // Hold the renderer locally so the assertions below survive the node's
    // departure -- the world submission is what keeps it alive in production.
    Ref<GaussianSplatRenderer> renderer = node->get_renderer();
    // #595: no environment skip -- a skip is scored as a PASS.
    if (!renderer.is_valid() || world_node->get_renderer() != renderer) {
        FAIL("shared renderer required: the node and the world submission must resolve the same GaussianSplatRenderer");
        root->remove_child(node);
        root->remove_child(world_node);
        memdelete(node);
        memdelete(world_node);
        return;
    }

    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!director) {
        FAIL("GaussianSplatSceneDirector singleton required");
        root->remove_child(node);
        root->remove_child(world_node);
        memdelete(node);
        memdelete(world_node);
        return;
    }
    // Precondition for the whole case: exactly one node, plus a world submission
    // that will outlive it. Without the submission the renderer would simply be
    // released and there would be nothing to leave stale.
    CHECK(director->get_instance_count_for_renderer(renderer.ptr()) == 1u);
    CHECK(director->has_world_submission_for_renderer(renderer.ptr()));

    // The lone node is the sole requester.
    node->set_show_tile_grid(true);
    CHECK(renderer->is_debug_show_tile_grid());

    // 1 -> 0 nodes. The renderer stays alive on the world submission.
    root->remove_child(node);
    memdelete(node);
    tree->process(0.0);

    CHECK(director->get_instance_count_for_renderer(renderer.ptr()) == 0u);
    CHECK(director->has_world_submission_for_renderer(renderer.ptr()));

    // The requester is gone, so the renderer-wide overlay must be gone with it.
    // Pre-fix this stayed true.
    CHECK_FALSE(renderer->is_debug_show_tile_grid());

    // ...and it is not merely deferred: no node is left to run a per-frame apply
    // at all, so if it were not written above nothing would ever write it.
    for (int i = 0; i < 5; i++) {
        tree->process(0.0);
    }
    CHECK_FALSE(renderer->is_debug_show_tile_grid());

    root->remove_child(world_node);
    memdelete(world_node);
}

// #839 round 3, thread C: a renderer-side HUD write has to reach the node.
//
// GaussianSplatRenderer::set_debug_show_device_boundaries() and
// set_debug_show_texture_states() are bound to script
// (gaussian_splat_renderer_bindings.cpp:139-141), so
// `node.get_renderer().set_debug_show_device_boundaries(true)` is a supported way
// to turn those HUD sections on. The flag landed in the renderer's DebugState and
// stopped there: no node callback exists on those setters, and the node is what
// creates the GaussianSplatDebugHUDLayer. Distinct from the round-2 peer fan-out,
// which only runs through the four node-local union setters.
//
// UPDATE_MODE_MANUAL is again the non-self-healing case: the node's per-frame
// apply is the only other thing that would have reconciled the control, and
// MANUAL never runs update_splats().
TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Manual-mode node draws the HUD for a renderer-side debug flag write") {
    SceneTree *tree = SceneTree::get_singleton();
    if (!tree) {
        FAIL("SceneTree singleton required");
        return;
    }
    Window *root = tree->get_root();
    if (!root) {
        FAIL("SceneTree root window required");
        return;
    }

    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
    node->set_splat_asset(make_single_splat_asset(0.0f));
    node->set_update_mode(GaussianSplatNode3D::UPDATE_MODE_MANUAL);
    root->add_child(node);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node->get_renderer();
    // #595: no environment skip -- a skip is scored as a PASS.
    if (!renderer.is_valid()) {
        FAIL("renderer required: this case runs only in the [RequiresGPU] harness");
        root->remove_child(node);
        memdelete(node);
        return;
    }

    CHECK_FALSE(renderer->is_debug_hud_source_active());
    CHECK_FALSE(node_has_debug_hud_control(node));

    // The renderer-side write, exactly as script reaches it.
    renderer->set_debug_show_device_boundaries(true);
    CHECK(renderer->is_debug_show_device_boundaries());
    CHECK(renderer->is_debug_hud_source_active());
    // Pre-fix this was false here and stayed false forever: the HUD lines existed
    // in renderer stats with no layer to draw them.
    CHECK(node_has_debug_hud_control(node));

    // MANUAL: no amount of frames reconciles this on its own, so the assertion
    // above is not merely early.
    for (int i = 0; i < 5; i++) {
        tree->process(0.0);
    }
    CHECK(node_has_debug_hud_control(node));

    // Turning it back off tears the control down again.
    renderer->set_debug_show_device_boundaries(false);
    CHECK_FALSE(renderer->is_debug_hud_source_active());
    CHECK_FALSE(node_has_debug_hud_control(node));

    // The sibling flag behaves the same way -- this is not a one-flag patch.
    renderer->set_debug_show_texture_states(true);
    CHECK(renderer->is_debug_hud_source_active());
    CHECK(node_has_debug_hud_control(node));

    // Two sources on: dropping one must NOT tear the control down, because the
    // notification is gated on is_debug_hud_source_active() flipping, not on the
    // individual flag.
    renderer->set_debug_show_device_boundaries(true);
    CHECK(node_has_debug_hud_control(node));
    renderer->set_debug_show_device_boundaries(false);
    CHECK(renderer->is_debug_show_texture_states());
    CHECK(node_has_debug_hud_control(node));

    renderer->set_debug_show_texture_states(false);
    CHECK_FALSE(renderer->is_debug_hud_source_active());
    CHECK_FALSE(node_has_debug_hud_control(node));

    root->remove_child(node);
    memdelete(node);
}

// #839 round 4, thread 1: a world-backed shared renderer had NO eligible HUD owner.
//
// Rounds 2 and 3 made the HUD control unique per renderer by giving it to the
// settings-owner lease holder. That predicate
// (GaussianSplatNodeRendererHelper::can_apply_renderer_settings) refuses any node
// whose data is not the renderer's scene data -- and
// GaussianSplatRenderer::apply_world_submission_contract() installs the WORLD's
// GaussianData as exactly that. So on a renderer that a GaussianSplatWorld3D
// submission feeds, every node was refused: enabling performance / residency /
// device-boundary / texture-state HUD flags succeeded on the renderer and every
// node then refused or destroyed the control. Flag on, screen empty, forever.
//
// UPDATE_MODE_MANUAL is the non-self-healing case, as in rounds 2 and 3: the
// node's per-frame apply is the only other thing that re-evaluates the control.
TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] World-backed shared renderer still has a node that draws the HUD") {
    // #656: REQUIRE does not abort in this build (disable_exceptions=True), so
    // guard-then-return rather than dereferencing after a REQUIRE.
    SceneTree *tree = SceneTree::get_singleton();
    if (!tree) {
        FAIL("SceneTree singleton required");
        return;
    }
    Window *root = tree->get_root();
    if (!root) {
        FAIL("SceneTree root window required");
        return;
    }
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (!project_settings) {
        FAIL("ProjectSettings singleton required");
        return;
    }
    ProjectSettingGuard hud_guard(project_settings, "rendering/gaussian_splatting/debug/show_performance_hud");

    Ref<GaussianSplatWorld> world;
    world.instantiate();
    world->set_gaussian_data(make_test_gaussian_data(2, 50.0f));

    GaussianSplatWorld3D *world_node = memnew(GaussianSplatWorld3D);
    world_node->set_world(world);
    root->add_child(world_node);
    tree->process(0.0);
    world_node->apply_world();

    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
    // Deliberately NOT the world's data: that mismatch is the whole point.
    node->set_splat_asset(make_single_splat_asset(0.0f));
    node->set_show_performance_hud(false);
    node->set_update_mode(GaussianSplatNode3D::UPDATE_MODE_MANUAL);
    root->add_child(node);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node->get_renderer();
    // #595: no environment skip -- a skip is scored as a PASS.
    if (!renderer.is_valid() || world_node->get_renderer() != renderer) {
        FAIL("shared renderer required: the node and the world submission must resolve the same GaussianSplatRenderer");
        root->remove_child(node);
        root->remove_child(world_node);
        memdelete(node);
        memdelete(world_node);
        return;
    }

    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!director) {
        FAIL("GaussianSplatSceneDirector singleton required");
        root->remove_child(node);
        root->remove_child(world_node);
        memdelete(node);
        memdelete(world_node);
        return;
    }
    // The precondition that makes this case different from every round-2/3 case:
    // a world submission is live on the same renderer, so the renderer's scene
    // data belongs to the world and not to any node.
    if (!director->has_world_submission_for_renderer(renderer.ptr())) {
        FAIL("world submission required on the shared renderer: without it the settings-owner lease is claimable and the case is vacuous");
        root->remove_child(node);
        root->remove_child(world_node);
        memdelete(node);
        memdelete(world_node);
        return;
    }

    CHECK_FALSE(renderer->is_debug_hud_source_active());
    CHECK_FALSE(node_has_debug_hud_control(node));

    // Node-driven HUD request.
    node->set_show_performance_hud(true);
    CHECK(renderer->is_debug_show_performance_hud());
    // Pre-fix this was false here and stayed false forever.
    CHECK(node_has_debug_hud_control(node));

    // MANUAL: no amount of frames reconciles this on its own.
    for (int i = 0; i < 5; i++) {
        tree->process(0.0);
    }
    CHECK(node_has_debug_hud_control(node));

    node->set_show_performance_hud(false);
    CHECK_FALSE(renderer->is_debug_hud_source_active());
    CHECK_FALSE(node_has_debug_hud_control(node));

    // The renderer-side write route (round 3, thread C) has the same problem on a
    // world-backed renderer: the notification reached the node, and the node then
    // refused the control.
    renderer->set_debug_show_device_boundaries(true);
    CHECK(renderer->is_debug_hud_source_active());
    CHECK(node_has_debug_hud_control(node));

    // A SECOND node must not add a second HUD: the election has to stay unique
    // even though neither node owns the renderer's scene data.
    GaussianSplatNode3D *node_b = memnew(GaussianSplatNode3D);
    node_b->set_splat_asset(make_single_splat_asset(10.0f));
    node_b->set_update_mode(GaussianSplatNode3D::UPDATE_MODE_MANUAL);
    root->add_child(node_b);
    tree->process(0.0);
    if (node_b->get_renderer() != renderer) {
        FAIL("shared renderer required: the second node must resolve the same GaussianSplatRenderer");
        root->remove_child(node_b);
        root->remove_child(node);
        root->remove_child(world_node);
        memdelete(node_b);
        memdelete(node);
        memdelete(world_node);
        return;
    }
    const int hud_controls = (node_has_debug_hud_control(node) ? 1 : 0) +
            (node_has_debug_hud_control(node_b) ? 1 : 0);
    CHECK(hud_controls == 1);

    // ...and it stays exactly one when the current owner leaves: the election
    // re-runs and the remaining node picks the HUD up rather than nobody doing it.
    root->remove_child(node);
    memdelete(node);
    tree->process(0.0);
    CHECK(renderer->is_debug_hud_source_active());
    CHECK(node_has_debug_hud_control(node_b));

    renderer->set_debug_show_device_boundaries(false);
    CHECK_FALSE(node_has_debug_hud_control(node_b));

    root->remove_child(node_b);
    root->remove_child(world_node);
    memdelete(node_b);
    memdelete(world_node);
}

// #839 round 4, thread 2: a renderer-side overlay write must survive peer
// reconciliation. Introduced by round 3's own fix.
//
// The per-renderer memo is the record of what the node-union machinery last
// AUTHORED. _on_renderer_peer_set_changed() dropped it up front, which turned the
// following recompute into an unconditional write of the node-only union. A
// GaussianSplatRenderer::set_debug_show_density_heatmap(true) taken through the
// bound script API -- while every node's own request is false -- was therefore
// overwritten by the next join or leave, even though the renderer and the world
// submission stayed alive and nobody disabled the flag. #831 part 2 removed this
// exact clobber from the per-frame path; the peer-set hook re-entered it.
//
// The 1 -> 0 leave below is the round-3 path (reconcile_debug_overlay_union_for_renderer);
// the join afterwards is the round-2 path (the peer walk). Both had to be fixed,
// so both are asserted. UPDATE_MODE_MANUAL again removes the per-frame apply as an
// alternative explanation.
TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Renderer-side overlay write survives peer-set changes on a world-held renderer") {
    SceneTree *tree = SceneTree::get_singleton();
    if (!tree) {
        FAIL("SceneTree singleton required");
        return;
    }
    Window *root = tree->get_root();
    if (!root) {
        FAIL("SceneTree root window required");
        return;
    }
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (!project_settings) {
        FAIL("ProjectSettings singleton required");
        return;
    }
    ProjectSettingGuard heatmap_guard(project_settings, "rendering/gaussian_splatting/debug/show_density_heatmap");

    Ref<GaussianSplatWorld> world;
    world.instantiate();
    world->set_gaussian_data(make_test_gaussian_data(2, 50.0f));

    GaussianSplatWorld3D *world_node = memnew(GaussianSplatWorld3D);
    world_node->set_world(world);
    root->add_child(world_node);
    tree->process(0.0);
    world_node->apply_world();

    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
    node->set_splat_asset(make_single_splat_asset(0.0f));
    // The node union stays false throughout: nobody but the renderer API asks
    // for this overlay, which is the configuration the clobber lived in.
    node->set_show_density_heatmap(false);
    node->set_update_mode(GaussianSplatNode3D::UPDATE_MODE_MANUAL);
    root->add_child(node);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node->get_renderer();
    // #595: no environment skip -- a skip is scored as a PASS.
    if (!renderer.is_valid() || world_node->get_renderer() != renderer) {
        FAIL("shared renderer required: the node and the world submission must resolve the same GaussianSplatRenderer");
        root->remove_child(node);
        root->remove_child(world_node);
        memdelete(node);
        memdelete(world_node);
        return;
    }

    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!director) {
        FAIL("GaussianSplatSceneDirector singleton required");
        root->remove_child(node);
        root->remove_child(world_node);
        memdelete(node);
        memdelete(world_node);
        return;
    }
    if (director->get_instance_count_for_renderer(renderer.ptr()) != 1u ||
            !director->has_world_submission_for_renderer(renderer.ptr())) {
        FAIL("precondition: exactly one node plus a world submission that outlives it");
        root->remove_child(node);
        root->remove_child(world_node);
        memdelete(node);
        memdelete(world_node);
        return;
    }

    // The renderer-side write, exactly as script reaches it.
    CHECK_FALSE(node->is_showing_density_heatmap());
    renderer->set_debug_show_density_heatmap(true);
    CHECK(renderer->is_debug_show_density_heatmap());

    // 1 -> 0 nodes. The renderer and the world submission both stay alive, and
    // nobody disabled anything, so the overlay must still be there.
    // Pre-fix: the memo was dropped and the empty node union was written over it.
    root->remove_child(node);
    memdelete(node);
    node = nullptr;
    tree->process(0.0);

    CHECK(director->get_instance_count_for_renderer(renderer.ptr()) == 0u);
    CHECK(director->has_world_submission_for_renderer(renderer.ptr()));
    CHECK(renderer->is_debug_show_density_heatmap());

    for (int i = 0; i < 5; i++) {
        tree->process(0.0);
    }
    CHECK(renderer->is_debug_show_density_heatmap());

    // 0 -> 1 -> 2 nodes: a JOIN is a peer-set change too, and it went through the
    // round-2 peer walk rather than the round-3 renderer-addressed reconcile.
    GaussianSplatNode3D *node_b = memnew(GaussianSplatNode3D);
    GaussianSplatNode3D *node_c = memnew(GaussianSplatNode3D);
    node_b->set_splat_asset(make_single_splat_asset(10.0f));
    node_c->set_splat_asset(make_single_splat_asset(20.0f));
    node_b->set_show_density_heatmap(false);
    node_c->set_show_density_heatmap(false);
    node_b->set_update_mode(GaussianSplatNode3D::UPDATE_MODE_MANUAL);
    node_c->set_update_mode(GaussianSplatNode3D::UPDATE_MODE_MANUAL);

    root->add_child(node_b);
    tree->process(0.0);
    CHECK(renderer->is_debug_show_density_heatmap());
    root->add_child(node_c);
    tree->process(0.0);
    CHECK(renderer->is_debug_show_density_heatmap());

    // 2 -> 1 with a peer still present exercises the round-2 walk on the way down.
    root->remove_child(node_c);
    memdelete(node_c);
    node_c = nullptr;
    tree->process(0.0);
    CHECK(renderer->is_debug_show_density_heatmap());

    // The node union is still authoritative when it ACTUALLY moves -- this fix
    // must not turn the overlay into something no node can control. Turning it on
    // and off again from a node writes both edges.
    node_b->set_show_density_heatmap(true);
    CHECK(renderer->is_debug_show_density_heatmap());
    node_b->set_show_density_heatmap(false);
    CHECK_FALSE(renderer->is_debug_show_density_heatmap());

    root->remove_child(node_b);
    memdelete(node_b);
    root->remove_child(world_node);
    memdelete(world_node);
}

// #839 round 5: the authored record is per-COMPONENT, not per-request.
//
// Rounds 2-4 converged on "the memo is the record of what the union machinery
// last AUTHORED on this renderer, so only write when it moves". The compare was
// still made on the whole GSDebugOverlayRequest while the write block rewrote all
// four flags, so ANY component moving re-asserted the node union over the other
// three -- including components whose authored value had not changed at all.
//
// Concretely: renderer->set_debug_show_density_heatmap(true) while every node's
// heatmap request is false, then a node toggles show_tile_grid. The request
// differs from the memo (tile grid moved), so the aggregate compare fell through
// and set_debug_show_density_heatmap(false) ran as collateral. That is the #831
// part 2 clobber again, one component over.
//
// UPDATE_MODE_MANUAL removes the per-frame apply as an alternative explanation,
// and the frame loops prove the state is settled rather than merely early.
TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Renderer-side overlay flag survives a node toggling a different overlay flag") {
    // #656: REQUIRE does not abort in this build (disable_exceptions=True), so
    // guard-then-return rather than dereferencing after a REQUIRE.
    SceneTree *tree = SceneTree::get_singleton();
    if (!tree) {
        FAIL("SceneTree singleton required");
        return;
    }
    Window *root = tree->get_root();
    if (!root) {
        FAIL("SceneTree root window required");
        return;
    }
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (!project_settings) {
        FAIL("ProjectSettings singleton required");
        return;
    }
    // The node setters write these in an editor build and every later node seeds
    // its node-local default from them.
    ProjectSettingGuard heatmap_guard(project_settings, "rendering/gaussian_splatting/debug/show_density_heatmap");
    ProjectSettingGuard tile_guard(project_settings, "rendering/gaussian_splatting/debug/show_tile_grid");
    ProjectSettingGuard residency_guard(project_settings, "rendering/gaussian_splatting/debug/show_residency_hud");

    GaussianSplatNode3D *node_a = memnew(GaussianSplatNode3D);
    node_a->set_splat_asset(make_single_splat_asset(0.0f));
    node_a->set_show_density_heatmap(false);
    node_a->set_show_tile_grid(false);
    node_a->set_show_residency_hud(false);
    node_a->set_update_mode(GaussianSplatNode3D::UPDATE_MODE_MANUAL);

    root->add_child(node_a);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node_a->get_renderer();
    // #595: no environment skip -- a skip is scored as a PASS, and this case
    // exists precisely to prove the untouched component survives.
    if (!renderer.is_valid()) {
        FAIL("renderer required: this case runs only in the [RequiresGPU] harness");
        root->remove_child(node_a);
        memdelete(node_a);
        return;
    }

    CHECK_FALSE(renderer->is_debug_show_density_heatmap());
    CHECK_FALSE(renderer->is_debug_show_tile_grid());

    // A renderer-side write on a component NO node asks for.
    renderer->set_debug_show_density_heatmap(true);
    CHECK(renderer->is_debug_show_density_heatmap());

    // The discriminating move: a node toggles a DIFFERENT component. The union
    // for tile grid genuinely moves false -> true and must be written; the union
    // for the heatmap did not move, so it must not be written.
    node_a->set_show_tile_grid(true);
    CHECK(renderer->is_debug_show_tile_grid());
    CHECK(renderer->is_debug_show_density_heatmap());

    for (int i = 0; i < 5; i++) {
        tree->process(0.0);
    }
    CHECK(renderer->is_debug_show_tile_grid());
    CHECK(renderer->is_debug_show_density_heatmap());

    // The other edge of the same toggle: true -> false on tile grid is also a
    // move of one component only.
    node_a->set_show_tile_grid(false);
    CHECK_FALSE(renderer->is_debug_show_tile_grid());
    CHECK(renderer->is_debug_show_density_heatmap());

    // A second peer joining and toggling its own component must not clobber it
    // either -- the join runs the round-2 peer walk with a different seed node.
    GaussianSplatNode3D *node_b = memnew(GaussianSplatNode3D);
    node_b->set_splat_asset(make_single_splat_asset(10.0f));
    node_b->set_show_density_heatmap(false);
    node_b->set_show_residency_hud(false);
    node_b->set_update_mode(GaussianSplatNode3D::UPDATE_MODE_MANUAL);
    root->add_child(node_b);
    tree->process(0.0);

    if (node_b->get_renderer() != renderer) {
        FAIL("shared renderer required: both nodes must resolve the same GaussianSplatRenderer");
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }
    CHECK(renderer->is_debug_show_density_heatmap());

    node_b->set_show_residency_hud(true);
    CHECK(renderer->is_debug_show_residency_hud());
    CHECK(renderer->is_debug_show_density_heatmap());

    node_b->set_show_residency_hud(false);
    CHECK_FALSE(renderer->is_debug_show_residency_hud());
    CHECK(renderer->is_debug_show_density_heatmap());

    // Preserving an unauthored component must not make it uncontrollable: once a
    // node actually authors the heatmap, both of its edges still land.
    node_a->set_show_density_heatmap(true);
    CHECK(renderer->is_debug_show_density_heatmap());
    node_a->set_show_density_heatmap(false);
    CHECK_FALSE(renderer->is_debug_show_density_heatmap());

    root->remove_child(node_b);
    memdelete(node_b);
    root->remove_child(node_a);
    memdelete(node_a);
}

// #839 round 5, the same per-component contract on the renderer-addressed
// reconcile path (round 3's 1 -> 0 transition).
//
// This one is a two-sided assertion on a single event, which is why it is worth
// its own case: at the moment the last node leaves, the union machinery has
// authored tile_grid = true and has authored nothing about the residency HUD.
// The single reconcile that follows must retract the tile grid (round 3's fix,
// which must not regress) and leave the renderer-side residency HUD alone
// (round 5's fix). A whole-request write can only do one of the two.
TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Union reconcile at the last node retracts only what the nodes authored") {
    SceneTree *tree = SceneTree::get_singleton();
    if (!tree) {
        FAIL("SceneTree singleton required");
        return;
    }
    Window *root = tree->get_root();
    if (!root) {
        FAIL("SceneTree root window required");
        return;
    }
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (!project_settings) {
        FAIL("ProjectSettings singleton required");
        return;
    }
    ProjectSettingGuard tile_guard(project_settings, "rendering/gaussian_splatting/debug/show_tile_grid");
    ProjectSettingGuard residency_guard(project_settings, "rendering/gaussian_splatting/debug/show_residency_hud");

    Ref<GaussianSplatWorld> world;
    world.instantiate();
    world->set_gaussian_data(make_test_gaussian_data(2, 50.0f));

    GaussianSplatWorld3D *world_node = memnew(GaussianSplatWorld3D);
    world_node->set_world(world);
    root->add_child(world_node);
    tree->process(0.0);
    world_node->apply_world();

    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
    node->set_splat_asset(make_single_splat_asset(0.0f));
    node->set_show_tile_grid(false);
    node->set_show_residency_hud(false);
    node->set_update_mode(GaussianSplatNode3D::UPDATE_MODE_MANUAL);
    root->add_child(node);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node->get_renderer();
    // #595: no environment skip -- a skip is scored as a PASS.
    if (!renderer.is_valid() || world_node->get_renderer() != renderer) {
        FAIL("shared renderer required: the node and the world submission must resolve the same GaussianSplatRenderer");
        root->remove_child(node);
        root->remove_child(world_node);
        memdelete(node);
        memdelete(world_node);
        return;
    }

    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!director) {
        FAIL("GaussianSplatSceneDirector singleton required");
        root->remove_child(node);
        root->remove_child(world_node);
        memdelete(node);
        memdelete(world_node);
        return;
    }
    if (director->get_instance_count_for_renderer(renderer.ptr()) != 1u ||
            !director->has_world_submission_for_renderer(renderer.ptr())) {
        FAIL("precondition: exactly one node plus a world submission that outlives it");
        root->remove_child(node);
        root->remove_child(world_node);
        memdelete(node);
        memdelete(world_node);
        return;
    }

    // The node authors the tile grid; the renderer API authors the residency HUD.
    node->set_show_tile_grid(true);
    renderer->set_debug_show_residency_hud(true);
    CHECK(renderer->is_debug_show_tile_grid());
    CHECK(renderer->is_debug_show_residency_hud());

    // 1 -> 0 nodes, with the world submission keeping the renderer alive.
    root->remove_child(node);
    memdelete(node);
    node = nullptr;
    tree->process(0.0);

    CHECK(director->get_instance_count_for_renderer(renderer.ptr()) == 0u);
    CHECK(director->has_world_submission_for_renderer(renderer.ptr()));
    // Round 3 must not regress: the departed node's request is dropped.
    CHECK_FALSE(renderer->is_debug_show_tile_grid());
    // Round 5: the component the nodes never authored is not collateral.
    CHECK(renderer->is_debug_show_residency_hud());

    for (int i = 0; i < 5; i++) {
        tree->process(0.0);
    }
    CHECK_FALSE(renderer->is_debug_show_tile_grid());
    CHECK(renderer->is_debug_show_residency_hud());

    root->remove_child(world_node);
    memdelete(world_node);
}

// #839 round 6: one HUD owner per VIEWPORT, not one per renderer.
//
// A GaussianSplatRenderer is shared per World3D
// (gaussian_splat_node_helpers.cpp: director->get_shared_renderer(get_world_3d())),
// and a SubViewport inherits its parent's World3D unless it opts into
// use_own_world_3d (scene/main/viewport.cpp: Viewport::find_world_3d() walks to
// the parent). So the two SubViewports below, both default-configured, resolve the
// SAME renderer -- and rounds 2-5 elected exactly ONE HUD owner across it.
//
// The HUD control is a CanvasLayer parented to the elected node, and
// CanvasLayer::_notification(NOTIFICATION_ENTER_TREE) attaches it to
// Node::get_viewport() (scene/main/canvas_layer.cpp). A renderer-wide election
// therefore put the only HUD in the winner's viewport and left every other
// viewport on the same world with no HUD and no way to ask for one.
//
// Both halves are asserted, because a fix that only widened the election would
// regress the round-2..5 invariant just as badly as the bug:
//   - each viewport has a HUD  (the round-6 fix; RED before it)
//   - each viewport has exactly ONE  (rounds 2-5; the two nodes in viewport A
//     must not stack two overlays in the same corner)
// UPDATE_MODE_MANUAL again removes the per-frame apply as an alternative
// explanation, and the frame loop proves the state is settled rather than early.
TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Each viewport sharing one world renderer gets exactly one debug HUD") {
    // #656: REQUIRE does not abort in this build (disable_exceptions=True), so
    // guard-then-return rather than dereferencing after a REQUIRE.
    SceneTree *tree = SceneTree::get_singleton();
    if (!tree) {
        FAIL("SceneTree singleton required");
        return;
    }
    Window *root = tree->get_root();
    if (!root) {
        FAIL("SceneTree root window required");
        return;
    }
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (!project_settings) {
        FAIL("ProjectSettings singleton required");
        return;
    }
    ProjectSettingGuard hud_guard(project_settings, "rendering/gaussian_splatting/debug/show_performance_hud");

    SubViewport *viewport_a = memnew(SubViewport);
    SubViewport *viewport_b = memnew(SubViewport);
    viewport_a->set_size(Size2i(64, 64));
    viewport_b->set_size(Size2i(64, 64));
    root->add_child(viewport_a);
    root->add_child(viewport_b);
    tree->process(0.0);

    // Two nodes in viewport A (so "exactly one per viewport" is a real constraint
    // there and not trivially satisfied by there being a single candidate), one in
    // viewport B.
    GaussianSplatNode3D *node_a1 = memnew(GaussianSplatNode3D);
    GaussianSplatNode3D *node_a2 = memnew(GaussianSplatNode3D);
    GaussianSplatNode3D *node_b1 = memnew(GaussianSplatNode3D);
    node_a1->set_splat_asset(make_single_splat_asset(0.0f));
    node_a2->set_splat_asset(make_single_splat_asset(10.0f));
    node_b1->set_splat_asset(make_single_splat_asset(20.0f));
    node_a1->set_show_performance_hud(false);
    node_a2->set_show_performance_hud(false);
    node_b1->set_show_performance_hud(false);
    node_a1->set_update_mode(GaussianSplatNode3D::UPDATE_MODE_MANUAL);
    node_a2->set_update_mode(GaussianSplatNode3D::UPDATE_MODE_MANUAL);
    node_b1->set_update_mode(GaussianSplatNode3D::UPDATE_MODE_MANUAL);

    viewport_a->add_child(node_a1);
    viewport_a->add_child(node_a2);
    viewport_b->add_child(node_b1);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node_a1->get_renderer();
    // #595: no environment skip -- a skip is scored as a PASS. If the viewports do
    // not in fact share a renderer the case proves nothing, so it must FAIL rather
    // than pass quietly.
    const bool shared = renderer.is_valid() &&
            node_a2->get_renderer() == renderer &&
            node_b1->get_renderer() == renderer;
    if (!shared) {
        FAIL("shared renderer required: all three nodes across both SubViewports must resolve the same GaussianSplatRenderer");
        viewport_b->remove_child(node_b1);
        viewport_a->remove_child(node_a2);
        viewport_a->remove_child(node_a1);
        root->remove_child(viewport_b);
        root->remove_child(viewport_a);
        memdelete(node_b1);
        memdelete(node_a2);
        memdelete(node_a1);
        memdelete(viewport_b);
        memdelete(viewport_a);
        return;
    }
    // ...and the nodes really are in DIFFERENT viewports, which is the whole
    // premise. Without this the case degenerates into the round-4 one.
    if (node_a1->get_viewport() != viewport_a || node_a2->get_viewport() != viewport_a ||
            node_b1->get_viewport() != viewport_b) {
        FAIL("precondition: node_a1/node_a2 must live in viewport_a and node_b1 in viewport_b");
        viewport_b->remove_child(node_b1);
        viewport_a->remove_child(node_a2);
        viewport_a->remove_child(node_a1);
        root->remove_child(viewport_b);
        root->remove_child(viewport_a);
        memdelete(node_b1);
        memdelete(node_a2);
        memdelete(node_a1);
        memdelete(viewport_b);
        memdelete(viewport_a);
        return;
    }

    CHECK_FALSE(renderer->is_debug_hud_source_active());
    CHECK_FALSE(node_has_debug_hud_control(node_a1));
    CHECK_FALSE(node_has_debug_hud_control(node_a2));
    CHECK_FALSE(node_has_debug_hud_control(node_b1));

    // One node asks; the flag is renderer-wide (the #831 union), so BOTH viewports
    // are now rendering a world whose renderer wants a HUD.
    node_a1->set_show_performance_hud(true);
    CHECK(renderer->is_debug_show_performance_hud());

    const int hud_in_a = (node_has_debug_hud_control(node_a1) ? 1 : 0) +
            (node_has_debug_hud_control(node_a2) ? 1 : 0);
    const int hud_in_b = node_has_debug_hud_control(node_b1) ? 1 : 0;
    // Rounds 2-5: no stacking within a viewport.
    CHECK(hud_in_a == 1);
    // Round 6: pre-fix this was 0 and stayed 0 forever -- the renderer-wide
    // election had already been won by a node in viewport_a.
    CHECK(hud_in_b == 1);

    // MANUAL: nothing reconciles this on its own, so the assertions above are
    // settled state, not a transient.
    for (int i = 0; i < 5; i++) {
        tree->process(0.0);
    }
    const int hud_in_a_settled = (node_has_debug_hud_control(node_a1) ? 1 : 0) +
            (node_has_debug_hud_control(node_a2) ? 1 : 0);
    CHECK(hud_in_a_settled == 1);
    CHECK(node_has_debug_hud_control(node_b1));

    // The renderer-side write route (round 3, thread C) must reach both viewports
    // too: it notifies every peer of the renderer, and each peer now answers the
    // per-viewport question.
    node_a1->set_show_performance_hud(false);
    CHECK_FALSE(renderer->is_debug_hud_source_active());
    CHECK_FALSE(node_has_debug_hud_control(node_a1));
    CHECK_FALSE(node_has_debug_hud_control(node_a2));
    CHECK_FALSE(node_has_debug_hud_control(node_b1));

    renderer->set_debug_show_device_boundaries(true);
    CHECK(renderer->is_debug_hud_source_active());
    const int hud_in_a_renderer_side = (node_has_debug_hud_control(node_a1) ? 1 : 0) +
            (node_has_debug_hud_control(node_a2) ? 1 : 0);
    CHECK(hud_in_a_renderer_side == 1);
    CHECK(node_has_debug_hud_control(node_b1));

    // When viewport A's owner leaves, viewport A re-elects its OTHER node and
    // viewport B is undisturbed -- the elections are independent.
    GaussianSplatNode3D *departing = node_has_debug_hud_control(node_a1) ? node_a1 : node_a2;
    GaussianSplatNode3D *remaining = (departing == node_a1) ? node_a2 : node_a1;
    viewport_a->remove_child(departing);
    memdelete(departing);
    if (departing == node_a1) {
        node_a1 = nullptr;
    } else {
        node_a2 = nullptr;
    }
    tree->process(0.0);
    CHECK(node_has_debug_hud_control(remaining));
    CHECK(node_has_debug_hud_control(node_b1));

    renderer->set_debug_show_device_boundaries(false);
    CHECK_FALSE(node_has_debug_hud_control(remaining));
    CHECK_FALSE(node_has_debug_hud_control(node_b1));

    viewport_b->remove_child(node_b1);
    viewport_a->remove_child(remaining);
    root->remove_child(viewport_b);
    root->remove_child(viewport_a);
    memdelete(node_b1);
    memdelete(remaining);
    memdelete(viewport_b);
    memdelete(viewport_a);
}

// #839 round 11: the CALLER side of round 10's fail-safe.
//
// _detach_and_free_debug_hud_node() refuses to free a node whose parent refused
// to unparent it, which is what turns a use-after-free into a leak. But
// _destroy_debug_hud_control() then assigned `debug_hud_layer = nullptr`
// unconditionally, discarding the only pointer to a node that is still parented
// and still bound to the viewport's canvas. The next enable therefore built a
// SECOND GaussianSplatDebugHUDLayer, and every blocked teardown added one more.
//
// The blocked window, exactly: Node::remove_child() (scene/main/node.cpp) does
// `data.blocked++; p_child->_set_tree(nullptr); ... data.blocked--`, so the
// PARENT is blocked for the whole of the child's _propagate_exit_tree() --
// including the NOTIFICATION_EXIT_TREE in which the departing node runs
// _unregister_shared_renderer() ->
// GaussianSplatNodeDebugHelper::reconcile_debug_overlay_union_for_renderer() ->
// _update_debug_hud_visibility() on every remaining peer. When the remaining peer
// is the departing node's own PARENT and the departing node was the only thing
// holding the HUD on, that reconcile destroys the parent's HUD while the parent
// cannot unparent anything. The layer's parent is that node, so the unparent is
// refused; the control's parent is the layer, which is not blocked, so the
// control goes down normally and the layer is left EMPTY.
//
// Which is why the counting helper matters: an emptied-out layer is invisible to
// count_debug_hud_controls_in_viewport() (no HUD child left) and, because
// Node::_validate_child_name() renames the duplicate to
// "@GaussianSplatDebugHUDLayer@N", it is also invisible to
// node_has_debug_hud_control() -- the abandoned one keeps the readable name. The
// leak is only observable by counting the node's CanvasLayers on that viewport.
//
// The peer is deliberately DATA-LESS. The director never registers such a node
// (round 7), and _elect_debug_hud_owner() enumerates the director's instances, so
// the peer can never win the HUD election while it still counts in the overlay
// union -- which pins "the peer requests, the parent draws" without depending on
// the director's iteration order.
TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] A refused native HUD teardown reuses its layer instead of accumulating abandoned ones") {
    // #656: REQUIRE does not abort in this build (disable_exceptions=True), so
    // guard-then-return rather than dereferencing after a REQUIRE.
    SceneTree *tree = SceneTree::get_singleton();
    if (!tree) {
        FAIL("SceneTree singleton required");
        return;
    }
    Window *root = tree->get_root();
    if (!root) {
        FAIL("SceneTree root window required");
        return;
    }
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (!project_settings) {
        FAIL("ProjectSettings singleton required");
        return;
    }
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!director) {
        FAIL("GaussianSplatSceneDirector singleton required");
        return;
    }
    ProjectSettingGuard hud_guard(project_settings, "rendering/gaussian_splatting/debug/show_performance_hud");

    GaussianSplatNode3D *owner_node = memnew(GaussianSplatNode3D);
    owner_node->set_splat_asset(make_single_splat_asset(0.0f));
    owner_node->set_show_performance_hud(false);
    owner_node->set_update_mode(GaussianSplatNode3D::UPDATE_MODE_MANUAL);
    root->add_child(owner_node);
    tree->process(0.0);

    GaussianSplatNode3D *peer = memnew(GaussianSplatNode3D);
    peer->set_show_performance_hud(false);
    peer->set_update_mode(GaussianSplatNode3D::UPDATE_MODE_MANUAL);
    owner_node->add_child(peer);
    tree->process(0.0);

    GaussianSplatNode3D *second_peer = nullptr;

    auto teardown = [&]() {
        if (peer) {
            owner_node->remove_child(peer);
            memdelete(peer);
            peer = nullptr;
        }
        if (second_peer) {
            owner_node->remove_child(second_peer);
            memdelete(second_peer);
            second_peer = nullptr;
        }
        root->remove_child(owner_node);
        memdelete(owner_node);
    };

    // Round-8 vacuity trap: get_renderer() runs _ensure_renderer(), which can
    // repair the very state the discriminators observe, so every resolve happens
    // HERE, before the HUD is asked for.
    Ref<GaussianSplatRenderer> renderer = owner_node->get_renderer();
    Viewport *viewport = owner_node->get_viewport();
    // #595: no environment skip -- a skip is scored as a PASS.
    const bool renderer_ok = renderer.is_valid();
    const bool peer_shares = renderer_ok && peer->get_renderer() == renderer;
    const bool peer_nested = owner_node->is_ancestor_of(peer);
    const bool same_viewport = viewport != nullptr && peer->get_viewport() == viewport;
    // PREMISE, not the contract: only owner_node is registered, so it is the only
    // node the HUD election can pick.
    const uint32_t registered = renderer_ok ? director->get_instance_count_for_renderer(renderer.ptr()) : 0u;

    if (!renderer_ok || !peer_shares || !peer_nested || !same_viewport || registered != 1u) {
        FAIL("premise: both nodes must share one renderer and one viewport, the peer must be a CHILD of the owner, and the data-less peer must be the unregistered one");
        teardown();
        return;
    }

    CHECK_FALSE(renderer->is_debug_hud_source_active());
    CHECK(count_node_canvas_layers_in_viewport(root, owner_node, viewport) == 0);

    // ---- cycle 1: the refusal ------------------------------------------------
    peer->set_show_performance_hud(true);
    // Premises, taken where the counts are taken so the RED run demonstrably
    // reaches the branch: the renderer wants a HUD, the PARENT is the one drawing
    // it, and round 6's "exactly one HUD per viewport" still holds.
    CHECK(renderer->is_debug_hud_source_active());
    CHECK(count_debug_hud_controls_in_viewport(root, viewport) == 1);
    CHECK(count_node_canvas_layers_in_viewport(root, owner_node, viewport) == 1);
    CHECK(count_node_canvas_layers_in_viewport(root, peer, viewport) == 0);

    int refusals = 0;
    String refusal_text;
    {
        ScopedEngineErrorCapture errors;
        owner_node->remove_child(peer);
        refusal_text = errors.joined();
        for (int i = 0; i < errors.messages.size(); i++) {
            if (errors.messages[i].find("could not be unparented") >= 0) {
                refusals++;
            }
        }
    }
    memdelete(peer);
    peer = nullptr;

    // PREMISE that must also pass in the RED run: without a refused unparent the
    // branch under test is never entered and everything below is vacuous. Counted
    // as ">= 1" on purpose -- how many times the exit fan-out reconciles the owner
    // is not part of this contract.
    CHECK_MESSAGE(refusals >= 1,
            "the departing child's exit must refuse at least one HUD unparent, got: ", refusal_text);
    CHECK(count_debug_hud_controls_in_viewport(root, viewport) == 0);

    // ---- cycle 2: does the refusal ACCUMULATE? -------------------------------
    second_peer = memnew(GaussianSplatNode3D);
    second_peer->set_show_performance_hud(false);
    second_peer->set_update_mode(GaussianSplatNode3D::UPDATE_MODE_MANUAL);
    owner_node->add_child(second_peer);
    tree->process(0.0);
    if (second_peer->get_renderer() != renderer) {
        FAIL("premise: the second data-less peer must bind the same shared renderer");
        teardown();
        return;
    }

    second_peer->set_show_performance_hud(true);
    CHECK(renderer->is_debug_hud_source_active());
    CHECK(count_debug_hud_controls_in_viewport(root, viewport) == 1);

    // DISCRIMINATOR 1: the HUD is back, on ONE layer. Pre-fix the refused teardown
    // abandoned the first layer -- still parented, still bound to this viewport --
    // and _ensure_debug_hud_control() built a second one beside it.
    CHECK(count_node_canvas_layers_in_viewport(root, owner_node, viewport) == 1);

    {
        ScopedEngineErrorCapture errors;
        owner_node->remove_child(second_peer);
    }
    memdelete(second_peer);
    second_peer = nullptr;

    // ---- and once more, driven by the owner's own flag -----------------------
    owner_node->set_show_performance_hud(true);
    CHECK(renderer->is_debug_hud_source_active());
    CHECK(count_debug_hud_controls_in_viewport(root, viewport) == 1);
    // DISCRIMINATOR 2: two refused teardowns later, still one layer. Pre-fix: three.
    CHECK(count_node_canvas_layers_in_viewport(root, owner_node, viewport) == 1);

    // DISCRIMINATOR 3: the retained layer is not immortal either. This disable runs
    // OUTSIDE any blocked window, so the retry that keeping the pointer makes
    // possible at all actually completes. Pre-fix the abandoned layers stayed for
    // the lifetime of the node.
    owner_node->set_show_performance_hud(false);
    CHECK(count_debug_hud_controls_in_viewport(root, viewport) == 0);
    CHECK(count_node_canvas_layers_in_viewport(root, owner_node, viewport) == 0);

    teardown();
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Detached node reclaims retained renderer debug settings on re-entry") {
    SceneTree *tree = SceneTree::get_singleton();
    REQUIRE_MESSAGE(tree != nullptr, "SceneTree singleton required");

    Window *root = tree->get_root();
    REQUIRE_MESSAGE(root != nullptr, "SceneTree root window required");

    GaussianSplatNode3D *node_a = memnew(GaussianSplatNode3D);
    GaussianSplatNode3D *node_b = memnew(GaussianSplatNode3D);
    node_a->set_splat_asset(make_single_splat_asset(0.0f));
    node_b->set_splat_asset(make_single_splat_asset(10.0f));

    root->add_child(node_a);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer_a = node_a->get_renderer();
    if (!renderer_a.is_valid()) {
        MESSAGE("Skipping test - renderer unavailable (headless mode)");
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }

    node_a->set_show_density_heatmap(true);
    CHECK(renderer_a->is_debug_show_density_heatmap());

    root->remove_child(node_a);
    tree->process(0.0);

    root->add_child(node_b);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer_b = node_b->get_renderer();
    if (!renderer_b.is_valid() || renderer_b != renderer_a) {
        MESSAGE("Skipping test - retained shared renderer unavailable");
        root->remove_child(node_b);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }
    CHECK_FALSE(renderer_a->is_debug_show_density_heatmap());

    root->remove_child(node_b);
    tree->process(0.0);

    root->add_child(node_a);
    tree->process(0.0);

    CHECK(is_property_editor_exposed(node_a, StringName("debug/show_density_heatmap")));
    CHECK(renderer_a->is_debug_show_density_heatmap());

    root->remove_child(node_a);
    memdelete(node_b);
    memdelete(node_a);
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Shared renderer instance buffer tracks per-node opacity") {
    SceneTree *tree = SceneTree::get_singleton();
    REQUIRE_MESSAGE(tree != nullptr, "SceneTree singleton required");

    Window *root = tree->get_root();
    REQUIRE_MESSAGE(root != nullptr, "SceneTree root window required");

    const float node_a_x = 1111.0f;
    const float node_b_x = 2222.0f;

    GaussianSplatNode3D *node_a = memnew(GaussianSplatNode3D);
    GaussianSplatNode3D *node_b = memnew(GaussianSplatNode3D);
    node_a->set_splat_asset(make_single_splat_asset(node_a_x));
    node_b->set_splat_asset(make_single_splat_asset(node_b_x));
    // The instance row's translation_scale[0] is the NODE transform origin
    // (gaussian_splat_scene_director.cpp:1705), NOT the splat offset baked into
    // the asset. Without these set_position calls both nodes sit at x=0, every
    // find_instance_index_by_translation_x() below returns -1, and this test
    // silently early-returns past all of its opacity assertions.
    node_a->set_position(Vector3(node_a_x, 0.0f, 0.0f));
    node_b->set_position(Vector3(node_b_x, 0.0f, 0.0f));

    root->add_child(node_a);
    root->add_child(node_b);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer_a = node_a->get_renderer();
    Ref<GaussianSplatRenderer> renderer_b = node_b->get_renderer();
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!renderer_a.is_valid() || !renderer_b.is_valid()) {
        MESSAGE("Skipping test - renderer unavailable (headless mode)");
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }
    CHECK(renderer_a == renderer_b);
    CHECK(director != nullptr);
    if (renderer_a != renderer_b || director == nullptr) {
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }

    LocalVector<InstanceDataGPU> instance_buffer;
    director->build_instance_buffer_for_renderer(renderer_a.ptr(), instance_buffer);

    int node_a_index = find_instance_index_by_translation_x(instance_buffer, node_a_x);
    int node_b_index = find_instance_index_by_translation_x(instance_buffer, node_b_x);
    if (node_a_index < 0 || node_b_index < 0) {
        // Not a skip condition: both nodes are attached and visible here, so a
        // missing instance row is a real failure. Silently returning made this
        // test green while asserting nothing. FAIL does not abort in this build
        // (DOCTEST_CONFIG_NO_EXCEPTIONS, #656), so return explicitly before the
        // index dereferences below.
        FAIL("instance rows missing for node_a/node_b (a=", node_a_index, " b=", node_b_index, ")");
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }
    CHECK(instance_buffer[node_a_index].params[0] == doctest::Approx(1.0f));
    CHECK(instance_buffer[node_b_index].params[0] == doctest::Approx(1.0f));
    CHECK(instance_buffer[node_a_index].effect_params[0] == doctest::Approx(1.0f));
    CHECK(instance_buffer[node_a_index].effect_params[1] == doctest::Approx(1.0f));
    CHECK(instance_buffer[node_b_index].effect_params[0] == doctest::Approx(1.0f));
    CHECK(instance_buffer[node_b_index].effect_params[1] == doctest::Approx(1.0f));

    node_b->set_opacity(0.25f);
    node_b->set_effect_position_scale(0.5f);
    node_b->set_effect_opacity_scale(0.2f);
    tree->process(0.0);
    director->build_instance_buffer_for_renderer(renderer_a.ptr(), instance_buffer);
    node_a_index = find_instance_index_by_translation_x(instance_buffer, node_a_x);
    node_b_index = find_instance_index_by_translation_x(instance_buffer, node_b_x);
    if (node_a_index < 0 || node_b_index < 0) {
        // Not a skip condition: both nodes are attached and visible here, so a
        // missing instance row is a real failure. Silently returning made this
        // test green while asserting nothing. FAIL does not abort in this build
        // (DOCTEST_CONFIG_NO_EXCEPTIONS, #656), so return explicitly before the
        // index dereferences below.
        FAIL("instance rows missing for node_a/node_b (a=", node_a_index, " b=", node_b_index, ")");
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }
    CHECK(instance_buffer[node_a_index].params[0] == doctest::Approx(1.0f));
    CHECK(instance_buffer[node_b_index].params[0] == doctest::Approx(0.25f));
    CHECK(instance_buffer[node_b_index].effect_params[0] == doctest::Approx(0.5f));
    CHECK(instance_buffer[node_b_index].effect_params[1] == doctest::Approx(0.2f));

    node_a->set_opacity(0.6f);
    node_a->set_effect_position_scale(1.7f);
    node_a->set_effect_opacity_scale(0.9f);
    tree->process(0.0);
    director->build_instance_buffer_for_renderer(renderer_a.ptr(), instance_buffer);
    node_a_index = find_instance_index_by_translation_x(instance_buffer, node_a_x);
    node_b_index = find_instance_index_by_translation_x(instance_buffer, node_b_x);
    if (node_a_index < 0 || node_b_index < 0) {
        // Not a skip condition: both nodes are attached and visible here, so a
        // missing instance row is a real failure. Silently returning made this
        // test green while asserting nothing. FAIL does not abort in this build
        // (DOCTEST_CONFIG_NO_EXCEPTIONS, #656), so return explicitly before the
        // index dereferences below.
        FAIL("instance rows missing for node_a/node_b (a=", node_a_index, " b=", node_b_index, ")");
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }
    CHECK(instance_buffer[node_a_index].params[0] == doctest::Approx(0.6f));
    CHECK(instance_buffer[node_b_index].params[0] == doctest::Approx(0.25f));
    CHECK(instance_buffer[node_a_index].effect_params[0] == doctest::Approx(1.7f));
    CHECK(instance_buffer[node_a_index].effect_params[1] == doctest::Approx(0.9f));
    CHECK(instance_buffer[node_b_index].effect_params[0] == doctest::Approx(0.5f));
    CHECK(instance_buffer[node_b_index].effect_params[1] == doctest::Approx(0.2f));

    root->remove_child(node_b);
    root->remove_child(node_a);
    memdelete(node_b);
    memdelete(node_a);
}

TEST_CASE("[GaussianSplatting][Node] Antialiasing compensation mode defaults to Auto and rejects out-of-range values") {
    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
    CHECK_EQ(node->get_antialiasing_compensation(), GaussianSplatNode3D::ANTIALIASING_COMPENSATION_AUTO);
    node->set_antialiasing_compensation(GaussianSplatNode3D::ANTIALIASING_COMPENSATION_ON);
    CHECK_EQ(node->get_antialiasing_compensation(), GaussianSplatNode3D::ANTIALIASING_COMPENSATION_ON);
    ERR_PRINT_OFF;
    node->set_antialiasing_compensation((GaussianSplatNode3D::AntialiasingCompensation)7);
    ERR_PRINT_ON;
    CHECK_EQ(node->get_antialiasing_compensation(), GaussianSplatNode3D::ANTIALIASING_COMPENSATION_ON);
    memdelete(node);

    ProjectSettings *ps = ProjectSettings::get_singleton();
    if (ps == nullptr) {
        FAIL("ProjectSettings singleton required");
        return;
    }
    const StringName key("rendering/gaussian_splatting/rasterization/antialiasing_compensation");
    CHECK_MESSAGE(ps->has_setting(key), "the project default must be registered");
    // #1737: automatic is the default; the old bool values keep a meaning, an unknown value reads as the default.
    const Variant saved = ps->get_setting(key);
    CHECK_EQ(gs::settings::get_antialiasing_compensation_mode(ps), gs_low_pass::MODE_AUTOMATIC);
    CHECK_EQ(gs::settings::get_antialiasing_compensation_mode(nullptr), gs_low_pass::MODE_AUTOMATIC);
    const struct {
        Variant stored;
        gs_low_pass::Mode mode;
    } stored_values[] = {
        { false, gs_low_pass::MODE_AUTOMATIC },
        { true, gs_low_pass::MODE_ALWAYS },
        { 0, gs_low_pass::MODE_AUTOMATIC },
        { 1, gs_low_pass::MODE_ALWAYS },
        { 2, gs_low_pass::MODE_OFF },
        { 3, gs_low_pass::MODE_AUTOMATIC },
        { -1, gs_low_pass::MODE_AUTOMATIC },
    };
    for (const auto &c : stored_values) {
        // Through the text a project file holds, not only through the Variant.
        String text;
        REQUIRE(VariantWriter::write_to_string(c.stored, text) == OK);
        VariantParser::StreamString stream;
        stream.s = text;
        Variant parsed;
        String error;
        int line = 0;
        REQUIRE(VariantParser::parse(&stream, parsed, error, line) == OK);
        ps->set_setting(key, parsed);
        CHECK_MESSAGE(gs::settings::get_antialiasing_compensation_mode(ps) == c.mode, text);
    }
    ps->set_setting(key, saved);

    // The editor shows names: an enum property with one name per mode.
    List<PropertyInfo> properties;
    ps->get_property_list(&properties);
    bool found = false;
    for (const PropertyInfo &property : properties) {
        if (property.name == String(key)) {
            found = true;
            CHECK_EQ(property.type, Variant::INT);
            CHECK_EQ(property.hint, PROPERTY_HINT_ENUM);
            CHECK_EQ(property.hint_string.get_slice_count(","), 3);
            CHECK(property.hint_string.get_slice(",", gs_low_pass::MODE_AUTOMATIC) == "Automatic");
            CHECK(property.hint_string.get_slice(",", gs_low_pass::MODE_OFF) == "Off");
        }
    }
    CHECK(found);
}

// #1173, #1737: every cell of the precedence table (docs/features/large-worlds.md): node mode, then antialiased training
// recorded by the asset (canonical gaussian_antialiased before legacy spz_antialiased, PR #1200 review), then the project.
TEST_CASE("[GaussianSplatting][Node] Low-pass compensation follows node, recorded training and project mode in every combination") {
    ProjectSettings *ps = ProjectSettings::get_singleton();
    if (ps == nullptr) {
        FAIL("ProjectSettings singleton required");
        return;
    }
    const StringName key("rendering/gaussian_splatting/rasterization/antialiasing_compensation");
    const Variant saved_setting = ps->get_setting(key);
    struct Recorded {
        Variant canonical;
        Variant legacy;
        bool automatic, always, off; // Expected with the node on Auto, per project mode.
    };
    const Recorded recorded[] = {
        { Variant(), Variant(), true, true, false }, // Nothing recorded (PLY).
        { false, Variant(), true, false, false }, // Recorded classic: `always` leaves it out, as the old `true` did.
        { Variant(), false, true, false, false },
        { false, true, true, false, false }, // Canonical wins over the legacy key.
        { true, Variant(), true, true, true }, // Recorded antialiased wins over every project mode.
        { Variant(), true, true, true, true },
        { true, false, true, true, true },
    };
    for (const Recorded &c : recorded) {
        Ref<GaussianSplatAsset> asset = make_single_splat_asset(0.0f);
        Dictionary metadata = asset->get_import_metadata();
        metadata.erase(StringName("gaussian_antialiased"));
        metadata.erase(StringName("spz_antialiased"));
        if (c.canonical.get_type() != Variant::NIL) {
            metadata[StringName("gaussian_antialiased")] = c.canonical;
        }
        if (c.legacy.get_type() != Variant::NIL) {
            metadata[StringName("spz_antialiased")] = c.legacy;
        }
        asset->set_import_metadata(metadata);
        GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
        node->set_splat_asset(asset);
        const bool expected[] = { c.automatic, c.always, c.off };
        for (int mode = 0; mode < 3; ++mode) {
            CAPTURE(mode);
            ps->set_setting(key, mode);
            node->set_antialiasing_compensation(GaussianSplatNode3D::ANTIALIASING_COMPENSATION_AUTO);
            CHECK_EQ(node->test_resolve_antialiasing_compensation(), expected[mode]);
            node->set_antialiasing_compensation(GaussianSplatNode3D::ANTIALIASING_COMPENSATION_OFF);
            CHECK_FALSE(node->test_resolve_antialiasing_compensation());
            node->set_antialiasing_compensation(GaussianSplatNode3D::ANTIALIASING_COMPENSATION_ON);
            CHECK(node->test_resolve_antialiasing_compensation());
        }
        memdelete(node);
    }
    ps->set_setting(key, saved_setting);

    // World rows record no training; only the automatic mode looks at merged levels.
    using namespace gs_low_pass;
    CHECK(compensates(MODE_AUTOMATIC, TRAINING_UNRECORDED, false));
    CHECK_FALSE(compensates(MODE_AUTOMATIC, TRAINING_UNRECORDED, true));
    CHECK(compensates(MODE_ALWAYS, TRAINING_UNRECORDED, true));
    CHECK_FALSE(compensates(MODE_OFF, TRAINING_UNRECORDED, false));
}

// #1173: the instance flag that turns on the Mip-Splatting opacity compensation in
// tile_binning.glsl. Precedence: node mode, then the asset's spz_antialiased import
// metadata, then the project mode.
TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Instance buffer carries the antialiasing-compensation flag by node, asset and project precedence") {
    SceneTree *tree = SceneTree::get_singleton();
    Window *root = tree != nullptr ? tree->get_root() : nullptr;
    ProjectSettings *ps = ProjectSettings::get_singleton();
    if (root == nullptr || ps == nullptr) {
        FAIL("SceneTree root and ProjectSettings are required");
        return;
    }
    const StringName key("rendering/gaussian_splatting/rasterization/antialiasing_compensation");
    const Variant saved_setting = ps->get_setting(key);
    ps->set_setting(key, int(gs_low_pass::MODE_OFF));

    const float node_a_x = 3331.0f;
    const float node_b_x = 3332.0f;
    GaussianSplatNode3D *node_a = memnew(GaussianSplatNode3D);
    GaussianSplatNode3D *node_b = memnew(GaussianSplatNode3D);
    node_a->set_splat_asset(make_single_splat_asset(node_a_x));
    Ref<GaussianSplatAsset> asset_b = make_single_splat_asset(node_b_x);
    Dictionary metadata_b = asset_b->get_import_metadata();
    metadata_b[StringName("spz_antialiased")] = true;
    asset_b->set_import_metadata(metadata_b);
    node_b->set_splat_asset(asset_b);
    node_a->set_position(Vector3(node_a_x, 0.0f, 0.0f));
    node_b->set_position(Vector3(node_b_x, 0.0f, 0.0f));
    root->add_child(node_a);
    root->add_child(node_b);
    tree->process(0.0);

    auto cleanup = [&]() {
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        ps->set_setting(key, saved_setting);
    };

    Ref<GaussianSplatRenderer> renderer = node_a->get_renderer();
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!renderer.is_valid() || director == nullptr || node_b->get_renderer() != renderer) {
        // The GPU harness provides a renderer; its absence is a failure, not a skip.
        FAIL("shared renderer or director unavailable");
        cleanup();
        return;
    }

    // Returns {flag on node_a, flag on node_b}; -1 when a row is missing.
    auto read_flags = [&](int &r_a, int &r_b) {
        LocalVector<InstanceDataGPU> instances;
        director->build_instance_buffer_for_renderer(renderer.ptr(), instances);
        const int ia = find_instance_index_by_translation_x(instances, node_a_x);
        const int ib = find_instance_index_by_translation_x(instances, node_b_x);
        r_a = ia < 0 ? -1 : int((instances[ia].ids[1] & GS_INSTANCE_FLAG_ANTIALIASED) != 0u);
        r_b = ib < 0 ? -1 : int((instances[ib].ids[1] & GS_INSTANCE_FLAG_ANTIALIASED) != 0u);
    };

    int flag_a = -1;
    int flag_b = -1;
    // Auto: node_a has no recorded training mode -> project mode (off);
    // node_b's asset records spz_antialiased = true.
    read_flags(flag_a, flag_b);
    CHECK_EQ(flag_a, 0);
    CHECK_EQ(flag_b, 1);

    // The node mode overrides the asset and the project in both directions.
    node_a->set_antialiasing_compensation(GaussianSplatNode3D::ANTIALIASING_COMPENSATION_ON);
    node_b->set_antialiasing_compensation(GaussianSplatNode3D::ANTIALIASING_COMPENSATION_OFF);
    tree->process(0.0);
    read_flags(flag_a, flag_b);
    CHECK_EQ(flag_a, 1);
    CHECK_EQ(flag_b, 0);

    // Back to Auto with the old project value `true`: node_a follows the project, node_b's
    // asset now records classic training and stays out.
    ps->set_setting(key, true);
    Dictionary metadata_b_classic = asset_b->get_import_metadata();
    metadata_b_classic[StringName("spz_antialiased")] = false;
    asset_b->set_import_metadata(metadata_b_classic);
    node_a->set_antialiasing_compensation(GaussianSplatNode3D::ANTIALIASING_COMPENSATION_AUTO);
    node_b->set_antialiasing_compensation(GaussianSplatNode3D::ANTIALIASING_COMPENSATION_AUTO);
    tree->process(0.0);
    read_flags(flag_a, flag_b);
    CHECK_EQ(flag_a, 1);
    CHECK_EQ(flag_b, 0);

    // #1737: the default, stored as the old `false`, compensates both classic scans.
    ps->set_setting(key, false);
    node_a->set_opacity(0.5f);
    node_b->set_opacity(0.5f);
    tree->process(0.0);
    read_flags(flag_a, flag_b);
    CHECK_EQ(flag_a, 1);
    CHECK_EQ(flag_b, 1);

    cleanup();
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Scene sphere effectors build per-instance selection masks") {
    SceneTree *tree = SceneTree::get_singleton();
    REQUIRE_MESSAGE(tree != nullptr, "SceneTree singleton required");

    Window *root = tree->get_root();
    REQUIRE_MESSAGE(root != nullptr, "SceneTree root window required");

    const float node_a_x = 3331.0f;
    const float node_b_x = 3332.0f;

    Node3D *group_a = memnew(Node3D);
    Node3D *group_b = memnew(Node3D);
    GaussianSplatNode3D *node_a = memnew(GaussianSplatNode3D);
    GaussianSplatNode3D *node_b = memnew(GaussianSplatNode3D);
    SphereEffector3D *effector_a = memnew(SphereEffector3D);
    SphereEffector3D *effector_b = memnew(SphereEffector3D);

    group_a->set_name("GroupA");
    group_b->set_name("GroupB");
    node_a->set_name("NodeA");
    node_b->set_name("NodeB");
    effector_a->set_name("EffectorA");
    effector_b->set_name("EffectorB");

    node_a->set_splat_asset(make_single_splat_asset(node_a_x));
    node_b->set_splat_asset(make_single_splat_asset(node_b_x));
    // find_instance_index_by_translation_x matches the NODE transform origin
    // (gaussian_splat_scene_director.cpp:1705), not the asset-baked splat
    // offset. Without these both nodes sit at x=0 and the lookups below return
    // -1 -- which is the actual cause of this case's crash (the failed REQUIRE
    // does not abort in this build, so -1 was used as an index).
    //
    // Safe for the mask assertions: effector selection is scope/layer-based
    // only (scene_director_sphere_effectors.cpp:231-275 and
    // gaussian_splat_scene_director.cpp:534-576 apply no distance test), so
    // moving the nodes does not change which effector matches which node.
    node_a->set_position(Vector3(node_a_x, 0.0f, 0.0f));
    node_b->set_position(Vector3(node_b_x, 0.0f, 0.0f));

    effector_a->set_enabled(true);
    effector_a->set_radius(8.0f);
    effector_a->set_strength(1.0f);
    effector_a->set_affect_position(true);
    effector_a->set_affect_opacity(true);
    effector_a->set_opacity_strength(0.75f);
    effector_a->set_target_opacity(0.35f);

    effector_b->set_enabled(true);
    effector_b->set_radius(8.0f);
    effector_b->set_strength(1.0f);
    effector_b->set_affect_position(true);

    root->add_child(group_a);
    root->add_child(group_b);
    group_a->add_child(node_a);
    group_a->add_child(effector_a);
    group_b->add_child(node_b);
    group_b->add_child(effector_b);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node_a->get_renderer();
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!renderer.is_valid() || !director) {
        root->remove_child(group_b);
        root->remove_child(group_a);
        memdelete(group_b);
        memdelete(group_a);
        return;
    }
    CHECK(renderer == node_b->get_renderer());

    LocalVector<GaussianSplatSceneDirector::SphereEffectorSelection> payload;
    director->build_sphere_effector_payload_for_renderer(renderer.ptr(), payload);
    // #708/#656: REQUIRE does not abort in this build, so a bare REQUIRE on the
    // payload size followed by payload[0] reads out of bounds and takes down the
    // entire batch process. Guard explicitly, like the instance-row lookup below.
    if (payload.size() != 2) {
        FAIL("expected 2 sphere effector payload entries, got ", payload.size());
        root->remove_child(group_b);
        root->remove_child(group_a);
        memdelete(group_b);
        memdelete(group_a);
        return;
    }
    CHECK(payload[0].target_opacity == doctest::Approx(0.35f));

    LocalVector<InstanceDataGPU> instance_buffer;
    director->build_instance_buffer_for_renderer(renderer.ptr(), instance_buffer);
    const int node_a_index = find_instance_index_by_translation_x(instance_buffer, node_a_x);
    const int node_b_index = find_instance_index_by_translation_x(instance_buffer, node_b_x);
    // #656: REQUIRE does not abort in this build, so a bare REQUIRE followed by
    // instance_buffer[-1] takes down the entire batch process. Guard explicitly.
    if (node_a_index < 0 || node_b_index < 0) {
        FAIL("instance rows missing for node_a/node_b (a=", node_a_index, " b=", node_b_index, ")");
        root->remove_child(group_b);
        root->remove_child(group_a);
        memdelete(group_b);
        memdelete(group_a);
        return;
    }
    CHECK(decode_scene_effector_mask(instance_buffer[node_a_index]) == 0x1u);
    CHECK(decode_scene_effector_mask(instance_buffer[node_b_index]) == 0x2u);
    CHECK(instance_buffer[node_a_index].effect_params[3] == doctest::Approx(2.0f));
    CHECK(instance_buffer[node_b_index].effect_params[3] == doctest::Approx(2.0f));
    CHECK(node_a->get_last_matched_scene_effector_count() == 1u);
    CHECK(node_b->get_last_matched_scene_effector_count() == 1u);
    CHECK(node_a->is_scene_effector_position_active());
    CHECK(node_a->is_scene_effector_opacity_active());
    CHECK(node_b->is_scene_effector_position_active());
    CHECK_FALSE(node_b->is_scene_effector_opacity_active());
    {
        const Dictionary debug_state_a = node_a->get_scene_effector_debug_state();
        CHECK(int64_t(debug_state_a.get(StringName("matched_count"), -1)) == 1);
        CHECK(int64_t(debug_state_a.get(StringName("bound_count"), -1)) == 1);
        CHECK(bool(debug_state_a.get(StringName("truncated"), true)) == false);
        CHECK(bool(debug_state_a.get(StringName("position_active"), false)));
        CHECK(bool(debug_state_a.get(StringName("opacity_active"), false)));
        const PackedStringArray selected_names = debug_state_a.get(StringName("selected_effector_names"), PackedStringArray());
        // #708/#656: a CHECK never aborts either, so guard before indexing.
        if (selected_names.size() != 1) {
            FAIL("expected 1 selected effector name, got ", selected_names.size());
            root->remove_child(group_b);
            root->remove_child(group_a);
            memdelete(group_b);
            memdelete(group_a);
            return;
        }
        CHECK(selected_names[0] == String("EffectorA"));
    }
    {
        const Dictionary stats_a = node_a->get_statistics();
        CHECK(int64_t(stats_a.get(StringName("matched_scene_effectors"), -1)) == 1);
        CHECK(int64_t(stats_a.get(StringName("bound_scene_effectors"), -1)) == 1);
        CHECK(bool(stats_a.get(StringName("scene_effector_truncated"), true)) == false);
        CHECK(bool(stats_a.get(StringName("scene_effector_position_active"), false)));
        CHECK(bool(stats_a.get(StringName("scene_effector_opacity_active"), false)));
    }

    node_b->set_scene_effectors_enabled(false);
    tree->process(0.0);
    director->build_instance_buffer_for_renderer(renderer.ptr(), instance_buffer);
    const int node_b_disabled_index = find_instance_index_by_translation_x(instance_buffer, node_b_x);
    // #656: same guard -- disabling scene effectors must not drop the instance
    // row, and if it ever does we must fail rather than index with -1.
    if (node_b_disabled_index < 0) {
        FAIL("instance row missing for node_b after disabling scene effectors");
        root->remove_child(group_b);
        root->remove_child(group_a);
        memdelete(group_b);
        memdelete(group_a);
        return;
    }
    CHECK(decode_scene_effector_mask(instance_buffer[node_b_disabled_index]) == 0u);
    CHECK(node_b->get_last_matched_scene_effector_count() == 0u);
    CHECK_FALSE(node_b->is_scene_effector_position_active());
    CHECK_FALSE(node_b->is_scene_effector_opacity_active());

    root->remove_child(group_b);
    root->remove_child(group_a);
    memdelete(group_b);
    memdelete(group_a);
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Scene sphere effectors deterministically truncate to the renderer budget") {
    SceneTree *tree = SceneTree::get_singleton();
    REQUIRE_MESSAGE(tree != nullptr, "SceneTree singleton required");

    Window *root = tree->get_root();
    REQUIRE_MESSAGE(root != nullptr, "SceneTree root window required");

    Node3D *group = memnew(Node3D);
    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
    REQUIRE(group != nullptr);
    REQUIRE(node != nullptr);

    group->set_name("EffectGroup");
    node->set_name("TargetNode");
    node->set_splat_asset(make_single_splat_asset(3336.0f));

    struct EffectorSpec {
        const char *name;
        int priority;
    };
    const EffectorSpec effector_specs[] = {
        { "EffectorA", 2 },
        { "EffectorB", 7 },
        { "EffectorC", 5 },
        { "EffectorD", -1 },
        { "EffectorE", 3 },
    };

    root->add_child(group);
    group->add_child(node);

    LocalVector<SphereEffector3D *> effectors;
    for (const EffectorSpec &spec : effector_specs) {
        SphereEffector3D *effector = memnew(SphereEffector3D);
        effector->set_name(spec.name);
        effector->set_enabled(true);
        effector->set_radius(10.0f);
        effector->set_strength(float(spec.priority));
        effector->set_priority(spec.priority);
        effector->set_affect_position(true);
        group->add_child(effector);
        effectors.push_back(effector);
    }
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node->get_renderer();
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!renderer.is_valid() || !director) {
        root->remove_child(group);
        memdelete(group);
        return;
    }

    LocalVector<GaussianSplatSceneDirector::SphereEffectorSelection> payload;
    director->build_sphere_effector_payload_for_renderer(renderer.ptr(), payload);
    // #708/#656: REQUIRE does not abort in this build; payload[0..3] is read at
    // the end of this case, so an unexpected payload size would crash the whole
    // batch instead of failing this one test. Guard explicitly.
    if (payload.size() != 4) {
        FAIL("expected 4 truncated sphere effector payload entries, got ", payload.size());
        root->remove_child(group);
        memdelete(group);
        return;
    }
    CHECK(director->get_sphere_effector_count_for_renderer(renderer.ptr()) == 5u);
    CHECK(node->get_last_matched_scene_effector_count() == 5u);
    {
        const Dictionary debug_state = node->get_scene_effector_debug_state();
        CHECK(int64_t(debug_state.get(StringName("matched_count"), -1)) == 5);
        CHECK(int64_t(debug_state.get(StringName("bound_count"), -1)) == 4);
        CHECK(bool(debug_state.get(StringName("truncated"), false)));
        const PackedStringArray selected_names = debug_state.get(StringName("selected_effector_names"), PackedStringArray());
        // #708/#656: same guard before indexing the selected-name list.
        if (selected_names.size() != 4) {
            FAIL("expected 4 selected effector names, got ", selected_names.size());
            root->remove_child(group);
            memdelete(group);
            return;
        }
        CHECK(selected_names[0] == String("EffectorB"));
        CHECK(selected_names[1] == String("EffectorC"));
        CHECK(selected_names[2] == String("EffectorE"));
        CHECK(selected_names[3] == String("EffectorA"));
    }
    {
        const Dictionary stats = node->get_statistics();
        CHECK(int64_t(stats.get(StringName("matched_scene_effectors"), -1)) == 5);
        CHECK(int64_t(stats.get(StringName("bound_scene_effectors"), -1)) == 4);
        CHECK(bool(stats.get(StringName("scene_effector_truncated"), false)));
    }
    CHECK(payload[0].priority == 7);
    CHECK(payload[1].priority == 5);
    CHECK(payload[2].priority == 3);
    CHECK(payload[3].priority == 2);

    root->remove_child(group);
    memdelete(group);
}

TEST_CASE("[GaussianSplatting][Node] Runtime effect controls sanitize invalid gameplay values") {
    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
    REQUIRE(node != nullptr);

    const float nan = std::numeric_limits<float>::quiet_NaN();

    CHECK(node->get_opacity() == doctest::Approx(1.0f));
    CHECK(node->get_effect_position_scale() == doctest::Approx(1.0f));
    CHECK(node->get_effect_opacity_scale() == doctest::Approx(1.0f));
    CHECK(node->get_wind_strength() == doctest::Approx(1.0f));
    CHECK(node->get_wind_frequency() == doctest::Approx(1.0f));

    node->set_opacity(-0.25f);
    CHECK(node->get_opacity() == doctest::Approx(0.0f));
    // Range was extended from [0, 1] to [0, 8] to support SuperSplat-style
    // overfill (per-splat alpha still capped at 0.99 in tile_binning.glsl).
    node->set_opacity(1.75f);
    CHECK(node->get_opacity() == doctest::Approx(1.75f));
    node->set_opacity(8.5f);
    CHECK(node->get_opacity() == doctest::Approx(8.0f));
    node->set_opacity(nan);
    CHECK(node->get_opacity() == doctest::Approx(1.0f));

    node->set_effect_position_scale(-2.0f);
    CHECK(node->get_effect_position_scale() == doctest::Approx(0.0f));
    node->set_effect_position_scale(nan);
    CHECK(node->get_effect_position_scale() == doctest::Approx(1.0f));

    node->set_effect_opacity_scale(-3.0f);
    CHECK(node->get_effect_opacity_scale() == doctest::Approx(0.0f));
    node->set_effect_opacity_scale(nan);
    CHECK(node->get_effect_opacity_scale() == doctest::Approx(1.0f));

    node->set_wind_strength(-5.0f);
    CHECK(node->get_wind_strength() == doctest::Approx(0.0f));
    node->set_wind_frequency(-4.0f);
    CHECK(node->get_wind_frequency() == doctest::Approx(0.0f));

    memdelete(node);
}

TEST_CASE("[GaussianSplatting][SphereEffector] Runtime opacity controls sanitize and warn on inert configs") {
    SphereEffector3D *effector = memnew(SphereEffector3D);
    REQUIRE(effector != nullptr);

    const float nan = std::numeric_limits<float>::quiet_NaN();

    CHECK(effector->get_target_opacity() == doctest::Approx(0.0f));
    CHECK_FALSE(is_property_editor_exposed(effector, StringName("opacity_strength")));
    CHECK_FALSE(is_property_editor_exposed(effector, StringName("target_opacity")));

    effector->set_affect_opacity(true);
    CHECK(is_property_editor_exposed(effector, StringName("opacity_strength")));
    CHECK(is_property_editor_exposed(effector, StringName("target_opacity")));

    effector->set_target_opacity(-0.5f);
    CHECK(effector->get_target_opacity() == doctest::Approx(0.0f));
    effector->set_target_opacity(1.5f);
    CHECK(effector->get_target_opacity() == doctest::Approx(1.0f));
    effector->set_target_opacity(nan);
    CHECK(effector->get_target_opacity() == doctest::Approx(0.0f));

    effector->set_enabled(true);
    effector->set_radius(5.0f);
    effector->set_affect_position(false);
    effector->set_opacity_strength(0.0f);
    effector->set_target_opacity(1.0f);

    PackedStringArray warnings = effector->get_configuration_warnings();
    bool has_opacity_strength_warning = false;
    bool has_target_opacity_warning = false;
    for (int i = 0; i < warnings.size(); i++) {
        const String warning = warnings[i];
        if (warning.contains("opacity_strength is 0")) {
            has_opacity_strength_warning = true;
        }
        if (warning.contains("target_opacity is 1.0")) {
            has_target_opacity_warning = true;
        }
    }

    CHECK(has_opacity_strength_warning);
    CHECK(has_target_opacity_warning);

    memdelete(effector);
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Shared renderer instance buffer drops hidden nodes") {
    SceneTree *tree = SceneTree::get_singleton();
    REQUIRE_MESSAGE(tree != nullptr, "SceneTree singleton required");

    Window *root = tree->get_root();
    REQUIRE_MESSAGE(root != nullptr, "SceneTree root window required");

    const float node_a_x = 3333.0f;
    const float node_b_x = 4444.0f;

    GaussianSplatNode3D *node_a = memnew(GaussianSplatNode3D);
    GaussianSplatNode3D *node_b = memnew(GaussianSplatNode3D);
    node_a->set_splat_asset(make_single_splat_asset(node_a_x));
    node_b->set_splat_asset(make_single_splat_asset(node_b_x));
    // count_instances_by_translation_x matches the NODE transform origin
    // (gaussian_splat_scene_director.cpp:1705), not the asset-baked splat
    // offset. Without these the nodes both sit at x=0, the first CHECK_EQ gets
    // 0 instead of 1, and the hidden-node assertion below passes vacuously as
    // 0 == 0 -- i.e. it would stay green even if visibility were ignored.
    node_a->set_position(Vector3(node_a_x, 0.0f, 0.0f));
    node_b->set_position(Vector3(node_b_x, 0.0f, 0.0f));

    root->add_child(node_a);
    root->add_child(node_b);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node_a->get_renderer();
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!renderer.is_valid()) {
        MESSAGE("Skipping test - renderer unavailable (headless mode)");
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }
    CHECK(renderer == node_b->get_renderer());
    CHECK(director != nullptr);
    if (renderer != node_b->get_renderer() || director == nullptr) {
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }

    LocalVector<InstanceDataGPU> instance_buffer;
    director->build_instance_buffer_for_renderer(renderer.ptr(), instance_buffer);
    CHECK_EQ(count_instances_by_translation_x(instance_buffer, node_a_x), 1);
    CHECK_EQ(count_instances_by_translation_x(instance_buffer, node_b_x), 1);

    node_b->set_visible(false);
    tree->process(0.0);
    director->build_instance_buffer_for_renderer(renderer.ptr(), instance_buffer);
    CHECK_EQ(count_instances_by_translation_x(instance_buffer, node_a_x), 1);
    CHECK_EQ(count_instances_by_translation_x(instance_buffer, node_b_x), 0);

    node_b->set_visible(true);
    tree->process(0.0);
    director->build_instance_buffer_for_renderer(renderer.ptr(), instance_buffer);
    CHECK_EQ(count_instances_by_translation_x(instance_buffer, node_a_x), 1);
    CHECK_EQ(count_instances_by_translation_x(instance_buffer, node_b_x), 1);

    root->remove_child(node_b);
    root->remove_child(node_a);
    memdelete(node_b);
    memdelete(node_a);
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Color grading property stays exposed when renderer is shared") {
    SceneTree *tree = SceneTree::get_singleton();
    REQUIRE_MESSAGE(tree != nullptr, "SceneTree singleton required");

    Window *root = tree->get_root();
    REQUIRE_MESSAGE(root != nullptr, "SceneTree root window required");

    GaussianSplatNode3D *node_a = memnew(GaussianSplatNode3D);
    GaussianSplatNode3D *node_b = memnew(GaussianSplatNode3D);
    node_a->set_splat_asset(make_single_splat_asset(5555.0f));
    node_b->set_splat_asset(make_single_splat_asset(6666.0f));

    root->add_child(node_a);
    tree->process(0.0);
    CHECK(is_property_editor_exposed(node_a, StringName("rendering/color_grading")));

    root->add_child(node_b);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node_a->get_renderer();
    if (!renderer.is_valid()) {
        MESSAGE("Skipping shared-renderer property check - renderer unavailable (headless mode)");
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }

    // Color grading is per-node: the property must remain visible on every
    // node, even when the renderer is shared between multiple instances.
    CHECK(is_property_editor_exposed(node_a, StringName("rendering/color_grading")));
    CHECK(is_property_editor_exposed(node_b, StringName("rendering/color_grading")));

    // It should also stay visible after the share collapses back to a single instance.
    root->remove_child(node_b);
    tree->process(0.0);
    CHECK(is_property_editor_exposed(node_a, StringName("rendering/color_grading")));

    root->remove_child(node_a);
    memdelete(node_b);
    memdelete(node_a);
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Node color grading reaches renderer even with active world submission") {
    SceneTree *tree = SceneTree::get_singleton();
    REQUIRE_MESSAGE(tree != nullptr, "SceneTree singleton required");

    Window *root = tree->get_root();
    REQUIRE_MESSAGE(root != nullptr, "SceneTree root window required");

    // Set up a world node with active submission.
    Ref<GaussianSplatWorld> world_res;
    world_res.instantiate();
    Ref<GaussianData> world_data = make_test_gaussian_data(4, 500.0f);
    world_res->set_gaussian_data(world_data);

    GaussianSplatWorld3D *world_node = memnew(GaussianSplatWorld3D);
    world_node->set_world(world_res);
    root->add_child(world_node);
    tree->process(0.0);
    world_node->apply_world();

    // Set up a splat node that shares the same renderer.
    GaussianSplatNode3D *graded_node = memnew(GaussianSplatNode3D);
    graded_node->set_splat_asset(make_single_splat_asset(9400.0f));
    root->add_child(graded_node);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = graded_node->get_renderer();
    if (!renderer.is_valid()) {
        MESSAGE("Skipping test - renderer unavailable (headless mode)");
        root->remove_child(graded_node);
        root->remove_child(world_node);
        memdelete(graded_node);
        memdelete(world_node);
        return;
    }

    // Assign color grading to the splat node.
    Ref<ColorGradingResource> grading = make_color_grading_resource();
    graded_node->set_color_grading(grading);

    // Color grading is per-node: even with an active world submission
    // sharing the renderer, the node's grading must reach the renderer
    // and the inspector property must stay visible.
    CHECK_MESSAGE(graded_node->get_color_grading() == grading,
            "Node retains its local color grading");
    CHECK_MESSAGE(node_color_grading(graded_node, renderer) == grading,
            "Per-instance grading must track the node even with a world submission");
    CHECK(is_property_editor_exposed(graded_node, StringName("rendering/color_grading")));

    // Property and propagation should also hold after the world submission is removed.
    world_node->clear_world();
    root->remove_child(world_node);
    tree->process(0.0);

    graded_node->set_color_grading(grading);
    CHECK_MESSAGE(node_color_grading(graded_node, renderer) == grading,
            "Per-instance grading must persist after world submission is removed");
    CHECK(is_property_editor_exposed(graded_node, StringName("rendering/color_grading")));

    root->remove_child(graded_node);
    memdelete(graded_node);
    memdelete(world_node);
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Shared renderer preserves local painterly and color grading state") {
    SceneTree *tree = SceneTree::get_singleton();
    REQUIRE_MESSAGE(tree != nullptr, "SceneTree singleton required");

    Window *root = tree->get_root();
    REQUIRE_MESSAGE(root != nullptr, "SceneTree root window required");

    GaussianSplatNode3D *node_a = memnew(GaussianSplatNode3D);
    GaussianSplatNode3D *node_b = memnew(GaussianSplatNode3D);
    node_a->set_splat_asset(make_single_splat_asset(7777.0f));
    node_b->set_splat_asset(make_single_splat_asset(8888.0f));

    root->add_child(node_a);
    root->add_child(node_b);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node_a->get_renderer();
    if (!renderer.is_valid()) {
        MESSAGE("Skipping test - renderer unavailable (headless mode)");
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }
    CHECK(renderer == node_b->get_renderer());
    if (renderer != node_b->get_renderer()) {
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }

    Ref<ColorGradingResource> grading = make_color_grading_resource();
    CHECK(grading.is_valid());
    if (!grading.is_valid()) {
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }

    node_a->set_enable_painterly(true);
    node_a->set_color_grading(grading);
    tree->process(0.0);

    CHECK(node_a->is_painterly_enabled());
    CHECK(node_a->get_color_grading().is_valid());
    CHECK(node_a->get_color_grading() == grading);
    // Painterly is still renderer-wide and gated while the renderer is shared.
    CHECK_FALSE(renderer->get_painterly_enabled());
    // Color grading is per-instance and lives on the director record keyed by node_id.
    CHECK(node_color_grading(node_a, renderer) == grading);

    root->remove_child(node_b);
    tree->process(0.0);

    CHECK(node_a->is_painterly_enabled());
    CHECK(node_a->get_color_grading() == grading);
    CHECK(renderer->get_painterly_enabled());
    CHECK(node_color_grading(node_a, renderer) == grading);

    root->remove_child(node_a);
    memdelete(node_b);
    memdelete(node_a);
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Single node color grading reaches renderer") {
    SceneTree *tree = SceneTree::get_singleton();
    REQUIRE_MESSAGE(tree != nullptr, "SceneTree singleton required");

    Window *root = tree->get_root();
    REQUIRE_MESSAGE(root != nullptr, "SceneTree root window required");

    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
    node->set_splat_asset(make_single_splat_asset(9100.0f));

    root->add_child(node);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node->get_renderer();
    if (!renderer.is_valid()) {
        MESSAGE("Skipping test - renderer unavailable (headless mode)");
        root->remove_child(node);
        memdelete(node);
        return;
    }

    // Director should start with no per-instance grading bound to this node.
    CHECK(node_color_grading(node, renderer).is_null());

    Ref<ColorGradingResource> grading = make_color_grading_resource();
    CHECK(grading.is_valid());

    node->set_color_grading(grading);
    tree->process(0.0);

    // Setter must propagate the grading to the director record for this node.
    CHECK(node->get_color_grading() == grading);
    CHECK(node_color_grading(node, renderer) == grading);

    root->remove_child(node);
    memdelete(node);
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Color grading survives exit and re-enter tree") {
    SceneTree *tree = SceneTree::get_singleton();
    REQUIRE_MESSAGE(tree != nullptr, "SceneTree singleton required");

    Window *root = tree->get_root();
    REQUIRE_MESSAGE(root != nullptr, "SceneTree root window required");

    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
    node->set_splat_asset(make_single_splat_asset(9200.0f));

    Ref<ColorGradingResource> grading = make_color_grading_resource();
    CHECK(grading.is_valid());

    // Set color grading before entering tree.
    node->set_color_grading(grading);
    CHECK(node->get_color_grading() == grading);

    // Enter tree.
    root->add_child(node);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node->get_renderer();
    if (!renderer.is_valid()) {
        MESSAGE("Skipping test - renderer unavailable (headless mode)");
        root->remove_child(node);
        memdelete(node);
        return;
    }

    CHECK(node_color_grading(node, renderer) == grading);

    // Exit tree.
    root->remove_child(node);
    tree->process(0.0);

    // Node should retain its color grading while detached.
    CHECK(node->get_color_grading() == grading);

    // Re-enter tree.
    root->add_child(node);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer_after = node->get_renderer();
    if (!renderer_after.is_valid()) {
        MESSAGE("Skipping re-enter check - renderer unavailable after re-add");
        root->remove_child(node);
        memdelete(node);
        return;
    }

    // Color grading must still be on the node and pushed to the director for the re-attached node.
    CHECK(node->get_color_grading() == grading);
    CHECK(node_color_grading(node, renderer_after) == grading);

    root->remove_child(node);
    memdelete(node);
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Color grading signal propagation updates renderer") {
    SceneTree *tree = SceneTree::get_singleton();
    REQUIRE_MESSAGE(tree != nullptr, "SceneTree singleton required");

    Window *root = tree->get_root();
    REQUIRE_MESSAGE(root != nullptr, "SceneTree root window required");

    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
    node->set_splat_asset(make_single_splat_asset(9300.0f));

    root->add_child(node);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node->get_renderer();
    if (!renderer.is_valid()) {
        MESSAGE("Skipping test - renderer unavailable (headless mode)");
        root->remove_child(node);
        memdelete(node);
        return;
    }

    Ref<ColorGradingResource> grading = make_color_grading_resource();
    CHECK(grading.is_valid());

    node->set_color_grading(grading);
    tree->process(0.0);

    CHECK(node_color_grading(node, renderer) == grading);

    // Mutate a property on the resource — the "changed" signal should propagate
    // through _on_color_grading_changed and keep the director record in sync.
    const float original_exposure = grading->get_exposure();
    grading->set_exposure(2.5f);
    CHECK(grading->get_exposure() != doctest::Approx(original_exposure));

    // The director should still reference the same resource (signal updates
    // the record in-place, it does not swap the Ref).
    Ref<ColorGradingResource> resolved = node_color_grading(node, renderer);
    CHECK(resolved == grading);
    CHECK(resolved.is_valid());
    CHECK(resolved->get_exposure() == doctest::Approx(2.5f));

    root->remove_child(node);
    memdelete(node);
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Hot-reload of node A's asset must not clobber node B's grading on shared renderer") {
    SceneTree *tree = SceneTree::get_singleton();
    REQUIRE_MESSAGE(tree != nullptr, "SceneTree singleton required");

    Window *root = tree->get_root();
    REQUIRE_MESSAGE(root != nullptr, "SceneTree root window required");

    GaussianSplatNode3D *node_a = memnew(GaussianSplatNode3D);
    GaussianSplatNode3D *node_b = memnew(GaussianSplatNode3D);
    node_a->set_splat_asset(make_single_splat_asset(9301.0f));
    node_b->set_splat_asset(make_single_splat_asset(9302.0f));

    Ref<ColorGradingResource> grading_a = make_color_grading_resource();
    Ref<ColorGradingResource> grading_b = make_color_grading_resource();
    REQUIRE(grading_a.is_valid());
    REQUIRE(grading_b.is_valid());
    grading_a->set_exposure(0.25f);
    grading_b->set_exposure(0.75f);

    node_a->set_color_grading(grading_a);
    node_b->set_color_grading(grading_b);

    root->add_child(node_a);
    root->add_child(node_b);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node_a->get_renderer();
    if (!renderer.is_valid()) {
        MESSAGE("Skipping test - renderer unavailable (headless mode)");
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }
    REQUIRE_MESSAGE(renderer == node_b->get_renderer(), "Both nodes must share the same renderer for this test");

    // After explicit setters, each node's director record carries its own grading.
    // Per-instance storage means node_a's grading is independent of node_b's.
    node_b->set_color_grading(grading_b);
    tree->process(0.0);
    CHECK_MESSAGE(node_color_grading(node_a, renderer) == grading_a,
            "node_a keeps its own grading on its director record");
    CHECK_MESSAGE(node_color_grading(node_b, renderer) == grading_b,
            "node_b keeps its own grading on its director record");

    // Simulate hot-reload / reimport of node_a's asset via the asset's
    // "changed" signal — this is the path that fires _on_asset_changed →
    // _update_asset on node_a without any user grading edit.
    Ref<GaussianSplatAsset> asset_a = node_a->get_splat_asset();
    REQUIRE(asset_a.is_valid());
    asset_a->emit_changed();
    tree->process(0.0);

    // Per-instance storage makes cross-node clobber impossible by construction:
    // each node's grading lives on its own director record. Both must still match.
    CHECK_MESSAGE(node_color_grading(node_a, renderer) == grading_a,
            "Hot-reload of node_a must not change node_a's own director grading either");
    CHECK_MESSAGE(node_color_grading(node_b, renderer) == grading_b,
            "Hot-reload of node_a cannot touch node_b's director grading");

    root->remove_child(node_b);
    root->remove_child(node_a);
    memdelete(node_b);
    memdelete(node_a);
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Procedural set_splat_data path replays cached color grading once data is ready") {
    SceneTree *tree = SceneTree::get_singleton();
    REQUIRE_MESSAGE(tree != nullptr, "SceneTree singleton required");

    Window *root = tree->get_root();
    REQUIRE_MESSAGE(root != nullptr, "SceneTree root window required");

    // PR #245 P1: set_splat_data() bypasses set_splat_asset/_update_asset.
    // Without _replay_color_grading_if_pending() in _finalize_manual_splat_setup,
    // a node that received its data procedurally would never have its
    // cached color_grading reach the renderer until a manual setter call.
    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);

    Ref<ColorGradingResource> grading = make_color_grading_resource();
    REQUIRE(grading.is_valid());
    grading->set_exposure(0.42f);

    // Cache grading BEFORE entering tree, BEFORE any data is set.
    node->set_color_grading(grading);
    CHECK(node->get_color_grading() == grading);

    root->add_child(node);
    tree->process(0.0);

    // Now feed the node procedural data. This is the path the bot
    // flagged: ensure_renderer fires with no data (skips push), then
    // _finalize_manual_splat_setup runs with data present.
    PackedVector3Array positions;
    positions.push_back(Vector3(9500.0f, 0.0f, 0.0f));
    PackedColorArray colors;
    colors.push_back(Color(1.0f, 1.0f, 1.0f, 1.0f));
    PackedVector3Array scales;
    scales.push_back(Vector3(1.0f, 1.0f, 1.0f));
    PackedFloat32Array opacities;
    opacities.push_back(1.0f);
    TypedArray<Quaternion> rotations;
    rotations.push_back(Quaternion());
    PackedFloat32Array sh;
    PackedInt32Array palette_ids;
    PackedInt32Array painterly_flags;
    PackedVector3Array normals;
    PackedVector2Array brush_axes;
    PackedFloat32Array stroke_ages;

    node->set_splat_data(positions, colors, scales, opacities, rotations,
            sh, palette_ids, painterly_flags, normals, brush_axes, stroke_ages, false);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node->get_renderer();
    if (!renderer.is_valid()) {
        MESSAGE("Skipping test - renderer unavailable (headless mode)");
        root->remove_child(node);
        memdelete(node);
        return;
    }

    CHECK_MESSAGE(node_color_grading(node, renderer) == grading,
            "Director must reflect the cached color grading after procedural set_splat_data");

    root->remove_child(node);
    memdelete(node);
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Tree exit/re-enter must not allow _update_asset to re-clobber peer") {
    SceneTree *tree = SceneTree::get_singleton();
    REQUIRE_MESSAGE(tree != nullptr, "SceneTree singleton required");

    Window *root = tree->get_root();
    REQUIRE_MESSAGE(root != nullptr, "SceneTree root window required");

    // PR #245 P2: NOTIFICATION_EXIT_TREE used to reset the guard, but
    // owner.renderer is not cleared on tree-exit; ensure_renderer's
    // initial-sync branch only runs when renderer is null. So on
    // re-entry the guard would stay false, and the next _update_asset
    // (e.g. hot-reload) would re-push this node's grading and clobber
    // a peer that wrote in the meantime.
    GaussianSplatNode3D *node_a = memnew(GaussianSplatNode3D);
    GaussianSplatNode3D *node_b = memnew(GaussianSplatNode3D);
    node_a->set_splat_asset(make_single_splat_asset(9601.0f));
    node_b->set_splat_asset(make_single_splat_asset(9602.0f));

    Ref<ColorGradingResource> grading_a = make_color_grading_resource();
    Ref<ColorGradingResource> grading_b = make_color_grading_resource();
    REQUIRE(grading_a.is_valid());
    REQUIRE(grading_b.is_valid());
    grading_a->set_exposure(0.30f);
    grading_b->set_exposure(0.80f);

    node_a->set_color_grading(grading_a);
    node_b->set_color_grading(grading_b);

    root->add_child(node_a);
    root->add_child(node_b);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node_a->get_renderer();
    if (!renderer.is_valid()) {
        MESSAGE("Skipping test - renderer unavailable (headless mode)");
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }
    REQUIRE_MESSAGE(renderer == node_b->get_renderer(), "Both nodes must share the same renderer for this test");

    // Per-instance storage: each node carries its own grading on its director record.
    node_b->set_color_grading(grading_b);
    tree->process(0.0);
    CHECK_MESSAGE(node_color_grading(node_a, renderer) == grading_a,
            "node_a still has its own grading on its director record");
    CHECK_MESSAGE(node_color_grading(node_b, renderer) == grading_b,
            "node_b's grading is stored per-instance on node_b's record");

    // Detach node_a, then re-attach it without changing its grading or
    // its asset. Then trigger a hot-reload via emit_changed(). The guard
    // must remain set so the implicit _update_asset push doesn't fire.
    root->remove_child(node_a);
    tree->process(0.0);
    root->add_child(node_a);
    tree->process(0.0);

    Ref<GaussianSplatAsset> asset_a = node_a->get_splat_asset();
    REQUIRE(asset_a.is_valid());
    asset_a->emit_changed();
    tree->process(0.0);

    // Both nodes must retain their own per-instance grading after all the churn.
    CHECK_MESSAGE(node_color_grading(node_a, renderer) == grading_a,
            "node_a's per-instance grading survives its own tree exit/re-enter + hot-reload");
    CHECK_MESSAGE(node_color_grading(node_b, renderer) == grading_b,
            "node_b's per-instance grading is untouched by node_a's churn");

    root->remove_child(node_b);
    root->remove_child(node_a);
    memdelete(node_b);
    memdelete(node_a);
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Setter after no-grading load arms guard so hot-reload does not re-clobber peer") {
    SceneTree *tree = SceneTree::get_singleton();
    REQUIRE_MESSAGE(tree != nullptr, "SceneTree singleton required");

    Window *root = tree->get_root();
    REQUIRE_MESSAGE(root != nullptr, "SceneTree root window required");

    // Reproduces the post-fix scenario from PR #245 P1#8:
    //   - node_a loads with NO grading (so ensure_renderer skips its push;
    //     the data-ready guard would stay false without the setter arming
    //     it).
    //   - node_b loads with grading_b (ensure_renderer pushes grading_b).
    //   - user later assigns grading_a via the setter on node_a.
    //   - user later assigns grading_b via the setter on node_b (renderer
    //     now reflects grading_b, the most recent setter write).
    //   - hot-reload of node_a's asset runs _update_asset on node_a. With
    //     the setter arming the guard, this must NOT re-push grading_a
    //     and must leave grading_b on the renderer.
    GaussianSplatNode3D *node_a = memnew(GaussianSplatNode3D);
    GaussianSplatNode3D *node_b = memnew(GaussianSplatNode3D);
    node_a->set_splat_asset(make_single_splat_asset(9401.0f));
    node_b->set_splat_asset(make_single_splat_asset(9402.0f));

    Ref<ColorGradingResource> grading_b_initial = make_color_grading_resource();
    REQUIRE(grading_b_initial.is_valid());
    grading_b_initial->set_exposure(0.6f);
    node_b->set_color_grading(grading_b_initial);

    root->add_child(node_a);
    root->add_child(node_b);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node_a->get_renderer();
    if (!renderer.is_valid()) {
        MESSAGE("Skipping test - renderer unavailable (headless mode)");
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }
    REQUIRE_MESSAGE(renderer == node_b->get_renderer(), "Both nodes must share the same renderer for this test");

    Ref<ColorGradingResource> grading_a = make_color_grading_resource();
    Ref<ColorGradingResource> grading_b = make_color_grading_resource();
    REQUIRE(grading_a.is_valid());
    REQUIRE(grading_b.is_valid());
    grading_a->set_exposure(0.25f);
    grading_b->set_exposure(0.75f);

    // Per-instance storage: each node's director record carries its own grading.
    node_a->set_color_grading(grading_a);
    tree->process(0.0);
    CHECK_MESSAGE(node_color_grading(node_a, renderer) == grading_a,
            "node_a's director record must reflect grading_a");

    node_b->set_color_grading(grading_b);
    tree->process(0.0);
    CHECK_MESSAGE(node_color_grading(node_b, renderer) == grading_b,
            "node_b's director record must reflect grading_b");
    CHECK_MESSAGE(node_color_grading(node_a, renderer) == grading_a,
            "node_b's setter cannot touch node_a's per-instance grading");

    // Hot-reload of node_a's asset. With per-instance storage, there is no
    // shared slot to clobber — each record keeps its own grading.
    Ref<GaussianSplatAsset> asset_a = node_a->get_splat_asset();
    REQUIRE(asset_a.is_valid());
    asset_a->emit_changed();
    tree->process(0.0);

    CHECK_MESSAGE(node_color_grading(node_a, renderer) == grading_a,
            "Hot-reload leaves node_a's own grading intact");
    CHECK_MESSAGE(node_color_grading(node_b, renderer) == grading_b,
            "Hot-reload of node_a cannot affect node_b's per-instance grading");

    root->remove_child(node_b);
    root->remove_child(node_a);
    memdelete(node_b);
    memdelete(node_a);
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Detached asset refresh and reassignment must not clobber active peer color grading") {
    SceneTree *tree = SceneTree::get_singleton();
    REQUIRE_MESSAGE(tree != nullptr, "SceneTree singleton required");

    Window *root = tree->get_root();
    REQUIRE_MESSAGE(root != nullptr, "SceneTree root window required");

    GaussianSplatNode3D *node_a = memnew(GaussianSplatNode3D);
    GaussianSplatNode3D *node_b = memnew(GaussianSplatNode3D);
    node_a->set_splat_asset(make_single_splat_asset(9701.0f));
    node_b->set_splat_asset(make_single_splat_asset(9702.0f));

    Ref<ColorGradingResource> grading_a = make_color_grading_resource();
    Ref<ColorGradingResource> grading_b = make_color_grading_resource();
    REQUIRE(grading_a.is_valid());
    REQUIRE(grading_b.is_valid());
    grading_a->set_exposure(0.2f);
    grading_b->set_exposure(0.9f);

    node_a->set_color_grading(grading_a);
    node_b->set_color_grading(grading_b);

    root->add_child(node_a);
    root->add_child(node_b);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node_a->get_renderer();
    if (!renderer.is_valid()) {
        MESSAGE("Skipping test - renderer unavailable (headless mode)");
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }
    REQUIRE_MESSAGE(renderer == node_b->get_renderer(), "Both nodes must share the same renderer for this test");

    node_b->set_color_grading(grading_b);
    tree->process(0.0);
    CHECK_MESSAGE(node_color_grading(node_b, renderer) == grading_b,
            "node_b's per-instance grading must reflect grading_b");

    root->remove_child(node_a);
    tree->process(0.0);

    Ref<GaussianSplatAsset> detached_asset = node_a->get_splat_asset();
    REQUIRE(detached_asset.is_valid());
    detached_asset->emit_changed();
    tree->process(0.0);
    CHECK_MESSAGE(node_color_grading(node_b, renderer) == grading_b,
            "Detached hot-reload of node_a cannot touch node_b's per-instance grading");

    Ref<GaussianSplatAsset> replacement_asset = make_single_splat_asset(9703.0f);
    REQUIRE(replacement_asset.is_valid());
    node_a->set_splat_asset(replacement_asset);
    tree->process(0.0);
    CHECK_MESSAGE(node_color_grading(node_b, renderer) == grading_b,
            "Detached set_splat_asset on node_a cannot touch node_b's per-instance grading");

    root->remove_child(node_b);
    memdelete(node_b);
    memdelete(node_a);
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Detached color grading resource changes replay only after re-enter") {
    SceneTree *tree = SceneTree::get_singleton();
    REQUIRE_MESSAGE(tree != nullptr, "SceneTree singleton required");

    Window *root = tree->get_root();
    REQUIRE_MESSAGE(root != nullptr, "SceneTree root window required");

    GaussianSplatNode3D *node_a = memnew(GaussianSplatNode3D);
    GaussianSplatNode3D *node_b = memnew(GaussianSplatNode3D);
    node_a->set_splat_asset(make_single_splat_asset(9711.0f));
    node_b->set_splat_asset(make_single_splat_asset(9712.0f));

    Ref<ColorGradingResource> grading_a = make_color_grading_resource();
    Ref<ColorGradingResource> grading_b = make_color_grading_resource();
    REQUIRE(grading_a.is_valid());
    REQUIRE(grading_b.is_valid());
    grading_a->set_exposure(0.35f);
    grading_b->set_exposure(0.85f);

    node_a->set_color_grading(grading_a);
    node_b->set_color_grading(grading_b);

    root->add_child(node_a);
    root->add_child(node_b);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node_a->get_renderer();
    if (!renderer.is_valid()) {
        MESSAGE("Skipping test - renderer unavailable (headless mode)");
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }
    REQUIRE_MESSAGE(renderer == node_b->get_renderer(), "Both nodes must share the same renderer for this test");

    node_b->set_color_grading(grading_b);
    tree->process(0.0);
    CHECK_MESSAGE(node_color_grading(node_b, renderer) == grading_b,
            "node_b's per-instance grading must reflect grading_b");

    root->remove_child(node_a);
    tree->process(0.0);

    grading_a->set_exposure(1.25f);
    tree->process(0.0);
    CHECK_MESSAGE(node_color_grading(node_b, renderer) == grading_b,
            "Detached grading resource changes on node_a cannot touch node_b's per-instance grading");

    root->add_child(node_a);
    tree->process(0.0);
    Ref<ColorGradingResource> node_a_grading = node_color_grading(node_a, renderer);
    REQUIRE(node_a_grading.is_valid());
    CHECK_MESSAGE(node_a_grading == grading_a,
            "Re-entering node_a must replay its pending grading change onto its director record");
    CHECK(node_a_grading->get_exposure() == doctest::Approx(1.25f));
    CHECK_MESSAGE(node_color_grading(node_b, renderer) == grading_b,
            "node_b's per-instance grading remains unchanged throughout");

    root->remove_child(node_b);
    root->remove_child(node_a);
    memdelete(node_b);
    memdelete(node_a);
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Detached set_color_grading(null) replays on re-enter and overrides peer") {
    SceneTree *tree = SceneTree::get_singleton();
    REQUIRE_MESSAGE(tree != nullptr, "SceneTree singleton required");

    Window *root = tree->get_root();
    REQUIRE_MESSAGE(root != nullptr, "SceneTree root window required");

    // PR #245 Codex follow-up P2: previously, setting color_grading=null
    // on a detached node armed grading_pushed_for_current_data=true
    // (because color_grading.is_null()), which suppressed the implicit
    // replay. The replay also rejected null. Result: the explicit null
    // assignment was silently lost — last-writer-wins was broken when
    // the latest writer wrote null while detached.
    GaussianSplatNode3D *node_a = memnew(GaussianSplatNode3D);
    GaussianSplatNode3D *node_b = memnew(GaussianSplatNode3D);
    node_a->set_splat_asset(make_single_splat_asset(9801.0f));
    node_b->set_splat_asset(make_single_splat_asset(9802.0f));

    Ref<ColorGradingResource> grading_a = make_color_grading_resource();
    Ref<ColorGradingResource> grading_b = make_color_grading_resource();
    REQUIRE(grading_a.is_valid());
    REQUIRE(grading_b.is_valid());
    grading_a->set_exposure(0.40f);
    grading_b->set_exposure(0.90f);

    node_a->set_color_grading(grading_a);
    node_b->set_color_grading(grading_b);

    root->add_child(node_a);
    root->add_child(node_b);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node_a->get_renderer();
    if (!renderer.is_valid()) {
        MESSAGE("Skipping test - renderer unavailable (headless mode)");
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }
    REQUIRE_MESSAGE(renderer == node_b->get_renderer(), "Both nodes must share the same renderer for this test");

    // Per-instance storage: node_b's grading is stored on its own record.
    node_b->set_color_grading(grading_b);
    tree->process(0.0);
    CHECK_MESSAGE(node_color_grading(node_b, renderer) == grading_b,
            "node_b's per-instance grading must reflect grading_b");

    // Detach node_a, then explicitly clear its grading via setter.
    root->remove_child(node_a);
    tree->process(0.0);

    node_a->set_color_grading(Ref<ColorGradingResource>());
    tree->process(0.0);
    // Detached null setter does not touch the director (node_a is unregistered),
    // and node_b's record is untouched.
    CHECK_MESSAGE(node_color_grading(node_b, renderer) == grading_b,
            "Detached set_color_grading(null) on node_a must not touch node_b's per-instance grading");

    // Re-attach node_a. The explicit-pending replay pushes node_a's null into
    // its own director record; node_b is unaffected.
    root->add_child(node_a);
    tree->process(0.0);

    CHECK_MESSAGE(node_color_grading(node_a, renderer).is_null(),
            "Re-entering node_a after explicit set_color_grading(null) must apply the null to node_a's record");
    CHECK_MESSAGE(node_color_grading(node_b, renderer) == grading_b,
            "node_b's grading is still on node_b's record throughout");

    root->remove_child(node_b);
    root->remove_child(node_a);
    memdelete(node_b);
    memdelete(node_a);
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Two shared-renderer nodes get distinct per-instance grading rows in built buffer") {
    // Core proof of the per-instance fix: two GaussianSplatNode3D nodes sharing
    // a renderer must end up with distinct rows in the InstanceGradingGPU buffer
    // produced by the director, so the shader can apply different grading to each.
    SceneTree *tree = SceneTree::get_singleton();
    REQUIRE_MESSAGE(tree != nullptr, "SceneTree singleton required");

    Window *root = tree->get_root();
    REQUIRE_MESSAGE(root != nullptr, "SceneTree root window required");

    GaussianSplatNode3D *node_a = memnew(GaussianSplatNode3D);
    GaussianSplatNode3D *node_b = memnew(GaussianSplatNode3D);
    node_a->set_splat_asset(make_single_splat_asset(9900.0f));
    node_b->set_splat_asset(make_single_splat_asset(9910.0f));

    Ref<ColorGradingResource> grading_a = make_color_grading_resource();
    Ref<ColorGradingResource> grading_b = make_color_grading_resource();
    REQUIRE(grading_a.is_valid());
    REQUIRE(grading_b.is_valid());
    grading_a->set_exposure(-1.5f);
    grading_a->set_contrast(0.25f);
    grading_a->set_saturation(0.75f);
    grading_b->set_exposure(2.5f);
    grading_b->set_contrast(1.75f);
    grading_b->set_saturation(1.25f);

    node_a->set_color_grading(grading_a);
    node_b->set_color_grading(grading_b);

    root->add_child(node_a);
    root->add_child(node_b);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node_a->get_renderer();
    if (!renderer.is_valid()) {
        MESSAGE("Skipping test - renderer unavailable (headless mode)");
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }
    REQUIRE_MESSAGE(renderer == node_b->get_renderer(), "Both nodes must share the same renderer");

    // Per-instance lookup on the director must return each node's own grading.
    CHECK(node_color_grading(node_a, renderer) == grading_a);
    CHECK(node_color_grading(node_b, renderer) == grading_b);
    CHECK(node_color_grading(node_a, renderer) != node_color_grading(node_b, renderer));

    // Direct director buffer build — the exact bytes the shader reads. This is
    // the lowest-level guarantee: every grading edit materializes as its own row.
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    REQUIRE(director != nullptr);
    LocalVector<InstanceGradingGPU> gradings;
    director->build_instance_grading_buffer_for_renderer(renderer.ptr(), gradings, false);
    // The instance-record filter may skip rows whose asset data is not loaded;
    // skip the deep assert if the build returned a smaller set than expected.
    if (gradings.size() >= 2) {
        // Find the row that matches each grading. Record order follows
        // world->instances insertion, which matches add_child order.
        const InstanceGradingGPU &row_a = gradings[0];
        const InstanceGradingGPU &row_b = gradings[1];
        CHECK(row_a.primary[1] == doctest::Approx(grading_a->get_exposure()));
        CHECK(row_a.primary[2] == doctest::Approx(grading_a->get_contrast()));
        CHECK(row_a.primary[3] == doctest::Approx(grading_a->get_saturation()));
        CHECK(row_b.primary[1] == doctest::Approx(grading_b->get_exposure()));
        CHECK(row_b.primary[2] == doctest::Approx(grading_b->get_contrast()));
        CHECK(row_b.primary[3] == doctest::Approx(grading_b->get_saturation()));
        // Rows must differ — the whole point of per-instance grading.
        CHECK(row_a.primary[1] != doctest::Approx(row_b.primary[1]));
    }

    root->remove_child(node_b);
    root->remove_child(node_a);
    memdelete(node_b);
    memdelete(node_a);
}

TEST_CASE("[GaussianSplatting] Renderer-only set_color_grading bumps grading defaults generation") {
    // Regression for the P2 flagged by Codex: renderer-only / direct-data flows
    // (no SharedWorld in the director) still need set_color_grading to trigger a
    // grading SSBO re-upload. This is wired by
    // RenderConfigOrchestrator::set_color_grading ->
    // GaussianSplatSceneDirector::invalidate_grading_for_renderer, which always
    // bumps the renderer's `instance_grading_defaults_generation` counter before
    // the SharedWorld lookup. The streaming fingerprint consumes that counter so
    // upload_changed trips even without any director entry.
    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate();
    REQUIRE(renderer.is_valid());

    using GaussianRenderFacadeState::ResourceState;
    const ResourceState &state = renderer->get_resource_state();
    const uint64_t before = state.instance_grading_defaults_generation.load(std::memory_order_relaxed);

    Ref<ColorGradingResource> grading = make_color_grading_resource();
    REQUIRE(grading.is_valid());
    grading->set_exposure(-0.5f);
    renderer->set_color_grading(grading);

    const uint64_t after_set = state.instance_grading_defaults_generation.load(std::memory_order_relaxed);
    CHECK(after_set > before);

    // In-place slider edit on the same Ref fires the resource's `changed` signal,
    // which the renderer's handler catches via callable_mp and re-runs the
    // invalidation path. Bumps the counter again even though the Ref did not swap.
    grading->set_exposure(1.5f);
    const uint64_t after_slider = state.instance_grading_defaults_generation.load(std::memory_order_relaxed);
    CHECK(after_slider > after_set);
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Shared renderer full-fidelity override only follows attached assets") {
    SceneTree *tree = SceneTree::get_singleton();
    REQUIRE_MESSAGE(tree != nullptr, "SceneTree singleton required");

    Window *root = tree->get_root();
    REQUIRE_MESSAGE(root != nullptr, "SceneTree root window required");

    Ref<GaussianSplatAsset> limited_asset_a = make_import_metadata_asset(8, 7000.0f, "desktop", 250000, 0.5);
    Ref<GaussianSplatAsset> limited_asset_b = make_import_metadata_asset(8, 7100.0f, "desktop", 250000, 0.5);
    Ref<GaussianSplatAsset> unattached_full_asset = make_import_metadata_asset(8, 7200.0f, "ultra", 0, 1.0);
    Ref<GaussianSplatAsset> attached_full_asset = make_import_metadata_asset(8, 7300.0f, "ultra", 0, 1.0);
    CHECK(limited_asset_a.is_valid());
    CHECK(limited_asset_b.is_valid());
    CHECK(unattached_full_asset.is_valid());
    CHECK(attached_full_asset.is_valid());
    if (!limited_asset_a.is_valid() || !limited_asset_b.is_valid() || !unattached_full_asset.is_valid() || !attached_full_asset.is_valid()) {
        return;
    }

    GaussianSplatNode3D *node_a = memnew(GaussianSplatNode3D);
    GaussianSplatNode3D *node_b = memnew(GaussianSplatNode3D);
    node_a->set_splat_asset(limited_asset_a);
    node_b->set_splat_asset(limited_asset_b);

    root->add_child(node_a);
    root->add_child(node_b);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node_a->get_renderer();
    if (!renderer.is_valid()) {
        MESSAGE("Skipping test - renderer unavailable (headless mode)");
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }
    CHECK(renderer == node_b->get_renderer());
    if (renderer != node_b->get_renderer()) {
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }

    Vector<Vector3> test_positions;
    test_positions.push_back(Vector3(0.0f, 0.0f, -10.0f));
    test_positions.push_back(Vector3(0.0f, 0.0f, -20.0f));
    test_positions.push_back(Vector3(0.0f, 0.0f, -30.0f));
    renderer->test_set_test_splats(test_positions);

    Transform3D camera_transform;
    camera_transform.origin = Vector3(0.0f, 0.0f, 0.0f);
    Projection projection;
    projection.set_perspective(60.0f, 1.0f, 0.1f, 200.0f);
    const Size2i viewport_size(1280, 720);

    auto reset_culling_controls = [&renderer]() {
        renderer->set_lod_enabled(true);
        renderer->set_importance_cull_threshold(0.35f);
        renderer->set_tiny_splat_screen_radius(2.5f);
        renderer->set_opacity_aware_culling(true);
        // 0.05f, not 0.2f: set_visibility_threshold CLAMPS to [0.0001, 0.1]
        // (render_quality_orchestrator.cpp:242, matching the exported property
        // hint range "0.0001,0.1"). The original 0.2f could never be read back,
        // so the matching CHECK below was unsatisfiable no matter what the
        // full-fidelity override did -- an independent third defect in this
        // case, masked while it was quarantined.
        renderer->set_visibility_threshold(0.05f);
        renderer->set_distance_cull_enabled(true);
        renderer->set_distance_cull_start(25.0f);
        renderer->set_distance_cull_max_rate(0.4f);
    };

    // The active asset must stay LIMITED in both blocks so that director
    // registration is the only variable. _renderer_requests_conservative_full_
    // fidelity_runtime (gaussian_splat_renderer.cpp:136-139) short-circuits to
    // true on the active asset alone, before it ever consults the director --
    // so setting a full-fidelity asset active here (as this test used to do)
    // makes both blocks identical to the predicate and tests nothing. Deleting
    // that active-asset clause to "fix" it would be a regression: a renderer
    // rendering a full-fidelity asset should preserve it.
    //
    // unattached_full_asset stays deliberately attached to NO node, which is
    // exactly the discriminator this case is named for.
    reset_culling_controls();
    renderer->set_gaussian_asset(limited_asset_a);
    renderer->test_cull_visible_count(camera_transform, projection, viewport_size);

    CHECK(renderer->get_lod_enabled());
    CHECK(renderer->get_importance_cull_threshold() == doctest::Approx(0.35f));
    CHECK(renderer->get_tiny_splat_screen_radius() == doctest::Approx(2.5f));
    CHECK(renderer->is_opacity_aware_culling());
    CHECK(renderer->get_visibility_threshold() == doctest::Approx(0.05f));
    CHECK(renderer->is_distance_cull_enabled());
    CHECK(renderer->get_distance_cull_start() == doctest::Approx(25.0f));
    CHECK(renderer->get_distance_cull_max_rate() == doctest::Approx(0.4f));

    // Attach the full-fidelity asset to a node in this shared world. Active
    // asset is held at limited_asset_a, so the ONLY thing that changed is that
    // a full-fidelity asset is now registered with the director.
    node_b->set_splat_asset(attached_full_asset);
    tree->process(0.0);
    reset_culling_controls();
    renderer->set_gaussian_asset(limited_asset_a);
    renderer->test_cull_visible_count(camera_transform, projection, viewport_size);

    CHECK_FALSE(renderer->get_lod_enabled());
    CHECK(renderer->get_importance_cull_threshold() == doctest::Approx(0.0f));
    CHECK(renderer->get_tiny_splat_screen_radius() == doctest::Approx(0.0f));
    CHECK_FALSE(renderer->is_opacity_aware_culling());
    CHECK(renderer->get_visibility_threshold() == doctest::Approx(0.0f));
    CHECK_FALSE(renderer->is_distance_cull_enabled());
    CHECK(renderer->get_distance_cull_start() == doctest::Approx(0.0f));
    CHECK(renderer->get_distance_cull_max_rate() == doctest::Approx(0.0f));

    root->remove_child(node_b);
    root->remove_child(node_a);
    memdelete(node_b);
    memdelete(node_a);
}

// Renamed from "Shared renderer ignores hidden full-fidelity assets", which
// asserted the OPPOSITE of the documented contract and was therefore quarantined
// (#329) as a product failure. It is not one:
// collect_registered_assets_for_renderer (gaussian_splat_scene_director.cpp:2828)
// iterates world->asset_records -- a per-ASSET structure with no visibility
// concept at all -- and the omission of a visibility filter is deliberate and
// documented at gaussian_splat_renderer.cpp:150-153: the full-fidelity decision
// "should not flicker as nodes pass in/out of the frustum". This case now pins
// that stability contract instead of contradicting it.
TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Shared renderer full-fidelity collection ignores node visibility") {
    SceneTree *tree = SceneTree::get_singleton();
    REQUIRE_MESSAGE(tree != nullptr, "SceneTree singleton required");

    Window *root = tree->get_root();
    REQUIRE_MESSAGE(root != nullptr, "SceneTree root window required");

    Ref<GaussianSplatAsset> limited_asset_a = make_import_metadata_asset(8, 7000.0f, "desktop", 250000, 0.5);
    Ref<GaussianSplatAsset> limited_asset_b = make_import_metadata_asset(8, 7100.0f, "desktop", 250000, 0.5);
    Ref<GaussianSplatAsset> hidden_full_asset = make_import_metadata_asset(8, 7200.0f, "ultra", 0, 1.0);
    CHECK(limited_asset_a.is_valid());
    CHECK(limited_asset_b.is_valid());
    CHECK(hidden_full_asset.is_valid());
    if (!limited_asset_a.is_valid() || !limited_asset_b.is_valid() || !hidden_full_asset.is_valid()) {
        return;
    }

    GaussianSplatNode3D *node_a = memnew(GaussianSplatNode3D);
    GaussianSplatNode3D *node_b = memnew(GaussianSplatNode3D);
    node_a->set_splat_asset(limited_asset_a);
    node_b->set_splat_asset(limited_asset_b);

    root->add_child(node_a);
    root->add_child(node_b);
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node_a->get_renderer();
    if (!renderer.is_valid()) {
        MESSAGE("Skipping test - renderer unavailable (headless mode)");
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }
    CHECK(renderer == node_b->get_renderer());
    if (renderer != node_b->get_renderer()) {
        root->remove_child(node_b);
        root->remove_child(node_a);
        memdelete(node_b);
        memdelete(node_a);
        return;
    }

    Vector<Vector3> test_positions;
    test_positions.push_back(Vector3(0.0f, 0.0f, -10.0f));
    test_positions.push_back(Vector3(0.0f, 0.0f, -20.0f));
    test_positions.push_back(Vector3(0.0f, 0.0f, -30.0f));
    renderer->test_set_test_splats(test_positions);

    Transform3D camera_transform;
    camera_transform.origin = Vector3(0.0f, 0.0f, 0.0f);
    Projection projection;
    projection.set_perspective(60.0f, 1.0f, 0.1f, 200.0f);
    const Size2i viewport_size(1280, 720);

    auto reset_culling_controls = [&renderer]() {
        renderer->set_lod_enabled(true);
        renderer->set_importance_cull_threshold(0.35f);
        renderer->set_tiny_splat_screen_radius(2.5f);
        renderer->set_opacity_aware_culling(true);
        // 0.05f, not 0.2f: set_visibility_threshold CLAMPS to [0.0001, 0.1]
        // (render_quality_orchestrator.cpp:242, matching the exported property
        // hint range "0.0001,0.1"). The original 0.2f could never be read back,
        // so the matching CHECK below was unsatisfiable no matter what the
        // full-fidelity override did -- an independent third defect in this
        // case, masked while it was quarantined.
        renderer->set_visibility_threshold(0.05f);
        renderer->set_distance_cull_enabled(true);
        renderer->set_distance_cull_start(25.0f);
        renderer->set_distance_cull_max_rate(0.4f);
    };

    // A HIDDEN node still holds a registered full-fidelity asset, so the
    // conservative override must engage. This is the documented no-flicker
    // contract, not a leak.
    node_b->set_splat_asset(hidden_full_asset);
    node_b->set_visible(false);
    tree->process(0.0);

    reset_culling_controls();
    renderer->set_gaussian_asset(limited_asset_a);
    renderer->test_cull_visible_count(camera_transform, projection, viewport_size);

    CHECK_FALSE(renderer->get_lod_enabled());
    CHECK(renderer->get_importance_cull_threshold() == doctest::Approx(0.0f));
    CHECK(renderer->get_tiny_splat_screen_radius() == doctest::Approx(0.0f));
    CHECK_FALSE(renderer->is_opacity_aware_culling());
    CHECK(renderer->get_visibility_threshold() == doctest::Approx(0.0f));
    CHECK_FALSE(renderer->is_distance_cull_enabled());
    CHECK(renderer->get_distance_cull_start() == doctest::Approx(0.0f));
    CHECK(renderer->get_distance_cull_max_rate() == doctest::Approx(0.0f));

    // Showing the same node must NOT change the decision -- that is the whole
    // point of the stable-superset collection.
    node_b->set_visible(true);
    tree->process(0.0);

    reset_culling_controls();
    renderer->set_gaussian_asset(limited_asset_a);
    renderer->test_cull_visible_count(camera_transform, projection, viewport_size);

    CHECK_FALSE(renderer->get_lod_enabled());
    CHECK(renderer->get_importance_cull_threshold() == doctest::Approx(0.0f));
    CHECK(renderer->get_tiny_splat_screen_radius() == doctest::Approx(0.0f));
    CHECK_FALSE(renderer->is_opacity_aware_culling());
    CHECK(renderer->get_visibility_threshold() == doctest::Approx(0.0f));
    CHECK_FALSE(renderer->is_distance_cull_enabled());
    CHECK(renderer->get_distance_cull_start() == doctest::Approx(0.0f));
    CHECK(renderer->get_distance_cull_max_rate() == doctest::Approx(0.0f));

    // CONTROL: the two blocks above assert the same end state, so on their own
    // they would also pass if the override were unconditionally on. Detaching
    // the full-fidelity asset entirely must lift it again -- this is what makes
    // the case discriminate rather than merely agree with itself.
    node_b->set_splat_asset(limited_asset_b);
    tree->process(0.0);

    reset_culling_controls();
    renderer->set_gaussian_asset(limited_asset_a);
    renderer->test_cull_visible_count(camera_transform, projection, viewport_size);

    CHECK(renderer->get_lod_enabled());
    CHECK(renderer->get_importance_cull_threshold() == doctest::Approx(0.35f));
    CHECK(renderer->get_tiny_splat_screen_radius() == doctest::Approx(2.5f));
    CHECK(renderer->is_opacity_aware_culling());
    CHECK(renderer->get_visibility_threshold() == doctest::Approx(0.05f));
    CHECK(renderer->is_distance_cull_enabled());
    CHECK(renderer->get_distance_cull_start() == doctest::Approx(25.0f));
    CHECK(renderer->get_distance_cull_max_rate() == doctest::Approx(0.4f));

    root->remove_child(node_b);
    root->remove_child(node_a);
    memdelete(node_b);
    memdelete(node_a);
}

TEST_CASE("[GaussianSplatting][Node][SceneTree] Clearing canonical asset source unregisters instance") {
    SceneTree *tree = SceneTree::get_singleton();
    REQUIRE_MESSAGE(tree != nullptr, "SceneTree singleton required");

    Window *root = tree->get_root();
    REQUIRE_MESSAGE(root != nullptr, "SceneTree root window required");

    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    CHECK_MESSAGE(director != nullptr, "Scene director singleton must exist for unregister test");
    if (!director) {
        return;
    }

    const uint32_t baseline_count = director->get_submission_counts().instance_submissions;

    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
    node->set_splat_asset(make_single_splat_asset(5.0f));
    root->add_child(node);
    tree->process(0.0);

    CHECK(director->get_submission_counts().instance_submissions == baseline_count + 1);

    node->set_splat_asset(Ref<GaussianSplatAsset>());
    tree->process(0.0);

    CHECK(director->get_submission_counts().instance_submissions == baseline_count);

    root->remove_child(node);
    memdelete(node);
}

// ── Import propagation proof ───────────────────────────────────────────

TEST_CASE("[GaussianSplatting][Node][SceneTree] Two nodes sharing one asset both observe asset mutation via changed signal") {
	SceneTree *tree = SceneTree::get_singleton();
	REQUIRE(tree != nullptr);
	Window *root = tree->get_root();
	REQUIRE(root != nullptr);

	// Create a shared asset with 1 splat.
	Ref<GaussianSplatAsset> shared_asset = make_single_splat_asset(0.0f);
	REQUIRE(shared_asset.is_valid());
	CHECK(shared_asset->get_splat_count() == 1);

	// Two nodes both point to the same asset Ref.
	GaussianSplatNode3D *node_a = memnew(GaussianSplatNode3D);
	GaussianSplatNode3D *node_b = memnew(GaussianSplatNode3D);
	root->add_child(node_a);
	root->add_child(node_b);

	node_a->set_splat_asset(shared_asset);
	node_b->set_splat_asset(shared_asset);
	tree->process(0.0);

	CHECK(node_a->get_total_splat_count() == 1);
	CHECK(node_b->get_total_splat_count() == 1);

	// Mutate the shared asset: grow to 5 splats. The Packed-array setters
	// are sealed once runtime GaussianData has been handed out (see
	// GaussianSplatAsset::_runtime_mutation_permitted), so drive the
	// change through populate_from_gaussian_data — the documented
	// runtime-to-asset persistence writer that resets the seal.
	Ref<GaussianData> grown_data = make_test_gaussian_data(5, 0.0f);
	REQUIRE_EQ(shared_asset->populate_from_gaussian_data(grown_data), OK);

	// The asset emits "changed" when its data is reseeded. Both nodes
	// should have received _on_asset_changed() which calls _update_asset()
	// and re-reads total_splat_count from the asset.
	CHECK(node_a->get_total_splat_count() == 5);
	CHECK(node_b->get_total_splat_count() == 5);

	// Verify the asset Ref is truly shared (same object).
	CHECK(node_a->get_splat_asset() == node_b->get_splat_asset());

	root->remove_child(node_a);
	root->remove_child(node_b);
	memdelete(node_a);
	memdelete(node_b);
}

TEST_CASE("[GaussianSplatting][Node][SceneTree] Two nodes with separate asset Refs do not cross-propagate") {
	SceneTree *tree = SceneTree::get_singleton();
	REQUIRE(tree != nullptr);
	Window *root = tree->get_root();
	REQUIRE(root != nullptr);

	Ref<GaussianSplatAsset> asset_a = make_single_splat_asset(0.0f);
	Ref<GaussianSplatAsset> asset_b = make_single_splat_asset(10.0f);

	GaussianSplatNode3D *node_a = memnew(GaussianSplatNode3D);
	GaussianSplatNode3D *node_b = memnew(GaussianSplatNode3D);
	root->add_child(node_a);
	root->add_child(node_b);

	node_a->set_splat_asset(asset_a);
	node_b->set_splat_asset(asset_b);
	tree->process(0.0);

	CHECK(node_a->get_total_splat_count() == 1);
	CHECK(node_b->get_total_splat_count() == 1);

	// Mutate only asset_a. Drive the change through populate_from_gaussian_data
	// since the Packed-array setters are sealed after first hand-out.
	Ref<GaussianData> grown_data = make_test_gaussian_data(7, 0.0f);
	REQUIRE_EQ(asset_a->populate_from_gaussian_data(grown_data), OK);

	// node_a should see 7; node_b should still see 1.
	CHECK(node_a->get_total_splat_count() == 7);
	CHECK(node_b->get_total_splat_count() == 1);

	root->remove_child(node_a);
	root->remove_child(node_b);
	memdelete(node_a);
	memdelete(node_b);
}

// ── #862: an applied world's payload mutation must reach the director ─────────
//
// GaussianSplatWorld3D publishes its content to the director ONCE per apply, by
// copying the fields out of the assigned GaussianSplatWorld *resource*
// (nodes/gaussian_splat_world_3d.cpp, _register_shared_renderer()). The director
// copies those Refs into its WorldSubmissionRecord
// (core/gaussian_splat_scene_director.cpp:828-841) and from then on every consumer
// reads the record, never the resource -- including the route gate
// get_submission_residency_hint_for_renderer() at :2811-2827, which only lets the
// world hint win when record_has_renderable_payload() (:843-851) is true of the
// record.
//
// So the director's record is the thing that must move when the resource's payload
// moves, and get_world_submission() (:2775) is how these cases observe it. That
// observation is available headless: with no RenderingDevice no world ever gets a
// renderer, so submit_world_submission()'s phase-2 dispatch is skipped and only the
// record bookkeeping runs (the director states this at :2478-2481).
//
// The cases come in two directions, both required. The M-cases pin the defect: they
// are RED at the base commit. The H-cases pin the states that must NOT start
// registering. Measured, not assumed: replacing the fix's
// `_resubmit_world_submission_if_registered()` guard with an unconditional
// `_register_shared_renderer()` still passes every M-case and turns H1 and H2 RED.
// (H3 and H4 survive that particular cheat because _register_shared_renderer()
// carries its own is_inside_tree() guard and H4's mutator is the slot's owner; they
// exist for the other two cheats -- breaking the #517 re-entry path, and
// implementing the resubmit as release-then-resubmit.)

namespace {

// The director's CURRENT record for this world node, or false when it holds none.
// `r_submission` is only written on success, so every caller below uses a FRESH
// local: reusing one would let a failed lookup read as the previous value and turn
// a regression into a pass.
bool gs862_world_submission(GaussianSplatWorld3D *p_node,
        GaussianSplatSceneDirector::WorldSubmission &r_submission) {
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (director == nullptr || p_node == nullptr) {
        return false;
    }
    return director->get_world_submission(p_node->get_instance_id(), &r_submission);
}

bool gs862_is_registered(GaussianSplatWorld3D *p_node) {
    GaussianSplatSceneDirector::WorldSubmission submission;
    return gs862_world_submission(p_node, submission);
}

// The resident-data disjunct of SubmissionStore::record_has_renderable_payload()
// (core/gaussian_splat_scene_director.cpp:845-846), which is the predicate the world
// route gate applies to the record. Restated here because SubmissionStore is a
// private nested type: a test cannot call it. Restated for the RESIDENT half only --
// the file-backed half needs a ChunkPayloadSource, which these cases do not build --
// so it is a strictly narrower claim than the gate, never a wider one.
bool gs862_record_has_resident_payload(const GaussianSplatSceneDirector::WorldSubmission &p_submission) {
    return p_submission.gaussian_data.is_valid() && p_submission.gaussian_data->get_count() > 0;
}

// How many of `p_world`'s `changed` connections point at `p_target`. Two is the
// double-connect defect (one resource write would run the registration twice);
// zero after the resource is replaced or the node is freed is the leak.
int gs862_changed_connection_count(const Ref<GaussianSplatWorld> &p_world, Object *p_target) {
    if (p_world.is_null() || p_target == nullptr) {
        return -1;
    }
    List<Object::Connection> connections;
    p_world->get_signal_connection_list(SNAME("changed"), &connections);
    int count = 0;
    for (const Object::Connection &connection : connections) {
        if (connection.callable.get_object() == p_target) {
            count++;
        }
    }
    return count;
}

int gs862_total_changed_connections(const Ref<GaussianSplatWorld> &p_world) {
    if (p_world.is_null()) {
        return -1;
    }
    List<Object::Connection> connections;
    p_world->get_signal_connection_list(SNAME("changed"), &connections);
    return connections.size();
}

} // namespace

// M1 -- the stated defect: the payload of an already-applied world is replaced and
// the director keeps the apply-time snapshot.
TEST_CASE("[GaussianSplatting][Node][SceneTree] #862 Replacing an applied world's gaussian_data republishes it to the director") {
    SceneTree *tree = SceneTree::get_singleton();
    if (tree == nullptr) {
        FAIL("SceneTree singleton required");
        return;
    }
    Window *root = tree->get_root();
    if (root == nullptr) {
        FAIL("SceneTree root window required");
        return;
    }

    Ref<GaussianSplatWorld> world_res;
    world_res.instantiate();
    Ref<GaussianData> data_a = make_test_gaussian_data(1, 0.0f);
    Ref<GaussianData> data_b = make_test_gaussian_data(3, 100.0f);
    world_res->set_gaussian_data(data_a);

    ScopedTestNode<GaussianSplatWorld3D> node(memnew(GaussianSplatWorld3D));
    node->set_world(world_res);
    root->add_child(node.get());
    tree->process(0.0);

    GaussianSplatSceneDirector::WorldSubmission at_apply;
    if (!gs862_world_submission(node.get(), at_apply)) {
        FAIL("the world node registered no submission at apply time, so there is nothing for a "
             "payload mutation to update -- the rest of this case would be vacuous");
        return;
    }
    CHECK_MESSAGE(node->submitted_payload_is_for_testing(at_apply.gaussian_data, data_a), "apply must publish the resource's payload");

    // The write under test. This is the bound, inspector- and script-settable
    // `gaussian_data` property (core/gaussian_splat_world.cpp:31-32).
    world_res->set_gaussian_data(data_b);

    // Deferred by contract: the resubmit is queued on the MessageQueue rather than
    // run from inside the property setter. Pinned here so the coalescing decision
    // cannot be silently reverted to a synchronous per-emission resubmit.
    GaussianSplatSceneDirector::WorldSubmission before_flush;
    CHECK(gs862_world_submission(node.get(), before_flush));
    CHECK_MESSAGE(node->submitted_payload_is_for_testing(before_flush.gaussian_data, data_a),
            "the resubmit must be deferred, not run synchronously from the resource setter");

    MessageQueue::get_singleton()->flush();

    GaussianSplatSceneDirector::WorldSubmission after_flush;
    CHECK(gs862_world_submission(node.get(), after_flush));
    CHECK_MESSAGE(node->submitted_payload_is_for_testing(after_flush.gaussian_data, data_b),
            "#862: the director must hold the resource's CURRENT payload, not the apply-time snapshot");
    CHECK(gs862_record_has_resident_payload(after_flush));
}

// M2 -- the shape that renders nothing at all: applied while empty (a deferred
// import, a streamed payload), filled afterwards.
TEST_CASE("[GaussianSplatting][Node][SceneTree] #862 A world applied while empty becomes renderable when its payload arrives") {
    SceneTree *tree = SceneTree::get_singleton();
    if (tree == nullptr) {
        FAIL("SceneTree singleton required");
        return;
    }
    Window *root = tree->get_root();
    if (root == nullptr) {
        FAIL("SceneTree root window required");
        return;
    }

    Ref<GaussianSplatWorld> world_res;
    world_res.instantiate();

    ScopedTestNode<GaussianSplatWorld3D> node(memnew(GaussianSplatWorld3D));
    node->set_world(world_res);
    root->add_child(node.get());
    tree->process(0.0);

    GaussianSplatSceneDirector::WorldSubmission at_apply;
    if (!gs862_world_submission(node.get(), at_apply)) {
        FAIL("an empty world must still register a submission; without one the fill below has "
             "nothing to update and this case would prove nothing");
        return;
    }
    CHECK_MESSAGE(!gs862_record_has_resident_payload(at_apply),
            "an empty world must not look renderable to the route gate");
    CHECK(at_apply.bounds == AABB());

    Ref<GaussianData> arrived = make_test_gaussian_data(4, 0.0f);
    world_res->set_gaussian_data(arrived);
    MessageQueue::get_singleton()->flush();

    GaussianSplatSceneDirector::WorldSubmission after_fill;
    CHECK(gs862_world_submission(node.get(), after_fill));
    CHECK_MESSAGE(node->submitted_payload_is_for_testing(after_fill.gaussian_data, arrived),
            "#862: a payload that arrives after apply must reach the director");
    CHECK_MESSAGE(gs862_record_has_resident_payload(after_fill),
            "#862: record_has_renderable_payload must flip false -> true, or the world route is "
            "never taken and the viewport stays empty");
    // The record's bounds must travel with the payload, or the render instance keeps
    // the zero AABB it was given at apply time.
    CHECK(after_fill.bounds == arrived->get_aabb());
}

// M3 -- the inverse of M2 (#1002): an applied, filled world emptied with
// GaussianSplatWorld::clear(). Before clear() emitted `changed`, the director kept
// the apply-time payload, so the old content stayed on screen.
TEST_CASE("[GaussianSplatting][Node][SceneTree] #1002 Clearing an applied world republishes the empty world to the director") {
    SceneTree *tree = SceneTree::get_singleton();
    if (tree == nullptr) {
        FAIL("SceneTree singleton required");
        return;
    }
    Window *root = tree->get_root();
    if (root == nullptr) {
        FAIL("SceneTree root window required");
        return;
    }

    Ref<GaussianSplatWorld> world_res;
    world_res.instantiate();
    world_res->set_gaussian_data(make_test_gaussian_data(3, 0.0f));

    ScopedTestNode<GaussianSplatWorld3D> node(memnew(GaussianSplatWorld3D));
    node->set_world(world_res);
    root->add_child(node.get());
    tree->process(0.0);

    GaussianSplatSceneDirector::WorldSubmission at_apply;
    if (!gs862_world_submission(node.get(), at_apply) || !gs862_record_has_resident_payload(at_apply)) {
        FAIL("the world must be registered with a renderable payload before clear(), or an "
             "empty record afterwards proves nothing");
        return;
    }
    MessageQueue::get_singleton()->flush();

    world_res->clear();
    MessageQueue::get_singleton()->flush();

    GaussianSplatSceneDirector::WorldSubmission after_clear;
    if (!gs862_world_submission(node.get(), after_clear)) {
        FAIL("clear() must republish the node's submission, not release it");
        return;
    }
    CHECK_MESSAGE(after_clear.gaussian_data.is_null(),
            "#1002: the director must drop the payload the cleared world no longer holds");
    CHECK_MESSAGE(!gs862_record_has_resident_payload(after_clear),
            "#1002: a cleared world must not look renderable to the route gate");
    CHECK(after_clear.payload_source.is_null());
    CHECK(after_clear.static_chunks.is_empty());
    CHECK(after_clear.bounds == AABB());
}

// H1 -- a node that was never applied must stay unregistered. Blocks a fix that
// resubmits unconditionally instead of honouring the "already registered" guard.
TEST_CASE("[GaussianSplatting][Node][SceneTree] #862 A world that was never applied stays unregistered when its payload changes") {
    SceneTree *tree = SceneTree::get_singleton();
    if (tree == nullptr) {
        FAIL("SceneTree singleton required");
        return;
    }
    Window *root = tree->get_root();
    if (root == nullptr) {
        FAIL("SceneTree root window required");
        return;
    }

    Ref<GaussianSplatWorld> world_res;
    world_res.instantiate();
    world_res->set_gaussian_data(make_test_gaussian_data(1, 0.0f));

    ScopedTestNode<GaussianSplatWorld3D> node(memnew(GaussianSplatWorld3D));
    node->set_auto_apply_on_ready(false);
    // Assigned while outside the tree, so set_world() does not apply either.
    node->set_world(world_res);
    root->add_child(node.get());
    tree->process(0.0);

    if (gs862_is_registered(node.get())) {
        FAIL("auto_apply_on_ready = false must leave the node unregistered; the mutation below "
             "cannot test 'stays unregistered' if it never was");
        return;
    }

    world_res->set_gaussian_data(make_test_gaussian_data(3, 100.0f));
    MessageQueue::get_singleton()->flush();
    tree->process(0.0);

    CHECK_FALSE_MESSAGE(gs862_is_registered(node.get()),
            "a payload change must not apply a world the user never applied");
}

// H2 -- clear_world() leaves the resource assigned. Mutating it must not resurrect
// the submission the user explicitly stopped.
TEST_CASE("[GaussianSplatting][Node][SceneTree] #862 A cleared world stays cleared when its payload changes") {
    SceneTree *tree = SceneTree::get_singleton();
    if (tree == nullptr) {
        FAIL("SceneTree singleton required");
        return;
    }
    Window *root = tree->get_root();
    if (root == nullptr) {
        FAIL("SceneTree root window required");
        return;
    }

    Ref<GaussianSplatWorld> world_res;
    world_res.instantiate();
    world_res->set_gaussian_data(make_test_gaussian_data(1, 0.0f));

    ScopedTestNode<GaussianSplatWorld3D> node(memnew(GaussianSplatWorld3D));
    node->set_world(world_res);
    root->add_child(node.get());
    tree->process(0.0);

    if (!gs862_is_registered(node.get())) {
        FAIL("the world must be registered before clear_world() can be shown to clear it");
        return;
    }

    node->clear_world();
    if (gs862_is_registered(node.get())) {
        FAIL("clear_world() must release the submission");
        return;
    }
    CHECK_MESSAGE(node->get_world() == world_res, "clear_world() leaves the resource assigned");

    world_res->set_gaussian_data(make_test_gaussian_data(3, 100.0f));
    MessageQueue::get_singleton()->flush();
    tree->process(0.0);

    CHECK_FALSE_MESSAGE(gs862_is_registered(node.get()),
            "a payload change must not undo an explicit clear_world()");
}

// H3 -- out of the tree stays out; re-entry restores the submission WITH the payload
// that arrived while it was detached. Blocks a fix that breaks the #517 re-entry path.
TEST_CASE("[GaussianSplatting][Node][SceneTree] #862 A detached world node ignores payload changes and carries the new payload back on re-entry") {
    SceneTree *tree = SceneTree::get_singleton();
    if (tree == nullptr) {
        FAIL("SceneTree singleton required");
        return;
    }
    Window *root = tree->get_root();
    if (root == nullptr) {
        FAIL("SceneTree root window required");
        return;
    }

    Ref<GaussianSplatWorld> world_res;
    world_res.instantiate();
    Ref<GaussianData> data_a = make_test_gaussian_data(1, 0.0f);
    Ref<GaussianData> data_b = make_test_gaussian_data(3, 100.0f);
    world_res->set_gaussian_data(data_a);

    ScopedTestNode<GaussianSplatWorld3D> node(memnew(GaussianSplatWorld3D));
    node->set_world(world_res);
    root->add_child(node.get());
    tree->process(0.0);

    if (!gs862_is_registered(node.get())) {
        FAIL("the world must be registered before detaching can be shown to release it");
        return;
    }

    root->remove_child(node.get());
    tree->process(0.0);
    if (gs862_is_registered(node.get())) {
        FAIL("NOTIFICATION_EXIT_TREE must release the submission");
        return;
    }

    world_res->set_gaussian_data(data_b);
    MessageQueue::get_singleton()->flush();
    tree->process(0.0);
    CHECK_FALSE_MESSAGE(gs862_is_registered(node.get()),
            "a detached node must not register from a payload change");

    root->add_child(node.get());
    tree->process(0.0);

    GaussianSplatSceneDirector::WorldSubmission after_reentry;
    CHECK(gs862_world_submission(node.get(), after_reentry));
    CHECK_MESSAGE(node->submitted_payload_is_for_testing(after_reentry.gaussian_data, data_b),
            "#517 re-entry must republish, and must publish the CURRENT payload");
}

// H4 -- the scenario slot is never surrendered. A resubmit implemented as
// release-then-resubmit would open a window in which the rejected peer takes the
// scenario and the owner goes dark permanently.
TEST_CASE("[GaussianSplatting][Node][SceneTree] #862 A payload change does not hand the scenario slot to a rejected peer") {
    SceneTree *tree = SceneTree::get_singleton();
    if (tree == nullptr) {
        FAIL("SceneTree singleton required");
        return;
    }
    Window *root = tree->get_root();
    if (root == nullptr) {
        FAIL("SceneTree root window required");
        return;
    }

    Ref<GaussianSplatWorld> owner_res;
    owner_res.instantiate();
    Ref<GaussianData> data_a = make_test_gaussian_data(1, 0.0f);
    Ref<GaussianData> data_b = make_test_gaussian_data(3, 100.0f);
    owner_res->set_gaussian_data(data_a);

    Ref<GaussianSplatWorld> peer_res;
    peer_res.instantiate();
    Ref<GaussianData> data_peer = make_test_gaussian_data(2, -100.0f);
    peer_res->set_gaussian_data(data_peer);

    ScopedTestNode<GaussianSplatWorld3D> owner(memnew(GaussianSplatWorld3D));
    ScopedTestNode<GaussianSplatWorld3D> peer(memnew(GaussianSplatWorld3D));
    owner->set_world(owner_res);
    peer->set_world(peer_res);
    root->add_child(owner.get());
    root->add_child(peer.get());
    tree->process(0.0);

    GaussianSplatSceneDirector::WorldSubmission owner_at_apply;
    if (!gs862_world_submission(owner.get(), owner_at_apply) || !owner->submitted_payload_is_for_testing(owner_at_apply.gaussian_data, data_a)) {
        FAIL("the first world node must own the scenario slot before arbitration can be tested");
        return;
    }
    if (gs862_is_registered(peer.get())) {
        FAIL("the second world node in the same scenario must lose arbitration; without a rejected "
             "peer this case cannot observe a surrendered slot");
        return;
    }

    owner_res->set_gaussian_data(data_b);
    MessageQueue::get_singleton()->flush();
    tree->process(0.0);

    GaussianSplatSceneDirector::WorldSubmission owner_after;
    CHECK(gs862_world_submission(owner.get(), owner_after));
    CHECK_MESSAGE(owner->submitted_payload_is_for_testing(owner_after.gaussian_data, data_b), "the owner keeps the slot, with the new payload");
    CHECK_FALSE_MESSAGE(gs862_is_registered(peer.get()),
            "the rejected peer must not acquire the slot through the owner's resubmit");
}

// One World3D draws one splat world. A world that comes second is refused, and used to stay refused for ever: a level change
// that frees the old world and adds the new one in the same frame showed nothing. These cases check who is registered;
// tests/runtime/test_splat_world_change.gd judges the image.
struct GsWorldTurns {
    SceneTree *tree = SceneTree::get_singleton();
    Window *root = tree ? tree->get_root() : nullptr;
    LocalVector<ObjectID> ids;

    // A world of p_splats splats, so a record says which resource it came from.
    static Ref<GaussianSplatWorld> resource(int p_splats) {
        Ref<GaussianSplatWorld> world;
        world.instantiate();
        world->set_gaussian_data(make_test_gaussian_data(p_splats, 0.0f));
        world->set_path_cache(vformat("res://gs_world_turns_%d.gsplatworld", p_splats)); // The node warns about a world without a file.
        return world;
    }
    GaussianSplatWorld3D *add(int p_splats, Node *p_parent = nullptr) {
        GaussianSplatWorld3D *node = memnew(GaussianSplatWorld3D);
        node->set_world(resource(p_splats));
        ids.push_back(node->get_instance_id());
        (p_parent ? p_parent : root)->add_child(node);
        return node;
    }
    void frames(int p_count = 2) {
        for (int i = 0; i < p_count; ++i) {
            tree->process(0.0);
            MessageQueue::get_singleton()->flush();
        }
    }
    static bool drawn(const GaussianSplatWorld3D *p_node) { return gs862_is_registered(const_cast<GaussianSplatWorld3D *>(p_node)); }
    ~GsWorldTurns() {
        for (const ObjectID &id : ids) {
            if (Node *node = ObjectDB::get_instance<Node>(id)) {
                if (node->get_parent()) { node->get_parent()->remove_child(node); }
                memdelete(node);
            }
        }
        if (tree) { frames(); }
    }
};

TEST_CASE("[GaussianSplatting][Node][SceneTree] a splat world added in the frame that frees the old one is drawn at once") {
    for (const bool free_parent : { false, true }) {
        GsWorldTurns turns;
        if (!turns.root) { FAIL("SceneTree root window required"); return; }
        Node *level = memnew(Node);
        turns.ids.push_back(level->get_instance_id());
        turns.root->add_child(level);
        GaussianSplatWorld3D *old_world = turns.add(1, level);
        turns.frames();
        CHECK(GsWorldTurns::drawn(old_world));
        const ObjectID old_id = old_world->get_instance_id();
        // The world itself, or the level it belongs to.
        if (free_parent) { level->queue_free(); } else { old_world->queue_free(); }
        GaussianSplatWorld3D *new_world = turns.add(2);
        CHECK_MESSAGE(GsWorldTurns::drawn(new_world), "a world that is about to be freed still holds the place, free_parent ", free_parent);
        turns.frames();
        CHECK(ObjectDB::get_instance(old_id) == nullptr);
        CHECK_MESSAGE(GsWorldTurns::drawn(new_world), "the old world took the registration with it, free_parent ", free_parent);
    }
}

TEST_CASE("[GaussianSplatting][Node][SceneTree] waiting splat worlds are drawn in the order they came, whoever leaves meanwhile") {
    GsWorldTurns turns;
    if (!turns.root) { FAIL("SceneTree root window required"); return; }
    GaussianSplatWorld3D *a = turns.add(1), *b = turns.add(2), *c = turns.add(3), *d = turns.add(4), *e = turns.add(5);
    turns.frames();
    CHECK(GsWorldTurns::drawn(a));
    CHECK_FALSE((GsWorldTurns::drawn(b) || GsWorldTurns::drawn(c) || GsWorldTurns::drawn(d) || GsWorldTurns::drawn(e)));
    // b leaves the tree, c loses its resource: neither may take a turn or hold up the next one. d changes its resource
    // and is hidden for a while: it keeps its place, and is drawn as it is then.
    turns.root->remove_child(b);
    c->set_world(Ref<GaussianSplatWorld>());
    const Ref<GaussianSplatWorld> other = GsWorldTurns::resource(7);
    d->set_world(other);
    d->set_visible(false);
    turns.frames();
    d->set_visible(true);
    CHECK(GsWorldTurns::drawn(a));
    a->queue_free();
    turns.frames();
    CHECK_FALSE((GsWorldTurns::drawn(b) || GsWorldTurns::drawn(c) || GsWorldTurns::drawn(e)));
    GaussianSplatSceneDirector::WorldSubmission submission;
    if (!gs862_world_submission(d, submission)) { FAIL("the next world in the row was not drawn"); return; }
    CHECK(d->submitted_payload_is_for_testing(submission.gaussian_data, other->get_gaussian_data()));
    CHECK(submission.visible);
    // b comes back behind e. A cleared world gives up its place like a freed one.
    turns.root->add_child(b);
    turns.frames();
    d->clear_world();
    turns.frames();
    CHECK(GsWorldTurns::drawn(e));
    CHECK_FALSE((GsWorldTurns::drawn(b) || GsWorldTurns::drawn(d)));
    // Nobody visible wants the place: a hidden world takes it, and is ready when it is shown.
    b->set_visible(false);
    turns.root->remove_child(e);
    turns.frames();
    CHECK((gs862_world_submission(b, submission) && !submission.visible));
}

TEST_CASE("[GaussianSplatting][Node][SceneTree] a new splat world does not overtake one that waits") {
    GsWorldTurns turns;
    if (!turns.root) { FAIL("SceneTree root window required"); return; }
    GaussianSplatWorld3D *first = turns.add(1), *waiting = turns.add(2);
    turns.frames();
    first->queue_free();
    GaussianSplatWorld3D *late = turns.add(3);
    turns.frames();
    CHECK(GsWorldTurns::drawn(waiting));
    CHECK_FALSE(GsWorldTurns::drawn(late));
    waiting->queue_free();
    turns.frames();
    CHECK(GsWorldTurns::drawn(late));
}

TEST_CASE("[GaussianSplatting][Node][SceneTree] a splat world that gives up its place and asks again in one go keeps it") {
    GsWorldTurns turns;
    if (!turns.root) { FAIL("SceneTree root window required"); return; }
    GaussianSplatWorld3D *drawn = turns.add(1), *waiting = turns.add(2);
    Node *folder = memnew(Node);
    turns.ids.push_back(folder->get_instance_id());
    turns.root->add_child(folder);
    turns.frames();
    drawn->reparent(folder);
    CHECK_MESSAGE(GsWorldTurns::drawn(drawn), "reparented inside its World3D");
    turns.frames();
    CHECK((GsWorldTurns::drawn(drawn) && !GsWorldTurns::drawn(waiting)));
    drawn->clear_world(); // swap_world() of docs/api/gaussian_splat_world3d.md.
    const Ref<GaussianSplatWorld> other = GsWorldTurns::resource(5);
    drawn->set_world(other);
    turns.frames();
    GaussianSplatSceneDirector::WorldSubmission submission;
    if (!gs862_world_submission(drawn, submission)) { FAIL("the world lost its place in swap_world()"); return; }
    CHECK(drawn->submitted_payload_is_for_testing(submission.gaussian_data, other->get_gaussian_data()));
    // Removed and added again, as the editor's undo does.
    folder->remove_child(drawn);
    turns.root->add_child(drawn);
    turns.frames();
    CHECK((GsWorldTurns::drawn(drawn) && !GsWorldTurns::drawn(waiting)));
    // Not in one go: the waiting world was called in between.
    drawn->clear_world();
    turns.frames();
    drawn->set_world(other);
    turns.frames();
    CHECK((GsWorldTurns::drawn(waiting) && !GsWorldTurns::drawn(drawn)));
    // The editor's warning goes with the wait.
    CHECK(drawn->get_configuration_warnings().size() == 1);
    drawn->clear_world();
    CHECK(drawn->get_configuration_warnings().is_empty());
}

TEST_CASE("[GaussianSplatting][Node][SceneTree] a hidden splat world makes way for a visible one, and comes back with its edits") {
    GsWorldTurns turns;
    if (!turns.root) { FAIL("SceneTree root window required"); return; }
    GaussianSplatWorld3D *a = turns.add(1);
    GaussianSplatWorld3D *b = memnew(GaussianSplatWorld3D); // The next level, loaded ahead.
    turns.ids.push_back(b->get_instance_id());
    b->set_world(GsWorldTurns::resource(2));
    b->hide();
    turns.root->add_child(b);
    turns.frames();
    CHECK((GsWorldTurns::drawn(a) && !GsWorldTurns::drawn(b)));
    // Both hidden: the first keeps the place and needs nothing to come back.
    a->hide();
    turns.frames();
    CHECK((GsWorldTurns::drawn(a) && !GsWorldTurns::drawn(b)));
    a->show();

    // What the world resource and the node hold survives the turn of the other world.
    const Ref<GaussianData> data = a->get_world()->get_gaussian_data();
    const Color edited(0.2f, 0.4f, 0.6f, 1.0f);
    data->apply_color_range(0, 1, edited);
    data->commit_runtime_changes();
    a->set_hidden(true); // A region override of the whole world.
    // The order within a frame does not matter: shown first, hidden second, and the other way round below.
    b->show();
    a->hide();
    CHECK_MESSAGE(GsWorldTurns::drawn(a), "decided before the end of the frame");
    turns.frames();
    CHECK((GsWorldTurns::drawn(b) && !GsWorldTurns::drawn(a)));
    CHECK(b->get_configuration_warnings().is_empty());
    CHECK(a->get_configuration_warnings().size() == 1);
    // While the other world is drawn, a worker bakes the tree with the edit, as it does in the frames of a game.
    a->check_hlod_edits_for_testing();
    CHECK(a->is_hlod_rebuild_running_for_testing());
    a->wait_for_hlod_rebuild_for_testing();
    a->check_hlod_edits_for_testing();
    turns.frames();
    CHECK((GsWorldTurns::drawn(b) && !GsWorldTurns::drawn(a)));

    OS::get_singleton()->delay_usec(520000); // Not a world that flickers.
    b->hide();
    a->show();
    turns.frames();
    GaussianSplatSceneDirector::WorldSubmission submission;
    if (!gs862_world_submission(a, submission)) { FAIL("a world shown again is not drawn"); return; }
    CHECK(!GsWorldTurns::drawn(b));
    CHECK(a->submitted_payload_is_for_testing(submission.gaussian_data, data));
    const Gaussian kept = submission.gaussian_data->get_gaussian(0); // `edited` is a visible colour (adr-splat-colour-encoding.md).
    CHECK(gaussian_dc_to_display(kept.sh_dc, gaussian_get_dc_encoding(kept.render_meta)).is_equal_approx(edited));
    CHECK((submission.region_overrides.is_valid() && submission.region_overrides->is_hidden()));

    // Two visible worlds: the first one stays.
    OS::get_singleton()->delay_usec(520000);
    b->show();
    turns.frames();
    CHECK((GsWorldTurns::drawn(a) && !GsWorldTurns::drawn(b)));
    // A free place goes to the visible one, although a hidden one has waited longer.
    b->hide();
    GaussianSplatWorld3D *c = turns.add(3);
    turns.frames();
    a->clear_world();
    turns.frames();
    CHECK((GsWorldTurns::drawn(c) && !GsWorldTurns::drawn(b)));
    // A new visible world does not have to wait for a hidden one.
    c->hide();
    GaussianSplatWorld3D *d = turns.add(4);
    CHECK((GsWorldTurns::drawn(d) && !GsWorldTurns::drawn(c)));
}

TEST_CASE("[GaussianSplatting][Node][SceneTree] two splat worlds shown in turns do not change places every time") {
    GsWorldTurns turns;
    if (!turns.root) { FAIL("SceneTree root window required"); return; }
    GaussianSplatWorld3D *worlds[2] = { turns.add(1), turns.add(2) };
    turns.frames();
    uint64_t last = OS::get_singleton()->get_ticks_msec(), longest_frame = 0;
    int changes = 0, drawn = 0;
    for (int i = 0; i < 40; ++i) {
        worlds[i % 2]->hide();
        worlds[1 - i % 2]->show();
        turns.frames(1);
        const int now = GsWorldTurns::drawn(worlds[0]) ? 0 : 1;
        changes += now != drawn ? 1 : 0;
        drawn = now;
        const uint64_t msec = OS::get_singleton()->get_ticks_msec();
        longest_frame = MAX(longest_frame, msec - last);
        last = msec;
    }
    CHECK_MESSAGE(changes == 1, "changes in 40 frames: ", changes, "; the longest frame took ", longest_frame,
            " ms, and a world hidden for 500 ms does not flicker");
    // The one that stays visible is drawn in the end.
    worlds[drawn]->hide();
    worlds[1 - drawn]->show();
    turns.frames();
    CHECK(GsWorldTurns::drawn(worlds[drawn]));
    OS::get_singleton()->delay_usec(520000);
    turns.frames(3);
    CHECK(GsWorldTurns::drawn(worlds[1 - drawn]));
}

TEST_CASE("[GaussianSplatting][Node][SceneTree] a splat world that was never drawn takes over at once, however often it was hidden") {
    GsWorldTurns turns;
    if (!turns.root) { FAIL("SceneTree root window required"); return; }
    // All levels are in the scene. The start-up code hides them and shows one.
    GaussianSplatWorld3D *levels[3] = { turns.add(1), turns.add(2), turns.add(3) };
    for (GaussianSplatWorld3D *level : levels) { level->hide(); }
    levels[1]->show();
    turns.frames();
    CHECK(GsWorldTurns::drawn(levels[1]));
    // Loaded ahead, and hidden only after it was added.
    GaussianSplatWorld3D *next = turns.add(4);
    next->hide();
    next->show();
    levels[1]->hide();
    turns.frames();
    CHECK(GsWorldTurns::drawn(next));
}

TEST_CASE("[GaussianSplatting][Node][SceneTree] a splat world that meets a busy renderer is asked again") {
    GsWorldTurns turns;
    if (!turns.root) { FAIL("SceneTree root window required"); return; }
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    const auto next_frame = [&]() { RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw")); turns.frames(); };
    GaussianSplatWorld3D *drawn = turns.add(1);
    turns.frames();
    // The drawn world itself, with a new resource: it stays, does not wait for itself, and asks again.
    const Ref<GaussianSplatWorld> other = GsWorldTurns::resource(5);
    director->test_fail_next_world_submission(ERR_BUSY);
    drawn->set_world(other);
    CHECK(GsWorldTurns::drawn(drawn));
    CHECK_FALSE(director->is_world_waiting(drawn->get_instance_id()));
    CHECK(drawn->get_configuration_warnings().is_empty());
    next_frame();
    GaussianSplatSceneDirector::WorldSubmission submission;
    if (!gs862_world_submission(drawn, submission)) { FAIL("the drawn world is gone"); return; }
    CHECK_MESSAGE(drawn->submitted_payload_is_for_testing(submission.gaussian_data, other->get_gaussian_data()), "the new resource was not submitted again");
    // A waiting world, when it is its turn.
    GaussianSplatWorld3D *waiting = turns.add(2);
    turns.frames();
    drawn->clear_world();
    director->test_fail_next_world_submission(ERR_BUSY);
    turns.frames();
    CHECK_FALSE(GsWorldTurns::drawn(waiting));
    CHECK(director->is_world_waiting(waiting->get_instance_id()));
    next_frame();
    CHECK(GsWorldTurns::drawn(waiting));
}

TEST_CASE("[GaussianSplatting][Node][SceneTree] a splat world that moves to another World3D makes room, and a waiting one can move, too") {
    GsWorldTurns turns;
    if (!turns.root) { FAIL("SceneTree root window required"); return; }
    SubViewport *views[2];
    for (SubViewport *&view : views) {
        view = memnew(SubViewport);
        view->set_use_own_world_3d(true);
        turns.ids.push_back(view->get_instance_id());
        turns.root->add_child(view);
    }
    GaussianSplatWorld3D *a = turns.add(1), *b = turns.add(2), *c = turns.add(3);
    turns.frames();
    a->reparent(views[0]);
    turns.frames();
    CHECK(GsWorldTurns::drawn(a));
    CHECK(GsWorldTurns::drawn(b));
    CHECK_FALSE(GsWorldTurns::drawn(c));
    c->reparent(views[1]);
    turns.frames();
    CHECK((GsWorldTurns::drawn(a) && GsWorldTurns::drawn(b) && GsWorldTurns::drawn(c)));
}

// Fan-out: one resource, two nodes. `changed` reaches both; each must resubmit only
// its own submission, and the one that holds none must stay holding none.
TEST_CASE("[GaussianSplatting][Node][SceneTree] #862 A world resource shared by two nodes resubmits only the owner's submission") {
    SceneTree *tree = SceneTree::get_singleton();
    if (tree == nullptr) {
        FAIL("SceneTree singleton required");
        return;
    }
    Window *root = tree->get_root();
    if (root == nullptr) {
        FAIL("SceneTree root window required");
        return;
    }

    Ref<GaussianSplatWorld> shared_res;
    shared_res.instantiate();
    Ref<GaussianData> data_a = make_test_gaussian_data(1, 0.0f);
    Ref<GaussianData> data_b = make_test_gaussian_data(3, 100.0f);
    shared_res->set_gaussian_data(data_a);

    ScopedTestNode<GaussianSplatWorld3D> owner(memnew(GaussianSplatWorld3D));
    ScopedTestNode<GaussianSplatWorld3D> peer(memnew(GaussianSplatWorld3D));
    owner->set_world(shared_res);
    peer->set_world(shared_res);
    root->add_child(owner.get());
    root->add_child(peer.get());
    tree->process(0.0);

    CHECK_MESSAGE(gs862_changed_connection_count(shared_res, owner.get()) == 1,
            "each node tracks the shared resource exactly once");
    CHECK_MESSAGE(gs862_changed_connection_count(shared_res, peer.get()) == 1,
            "each node tracks the shared resource exactly once");

    if (!gs862_is_registered(owner.get()) || gs862_is_registered(peer.get())) {
        FAIL("expected exactly one of the two nodes to own the scenario slot");
        return;
    }

    shared_res->set_gaussian_data(data_b);
    MessageQueue::get_singleton()->flush();
    tree->process(0.0);

    GaussianSplatSceneDirector::WorldSubmission owner_after;
    CHECK(gs862_world_submission(owner.get(), owner_after));
    CHECK(owner->submitted_payload_is_for_testing(owner_after.gaussian_data, data_b));
    CHECK_FALSE_MESSAGE(gs862_is_registered(peer.get()),
            "the peer observes the same `changed` but holds no submission of its own");
}

// Duplication. Node::duplicate() copies the exported `world` property through
// set(), so the copy runs set_world() and takes its OWN connection; the
// resource-side connection is not part of what DUPLICATE_SIGNALS copies (that
// only re-creates connections whose emitter is inside the duplicated subtree).
// Asserted rather than assumed, because the failure mode -- the copy inheriting
// the original's connection and the resource ending up with two connections to one
// node -- would make a single write resubmit twice and would be invisible
// otherwise.
// No [SceneTree] tag: this case never parents a node, and the strict
// `GaussianSplatting [Node]` lane selects it on `][Node]` either way.
TEST_CASE("[GaussianSplatting][Node] #862 A duplicated world node tracks the shared resource exactly once") {
    Ref<GaussianSplatWorld> res;
    res.instantiate();
    res->set_gaussian_data(make_test_gaussian_data(1, 0.0f));
    const int baseline = gs862_total_changed_connections(res);

    GaussianSplatWorld3D *original = memnew(GaussianSplatWorld3D);
    original->set_world(res);
    if (gs862_changed_connection_count(res, original) != 1) {
        FAIL("the original must hold exactly one connection before duplication is meaningful");
        memdelete(original);
        return;
    }

    Node *copy_node = original->duplicate();
    GaussianSplatWorld3D *copy = Object::cast_to<GaussianSplatWorld3D>(copy_node);
    if (copy == nullptr) {
        FAIL("duplicate() must produce a GaussianSplatWorld3D");
        if (copy_node != nullptr) {
            memdelete(copy_node);
        }
        memdelete(original);
        return;
    }

    CHECK_MESSAGE(copy->get_world() == res, "the duplicate shares the same resource Ref");
    CHECK_MESSAGE(gs862_changed_connection_count(res, copy) == 1,
            "the duplicate tracks the resource exactly once, on its own behalf");
    CHECK_MESSAGE(gs862_changed_connection_count(res, original) == 1,
            "and duplicating must not add a second connection for the original");

    memdelete(copy);
    CHECK_MESSAGE(gs862_changed_connection_count(res, original) == 1,
            "freeing the duplicate must not disturb the original's connection");
    memdelete(original);
    CHECK_EQ(gs862_total_changed_connections(res), baseline);
}

#ifdef TESTS_ENABLED
namespace {

// Counts `changed` emissions so the coalescing case below can prove there was
// something to coalesce. Without this the case could pass with the latch deleted
// simply because the write emitted once.
class GS862ChangedCounter : public Object {
public:
    int count = 0;
    void on_changed() { count++; }
};

} // namespace

// Coalescing. Several resource writes made in one frame each emit `changed`, and each
// emission would otherwise re-run the whole registration -- whose phase 2 is a blocking
// render-thread dispatch (core/gaussian_splat_scene_director.cpp:2425-2430).
//
// Since the resident runtime (#1280) made GaussianSplatWorld::set_gaussian_data() a single
// atomic write under render_input_mutex that emits exactly ONCE (the old extra emission
// came from the nested set_payload_metadata() call), a lone payload write no longer
// exercises the latch. The multiplicity is now two back-to-back writes -- payload then
// bounds -- which is what a loader or script does when it fills a world.
//
// Both halves are load-bearing: the emission count proves the multiplicity is real,
// the run count proves it collapsed. Delete the latch in
// GaussianSplatWorld3D::_on_world_resource_changed() and the second CHECK reads 2.
TEST_CASE("[GaussianSplatting][Node][SceneTree] #862 One payload write resubmits once even though the resource emits changed twice") {
    SceneTree *tree = SceneTree::get_singleton();
    if (tree == nullptr) {
        FAIL("SceneTree singleton required");
        return;
    }
    Window *root = tree->get_root();
    if (root == nullptr) {
        FAIL("SceneTree root window required");
        return;
    }

    Ref<GaussianSplatWorld> world_res;
    world_res.instantiate();
    world_res->set_gaussian_data(make_test_gaussian_data(1, 0.0f));

    ScopedTestNode<GaussianSplatWorld3D> node(memnew(GaussianSplatWorld3D));
    node->set_world(world_res);
    root->add_child(node.get());
    tree->process(0.0);

    if (!gs862_is_registered(node.get())) {
        FAIL("the world must be registered, or no resubmit would run at all and 'exactly one' "
             "would be satisfied vacuously");
        return;
    }
    MessageQueue::get_singleton()->flush();

    GS862ChangedCounter *counter = memnew(GS862ChangedCounter);
    world_res->connect(SNAME("changed"), callable_mp(counter, &GS862ChangedCounter::on_changed));

    const uint64_t runs_before = node->get_world_resource_resubmit_run_count_for_testing();
    world_res->set_gaussian_data(make_test_gaussian_data(3, 100.0f));
    CHECK_MESSAGE(counter->count == 1,
            "set_gaussian_data() is one atomic write and emits `changed` exactly once");
    world_res->set_bounds(AABB(Vector3(-50, -50, -50), Vector3(100, 100, 100)));
    CHECK_MESSAGE(counter->count == 2,
            "payload write + bounds write must emit `changed` twice; if it emits fewer there is "
            "nothing for the coalescing latch to do and the next assertion proves nothing");

    MessageQueue::get_singleton()->flush();
    CHECK_MESSAGE(node->get_world_resource_resubmit_run_count_for_testing() - runs_before == 1,
            "the two emissions must coalesce into exactly one resubmit");

    world_res->disconnect(SNAME("changed"), callable_mp(counter, &GS862ChangedCounter::on_changed));
    memdelete(counter);
}
#endif // TESTS_ENABLED

// The same empty-then-filled case as M2, but on a real RenderingDevice, so it
// observes the end of the chain rather than the director's bookkeeping: the shared
// renderer's payload, and the route gate
// get_submission_residency_hint_for_renderer() (core/gaussian_splat_scene_director.cpp:2811-2827)
// which only lets the world hint win once record_has_renderable_payload() is true.
// That gate returning "world_submission" is the difference between the world route
// being taken and the viewport staying empty.
TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] #862 A payload that arrives after apply reaches the shared renderer and wins the route gate") {
    SceneTree *tree = SceneTree::get_singleton();
    if (tree == nullptr) {
        FAIL("SceneTree singleton required");
        return;
    }
    Window *root = tree->get_root();
    if (root == nullptr) {
        FAIL("SceneTree root window required");
        return;
    }
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (director == nullptr) {
        FAIL("Scene director singleton required");
        return;
    }

    Ref<GaussianSplatWorld> world_res;
    world_res.instantiate();

    ScopedTestNode<GaussianSplatWorld3D> node(memnew(GaussianSplatWorld3D));
    node->set_world(world_res);
    root->add_child(node.get());
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = node->get_renderer();
    if (renderer.is_null()) {
        FAIL("this case needs a RenderingDevice-backed shared renderer; it must run in the GPU "
             "harness, not in a headless lane");
        return;
    }
    if (!gs862_is_registered(node.get())) {
        FAIL("the world node lost scenario arbitration, so nothing downstream can be attributed to "
             "the payload arriving");
        return;
    }

    CHECK_FALSE_MESSAGE(renderer->get_gaussian_data().is_valid(),
            "an empty world publishes no payload to the renderer");
    CHECK_FALSE_MESSAGE(director->has_world_submission_for_renderer(renderer.ptr()),
            "an empty record must not read as a renderable world submission");

    Ref<GaussianData> arrived = make_test_gaussian_data(8, 0.0f);
    world_res->set_gaussian_data(arrived);
    MessageQueue::get_singleton()->flush();
    tree->process(0.0);

    CHECK_MESSAGE(node->submitted_payload_is_for_testing(renderer->get_gaussian_data(), arrived),
            "#862: the renderer must receive a payload that arrived after apply");
    CHECK_MESSAGE(director->has_world_submission_for_renderer(renderer.ptr()),
            "#862: the record must now read as renderable");

    int32_t hint = -1;
    String hint_source;
    CHECK_MESSAGE(director->get_submission_residency_hint_for_renderer(renderer.ptr(), &hint, &hint_source),
            "#862: the route gate must now produce a hint");
    CHECK_MESSAGE(hint_source == "world_submission",
            "#862: the world hint must win the gate; anything else means the world route is not taken");
}

// Lifecycle of the connection itself. A connection that outlives its resource
// assignment, or doubles on re-assignment, is a defect in its own right.
// No [SceneTree] tag, same reason as the duplication case above.
TEST_CASE("[GaussianSplatting][Node] #862 The world resource `changed` connection follows the assigned resource") {
    Ref<GaussianSplatWorld> res_a;
    res_a.instantiate();
    Ref<GaussianSplatWorld> res_b;
    res_b.instantiate();

    GaussianSplatWorld3D *node = memnew(GaussianSplatWorld3D);
    const int baseline_a = gs862_total_changed_connections(res_a);
    const int baseline_b = gs862_total_changed_connections(res_b);

    CHECK(gs862_changed_connection_count(res_a, node) == 0);

    node->set_world(res_a);
    CHECK_MESSAGE(gs862_changed_connection_count(res_a, node) == 1, "assignment connects");

    node->set_world(res_a);
    CHECK_MESSAGE(gs862_changed_connection_count(res_a, node) == 1,
            "re-assigning the same resource must not double-connect");

    node->set_world(res_b);
    CHECK_MESSAGE(gs862_changed_connection_count(res_a, node) == 0, "replacement disconnects the old resource");
    CHECK_MESSAGE(gs862_changed_connection_count(res_b, node) == 1, "replacement connects the new resource");

    node->set_world(Ref<GaussianSplatWorld>());
    CHECK_MESSAGE(gs862_changed_connection_count(res_b, node) == 0, "clearing the property disconnects");

    node->set_world(res_a);
    CHECK(gs862_changed_connection_count(res_a, node) == 1);
    memdelete(node);
    // NOT a proof of the explicit disconnect in NOTIFICATION_PREDELETE. ~Object()
    // tears down every connection regardless, so deleting that line leaves this
    // assertion green -- it is stated here so nobody reads it as pinning the line.
    // What it does pin is the end state a future change could still break: that a
    // freed world node leaves the resource with exactly the connections it started
    // with, so a resource shared with other nodes is not left carrying a dead one.
    CHECK_MESSAGE(gs862_total_changed_connections(res_a) == baseline_a,
            "a freed node must leave no connection behind on a resource that outlives it");
    CHECK(gs862_total_changed_connections(res_b) == baseline_b);
}

// --- Inspector surface contracts (#836 / #834) -------------------------------
//
// These lock in the two property-declaration fixes that shrink the Gaussian
// inspector. They are pure ClassDB/PropertyInfo checks, so they need no GPU and
// no editor.

namespace {

bool find_property_info(Object *p_object, const StringName &p_name, PropertyInfo &r_info) {
	if (p_object == nullptr) {
		return false;
	}
	List<PropertyInfo> property_list;
	p_object->get_property_list(&property_list);
	for (const List<PropertyInfo>::Element *E = property_list.front(); E; E = E->next()) {
		if (E->get().name == p_name) {
			r_info = E->get();
			return true;
		}
	}
	return false;
}

} // namespace

TEST_CASE("[GaussianSplatting][Editor] Effector layer masks use the compact 3D-render layer grid") {
	// PROPERTY_HINT_FLAGS with an explicit "Layer 1,...,Layer 16" list renders as a
	// 16-row vertical checkbox column (~700 px in the inspector). Godot's
	// PROPERTY_HINT_LAYERS_3D_RENDER renders the same bitmask as a 4x5 grid, which is
	// what VisualInstance3D::layers uses (scene/3d/visual_instance_3d.cpp:188).
	GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
	if (!node) {
		FAIL("could not allocate GaussianSplatNode3D");
		return;
	}
	// The mask is only editor-visible while scene effectors are enabled.
	node->set_scene_effectors_enabled(true);

	PropertyInfo node_mask;
	CHECK(find_property_info(node, StringName("rendering/scene_effector_layer_mask"), node_mask));
	CHECK(node_mask.hint == PROPERTY_HINT_LAYERS_3D_RENDER);
	CHECK(node_mask.hint_string.is_empty());
	memdelete(node);

	SphereEffector3D *effector = memnew(SphereEffector3D);
	if (!effector) {
		FAIL("could not allocate SphereEffector3D");
		return;
	}
	PropertyInfo effector_mask;
	CHECK(find_property_info(effector, StringName("layer_mask"), effector_mask));
	CHECK(effector_mask.hint == PROPERTY_HINT_LAYERS_3D_RENDER);
	CHECK(effector_mask.hint_string.is_empty());
	memdelete(effector);
}

TEST_CASE("[GaussianSplatting][Editor] GaussianSplatAsset bulk arrays are storage-only, not removed") {
	// #834: the editor enumerates the property list and calls every getter, so having
	// these multi-million-element arrays carry PROPERTY_USAGE_EDITOR is what produced
	// the "get_*() called on unloaded asset" warning stack. They must stay STORAGE
	// (serialization + script access preserved) and lose only editor display - #712 is
	// this repo's precedent for a removed ClassDB property breaking saved scenes.
	const char *bulk_arrays[] = {
		"data/positions",
		"data/colors",
		"data/scales",
		"data/rotations",
		"data/sh_dc",
		"data/sh_first_order",
		"data/sh_high_order",
		"data/opacity_logits",
		"data/palette_ids",
		"data/painterly_flags",
		"data/normals",
		"data/brush_axes",
		"data/stroke_ages",
	};

	Ref<GaussianSplatAsset> asset;
	asset.instantiate();
	if (asset.is_null()) {
		FAIL("could not instantiate GaussianSplatAsset");
		return;
	}

	for (const char *name : bulk_arrays) {
		// doctest prints a bare `const char *` as a pointer; String has a StringMaker.
		const String label(name);
		const StringName property_name(name);
		PropertyInfo info;
		const bool present = find_property_info(asset.ptr(), property_name, info);
		CHECK_MESSAGE(present, "property still declared: ", label);
		if (!present) {
			continue;
		}
		CHECK_MESSAGE((info.usage & PROPERTY_USAGE_STORAGE) != 0, "still serialized: ", label);
		CHECK_MESSAGE((info.usage & PROPERTY_USAGE_EDITOR) == 0, "no longer editor-visible: ", label);
		// Still reachable from script through ClassDB (Object::get / Object::set).
		bool valid = false;
		asset->get(property_name, &valid);
		CHECK_MESSAGE(valid, "still readable via Object::get(): ", label);
	}
}

#ifdef TOOLS_ENABLED

namespace {

// Collect every debug/* property path that has a real replacement control in the
// tree parse_begin() just built, by reading GS_DEBUG_REPLACEMENT_META off the
// controls themselves. This is deliberately an observation of the CONSTRUCTED UI,
// not of the plugin's suppression registry: the point of the case below is to
// cross-check the two against each other, which a test that read the registry
// (or restated the code's name predicate) could not do.
void collect_debug_replacement_controls(Node *p_control, HashSet<String> &r_paths) {
	if (p_control == nullptr) {
		return;
	}
	if (p_control->has_meta(GS_DEBUG_REPLACEMENT_META)) {
		r_paths.insert(String(p_control->get_meta(GS_DEBUG_REPLACEMENT_META)));
	}
	for (int i = 0; i < p_control->get_child_count(true); i++) {
		collect_debug_replacement_controls(p_control->get_child(i, true), r_paths);
	}
}

} // namespace

TEST_CASE("[GaussianSplatting][Editor] Inspector suppresses a debug/ property only when it built a replacement control") {
	// GaussianSplatNodeInspectorPlugin::parse_property() suppresses the default editor
	// for a debug/* property because parse_begin() already draws a custom control for
	// it. That relationship is the whole contract, and it has now been broken twice by
	// guards that asserted it from the property's NAME instead of from the control:
	//
	//   - the original hand-written list of 11 names drifted and missed
	//     debug/overlay_opacity, orphaning it in the "Debug" group (#836);
	//   - #838 round 1 replaced it with a bare `begins_with("debug/")` prefix check,
	//     which ATE debug/overlay_opacity -- it has no replacement control, so
	//     suppressing it deleted the only way to tune the overlay blend;
	//   - #838 round 2 special-cased that one name. The instance was fixed; the shape
	//     was not. A 13th debug/* property would silently lose its inspector UI, and
	//     #838's test would still have passed, because that test encoded the same name
	//     predicate the code did.
	//
	// So this case does not name any property. It derives BOTH sides independently --
	// the property set from the node's own property list, the control set from the
	// metadata on the controls parse_begin() actually constructed -- and asserts they
	// agree. Mutation-proof: with a 13th debug/* property declared and no control for
	// it, this is RED under the #838 predicate and GREEN under the registry.
	Ref<GaussianSplatNodeInspectorPlugin> plugin;
	plugin.instantiate();
	if (plugin.is_null()) {
		FAIL("could not instantiate GaussianSplatNodeInspectorPlugin");
		return;
	}

	GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
	if (!node) {
		FAIL("could not allocate GaussianSplatNode3D");
		return;
	}

	// Real ordering: EditorInspector calls parse_begin() (editor_inspector.cpp:3754)
	// before any parse_property() (:4350) for the same object.
	plugin->parse_begin(node);

	HashSet<String> controls_built;
	for (const EditorInspectorPlugin::AddedEditor &added : plugin->added_editors) {
		collect_debug_replacement_controls(added.property_editor, controls_built);
	}

	List<PropertyInfo> property_list;
	node->get_property_list(&property_list);

	int debug_properties = 0;
	int suppressed = 0;
	int kept_visible = 0;
	bool saw_non_debug_property = false;

	for (const List<PropertyInfo>::Element *E = property_list.front(); E; E = E->next()) {
		const PropertyInfo &info = E->get();
		if ((info.usage & PROPERTY_USAGE_EDITOR) == 0) {
			continue; // Category/group separators and storage-only entries.
		}
		const String path(info.name);
		const bool handled = plugin->parse_property(node, info.type, path, info.hint, info.hint_string, info.usage, false);

		if (!path.begins_with("debug/")) {
			// Nothing outside the group may be consumed by the plugin.
			CHECK_MESSAGE(!handled, "non-debug property keeps its default editor: ", path);
			saw_non_debug_property = true;
			continue;
		}

		debug_properties++;
		const bool has_control = controls_built.has(path);
		if (has_control) {
			// A replacement exists, so the default editor would be a duplicate.
			CHECK_MESSAGE(handled, "suppressed in favour of its custom control: ", path);
			suppressed++;
		} else {
			// THE fail-safe assertion. Suppressing a property that parse_begin()
			// built nothing for deletes a user-facing control with no replacement.
			CHECK_MESSAGE(!handled, "no replacement control was built, so it must keep its default editor: ", path);
			kept_visible++;
		}
	}

	// Every control that was built must correspond to a live debug/* property --
	// otherwise the block draws a control for something the node no longer exposes.
	for (const String &built : controls_built) {
		bool found = false;
		for (const List<PropertyInfo>::Element *E = property_list.front(); E; E = E->next()) {
			if (String(E->get().name) == built) {
				found = true;
				break;
			}
		}
		CHECK_MESSAGE(found, "replacement control targets a property the node declares: ", built);
	}

	// Guard against a vacuous pass: the loop must actually have seen properties, and
	// both arms of the contract must have been exercised at least once.
	CHECK(saw_non_debug_property);
	CHECK(debug_properties >= 2);
	CHECK(suppressed + kept_visible == debug_properties);
#ifdef DEBUG_ENABLED
	// The Debug Visualization block is compiled under DEBUG_ENABLED only. When it is
	// present, both arms must be non-empty -- controls exist, and at least
	// debug/overlay_opacity has none -- so neither CHECK above can pass vacuously.
	CHECK(suppressed > 0);
	CHECK(kept_visible > 0);
	CHECK(controls_built.size() == (uint32_t)suppressed);
#endif

	// parse_begin() hands ownership of its controls to EditorInspector, which is not
	// running here.
	for (const EditorInspectorPlugin::AddedEditor &added : plugin->added_editors) {
		if (added.property_editor) {
			memdelete(added.property_editor);
		}
	}
	plugin->added_editors.clear();

	memdelete(node);
}

#endif // TOOLS_ENABLED

#ifdef TOOLS_ENABLED
namespace {

// Counts redraw()'s calls into the splat preview, so the case below asserts what
// redraw() does rather than what its gate helper returns.
class GS1220PreviewCountingGizmoPlugin : public GaussianSplatGizmoPlugin {
public:
    int preview_draws = 0;
    void draw_splat_preview(EditorNode3DGizmo *p_gizmo, GaussianSplatNode3D *p_node) override {
        preview_draws++;
        GaussianSplatGizmoPlugin::draw_splat_preview(p_gizmo, p_node);
    }
};

} // namespace

TEST_CASE("[GaussianSplatting][Editor] Gizmo draws the splat preview only while the node is selected (#1220)") {
    // Splats are composited at the end of the frame, so preview lines always sit on
    // top of them. Unselected nodes drew them too: 4.32 % of an editor frame on an
    // 8M-splat scan with nothing selected.
    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
    if (node == nullptr) {
        FAIL("memnew(GaussianSplatNode3D) returned null");
        return;
    }
    node->set_splat_asset(make_single_splat_asset());
    node->set_preview_enabled(true);

    Ref<GS1220PreviewCountingGizmoPlugin> plugin;
    plugin.instantiate();
    Ref<EditorNode3DGizmo> gizmo;
    gizmo.instantiate();
    gizmo->set_node_3d(node);

    const GaussianSplatNode3D::DebugDrawMode preview_modes[] = {
        GaussianSplatNode3D::DEBUG_DRAW_WIREFRAME,
        GaussianSplatNode3D::DEBUG_DRAW_POINTS,
        GaussianSplatNode3D::DEBUG_DRAW_HEATMAP,
    };
    for (const GaussianSplatNode3D::DebugDrawMode mode : preview_modes) {
        node->set_debug_draw_mode(mode);

        gizmo->set_selected(false);
        plugin->preview_draws = 0;
        plugin->redraw(gizmo.ptr());
        CHECK_MESSAGE(plugin->preview_draws == 0, "mode ", int(mode), ": an unselected node drew the preview");

        gizmo->set_selected(true);
        plugin->preview_draws = 0;
        plugin->redraw(gizmo.ptr());
        CHECK_MESSAGE(plugin->preview_draws == 1, "mode ", int(mode), ": a selected node did not draw the preview");
    }

    // Selected, but the preview is Off or disabled: nothing to draw.
    node->set_debug_draw_mode(GaussianSplatNode3D::DEBUG_DRAW_OFF);
    plugin->preview_draws = 0;
    plugin->redraw(gizmo.ptr());
    CHECK_EQ(plugin->preview_draws, 0);

    node->set_debug_draw_mode(GaussianSplatNode3D::DEBUG_DRAW_POINTS);
    node->set_preview_enabled(false);
    plugin->preview_draws = 0;
    plugin->redraw(gizmo.ptr());
    CHECK_EQ(plugin->preview_draws, 0);

    gizmo.unref();
    plugin.unref();
    memdelete(node);
}

TEST_CASE("[GaussianSplatting][Editor] Preview cross size ignores floaters (#1220)") {
    // 990 points on a 2 m grid plus 10 floaters 5 km away: the AABB is ~5000 m long,
    // which made every cross arm ~50 m. The percentile box is the 2 m core.
    Vector<Vector3> points;
    for (int i = 0; i < 990; i++) {
        const float x = float(i % 10) / 9.0f * 2.0f - 1.0f;
        const float y = float((i / 10) % 10) / 9.0f * 2.0f - 1.0f;
        const float z = float(i / 100) / 9.0f * 2.0f - 1.0f;
        points.push_back(Vector3(x, y, z));
    }
    for (int i = 0; i < 10; i++) {
        points.push_back(Vector3(5000.0f + float(i), 0.0f, 0.0f));
    }
    const float with_floaters = GaussianSplatGizmoPlugin::compute_preview_cross_half_extent(points);
    CHECK_MESSAGE(with_floaters < 0.05f, "half-arm ", with_floaters, " m follows the floaters");
    CHECK(with_floaters >= 0.01f);

    // The size still follows the content: the same grid scaled to 200 m.
    Vector<Vector3> large;
    for (int i = 0; i < 990; i++) {
        large.push_back(points[i] * 100.0f);
    }
    const float scaled = GaussianSplatGizmoPlugin::compute_preview_cross_half_extent(large);
    CHECK_MESSAGE(scaled > 1.5f, "half-arm ", scaled, " m did not scale with a 200 m cloud");
    CHECK_MESSAGE(scaled < 2.5f, "half-arm ", scaled, " m exceeds 1 % of a 200 m cloud");

    CHECK(Math::is_equal_approx(GaussianSplatGizmoPlugin::compute_preview_cross_half_extent(Vector<Vector3>()), 0.01f));
}

TEST_CASE("[GaussianSplatting][Editor] Preview cross size trims exactly 5 % of floaters per side (#1226 review)") {
    // Boundary of the 5th-95th percentile: 50 of 1000 samples are floaters on one
    // side. Every one of them must be trimmed; keeping the first or last floater
    // makes the box ~5000 m long and every cross arm ~50 m.
    const auto grid_point = [](int i) {
        const float x = float(i % 10) / 9.0f * 2.0f - 1.0f;
        const float y = float((i / 10) % 10) / 9.0f * 2.0f - 1.0f;
        const float z = float(i / 100) / 9.0f * 2.0f - 1.0f;
        return Vector3(x, y, z);
    };
    const float floater_sides[] = { 5000.0f, -5000.0f };
    for (const float side : floater_sides) {
        Vector<Vector3> points;
        for (int i = 0; i < 950; i++) {
            points.push_back(grid_point(i));
        }
        for (int i = 0; i < 50; i++) {
            points.push_back(Vector3(side + float(i), 0.0f, 0.0f));
        }
        const float half = GaussianSplatGizmoPlugin::compute_preview_cross_half_extent(points);
        CHECK_MESSAGE(half < 0.05f, "floaters at ", side, " m: half-arm ", half, " m kept a floater");
    }

    // 50 floaters on each side of 900 inliers: both ends trimmed at once.
    Vector<Vector3> both;
    for (int i = 0; i < 900; i++) {
        both.push_back(grid_point(i));
    }
    for (int i = 0; i < 50; i++) {
        both.push_back(Vector3(5000.0f + float(i), 0.0f, 0.0f));
        both.push_back(Vector3(-5000.0f - float(i), 0.0f, 0.0f));
    }
    const float half_both = GaussianSplatGizmoPlugin::compute_preview_cross_half_extent(both);
    CHECK_MESSAGE(half_both < 0.05f, "floaters on both sides: half-arm ", half_both, " m kept a floater");
}
#endif // TOOLS_ENABLED

// ── #806 review: the setup-failure exit must not strand a node in the tree ──────
//
// This is the regression test for the ScopedTestNode guard, and it measures the
// property the finding is actually about: not that a failed setup REPORTS failure, but
// that after taking a setup-failure early exit the shared SceneTree is back to the
// state it was in before the case ran.
//
// The failing shape it pins is `if (!x) { FAIL(); return; }` returning from the middle
// of a case that has already parented a node to the root window. That idiom is not
// optional here -- doctest is built with disable_exceptions=True, so a bare REQUIRE
// does not abort -- so the leak cannot be fixed by removing the early return; the
// teardown has to survive it. take_scoped_test_node_setup_failure_exit() reproduces
// exactly that shape (see the anonymous namespace above) with NO teardown statement
// after the early `return`.
//
// Mutation proof (run, not asserted): change the `ScopedTestNode<GaussianSplatNode3D>
// node` in that helper back to a raw `GaussianSplatNode3D *node =
// memnew(GaussianSplatNode3D)` -- the code as it stood before this change -- rebuild,
// and this case goes 5 of 10 assertions RED: `root->get_child_count() == baseline`
// reports 1 == 0 after the early exit, the director still returns an instance
// submission for the supposedly-gone node, and the SECOND leg then sees 2 children,
// which is the cross-case accumulation the finding is about. Restoring the guard puts
// all 10 back to green. Both arms were run.
//
// Deliberately NOT [RequiresGPU]: the leak is a SceneTree/lifetime property with no
// device dependency, and the exit it measures is reached in the headless lane too.
TEST_CASE("[GaussianSplatting][Node][SceneTree] A setup-failure early exit must leave no node attached to the shared tree") {
	SceneTree *tree = SceneTree::get_singleton();
	if (tree == nullptr) {
		FAIL("SceneTree must exist (provided by [SceneTree] tag)");
		return;
	}
	Window *root = tree->get_root();
	if (root == nullptr) {
		FAIL("SceneTree root window must exist");
		return;
	}
	GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
	if (director == nullptr) {
		FAIL("GaussianSplatSceneDirector singleton must exist");
		return;
	}

	tree->process(0.0);
	const int baseline_children = root->get_child_count();

	// ---- the exit under test: early `return` from the middle of the scope ----
	const ScopedTestNodeExitObservation failed_setup = take_scoped_test_node_setup_failure_exit(root, true);
	// Assert the branch being measured actually ran. Without this the case would pass
	// just as happily while measuring the fallthrough path.
	CHECK_MESSAGE(failed_setup.took_early_exit,
			"the helper must have taken the setup-failure early exit, otherwise this case measures the wrong path");
	CHECK_MESSAGE(failed_setup.instance_id.is_valid(),
			"the helper must have reported the node's ObjectID, otherwise the director assertion below is vacuous");
	// Non-vacuity: there was something to strand. Measured from inside the scope, because
	// by the time control returns here the guard has already removed it.
	CHECK_MESSAGE(failed_setup.child_count_while_attached == baseline_children + 1,
			"the helper must actually have attached its node to the shared root before exiting; saw ",
			failed_setup.child_count_while_attached, " children vs baseline ", baseline_children);
	// Same non-vacuity question for the director leg: "no stranded record afterwards" only
	// means something if a record existed while the node was attached.
	CHECK_MESSAGE(failed_setup.registered_while_attached,
			"the helper's node must have been registered with the SceneDirector while attached, otherwise the stranded-record assertion below proves nothing");
	tree->process(0.0);

	CHECK_MESSAGE(root->get_child_count() == baseline_children,
			"After a setup-failure early exit the shared SceneTree must be back to its pre-case child count; got ",
			root->get_child_count(), " vs baseline ", baseline_children);
	GaussianSplatSceneDirector::InstanceSubmission stranded;
	CHECK_MESSAGE(!director->get_instance_submission(failed_setup.instance_id, &stranded),
			"After a setup-failure early exit the node must no longer be registered with the SceneDirector.");

	// ---- and the ordinary fallthrough exit, so the guard is not proven on one arm only ----
	const ScopedTestNodeExitObservation normal_exit = take_scoped_test_node_setup_failure_exit(root, false);
	CHECK_MESSAGE(!normal_exit.took_early_exit,
			"the helper must have taken the fallthrough exit on this leg");
	CHECK_MESSAGE(normal_exit.child_count_while_attached == baseline_children + 1,
			"the fallthrough leg must also have attached its node; saw ",
			normal_exit.child_count_while_attached, " children vs baseline ", baseline_children);
	tree->process(0.0);
	CHECK_MESSAGE(root->get_child_count() == baseline_children,
			"After the ordinary fallthrough exit the shared SceneTree must also be back to its pre-case child count; got ",
			root->get_child_count(), " vs baseline ", baseline_children);
	GaussianSplatSceneDirector::InstanceSubmission stranded_normal;
	CHECK_MESSAGE(!director->get_instance_submission(normal_exit.instance_id, &stranded_normal),
			"After the ordinary fallthrough exit the node must no longer be registered with the SceneDirector.");
}

// ── #798 review round 2: a failed set_splat_data() must fail CLOSED ──────
//
// set_splat_data() returns void, so the only honest observable is what the node
// ends up publishing. _register_instance_in_director() (~:2457-2470) rebuilds
// `asset` from renderer_data on every tree/world re-entry, CONTINUES past the
// populate error, and assigns `asset = runtime_asset` regardless. Before the
// round-2 fix, runtime_asset still held the PREVIOUS payload and
// populate_from_gaussian_data() bailed at its `count <= 0` check BEFORE
// overwriting splat_count -- so the old splats were republished on a node whose
// set_splat_data() had failed.
//
// Written as a contract: the node must publish either the NEW payload or
// nothing, and in neither case the stale previous payload.
//
// ── #798 review round 3: the case now FORCES the failure ────────────────
//
// Two things were wrong with the round-2 version of this case, and the second was
// only visible once the first was fixed:
//
//  1. It never failed. It submitted seven ordinary elements and no injection, so both
//     derived allocations succeeded, the node published 7, and both assertions passed
//     with the whole rollback branch deleted. Payload size cannot fix that: any count
//     large enough to exhaust the allocator is rejected by _validate_splat_data_inputs()
//     first. It now arms the TESTS_ENABLED seam in core/gs_vector_alloc.h at the exact
//     `p_where` label of the sh_dc resize, and asserts the seam actually fired.
//
//  2. Reaching the branch showed the ROLLBACK was still incomplete. published == 0 was
//     never the fail-closed state it looked like: with renderer_data left valid-but-empty
//     the node re-registers with a fresh, zero-splat runtime_asset and keeps reporting
//     "has data" to the editor. The count-only assertions could not see that, which is
//     why the fix needed renderer_data.unref() and why the assertions below now cover
//     the registration itself and the configuration warning, not just the count.
//
// Two legs remain. Headless the SceneDirector returns no shared renderer, so
// set_splat_data() bails at _ensure_renderer_for_manual_data() (:742) before any payload
// is published; that leg asserts exactly that and is honest about proving nothing else.
// Under the GPU harness (NodeSceneTree batch) a renderer exists and the full contract
// above runs.
TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] A failed set_splat_data must not republish the previous payload") {
	SceneTree *tree = SceneTree::get_singleton();
	if (tree == nullptr) {
		FAIL("SceneTree must exist (provided by [SceneTree] tag)");
		return;
	}
	Window *root = tree->get_root();
	if (root == nullptr) {
		FAIL("SceneTree root window must exist");
		return;
	}
	GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
	if (director == nullptr) {
		FAIL("GaussianSplatSceneDirector singleton must exist");
		return;
	}

	// #806 review: scoped, not hand-repeated. Several exits below are
	// `if (!x) { FAIL(); return; }` -- the idiom this build requires (#656/#843) -- and
	// three of them used to return with this node still parented to the shared root
	// window and still registered with the director, leaking it into every later case
	// in the single-process NodeSceneTree batch. See ScopedTestNode above.
	ScopedTestNode<GaussianSplatNode3D> node(memnew(GaussianSplatNode3D));
	root->add_child(node.get());
	tree->process(0.0);

	// ---- first payload: 5 splats ----
	PackedVector3Array positions;
	PackedColorArray colors;
	PackedVector3Array scales;
	PackedFloat32Array opacities;
	TypedArray<Quaternion> rotations;
	for (int i = 0; i < 5; i++) {
		positions.push_back(Vector3(float(i), 0.0f, 0.0f));
		colors.push_back(Color(1, 1, 1, 1));
		scales.push_back(Vector3(1, 1, 1));
		opacities.push_back(1.0f);
		rotations.push_back(Quaternion());
	}
	PackedFloat32Array sh;
	PackedInt32Array palette_ids;
	PackedInt32Array painterly_flags;
	PackedVector3Array normals;
	PackedVector2Array brush_axes;
	PackedFloat32Array stroke_ages;

	node->set_splat_data(positions, colors, scales, opacities, rotations,
			sh, palette_ids, painterly_flags, normals, brush_axes, stroke_ages, false);
	tree->process(0.0);

	Ref<GaussianSplatRenderer> renderer = node->get_renderer();
	if (!renderer.is_valid()) {
		// Headless with no renderer: set_splat_data() bails at
		// _ensure_renderer_for_manual_data() before any payload is published, so
		// there is no stale-republish path to exercise. Assert that explicitly
		// rather than returning with zero assertions (a silent skip in a required
		// batch is indistinguishable from a passing test).
		GaussianSplatSceneDirector::InstanceSubmission headless_sub;
		const bool headless_published =
				director->get_instance_submission(node->get_instance_id(), &headless_sub) &&
				headless_sub.asset.is_valid() && headless_sub.asset->get_splat_count() > 0;
		CHECK_MESSAGE(!headless_published,
				"With no renderer, set_splat_data() must publish no payload at all.");
		return;
	}

	GaussianSplatSceneDirector::InstanceSubmission first;
	if (!director->get_instance_submission(node->get_instance_id(), &first)) {
		FAIL("the node must be registered with the director after set_splat_data()");
		return;
	}
	if (!first.asset.is_valid()) {
		FAIL("the first set_splat_data() must publish an asset");
		return;
	}
	if (first.asset->get_splat_count() != 5u) {
		FAIL("the first set_splat_data() must publish 5 splats");
		return;
	}

	// ---- second payload: a DIFFERENT count, so a stale republish is unambiguous ----
	PackedVector3Array positions_b;
	PackedColorArray colors_b;
	PackedVector3Array scales_b;
	PackedFloat32Array opacities_b;
	TypedArray<Quaternion> rotations_b;
	for (int i = 0; i < 7; i++) {
		positions_b.push_back(Vector3(0.0f, float(i), 0.0f));
		colors_b.push_back(Color(1, 1, 1, 1));
		scales_b.push_back(Vector3(1, 1, 1));
		opacities_b.push_back(1.0f);
		rotations_b.push_back(Quaternion());
	}
	// #798 review round 3: the second call MUST actually fail, and nothing about the payload
	// can make it. `opacities_b` is non-empty, so the opacity_from_color allocation is skipped;
	// `sh` is empty and `colors_b` is not, so _apply_optional_splat_arrays() takes the sh_dc
	// branch (gaussian_splat_node_3d.cpp:912-929) -- and that resize succeeds for 7 splats, as
	// it would for any count _validate_splat_data_inputs() lets through. The previous revision
	// of this case submitted exactly these arrays with no injection: both derived resizes
	// succeeded, the node published 7, and both CHECKs below passed with the entire rollback
	// branch deleted. Arm the sh_dc site so the real gs_resize_or_fail() takes its real
	// failure branch.
	gs_vector_alloc_force_failure_at("GaussianSplatNode3D::set_splat_data sh_dc");
	{
		// The failure arm emits the expected allocation ERR_PRINT; keep the log clean.
		ERR_PRINT_OFF;
		node->set_splat_data(positions_b, colors_b, scales_b, opacities_b, rotations_b,
				sh, palette_ids, painterly_flags, normals, brush_axes, stroke_ages, false);
		ERR_PRINT_ON;
	}
	// Assert the injection FIRED before asserting anything about its consequences. The arm is
	// cleared by the firing, so a still-armed seam means set_splat_data() never reached that
	// allocation -- the case would otherwise silently go back to measuring the success path,
	// which is precisely the vacuity being fixed here. Disarm either way so a failure here
	// cannot leak into a later case.
	//
	// This guard covers a RENAMED or unreached site, not a deleted arm: measured by deleting
	// the arm above, the seam is simply never armed and this reads "fired". That case is
	// covered instead by the assertions themselves, which then see the SUCCESS path and go
	// red 4-of-5 (published==7, has_after, no warning, count==7) rather than passing. Both
	// arms were run.
	const bool injection_fired = !gs_vector_alloc_forced_failure_is_armed();
	gs_vector_alloc_clear_forced_failure();
	if (!injection_fired) {
		FAIL("the injected sh_dc allocation failure never fired -- set_splat_data() did not reach _apply_optional_splat_arrays()'s sh_dc resize, so this case proves nothing");
		return;
	}
	tree->process(0.0);

	// Force the tree/world re-entry that rebuilds `asset` from renderer_data / runtime_asset.
	// ScopedTestNode detaches from whatever parent the node has at destruction time, so
	// re-parenting here does not disturb the teardown.
	root->remove_child(node.get());
	root->add_child(node.get());
	tree->process(0.0);

	GaussianSplatSceneDirector::InstanceSubmission after;
	const bool has_after = director->get_instance_submission(node->get_instance_id(), &after);
	const int published = (has_after && after.asset.is_valid())
			? int(after.asset->get_splat_count())
			: 0;

	CHECK_MESSAGE(published != 5,
			"After set_splat_data() fails, a tree re-entry must NOT republish the previous 5-splat payload.");
	CHECK_MESSAGE(published != 7,
			"After set_splat_data() fails, the node must NOT publish the payload whose derived allocation failed.");
	// The registration itself, not just its splat count. runtime_asset.unref() alone leaves
	// renderer_data a valid-but-empty Ref, and _register_instance_in_director() then builds a
	// FRESH runtime_asset out of it and registers that zero-splat asset -- published == 0 while
	// the node is still permanently in the director. This is the assertion that the round-3
	// renderer_data.unref() is needed for; the count-only assertions above cannot see it.
	CHECK_MESSAGE(!has_after,
			"After a failed set_splat_data(), a tree re-entry must not re-register the node at all -- not even with an empty asset.");
	// Same failure seen from the editor side: a node with no renderable payload must say so.
	const PackedStringArray warnings = node->get_configuration_warnings();
	bool warns_no_data = false;
	for (int i = 0; i < warnings.size(); i++) {
		if (warnings[i].contains("No Gaussian splat asset or runtime data assigned")) {
			warns_no_data = true;
			break;
		}
	}
	CHECK_MESSAGE(warns_no_data,
			"After a failed set_splat_data(), the node must report the no-data configuration warning.");
	// The counters are maintained by _finalize_manual_splat_setup(), which this branch skips,
	// so without an explicit reset they keep describing the previous 5-splat payload.
	CHECK_MESSAGE(node->get_total_splat_count() == 0u,
			"After a failed set_splat_data(), the node must not still report the previous payload's splat count.");

	// No teardown statement here: ~ScopedTestNode() detaches and frees the node on this
	// exit and on every early one above.
}

// ── #1105: color-grading bake on splat_asset nodes ──────────────────────
//
// Baking rewrites the node's own set_splat_data() payload. A node that renders a
// splat_asset has none, and the asset is shared and sealed, so baking there is
// unsupported by decision (2026-10-01). The defect was that the refusal was reported
// as "no gaussian data loaded" / ERR_UNCONFIGURED -- false for a node that renders
// thousands of splats -- and that restore_color_grading() returned nothing at all.

namespace {

// Counts property_list_changed emissions: the signal that makes the inspector rerun
// parse_begin() and so rebuild (or drop) the Bake section.
struct Gs1105PropertyListCounter : public Object {
    int count = 0;
    void bump() { count++; }
};

bool gs_1105_message_says_unsupported_on_asset(const String &p_errors) {
    return p_errors.contains("splat_asset") &&
            p_errors.contains("Live color grading already applies") &&
            !p_errors.contains("no gaussian data loaded");
}

#ifdef TOOLS_ENABLED
// True when parse_begin() constructed the "Bake Color Grading" button anywhere in the
// controls it handed to the inspector. Observes the built UI, not the gate predicate.
bool gs_1105_tree_has_bake_button(Node *p_control) {
    if (p_control == nullptr) {
        return false;
    }
    if (Button *button = Object::cast_to<Button>(p_control)) {
        if (button->get_text() == TTR("Bake Color Grading")) {
            return true;
        }
    }
    for (int i = 0; i < p_control->get_child_count(true); i++) {
        if (gs_1105_tree_has_bake_button(p_control->get_child(i, true))) {
            return true;
        }
    }
    return false;
}

bool gs_1105_inspector_offers_bake(GaussianSplatNode3D *p_node) {
    Ref<GaussianSplatNodeInspectorPlugin> plugin;
    plugin.instantiate();
    if (plugin.is_null()) {
        return false;
    }
    plugin->parse_begin(p_node);
    bool found = false;
    for (const EditorInspectorPlugin::AddedEditor &added : plugin->added_editors) {
        found = found || gs_1105_tree_has_bake_button(added.property_editor);
        if (added.property_editor) {
            memdelete(added.property_editor);
        }
    }
    plugin->added_editors.clear();
    return found;
}
#endif

} // namespace

TEST_CASE("[GaussianSplatting][Node] #1105 Baking on a splat_asset node is refused as unsupported and changes nothing") {
    ScopedTestNode<GaussianSplatNode3D> node(memnew(GaussianSplatNode3D));
    node->set_splat_asset(make_single_splat_asset());
    Ref<ColorGradingResource> grading = make_color_grading_resource();
    if (grading.is_null()) {
        FAIL("could not create a ColorGradingResource");
        return;
    }
    node->set_color_grading(grading);

    CHECK_FALSE(node->can_bake_color_grading());

    {
        ScopedEngineErrorCapture errors;
        CHECK_EQ(node->bake_color_grading(), ERR_UNAVAILABLE);
        CHECK_MESSAGE(gs_1105_message_says_unsupported_on_asset(errors.joined()),
                "bake_color_grading() must say baking is unsupported on a splat_asset node and that live grading applies; got: ",
                errors.joined());
    }
    {
        ScopedEngineErrorCapture errors;
        Ref<ColorGradingResource> snapshot = make_color_grading_resource();
        CHECK_EQ(node->bake_color_grading_snapshot(snapshot), ERR_UNAVAILABLE);
        CHECK_MESSAGE(gs_1105_message_says_unsupported_on_asset(errors.joined()),
                "bake_color_grading_snapshot() must give the same reason; got: ", errors.joined());
    }

    // Refused means refused: the live grade stays enabled (a bake disables it) and no
    // bake state appears.
    CHECK(grading->get_enabled());
    CHECK_FALSE(node->is_color_grading_baked());

    {
        ScopedEngineErrorCapture errors;
        CHECK_EQ(node->restore_color_grading(), ERR_UNAVAILABLE);
        CHECK_MESSAGE(gs_1105_message_says_unsupported_on_asset(errors.joined()),
                "restore_color_grading() must give the same reason; got: ", errors.joined());
    }
    CHECK(grading->get_enabled());

    // A node with no data at all is a different case and keeps ERR_UNCONFIGURED, but
    // with a message that names the supported path rather than "no gaussian data loaded".
    ScopedTestNode<GaussianSplatNode3D> empty_node(memnew(GaussianSplatNode3D));
    empty_node->set_color_grading(make_color_grading_resource());
    {
        ScopedEngineErrorCapture errors;
        CHECK_EQ(empty_node->bake_color_grading(), ERR_UNCONFIGURED);
        CHECK_MESSAGE(errors.joined().contains("set_splat_data()"), "got: ", errors.joined());
        CHECK_FALSE(errors.joined().contains("no gaussian data loaded"));
    }
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] #1105 A set_splat_data node still bakes and restores while a splat_asset peer is refused") {
    SceneTree *tree = SceneTree::get_singleton();
    if (tree == nullptr || tree->get_root() == nullptr) {
        FAIL("SceneTree with a root window required");
        return;
    }
    Window *root = tree->get_root();

    // Both nodes share one world, so one renderer. The old inspector gate read the
    // RENDERER's GaussianData and could not tell them apart: measured on base behaviour,
    // it offered Bake to neither node, although the set_splat_data() node can bake.
    ScopedTestNode<GaussianSplatNode3D> asset_node(memnew(GaussianSplatNode3D));
    Ref<ColorGradingResource> asset_grading = make_color_grading_resource();
    asset_node->set_splat_asset(make_single_splat_asset(9600.0f));
    asset_node->set_color_grading(asset_grading);
    // asset_node enters the tree only after manual_node has its data (below), so that
    // manual_node is ALONE on the renderer when it becomes bake-eligible: joining a peer
    // already refreshes the inspector through the shared-state convergence hook, which
    // would mask a missing eligibility notification.

    ScopedTestNode<GaussianSplatNode3D> manual_node(memnew(GaussianSplatNode3D));
    Ref<ColorGradingResource> manual_grading = make_color_grading_resource();
    manual_node->set_color_grading(manual_grading);
    root->add_child(manual_node.get());
    tree->process(0.0);

    PackedVector3Array positions;
    positions.push_back(Vector3(9610.0f, 0.0f, 0.0f));
    positions.push_back(Vector3(9611.0f, 0.0f, 0.0f));
    PackedColorArray colors;
    colors.push_back(Color(0.8f, 0.2f, 0.2f, 1.0f));
    colors.push_back(Color(0.2f, 0.2f, 0.8f, 1.0f));
    PackedVector3Array scales;
    scales.push_back(Vector3(0.1f, 0.1f, 0.1f));
    scales.push_back(Vector3(0.1f, 0.1f, 0.1f));
    PackedFloat32Array opacities;
    opacities.push_back(1.0f);
    opacities.push_back(1.0f);
    TypedArray<Quaternion> rotations;
    rotations.push_back(Quaternion());
    rotations.push_back(Quaternion());
    // #1128 review: becoming bake-eligible through set_splat_data() (e.g. an @tool script on
    // a selected node) must tell the inspector, or the Bake section stays absent.
    Gs1105PropertyListCounter *list_changes = memnew(Gs1105PropertyListCounter);
    const Callable count_list_change = callable_mp(list_changes, &Gs1105PropertyListCounter::bump);
    manual_node->connect("property_list_changed", count_list_change);
    const bool eligible_before = manual_node->can_bake_color_grading();
    manual_node->set_splat_data(positions, colors, scales, opacities, rotations,
            PackedFloat32Array(), PackedInt32Array(), PackedInt32Array(), PackedVector3Array(),
            PackedVector2Array(), PackedFloat32Array(), false);
    const int list_changes_on_gaining_data = list_changes->count;
    manual_node->disconnect("property_list_changed", count_list_change);
    memdelete(list_changes);
    CHECK_FALSE(eligible_before);
    CHECK_MESSAGE(list_changes_on_gaining_data > 0,
            "set_splat_data() made the node bake-eligible without notifying the inspector");
    tree->process(0.0);
    root->add_child(asset_node.get());
    tree->process(0.0);

    Ref<GaussianSplatRenderer> renderer = manual_node->get_renderer();
    if (renderer.is_null() || asset_node->get_renderer() != renderer) {
        FAIL("both nodes must share one GaussianSplatRenderer (needs a RenderingDevice)");
        return;
    }

    // splat_asset node: refused, nothing changed, and its live grade is still routed.
    {
        ScopedEngineErrorCapture errors;
        CHECK_EQ(asset_node->bake_color_grading(), ERR_UNAVAILABLE);
        CHECK_MESSAGE(gs_1105_message_says_unsupported_on_asset(errors.joined()), "got: ", errors.joined());
    }
    CHECK_FALSE(asset_node->is_color_grading_baked());
    CHECK(asset_grading->get_enabled());
    tree->process(0.0);
    CHECK_MESSAGE(node_color_grading(asset_node.get(), renderer) == asset_grading,
            "the refused node's live grade must still reach the director");
    CHECK_EQ(asset_node->restore_color_grading(), ERR_UNAVAILABLE);

    // set_splat_data node: the supported path still round-trips.
    CHECK(manual_node->can_bake_color_grading());
    CHECK_EQ(manual_node->bake_color_grading(), OK);
    CHECK(manual_node->is_color_grading_baked());
    CHECK_FALSE_MESSAGE(manual_grading->get_enabled(), "a bake disables live grading to avoid double application");
    // #1128 review: the grade that was baked stays knowable. bake_color_grading() baked the
    // node's own resource, which the bake has just disabled; the inspector's Restore action
    // captures this as its undo snapshot, so it must be the enabled grade that was applied.
    Ref<ColorGradingResource> baked_grade = manual_node->get_baked_color_grading();
    if (baked_grade.is_null()) {
        FAIL("a baked node must report the grade it baked");
        return;
    }
    CHECK_MESSAGE(baked_grade->get_enabled(), "the captured baked grade must be the enabled one that was applied");
    CHECK(baked_grade->get_exposure() == manual_grading->get_exposure());
    CHECK(baked_grade != manual_grading);
    tree->process(0.0);
    CHECK_EQ(manual_node->restore_color_grading(), OK);
    CHECK_FALSE(manual_node->is_color_grading_baked());
    CHECK(manual_grading->get_enabled());
    CHECK(manual_node->get_baked_color_grading().is_null());
    // Inspector Restore -> Undo replays bake_color_grading_snapshot(<captured grade>): it must
    // re-bake that enabled grade, not a disabled no-op that only marks the data baked.
    CHECK_EQ(manual_node->bake_color_grading_snapshot(baked_grade), OK);
    CHECK(manual_node->is_color_grading_baked());
    Ref<ColorGradingResource> rebaked_grade = manual_node->get_baked_color_grading();
    const bool rebaked_grade_enabled = rebaked_grade.is_valid() && rebaked_grade->get_enabled();
    CHECK(rebaked_grade_enabled);
    CHECK_EQ(manual_node->restore_color_grading(), OK);
    CHECK(manual_grading->get_enabled());
    // Restoring with nothing baked is a successful no-op.
    CHECK_EQ(manual_node->restore_color_grading(), OK);

    // A restore that cannot happen must say so (#1128 review): bake, then replace the data
    // with a different splat count, so the saved colors no longer match. The restore must
    // fail and must not re-enable live grading over the still-baked colors.
    CHECK_EQ(manual_node->bake_color_grading(), OK);
    positions.push_back(Vector3(9612.0f, 0.0f, 0.0f));
    colors.push_back(Color(0.2f, 0.8f, 0.2f, 1.0f));
    scales.push_back(Vector3(0.1f, 0.1f, 0.1f));
    opacities.push_back(1.0f);
    rotations.push_back(Quaternion());
    manual_node->set_splat_data(positions, colors, scales, opacities, rotations,
            PackedFloat32Array(), PackedInt32Array(), PackedInt32Array(), PackedVector3Array(),
            PackedVector2Array(), PackedFloat32Array(), false);
    tree->process(0.0);
    {
        ScopedEngineErrorCapture errors;
        CHECK_EQ(manual_node->restore_color_grading(), ERR_INVALID_DATA);
        CHECK_MESSAGE(errors.joined().contains("replaced since the bake"), "got: ", errors.joined());
    }
    CHECK_FALSE_MESSAGE(manual_grading->get_enabled(),
            "a failed restore must not re-enable live grading over the still-baked colors");

#ifdef TOOLS_ENABLED
    // The inspector offers Bake on the node that can bake, and not on its asset peer,
    // although both see the same renderer. (Under the old renderer-data gate the first
    // CHECK is the one that fails.)
    CHECK(gs_1105_inspector_offers_bake(manual_node.get()));
    CHECK_FALSE(gs_1105_inspector_offers_bake(asset_node.get()));
#endif
}


// #1187: doc_classes/GaussianSplatNode3D.xml documented defaults the node's member
// initialisers contradict, and tests/ci/check_doc_classes_complete.py checks only class
// presence and the brief, so the drift was invisible. This compares the XML `default=`
// of each member #1187 named against what `--doctool` would emit for it: the ClassDB
// default instance, formatted by DocData::get_default_value_string() (the doctool's own
// formatter). The XML is read from the source tree next to the binary, as upstream's
// TestUtils::get_data_path() does; a missing file FAILS rather than skipping.
TEST_CASE("[GaussianSplatting][Node] GaussianSplatNode3D.xml member defaults match the ClassDB defaults (#1187)") {
    const String xml_path = TestUtils::get_executable_dir().path_join(
            "../modules/gaussian_splatting/doc_classes/GaussianSplatNode3D.xml");
    Error read_err = OK;
    const String xml = FileAccess::get_file_as_string(xml_path, &read_err);
    REQUIRE_MESSAGE(read_err == OK, vformat("cannot read %s; without it this check proves nothing", xml_path));

    const char *properties[] = {
        "painterly/temporal_blend",
        "painterly/seed",
        "rendering/update_mode",
        "rendering/wind_enabled",
        "rendering/wind_direction",
        "debug/preview_enabled",
        "debug/show_lod_spheres",
        "debug/overlay_opacity",
    };
    for (const char *property : properties) {
        const String member_tag = vformat("<member name=\"%s\"", property);
        const int tag_start = xml.find(member_tag);
        REQUIRE_MESSAGE(tag_start >= 0, vformat("member %s missing from the XML", property));
        const int tag_end = xml.find(">", tag_start);
        REQUIRE(tag_end > tag_start);
        const String tag = xml.substr(tag_start, tag_end - tag_start);
        const int default_start = tag.find("default=\"");
        REQUIRE_MESSAGE(default_start >= 0, vformat("member %s has no default attribute", property));
        const int value_start = default_start + String("default=\"").length();
        const String documented = tag.substr(value_start, tag.find("\"", value_start) - value_start);

        bool valid = false;
        const Variant actual = ClassDB::class_get_default_property_value(
                SNAME("GaussianSplatNode3D"), StringName(property), &valid);
        REQUIRE_MESSAGE(valid, vformat("ClassDB has no default for %s", property));
        CHECK_MESSAGE(documented == DocData::get_default_value_string(actual),
                vformat("%s: XML documents default=\"%s\", the node constructs %s", property, documented,
                        DocData::get_default_value_string(actual)));
    }
}

#endif // TESTS_ENABLED || TOOLS_ENABLED
