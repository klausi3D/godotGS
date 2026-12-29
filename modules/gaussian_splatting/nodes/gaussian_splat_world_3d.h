#ifndef GAUSSIAN_SPLAT_WORLD_3D_H
#define GAUSSIAN_SPLAT_WORLD_3D_H

#include "gaussian_splat_drawn_pose.h"
#include "scene/3d/node_3d.h"
#include "../resources/color_grading_resource.h"
#include "../resources/gaussian_splat_region_override.h"
#include "core/math/aabb.h"

#include "../core/gaussian_splat_world.h"
#include "../core/gs_low_pass_compensation.h"
#include "../lod/hlod_resident_auto_tree.h"
#include "../lod/hlod_world_preparation.h"
#include "../lod/hlod_world_route_check.h"
#include "gaussian_splat_render_instance.h"

// #862: the coalescing latch below is armed from whichever thread emitted
// `changed` and cleared from the main thread, so it must be atomic.
#include <atomic>

class GaussianSplatRenderer;

class GaussianSplatWorld3D : public Node3D {
    GDCLASS(GaussianSplatWorld3D, Node3D);
    Ref<GSRegionOverrideState> region_overrides;
    void _sync_region_overrides();
    bool _write_region_field(const StringName &p_region, const StringName &p_field, const Variant &p_value);
    Variant _read_whole_field(const StringName &p_field) const;
    void _regions_may_have_changed(); // Another world, or its metadata: the names decide which regions/ properties exist.

public:
    enum WindMode { WIND_MODE_AUTO, WIND_MODE_ON, WIND_MODE_OFF };
    // What is drawn of the committed edits of a world in memory (lod/hlod_runtime_edit_state.h).
    enum EditStatus {
        EDIT_STATUS_NOT_TRACKED, // no world in memory that this node draws on the HLOD route
        EDIT_STATUS_SHOWN,
        EDIT_STATUS_UPDATING, // a worker bakes the new tree, or the renderer does not have it yet
        EDIT_STATUS_FAILED, // one of the two was refused; the next edit, bake or apply_world() tries again
        EDIT_STATUS_NEEDS_BAKE, // the world has a tree of its own: GaussianSplatWorld.bake_hlod()
    };

private:
    Ref<GaussianSplatWorld> world;
    Ref<GaussianSplatRenderer> renderer;
    RID renderer_scenario; // Whose renderer it is: one per World3D.

    RID render_instance;
    real_t deformation_visibility_margin = -1.0;
    real_t deformation_scene_visibility_margin = 0.0; // The same in world units, as the storage slot has it.
    RID gaussian_base;
    GaussianSplatSlotShadow slot_shadow;

    // Scenario RID cached at the moment we first resolve a valid World3D
    // (in _ensure_renderer / _apply_world_internal). NOTIFICATION_PREDELETE
    // can run after the node has left its world ancestor, at which point
    // Node3D::get_world_3d() returns null; without this cache the director
    // entry for world-submission-only scenes would leak because PREDELETE
    // could not resolve the scenario. Mirrors GaussianSplatNode3D's
    // last_known_scenario pattern -- see PR 4 of #352.
    RID last_known_scenario;

    bool auto_apply_on_ready = true;
    bool cast_shadow = false;
    uint32_t pick_layer = 1u;
    // AUTO inherits project wind only for splats with baked semantics; legacy worlds opt in with ON.
    WindMode wind_mode = WIND_MODE_AUTO;
    float wind_intensity = 1.0f;
    bool effectors_enabled = false;
    bool bounds_dirty = true;
    bool warned_non_identity_transform = false;
    // One-route PR-8. hlod_world_placed: the last submission took the HLOD route (a snapshot), which places the world by
    // this node's transform; a move then updates only the world's row. submitted_transform_supported: that submission's
    // transform was rigid with a positive uniform scale; a move that changes it resubmits. Main thread.
    bool hlod_world_placed = false;
    bool submitted_transform_supported = true;
    // The last submission's transform was one the route cannot place, and that was warned about. Main thread.
    bool hlod_transform_warned = false;
    bool configuration_transform_supported = true; // what the configuration warnings last showed
    // Refused, because another world is drawn in this World3D; the director calls _on_world_slot_free() when it is our turn.
    bool waiting_for_world_slot = false;
    bool warned_waiting_for_world_slot = false; // Since it was drawn last.
    GaussianSplatDrawnPose drawn_pose; // Read it through _get_drawn_transform().

    // Sticky "this node has a live, successfully-registered world submission"
    // flag. Set true when _register_shared_renderer() successfully submits to
    // the director; cleared only by clear_world() (explicit user intent to
    // deactivate). NOTIFICATION_EXIT_TREE deliberately does NOT clear this --
    // it tears down the *live* director/RS state (see _notification's
    // EXIT_TREE case) but does not change what the node was configured to
    // show. NOTIFICATION_ENTER_TREE consults this flag to distinguish a
    // node's first-ever entry (gated by auto_apply_on_ready, as before) from
    // a re-entry after reparenting (exit+enter), where the prior submission
    // must be restored unconditionally -- see issue #517.
    bool was_world_submission_active = false;
    // The last reason the automatic HLOD route was not taken that this node warned about (one warning per cause).
    String hlod_auto_route_warned_reason;
    // The last route problem (lod/hlod_world_route_check.h) warned about at submission. Main thread.
    gs_hlod_world_route_check::Problem hlod_route_problem_warned = gs_hlod_world_route_check::Problem::NONE;
    // One-route PR-6 (OD-1, lod/hlod_resident_auto_tree.h): the in-core HLOD tree of a resident world without a tree.
    // hlod_auto_tree_world is the private candidate this node submits instead of `world` (null when none is in use);
    // hlod_auto_tree_key is the source it was built from or refused for, and hlod_auto_tree_refusal that refusal (NONE
    // while the candidate is in use). A refusal is kept for its source, so a resubmission neither bakes nor counts again;
    // apply_world() clears it. hlod_auto_tree_warned: the last refusal key warned about. Main thread.
    Ref<GaussianSplatWorld> hlod_auto_tree_world;
    gs_hlod_resident_auto_tree::SourceKey hlod_auto_tree_key;
    gs_hlod_resident_auto_tree::Refusal hlod_auto_tree_refusal = gs_hlod_resident_auto_tree::Refusal::NONE;
    String hlod_auto_tree_warned;
    // Edits of the splats of the shown world (lod/hlod_runtime_edit_state.h). hlod_rebuild bakes a new automatic tree on a
    // worker while the old candidate is drawn; hlod_rebuild_snapshot is its result for the next submission; hlod_rebuild_refused
    // is the edited state whose bake was refused, so that it is not tried again before the next edit or apply_world().
    // hlod_submitted_snapshot is what the last submission drew; a world with a baked tree submits it again after an edit, and
    // while such a world is off the HLOD route, hlod_edited_snapshot keeps it for the way back, edited or not. Main thread.
    gs_hlod_resident_auto_tree::BackgroundBuild hlod_rebuild;
    Ref<GaussianSplatHlodRuntimeData> hlod_rebuild_snapshot;
    gs_hlod_resident_auto_tree::SourceKey hlod_rebuild_refused;
    // The state whose submission was refused last, and the frames since. After ERR_BUSY the director asks this node again before the
    // second frame. If it did not, nobody tries again by itself, and get_edit_status() says FAILED.
    static constexpr int SUBMISSION_RETRY_FRAMES = 2;
    gs_hlod_resident_auto_tree::SourceKey hlod_submission_refused;
    String hlod_submission_refused_reason;
    int hlod_submission_refused_frames = 0;
    Ref<GaussianSplatHlodRuntimeData> hlod_submitted_snapshot;
    // #1933: what is to replace the drawn world, while a worker prepares it and the renderer uploads it: another world assigned to
    // this node, or the new tree of the drawn one after an edit. Until it is shown, `world` and all that follows from it stay the
    // drawn world's. Whatever needs a new submission meanwhile takes it over at once (_take_over_next_world()). Main thread.
    struct NextWorld {
        bool active = false;
        Ref<GaussianSplatWorld> world; // Null after an edit.
        Dictionary metadata; // The world's, read before the worker locks it.
        gs_hlod_resident_auto_tree::Build edit;
        gs_hlod_world_preparation::Preparation::Result prepared;
        bool started = false; // Its preparation. The one of a world that was replaced before it was ready may still run.
        bool uploading = false;
        bool at_once = false; // Hidden meanwhile: no upload beside a world that nobody sees.
        // Of the world that is still drawn, for the way back to it.
        bool drawn_changed = false; // Its resource emitted `changed`, and that was not submitted.
        bool drawn_kept = false; // Its snapshot's keep_until_replaced, before this world was assigned.
        int handoff_retries = 0;
    };
    NextWorld next_world;
    // The renderer refused to exchange the paged world it draws for `world`, and draws the old one. Before the next frame the new one
    // is prepared again. After HANDOFF_RETRIES times it is submitted like one that nobody prepared, which can leave a short gap.
    static constexpr int HANDOFF_RETRIES = 3;
    struct HandoffRetry {
        bool refused = false;
        int retries = 0;
        Ref<GaussianSplatWorld> drawn;
        bool drawn_changed = false; // As in NextWorld.
        bool drawn_kept = false;
    };
    HandoffRetry handoff_retry;
    gs_hlod_world_preparation::Preparation world_preparation;
    gs_hlod_world_preparation::Disposal world_disposal;
    Ref<GaussianSplatHlodRuntimeData> hlod_next_snapshot; // Of a world with its own tree, for the submission that shows it.
    bool renderer_has_next_world = false;
    Ref<GaussianSplatHlodRuntimeData> hlod_edited_snapshot;
    uint64_t hlod_outdated_since_usec = 0;
    bool hlod_uncommitted_counted = false;
    bool hlod_outdated_counted = false;
    bool hlod_uncommitted_warned = false;
    int hlod_edit_status = 0; // EditStatus, as the signal said it last
    gs_low_pass::WorldAnswer low_pass_world_answer; // Main thread.

    // #862 coalescing latch. True from the moment a `changed` emission from the
    // assigned GaussianSplatWorld has queued a deferred resubmit until that
    // resubmit runs. Further emissions in the same frame fold into the pending
    // run instead of queueing another one -- a single user-visible content write
    // emits `changed` more than once (see _on_world_resource_changed()), and
    // re-running the registration per emission would turn one property write into
    // several render-thread round trips. It is also the re-entrancy guard: a
    // `changed` emitted from inside the flush cannot nest a second registration.
    //
    // ATOMIC, not a plain bool, because the two accesses are not on the same
    // thread. Resource::emit_changed() (core/io/resource.cpp:44-51) routes to
    // ResourceLoader::resource_changed_emit() when a threaded load is running on a
    // worker thread, and that calls the connected callable SYNCHRONOUSLY on the
    // loader thread (core/io/resource_loader.cpp:965-974). So the arm can happen
    // off the main thread while the disarm always happens on it. A plain
    // read-then-write would be an unsynchronized read-modify-write on a shared
    // object; the arm below uses exchange() so two concurrent emissions still
    // queue exactly one flush.
    std::atomic<bool> world_resource_resubmit_pending{ false };

#ifdef TESTS_ENABLED
    // Test-only witness for the coalescing contract above, compiled out of every
    // build without TESTS_ENABLED (release templates included -- #725 shipped test
    // hooks in a release build once). Counts RESUBMITS, not flushes: it is
    // incremented past the already-registered guard, so a flush on a node that
    // holds no submission leaves it alone and a test may read it as "this node
    // resubmitted N times". How many `changed` emissions a resource write produced
    // and how many resubmits they collapsed into is otherwise unobservable from
    // outside the node, so a test asserting "one write, one resubmit" would have
    // nothing to assert and the latch could be deleted with every test still green.
    uint64_t world_resource_resubmit_run_count = 0;
#endif

    AABB local_aabb;
    AABB world_aabb;
    // Main-thread diagnostics from the most recent island manifest query or placement.
    PackedStringArray island_errors;

    // Renderer parity settings (matches the core controls on GaussianSplatNode3D).
    bool lod_enabled = true;
    float lod_bias = 1.0f;
    float hlod_tau_px = 0.0f;
    float max_render_distance = 0.0f; // 0: no limit (#1815 review: an untouched open world is not cut)
    int max_splat_count = 1000000;
    bool use_frustum_culling = true;
    bool async_upload_enabled = true;
    float opacity = 1.0f;
    Ref<ColorGradingResource> color_grading;
    void _on_color_grading_changed();

    void _ensure_renderer();
    Dictionary _build_desired_renderer_overrides() const;
    // Returns true when this node held a live director submission and the
    // re-registration was therefore run. It does NOT report whether the director
    // accepted the resubmission -- _register_shared_renderer() can still lose
    // scenario arbitration -- only whether the "already registered" precondition
    // held. Callers that must not act on an unregistered node key off this.
    bool _resubmit_world_submission_if_registered();
    void _settings_changed(); // For every setter whose value needs no new submission.
    // What the last submission asked the memory budget to admit, also when it was refused. A setting submits the world again only
    // when these changed (a tier preset lowers max_splats): so a new preset is asked for once, and a refused value not again.
    bool asked_lod_enabled = true;
    int64_t asked_max_splats = 0;
    void _apply_world_internal();
    static Ref<GaussianSplatWorld> _create_transformed_world_bind(const Ref<GaussianSplatWorld> &p_world, const Transform3D &p_transform, const String &p_path) {
        return create_transformed_world(p_world, p_transform, p_path);
    }
    // #862: keeps the assigned GaussianSplatWorld's `changed` signal connected for
    // exactly as long as it is the assigned resource. A null Ref is a no-op, and
    // both directions are idempotent for every call made on the main thread --
    // which is every call this class makes in practice, because a
    // GaussianSplatWorld3D is constructed by scene instantiation.
    //
    // NOT idempotent across a threaded load: Resource::connect_changed() called on
    // a loader thread only queues the connection into the ThreadLoadTask
    // (core/io/resource_loader.cpp:933-949) and a later disconnect_changed() from
    // the MAIN thread takes the ordinary path, finds nothing connected, and leaves
    // the queued entry to be honoured when the load completes at :894. See #1005.
    void _set_world_resource_changed_connection(const Ref<GaussianSplatWorld> &p_world, bool p_connect);
    void _on_world_resource_changed();
    void _queue_world_resource_resubmit();
    void _flush_world_resource_resubmit();
    void _register_shared_renderer();
    // One-route PR-6: whether this submission is case C2b with nothing else keeping it off the HLOD route; and the world
    // to submit for it (the candidate, or `world` with r_refusal set). _route_world() is the world the last submission used.
    bool _hlod_auto_tree_wanted(bool p_rigid_transform) const;
    Ref<GaussianSplatWorld> _resolve_hlod_auto_tree(gs_hlod_resident_auto_tree::Refusal &r_refusal);
    void _refuse_hlod_auto_tree(gs_hlod_resident_auto_tree::Refusal p_refusal, const String &p_detail);
    void _check_hlod_auto_tree_source();
    void _take_hlod_rebuild();
    void _forget_hlod_auto_tree();
    void _update_hlod_edit_state();
    void _set_hlod_submitted_snapshot(const Ref<GaussianSplatHlodRuntimeData> &p_snapshot);
    bool _prepare_next_world(const Ref<GaussianSplatWorld> &p_world); // False: not possible now, or nothing is drawn yet.
    bool _prepare_edited_world(const gs_hlod_resident_auto_tree::Build &p_edit);
    bool _can_prepare() const;
    void _advance_next_world();
    void _show_next_world();
    void _retry_refused_handoff();
    bool _take_over_next_world(); // `world` and its tree become the next one's, without a submission. False: there is none.
    void _drop_next_world();
    void _withdraw_next_world(); // From the renderer.
    Dictionary _assigned_metadata() const { return next_world.world.is_valid() ? next_world.metadata : (world.is_valid() ? world->get_metadata() : Dictionary()); }
    void _assign_world(const Ref<GaussianSplatWorld> &p_world);
    void _accept_hlod_rebuild(const gs_hlod_resident_auto_tree::Build &p_build);
    EditStatus _get_drawn_edit_status() const;
    void _set_world_now(const Ref<GaussianSplatWorld> &p_world);
    void _on_frame_pre_draw();
    void _on_world_slot_free();
    void _on_world_slot_lost();
    void _warn_waiting_for_world_slot();
    Ref<GaussianSplatWorld> _route_world() const { return hlod_auto_tree_world.is_valid() ? hlod_auto_tree_world : world; }
    void _unregister_shared_renderer();
    void _update_bounds();
    void _update_render_instance();
    void _update_deformation_visibility_margin();
    void _on_global_transform_changed();
    Transform3D _get_drawn_transform() const;
    void _push_drawn_transform(const Transform3D &p_transform);
    Transform3D _render_instance_transform() const;
    void _refresh_render_instance_placement();
    void _ensure_gaussian_base();
    void _release_gaussian_base();
    void _sync_gaussian_storage();
    void _set_instance_base(const RID &p_base);

protected:
    virtual void fti_update_servers_xform() override;
    static void _bind_methods();
    bool _set(const StringName &p_name, const Variant &p_value);
    bool _get(const StringName &p_name, Variant &r_ret) const;
    void _get_property_list(List<PropertyInfo> *p_list) const;
    bool _property_can_revert(const StringName &p_name) const;
    bool _property_get_revert(const StringName &p_name, Variant &r_property) const;
    void _notification(int p_what);

public:
    // PR-11a-3c3 (plan section 2.3): the route budget's refusal of this world (hlod_world_over_budget_class:<class>), with
    // what to change. Empty when the world was admitted.
    PackedStringArray get_configuration_warnings() const override;
private:
    String admission_warning_reason; // The admission reason the configuration warnings last showed (review K-M2).
public:
    // Out of line: the Ref<GaussianSplatRenderer> member needs the complete type.
    GaussianSplatWorld3D();
    ~GaussianSplatWorld3D();

    void set_world(const Ref<GaussianSplatWorld> &p_world);
    Ref<GaussianSplatWorld> get_world() const { return next_world.world.is_valid() ? next_world.world : world; }
    // The world has splats, and only this scene refers to it. A scene file cannot store them (#1795). The object metadata
    // `_skip_save_`, with which the engine's savers leave a resource out, says that this is meant: a script builds it again.
    bool has_world_without_file() const {
        const Ref<GaussianSplatWorld> assigned = get_world();
        return assigned.is_valid() && assigned->is_built_in() && assigned->get_splat_count() > 0 && !bool(assigned->get_meta(SNAME("_skip_save_"), false));
    }

    void set_auto_apply_on_ready(bool p_enabled);
    bool is_auto_apply_on_ready() const { return auto_apply_on_ready; }

    void set_cast_shadow(bool p_enabled);
    bool is_cast_shadow() const { return cast_shadow; }
    // Read live by GaussianSplatSceneDirector::intersect_ray(); no effect on rendering.
    void set_pick_layer(uint32_t p_layer) { pick_layer = p_layer; }
    uint32_t get_pick_layer() const { return pick_layer; }

    void set_wind_mode(WindMode p_mode);
    WindMode get_wind_mode() const { return wind_mode; }
    void set_wind_intensity(float p_intensity);
    float get_wind_intensity() const { return wind_intensity; }
    void set_effectors_enabled(bool p_enabled);
    bool is_effectors_enabled() const { return effectors_enabled; }

    void set_lod_enabled(bool p_enabled);
    bool is_lod_enabled() const { return lod_enabled; }

    void set_hlod_tau_px(float p_tau);
    float get_hlod_tau_px() const { return hlod_tau_px; }
    void set_lod_bias(float p_bias);
    float get_lod_bias() const { return lod_bias; }

    void set_max_render_distance(float p_distance);
    float get_max_render_distance() const { return max_render_distance; }

    void set_max_splat_count(int p_count);
    int get_max_splat_count() const { return max_splat_count; }

    void set_use_frustum_culling(bool p_enabled);
    bool is_frustum_culling_enabled() const { return use_frustum_culling; }

    void set_async_upload_enabled(bool p_enabled);
    bool is_async_upload_enabled() const { return async_upload_enabled; }

    int get_region_id(const StringName &p_name) const;
    PackedStringArray get_region_names() const;
    void set_region_override(int p_region, const Ref<GaussianSplatRegionOverride> &p_override);
    void clear_region_override(int p_region);
    void clear_all_region_overrides();
    // The same values as single properties. Named regions follow as regions/<name>/<field> through _set()/_get().
    void set_tint_color(const Color &p_color);
    Color get_tint_color() const;
    void set_tint_strength(float p_strength);
    float get_tint_strength() const;
    Color get_emissive() const;
    void set_tint(const Color &p_color, float p_strength);
    void set_emissive(const Color &p_color);
    void set_hidden(bool p_hidden);

    void set_opacity(float p_opacity);
    float get_opacity() const { return opacity; }
    void set_color_grading(const Ref<ColorGradingResource> &p_grading);
    Ref<ColorGradingResource> get_color_grading() const { return color_grading; }

    void apply_world();
    void clear_world();
    EditStatus get_edit_status() const; // What is drawn right now, also before the next frame looked at the edit.

    // Deletion plan v2 step 2.4 (core/gs_world_transform_bake.h). create_transformed_world(): a new world with p_transform
    // applied to every splat; with p_path saved there as a V4 package and loaded from it. Null, with an error message, when
    // refused. bake_transform(): the same with this node's global transform; the node takes the new world and the identity
    // transform, and its children stay where they are.
    static Ref<GaussianSplatWorld> create_transformed_world(const Ref<GaussianSplatWorld> &p_world, const Transform3D &p_transform, const String &p_path = String(),
            bool p_load = true); // false: return the world in memory, the saved file is not loaded (the editor imports it first)
    Error bake_transform(const String &p_path = String());

    Array create_island_nodes(Node *p_parent = nullptr);
    PackedStringArray get_island_names();
    PackedStringArray get_island_errors() const { return island_errors; }

    Ref<GaussianSplatRenderer> get_renderer() const;

#ifdef TESTS_ENABLED
    // See world_resource_resubmit_run_count above. Test-only.
    Ref<GSRegionOverrideState> test_region_overrides() const { return region_overrides; }
    uint64_t get_world_resource_resubmit_run_count_for_testing() const {
        return world_resource_resubmit_run_count;
    }
    // One-route PR-6: the private auto-tree candidate in use (null when none). Test-only.
    Ref<GaussianSplatWorld> get_hlod_auto_tree_world_for_testing() const { return hlod_auto_tree_world; }
    // The per-frame source check (frame_pre_draw), callable without a RenderingServer draw. Test-only.
    void check_hlod_auto_tree_source_for_testing() { _check_hlod_auto_tree_source(); }
    // The same with the counters of edited worlds. Test-only.
    void check_hlod_edits_for_testing() { _check_hlod_auto_tree_source(); _update_hlod_edit_state(); }
    void wait_for_hlod_rebuild_for_testing() const { hlod_rebuild.wait(); }
    bool is_hlod_rebuild_running_for_testing() const { return hlod_rebuild.is_running(); }
    Ref<GaussianSplatHlodRuntimeData> get_hlod_rebuild_snapshot_for_testing() const { return hlod_rebuild_snapshot; }
    bool has_uncommitted_edits_for_testing() const { return hlod_uncommitted_counted; }
    bool is_hlod_outdated_for_testing() const { return hlod_outdated_counted; }
    // Whether a submitted payload publishes p_source: p_source itself, or the payload of this node's auto-tree candidate
    // baked from p_source at its current content revision (one-route PR-6). Exact source identity either way. Test-only.
    bool submitted_payload_is_for_testing(const Ref<GaussianData> &p_submitted, const Ref<GaussianData> &p_source) const {
        if (p_source.is_null()) {
            return p_submitted.is_null();
        }
        if (p_submitted == p_source) {
            return hlod_auto_tree_world.is_null();
        }
        return hlod_auto_tree_world.is_valid() && p_submitted.is_valid() && p_submitted == hlod_auto_tree_world->get_gaussian_data() &&
                hlod_auto_tree_key.data == p_source->get_instance_id() && hlod_auto_tree_key.revision == p_source->get_content_revision();
    }
#endif
};

VARIANT_ENUM_CAST(GaussianSplatWorld3D::WindMode);
VARIANT_ENUM_CAST(GaussianSplatWorld3D::EditStatus);

#endif // GAUSSIAN_SPLAT_WORLD_3D_H
