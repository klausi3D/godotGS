#ifndef GAUSSIAN_SPLAT_SCENE_DIRECTOR_H
#define GAUSSIAN_SPLAT_SCENE_DIRECTOR_H

#include "../resources/gaussian_splat_region_override.h"
#include "core/object/object.h"
#include "core/object/object_id.h"
#include "core/os/mutex.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "core/templates/local_vector.h"
#include "core/templates/vector.h"
#include "core/math/transform_3d.h"
#include "core/math/aabb.h"
#include "core/variant/variant.h"
#include "scene/resources/3d/world_3d.h"

#include "gaussian_data.h"
#include "gaussian_splat_asset.h"
#include "gaussian_splat_hlod_runtime_data.h"
#include "gaussian_splat_world_frame.h"
#include "gs_project_settings.h"
#include "streaming_chunk_payload_source.h"
#include "thread_owned_mutex.h"
#include "../lod/lod_config.h"
#include "../interfaces/gpu_culler.h"
#include "../renderer/gaussian_gpu_layout.h"

class ColorGradingResource;
class GaussianSplatRayIndexCache;
class GaussianSplatRayWorldCache;
class GaussianSplatRayQueryParameters3D;
class GaussianSplatRayQueryResult3D;
class GaussianSplatRenderer;
class Node;
class Node3D;
class RenderingDevice;
struct GaussianSplatWorldSubmissionContract;
struct GaussianSplatWorldSubmissionRuntimeStateSnapshot;
struct InstanceAssetRegistration;

class GaussianSplatSceneDirector : public Object {
    GDCLASS(GaussianSplatSceneDirector, Object);

public:
    enum InstanceWindMode : uint32_t {
        INSTANCE_WIND_INHERIT = 0u,
        INSTANCE_WIND_FORCE_DISABLED = 1u,
        INSTANCE_WIND_FORCE_ENABLED = 2u,
        INSTANCE_WIND_SEMANTIC_INHERIT = 3u,
    };

    enum SubmissionResidencyHint : int32_t {
        SUBMISSION_RESIDENCY_HINT_RESIDENT = 0,
        SUBMISSION_RESIDENCY_HINT_STREAMING = 1,
    };

    struct InstanceSubmission {
        ObjectID node_id;
        RID scenario;
        Ref<GaussianSplatRenderer> renderer;
        Ref<GaussianSplatAsset> asset;
        Transform3D transform;
        float opacity = 1.0f;
        float lod_bias = 0.0f;
        float wind_intensity = 1.0f;
        uint32_t wind_mode = INSTANCE_WIND_INHERIT;
        Vector3 wind_direction = Vector3();
        float wind_frequency = 1.0f;
        float effect_position_scale = 1.0f;
        float effect_opacity_scale = 1.0f;
        uint32_t flags = 0;
        uint32_t last_lod = 0;
        bool casts_shadow = false;
        bool visible = true;
        bool has_desired_residency_hint = false;
        int32_t desired_residency_hint = SUBMISSION_RESIDENCY_HINT_RESIDENT;
        Ref<ColorGradingResource> color_grading;
    };

    struct WorldSubmission {
        Ref<GSRegionOverrideState> region_overrides;
        Ref<GaussianSplatHlodRuntimeData> hlod_snapshot;
        String hlod_reason;
        float hlod_tau_px = 0.0f;
        uint64_t hlod_world_key = 0;
        ObjectID owner_id;
        RID scenario;
        Ref<GaussianData> gaussian_data;
        Ref<ChunkPayloadSource> payload_source;
        Vector<StaticChunk> static_chunks;
        AABB bounds;
        Dictionary metadata;
        bool has_desired_residency_hint = false;
        int32_t desired_residency_hint = SUBMISSION_RESIDENCY_HINT_RESIDENT;
        Dictionary desired_renderer_overrides;
        // The world's own cast_shadow (GaussianSplatWorld3D). Godot gives the shared renderer a shadow pass when ANY of its
        // Gaussian instances casts, so the HLOD shadow casters read the world's flag here (row 0) instead of assuming it.
        bool casts_shadow = true;
        // #1719: the world node is visible in the tree (Node3D::is_visible_in_tree). The world's render instance alone cannot
        // hide it: the shared renderer still draws when any of its node instances is visible, so the HLOD route reads the
        // world's own flag here (row 0) and draws, and casts, no world record while it is false. Updated in place by
        // set_world_submission_visible(): no resubmission, no bundle rebuild.
        bool visible = true;
        // The world node's global transform. The HLOD route places the world by it (row 0 of the bundle) when it is rigid
        // with a positive uniform scale (renderer/hlod_world_placement.h, one-route PR-8); the other routes ignore it.
        Transform3D transform;
        // W-S / O4: no baked semantics exist yet, so legacy worlds explicitly opt in. These fields are copied into
        // the submission record under world_mutex; row 0 never inherits a node instance's wind or effector policy.
        float wind_intensity = 1.0f;
        uint32_t wind_mode = INSTANCE_WIND_SEMANTIC_INHERIT;
        bool scene_effectors_enabled = false;
        // The world has merged HLOD levels (gs_low_pass::WorldAnswer): the automatic low-pass compensation leaves it out.
        // True until the submitter knows better.
        bool has_merged_levels = true;
        // The automatic HLOD route's sticky demotion (lod/hlod_auto_route.h): called deferred, on the main thread, with the
        // cause when the renderer finds that the route cannot serve this world. Empty: the world is never demoted. The
        // node binds its submission generation to it and drops a call that arrives for an older submission.
        Callable hlod_demotion_callback;
        // A scenario draws one world. Called deferred, on the main thread, when it is this world's turn after it was refused
        // because another one is drawn; the owner submits again then (see waiting_worlds).
        Callable slot_free_callback;
        // Called deferred when this world was hidden and made way for a visible one. It waits from then on.
        Callable slot_lost_callback;
    };

    struct SubmissionCounts {
        uint32_t instance_submissions = 0;
        uint32_t world_submissions = 0;
    };

    enum SphereEffectorScopeMode : uint32_t {
        SPHERE_EFFECTOR_SCOPE_WORLD = 0u,
        SPHERE_EFFECTOR_SCOPE_SUBTREE = 1u,
        SPHERE_EFFECTOR_SCOPE_EXPLICIT_ROOT = 2u,
    };

    struct SphereEffectorSelection {
        ObjectID effector_id;
        RID scenario;
        Transform3D transform;
        Vector3 center;
        float radius = 0.0f;
        float strength = 0.0f;
        float falloff = 2.0f;
        float frequency = 2.0f;
        float opacity_strength = 1.0f;
        float target_opacity = 0.0f;
        uint32_t layer_mask = 1u;
        uint32_t scope_mode = SPHERE_EFFECTOR_SCOPE_SUBTREE;
        ObjectID scope_root_id;
        int32_t priority = 0;
        uint32_t matched_effector_count = 0;
        bool enabled = false;
        bool affect_position = true;
        bool affect_opacity = false;
    };

    static GaussianSplatSceneDirector *get_singleton();

    // Origin of the GS render frame (ADR 14.3, package C). Owned by the module, never by a scene node: changing
    // it moves no scene node and no stored payload; it bumps a revision that frame-dependent snapshots and caches
    // key on. Gameplay/physics origin handling attaches through add_world_origin_hook() only. Thread-safe.
    bool set_world_origin(const gs_world_frame::PreciseCoord &p_origin);
    bool shift_world_origin_by(const double p_delta[3]);
    void get_world_origin(gs_world_frame::PreciseCoord &r_origin, uint64_t &r_revision) const;
    uint64_t get_world_origin_revision() const;
    void add_world_origin_hook(gs_world_frame::OriginShiftHook *p_hook);
    void remove_world_origin_hook(gs_world_frame::OriginShiftHook *p_hook);

    GaussianSplatSceneDirector();
    ~GaussianSplatSceneDirector();

	void register_instance(ObjectID p_node_id, const Ref<GaussianSplatAsset> &p_asset, const Transform3D &p_transform,
			float p_opacity, float p_lod_bias, uint32_t p_flags, bool p_casts_shadow = false,
			float p_wind_intensity = 1.0f, uint32_t p_wind_mode = INSTANCE_WIND_INHERIT,
			const Vector3 &p_wind_direction = Vector3(), float p_wind_frequency = 1.0f,
			bool p_visible = true, bool p_has_desired_residency_hint = false,
			int32_t p_desired_residency_hint = SUBMISSION_RESIDENCY_HINT_RESIDENT,
			float p_effect_position_scale = 1.0f, float p_effect_opacity_scale = 1.0f);
	void update_instance_transform(ObjectID p_node_id, const Transform3D &p_transform);
	// Cache the per-instance scene-effector filter state on the InstanceRecord. Called
	// from GaussianSplatNode3D setters so the render thread never has to read these
	// fields back from the live Node3D during build_instance_buffer_for_renderer.
	void update_instance_scene_effector_filter(ObjectID p_node_id, bool p_enabled,
			uint32_t p_layer_mask, bool p_scope_filter_present, bool p_scope_filter_valid,
			ObjectID p_scope_root_id, const LocalVector<ObjectID> &p_scene_tree_ancestor_ids);
	void update_instance_params(ObjectID p_node_id, float p_opacity, float p_lod_bias, uint32_t p_flags, bool p_casts_shadow = false,
			float p_wind_intensity = 1.0f, uint32_t p_wind_mode = INSTANCE_WIND_INHERIT,
			const Vector3 &p_wind_direction = Vector3(), float p_wind_frequency = 1.0f,
			bool p_visible = true, bool p_has_desired_residency_hint = false,
			int32_t p_desired_residency_hint = SUBMISSION_RESIDENCY_HINT_RESIDENT,
			float p_effect_position_scale = 1.0f, float p_effect_opacity_scale = 1.0f);
	// One-route PR-4: the node's CPU camera-frustum cull, apart from its scene visibility (`p_visible` above). The HLOD
	// route's rows and shadow caster keys ignore it (an off-screen object still casts into a light view); every other
	// consumer draws only visible && !frustum_culled. A flip invalidates exactly as a visibility flip does.
	void set_instance_frustum_culled(ObjectID p_node_id, bool p_frustum_culled);
	void unregister_instance(ObjectID p_node_id);
    void update_instance_lods_for_renderer(const GaussianSplatRenderer *p_renderer, const Vector3 &p_camera_pos,
            const LODConfig &p_lod_config, float p_hysteresis_zone);
    void update_region_overrides(ObjectID p_owner, const Ref<GSRegionOverrideState> &p_state);
    struct RegionOverrideSource { uint64_t placement; LocalVector<RegionOverrideGPU> entries; }; // GSRegionOverrideState::snapshot().
    void collect_region_overrides(const GaussianSplatRenderer *p_renderer, LocalVector<RegionOverrideSource> &r_sources) const;
	// Builds the per-instance GPU rows. When r_submission_asset_ids is non-null it is
	// filled parallel to `out` with each instance's FULL 64-bit submission asset
	// identity (the asset_records key). The GPU InstanceDataGPU::ids[0] field is only
	// 32 bits and therefore cannot carry that identity losslessly once 64-bit ObjectIDs
	// are in play; update_instance_buffer() uses this parallel array as the collision-
	// free key into PublishedInstanceAssetRemap before overwriting ids[0] with the
	// resolved dense slot.
	void build_instance_buffer_for_renderer(const GaussianSplatRenderer *p_renderer, LocalVector<InstanceDataGPU> &out,
			bool p_shadow_casters_only = false,
			LocalVector<uint64_t> *r_submission_asset_ids = nullptr) const;
	// Build the per-instance color grading SSBO for the supplied renderer. Walks the same
	// instance list as build_instance_buffer_for_renderer; falls back to the renderer's
	// RenderConfig::color_grading when a record has no per-instance ref. When no director
	// instances exist but the renderer is active (early setup / legacy world-submission shim),
	// produces a 1-row buffer so the shader always has a valid index.
	void build_instance_grading_buffer_for_renderer(const GaussianSplatRenderer *p_renderer,
			LocalVector<InstanceGradingGPU> &out, bool p_shadow_casters_only = false) const;
	// Fill a single GPU grading row from a ColorGradingResource ref (null → neutral
	// disabled). Exposed so streaming/resident fallback paths that inject synthetic
	// instance rows outside the director's record list can still honor the renderer's
	// color_grading default instead of forcing neutral.
	static void fill_instance_grading_entry(const Ref<ColorGradingResource> &p_grading,
			InstanceGradingGPU &r_entry);
	// Per-instance color grading setter. Stores the grading ref on the record identified
	// by node_id; the next frame's build_instance_grading_buffer_for_renderer picks it up.
	// No-op when the node is unregistered.
	//
	// `p_force_refresh` controls cache-invalidation cadence. Callers that know the
	// underlying grading values just changed (e.g. a ColorGradingResource `changed`
	// signal for slider edits) pass true — the generation is bumped even when the
	// ref is unchanged so the buffer re-uploads with fresh values. Callers that
	// merely echo the current ref (per-frame apply) leave it false so unrelated
	// setting churn does not bust sort/raster caches every frame.
	bool update_instance_color_grading(ObjectID p_node_id, const Ref<ColorGradingResource> &p_grading,
			bool p_force_refresh = false);
	// Accessor for tests and diagnostics.
	Ref<ColorGradingResource> get_instance_color_grading(ObjectID p_node_id) const;
	// Bump the instance generation of the world bound to this renderer so the
	// next frame rebuilds the grading SSBO. Called when the renderer's legacy
	// renderer-wide color_grading default changes — records with no per-instance
	// grading read from that default via the build step's fallback, so their
	// rows need to re-upload even though no per-instance ref changed.
	void invalidate_grading_for_renderer(const GaussianSplatRenderer *p_renderer);
	// Hash every per-instance grading bound to this renderer. Used by the sort/raster cache
	// invalidation path so any node's grading edit busts the cache.
	//
	// `p_shadow_casters_only` mirrors the filter in build_instance_grading_buffer_for_renderer.
	// When the renderer is rendering a shadow pass, non-shadow-caster records are filtered
	// out of the grading buffer — their gradings MUST not participate in the shadow cache
	// signature either, otherwise grading edits on non-shadow nodes spuriously bust the
	// shadow sort/raster cache.
	uint64_t compute_color_grading_signature_for_renderer(const GaussianSplatRenderer *p_renderer,
			bool p_shadow_casters_only = false) const;
	uint32_t get_instance_count_for_renderer(const GaussianSplatRenderer *p_renderer) const;
	// Node IDs of every instance currently registered against `p_renderer`.
	//
	// #329: the P2 "renderer is shared" gate is a function of this set, so a node
	// that joins or leaves has to be able to tell its PEERS to re-evaluate — the
	// peer's own state is stale the instant the set changes and nothing else on a
	// non-per-frame path re-reads it. Returns IDs (not pointers) so the caller
	// resolves through ObjectDB and cannot act on a freed node.
	//
	// Takes world_mutex, so it must NOT be called while the caller already holds
	// it (i.e. never from inside another director method under the lock).
	void collect_instance_node_ids_for_renderer(const GaussianSplatRenderer *p_renderer,
			LocalVector<ObjectID> &r_node_ids) const;
	uint64_t get_instance_generation_for_renderer(const GaussianSplatRenderer *p_renderer) const;

	// #839 round 3, thread C: renderer -> node notification for "a debug HUD
	// source flag on this renderer changed".
	//
	// GaussianSplatRenderer::set_debug_show_performance_hud() and friends are bound
	// to script, so `node.get_renderer().set_debug_show_device_boundaries(true)` is
	// a supported way to turn a HUD line on. That write reaches the renderer's own
	// state, but nothing tells the NODES — and the node is what actually creates the
	// GaussianSplatDebugHUDLayer control. Under UPDATE_MODE_MANUAL the node's
	// per-frame apply never runs either, so the flag was enabled with no HUD on
	// screen, permanently.
	//
	// The listener lives here rather than being a direct call because renderer/
	// deliberately does not include nodes/ — the director is the only layer that
	// already maps a renderer to its nodes. The node layer installs the callback at
	// module init (register_types.cpp) and clears it at shutdown; a null callback
	// (no node layer, or after teardown) makes notify a no-op.
	typedef void (*RendererDebugHudSourcesChangedCallback)(GaussianSplatRenderer *p_renderer);
	static void set_renderer_debug_hud_sources_changed_callback(RendererDebugHudSourcesChangedCallback p_callback);
	static void notify_renderer_debug_hud_sources_changed(GaussianSplatRenderer *p_renderer);

    uint64_t get_instance_asset_generation_for_renderer(const GaussianSplatRenderer *p_renderer) const;
    // The canonical consumers' asset generation (InstanceStore::canonical_asset_generation(): asset changes and frustum flips).
    uint64_t get_instance_canonical_asset_generation_for_renderer(const GaussianSplatRenderer *p_renderer) const;
    void register_sphere_effector(ObjectID p_effector_id, const Transform3D &p_transform,
            float p_radius, float p_strength, float p_falloff, float p_frequency,
            bool p_enabled = true, bool p_affect_position = true, bool p_affect_opacity = false,
            float p_opacity_strength = 1.0f, float p_target_opacity = 0.0f, uint32_t p_layer_mask = 1u,
            uint32_t p_scope_mode = SPHERE_EFFECTOR_SCOPE_SUBTREE,
            ObjectID p_scope_root_id = ObjectID(), int32_t p_priority = 0);
    void update_sphere_effector(ObjectID p_effector_id, const Transform3D &p_transform,
            float p_radius, float p_strength, float p_falloff, float p_frequency,
            bool p_enabled = true, bool p_affect_position = true, bool p_affect_opacity = false,
            float p_opacity_strength = 1.0f, float p_target_opacity = 0.0f, uint32_t p_layer_mask = 1u,
            uint32_t p_scope_mode = SPHERE_EFFECTOR_SCOPE_SUBTREE,
            ObjectID p_scope_root_id = ObjectID(), int32_t p_priority = 0);
    void unregister_sphere_effector(ObjectID p_effector_id);
    // Build the renderer's effector payload. When `r_total_scene_effectors` is
    // non-null, it also returns the raw effector count for this renderer's
    // world under the same `world_mutex` lock — callers that need both values
    // should use this overload to avoid a double-query race where the main
    // thread can mutate the effector list between two director calls.
    void build_sphere_effector_payload_for_renderer(const GaussianSplatRenderer *p_renderer,
            LocalVector<SphereEffectorSelection> &out,
            uint32_t *r_total_scene_effectors = nullptr) const;
    Dictionary get_scene_effector_debug_state_for_instance(ObjectID p_node_id) const;
    uint32_t get_sphere_effector_count_for_renderer(const GaussianSplatRenderer *p_renderer) const;
    uint64_t get_sphere_effector_generation_for_renderer(const GaussianSplatRenderer *p_renderer) const;
    // Main-thread frame_pre_draw: the shared row-global envelope must reach RenderingServer before its outer AABB cull.
    // A renderer outside the director uses its caller's own row, preserving standalone opt-in/override semantics.
    static double deformation_visibility_margin_for_renderer(const GaussianSplatRenderer *p_renderer,
            const InstanceDataGPU &p_fallback_row);
    void register_instance_submission(ObjectID p_node_id, const Ref<GaussianSplatAsset> &p_asset,
            const Transform3D &p_transform, float p_opacity, float p_lod_bias, uint32_t p_flags,
            bool p_casts_shadow = false, float p_wind_intensity = 1.0f,
            uint32_t p_wind_mode = INSTANCE_WIND_INHERIT, const Vector3 &p_wind_direction = Vector3(),
            float p_wind_frequency = 1.0f, bool p_visible = true,
            bool p_has_desired_residency_hint = false,
            int32_t p_desired_residency_hint = SUBMISSION_RESIDENCY_HINT_RESIDENT,
            float p_effect_position_scale = 1.0f, float p_effect_opacity_scale = 1.0f);
    void update_instance_submission_transform(ObjectID p_node_id, const Transform3D &p_transform);
    void update_instance_submission_params(ObjectID p_node_id, float p_opacity, float p_lod_bias, uint32_t p_flags,
            bool p_casts_shadow = false, float p_wind_intensity = 1.0f,
            uint32_t p_wind_mode = INSTANCE_WIND_INHERIT, const Vector3 &p_wind_direction = Vector3(),
            float p_wind_frequency = 1.0f, bool p_visible = true,
            bool p_has_desired_residency_hint = false,
            int32_t p_desired_residency_hint = SUBMISSION_RESIDENCY_HINT_RESIDENT,
            float p_effect_position_scale = 1.0f, float p_effect_opacity_scale = 1.0f);
    void unregister_instance_submission(ObjectID p_node_id);
    bool get_instance_submission(ObjectID p_node_id, InstanceSubmission *r_submission) const;

	void collect_instance_assets_for_renderer(const GaussianSplatRenderer *p_renderer, LocalVector<InstanceAssetRegistration> &out,
			bool p_shadow_casters_only = false) const;
	// Like collect_instance_assets_for_renderer(), but returns every asset retained by this
	// renderer's shared world regardless of any instance's current visibility or shadow-casting
	// state. Used by the resident contract publisher so the resident atlas is a stable superset
	// of registered content -- visibility/casts_shadow flips never mutate atlas membership and
	// therefore never trigger a full atlas repack. Streaming and renderer-quality callers that
	// must react to per-frame visibility keep using collect_instance_assets_for_renderer().
	void collect_registered_assets_for_renderer(const GaussianSplatRenderer *p_renderer,
			LocalVector<InstanceAssetRegistration> &out) const;
    // Runtime world-submission path. Applies the submitted payload to the shared renderer and
    // becomes the authoritative active world-backed source for the scenario.
    bool submit_world_submission(const WorldSubmission &p_submission);
    // Runtime inverse of submit_world_submission(). Clears renderer-owned world state and
    // releases the active world-backed source for this owner.
    void release_world_submission(ObjectID p_owner_id);
    // Whether this world was refused for another one of its scenario and waits for its turn.
    bool is_world_waiting(ObjectID p_owner_id) const;
    // Explicit, idempotent teardown of every SharedWorld entry bound to this scenario.
    //
    // Drops the director's owned Ref<GaussianSplatRenderer> and clears all GPU-resource-bearing
    // refs (asset records, world-submission record).
    //
    // NOT called from any node's NOTIFICATION_PREDELETE. Both GaussianSplatWorld3D
    // (gaussian_splat_world_3d.cpp) and GaussianSplatNode3D (gaussian_splat_node_3d.cpp)
    // deliberately use the ownership-aware release_world_submission() +
    // try_prune_world_if_unused() pair instead, and each carries a comment explaining why:
    // a scenario-wide teardown would wipe the SharedWorld (instances, world-submission,
    // renderer ref) shared by sibling nodes / a still-live peer world node in the same
    // scenario. Do not "restore" a PREDELETE call here.
    //
    // Live callers are:
    //   * release_all_worlds() (below), which reuses this path for its per-scenario teardown
    //     because it already implements the #611 deferred renderer-release discipline; and
    //   * tests (test_renderer_lifetime_proof.h, test_scene_director_submission_scaffolding.h).
    // The motivating scenario is still editor F6 reload -- which throws the SceneTree away
    // without invoking `~GaussianSplatSceneDirector` -- reached today through
    // release_all_worlds() rather than through a node notification.
    //
    // Bypasses the `_should_prune_world` refcount>1 guard intentionally: external Refs held
    // by the about-to-be-deleted scene tree nodes will drop in their own dtors that follow
    // PREDELETE. After teardown the next register_* call rebuilds the SharedWorld lazily.
    void teardown_world_for_scenario(const RID &p_scenario);
    // Idempotent teardown of EVERY SharedWorld, equivalent to what
    // `~GaussianSplatSceneDirector` does via world_registry.clear() but callable while the
    // engine is still fully alive. Added for the --gs-gpu-test harness (#329), which
    // must free renderer-owned GPU resources before it destroys the RenderingDevice
    // it owns, and destroy that device before Main::test_cleanup() deletes Engine.
    // Safe to call at any point: after it returns the director simply rebuilds each
    // SharedWorld lazily on the next register_* call.
    void release_all_worlds();
    // Public wrapper around _prune_world_if_unused. Required by per-instance PREDELETE
    // handlers (GaussianSplatNode3D and GaussianSplatWorld3D) to garbage-collect the
    // SharedWorld AFTER renderer.unref() finally drops the node's reference. The
    // earlier NOTIFICATION_EXIT_TREE prune call still observes refcount>1 because the
    // node still holds its renderer Ref at that point; the second unregister call in
    // PREDELETE is a no-op (the instance/world-submission record is already gone), so
    // it never reaches the internal prune helper with the reduced refcount. Without
    // this explicit call the SharedWorld lingers across F6 reload cycles holding the
    // renderer/data lifetime anchor. See Codex review comments #3294797692 and
    // #3294797697 on PR #387.
    void try_prune_world_if_unused(const RID &p_scenario);
    // Test/diagnostics-only: returns true iff a SharedWorld entry exists for the
    // given scenario in the director's map. Distinct from get_shared_renderer(),
    // which lazily creates the entry on a miss.
    bool has_shared_world_for_scenario(const RID &p_scenario) const;
    // #611: how many times a renderer-contract entry point
    // (_apply_world_submission_to_renderer / _restore_world_submission_renderer /
    // _initialize_world_renderer) reached a live renderer while the calling
    // thread already held world_mutex.
    //
    // READ THIS AS: "an ordering violation occurred", NOT "a stall occurred".
    //   * The count says the lock was held across the renderer-contract boundary.
    //     Whether the dispatch that follows actually blocks depends on the run —
    //     under `--headless` RenderThreadDispatcher short-circuits and returns
    //     immediately (render_thread_dispatcher.cpp:17-22 and :116-122), so a
    //     headless run can increment this without anything stalling.
    //   * SCOPE. Every route from this class to a blocking render-thread dispatch
    //     now passes through one of the three instrumented functions above:
    //     `apply_world_submission_contract` and
    //     `restore_world_submission_runtime_state` via the first two,
    //     `GaussianSplatRenderer::initialize` via the third. PR A's revision of
    //     this comment called the counter a LOWER BOUND because
    //     register_instance called `initialize()` directly, bypassing it; that
    //     call now goes through `_initialize_world_renderer`, so the gap is
    //     closed. This is a *structural* claim about the current call graph, not
    //     a guarantee: a new direct `renderer->` call that dispatches would be
    //     invisible again. The static guard in
    //     tests/ci/check_renderer_contract_boundary.py is what keeps it true.
    //
    // No lane in this repo can reproduce the stall behaviourally (every doctest
    // process runs `--headless --test`, tests/ci/run_module_tests.py:350), so an
    // inspectable counter is the honest substitute — provided it is read as the
    // ordering signal it is.
    //
    // Process-wide, monotonic except for the explicit reset below.
    static uint64_t get_renderer_contract_lock_violation_count();
    static void reset_renderer_contract_lock_violation_count();
#if defined(TESTS_ENABLED) || defined(TOOLS_ENABLED)
    // Test/diagnostics-only: returns the SharedWorld::asset_records key the
    // director derives from an asset's ObjectID. Exposed so a regression test
    // can prove two ObjectIDs colliding in the low 32 bits do NOT alias.
    static uint64_t test_asset_records_key(ObjectID p_asset_object_id) {
        return _asset_records_key(p_asset_object_id);
    }
    // Test-only: the next world submission that reaches the renderer ends with this error, as if the renderer had returned it.
    void test_fail_next_world_submission(Error p_error) { test_next_submission_error = p_error; }
    Error test_next_submission_error = OK;
#ifdef TESTS_ENABLED
    // The drawn state without a render thread: publish the world of a scenario, and build what the renderer would from it.
    // Returns how many object records were ever copied into it.
    void test_publish_drawn_world(const RID &p_scenario);
    bool test_get_drawn_world(const RID &p_scenario, WorldSubmission *r_submission) const; // The world as the render thread has it.
    Ref<GaussianData> test_get_drawn_asset(const RID &p_scenario, uint64_t p_asset_id) const;
    void test_collect_live_regions(const RID &p_scenario, LocalVector<RegionOverrideGPU> &r_regions) const; // Of all objects, in the order of the store.
    uint32_t test_changes_noted(const RID &p_scenario) const; // By the store of the objects, for the next publication.
    uint64_t test_build_drawn_rows(const RID &p_scenario, LocalVector<InstanceDataGPU> &r_rows, LocalVector<InstanceGradingGPU> &r_grading,
            LocalVector<uint64_t> &r_keys, LocalVector<SphereEffectorSelection> &r_effectors, LocalVector<RegionOverrideGPU> &r_regions);
#endif
    // Test/diagnostics-only: number of distinct asset records retained in the
    // SharedWorld bound to the given scenario (0 if no world exists).
    uint32_t test_asset_record_count_for_scenario(const RID &p_scenario) const;
    // Test/diagnostics-only: true iff the SharedWorld for the scenario holds an
    // asset record under the full 64-bit ObjectID key.
    bool test_has_asset_record_for_scenario(const RID &p_scenario, ObjectID p_asset_object_id) const;
    // Test/diagnostics-only: splat count of the cached GaussianData in that asset record
    // (-1 if no world/record/data). Proves a re-populated DYNAMIC asset rebuilds its
    // cached data instead of serving the stale first payload (DATA-001).
    int test_asset_record_splat_count_for_scenario(const RID &p_scenario, ObjectID p_asset_object_id) const;
    // Test/diagnostics-only: the InstanceStore instance / asset generation
    // counters for the SharedWorld bound to the given scenario (0 if no world
    // exists). These read the EXACT same InstanceStore::generation() /
    // asset_generation() values that get_instance_generation_for_renderer() /
    // get_instance_asset_generation_for_renderer() return once a renderer is
    // attached -- the only difference is the world is located by scenario rather
    // than by renderer pointer. Exposed so the cache-invalidation bump can be
    // exercised in a headless [SceneDirector] doctest without a RenderingDevice.
    uint64_t test_instance_generation_for_scenario(const RID &p_scenario) const;
    uint64_t test_instance_asset_generation_for_scenario(const RID &p_scenario) const;
    uint64_t test_instance_canonical_asset_generation_for_scenario(const RID &p_scenario) const;
    // Test-only: has_hlod_world_submission / build_hlod_instance_rows_for_renderer for the world of a scenario (same
    // code, located by scenario; rows use a null renderer-default grading). No RenderingDevice needed.
    bool test_has_hlod_world_submission_for_scenario(const RID &p_scenario, uint64_t p_owner) const;
    // Test-only: request_hlod_auto_route_demotion for the world of a scenario (same staleness check, located by scenario).
    bool test_request_hlod_auto_route_demotion_for_scenario(const RID &p_scenario, uint64_t p_owner,
            const Ref<GaussianSplatHlodRuntimeData> &p_refused_snapshot, const String &p_cause);
    void test_build_hlod_instance_rows_for_scenario(const RID &p_scenario, LocalVector<InstanceDataGPU> &r_rows,
            LocalVector<InstanceGradingGPU> &r_grading, LocalVector<uint64_t> &r_asset_ids, LocalVector<uint64_t> &r_instance_keys,
            bool p_empty_world_row = false) const;
    double test_deformation_visibility_margin_for_scenario(const RID &p_scenario,
            const gs::settings::GSWindSettings &p_wind) const;
    // Test-only: the same margin computed from all rows, leaving the cache as it was; and the rows built for it so far.
    double test_uncached_deformation_visibility_margin_for_scenario(const RID &p_scenario,
            const gs::settings::GSWindSettings &p_wind) const;
    uint64_t test_deformation_margin_rows_built_for_scenario(const RID &p_scenario) const;
    Transform3D test_sphere_effector_transform_for_scenario(const RID &p_scenario, ObjectID p_effector_id) const;
    // Test-only: the renderer contract SubmissionStore::build_contract builds for this submission against a renderer whose
    // max_splats is `p_renderer_max_splats` (the clamp to the data count and the pre-clamp view cap, PR1b).
    static GaussianSplatWorldSubmissionContract test_build_world_contract(const WorldSubmission &p_submission,
            int p_renderer_max_splats);
    // Test-only: gives the world of a scenario a renderer without a device.
    void test_set_renderer_for_scenario(const RID &p_scenario, const Ref<GaussianSplatRenderer> &p_renderer);
    bool test_world_mutex_free_within(uint32_t p_msec) const; // For the calling thread.
    static uint64_t test_waits_for_render_thread(); // How often rest_render_thread() has waited in this process.
#endif
    // The main thread calls this before it writes into a renderer itself: the contract of a world, and the settings of a node
    // (LOD, painterly, debug). It also calls it before it reads what a frame writes: the queries that return strings, lists or
    // dictionaries (#1030). With a separate render thread it waits until the frame before is drawn, so the change belongs
    // to the next one, whole. It costs nothing the second time in a frame, and nothing without such a thread. Not for what changes
    // in every frame: that goes through the director's stores, or the two threads would take turns.
    static void rest_render_thread();
    // To be called after a connection to RenderingServer.frame_pre_draw whose receiver writes into the director. Receivers are
    // called in the order in which they connected, and the publication of the drawn state has to be the last. It also moves
    // itself to the end after every frame, and at the end of every SceneTree::process(), after _process(), timers and tweens.
    // So `await RenderingServer.frame_pre_draw` in a script is in time, too, in a loop or in _process(). Only a script that
    // connects later than that, in a receiver of the signal itself, is late, in its first frame.
    static void keep_publication_last();
    static void on_scene_processed(); // SceneTree::add_idle_callback().
    bool get_world_submission(ObjectID p_owner_id, WorldSubmission *r_submission = nullptr) const;
    bool get_world_submission_for_scenario(const RID &p_scenario, WorldSubmission *r_submission) const;
    // The HLOD route's world: an active world submission owned by `p_owner` (ADR one-route-many-producers, PR1b). Node
    // instances no longer make it exclusive: they join the route as rows 1..N (build_hlod_instance_rows_for_renderer).
    bool has_hlod_world_submission(const GaussianSplatRenderer *p_renderer, uint64_t p_owner) const;
    // The automatic HLOD route's sticky demotion: queues the active world submission's demotion callback (deferred, main
    // thread) when p_owner still owns it and p_refused_snapshot is still its submitted snapshot (a refusal of a snapshot
    // a newer submission replaced is stale). Any thread; the callback is called outside world_mutex. True when queued.
    bool request_hlod_auto_route_demotion(const GaussianSplatRenderer *p_renderer, uint64_t p_owner,
            const Ref<GaussianSplatHlodRuntimeData> &p_refused_snapshot, const String &p_cause);
    // The HLOD route's rows: row 0 is the world's identity row (asset 0), then one row per visible node instance with
    // asset data, in instance-store order, built exactly as build_instance_buffer_for_renderer builds a node row.
    // `r_asset_ids` and `r_instance_keys` are parallel: each row's 64-bit asset id and the stable key of its instance
    // (the node's ObjectID; 0 for the world). Empty when there is no renderable world submission. Unlike
    // build_instance_buffer_for_renderer (unchanged: the canonical routes keep their behaviour until follow-up F1),
    // a node never removes the world row.
    // Splat shadow casters (#1095): the stable keys (node ObjectIDs) of this renderer's world's node instances that are
    // visible and cast shadows. The HLOD shadow pass casts exactly the drawn rows among them. Returns whether the world
    // itself (row 0) casts: its submission's casts_shadow and visible (#1719); false without an active world submission.
    bool collect_hlod_shadow_caster_keys_for_renderer(const GaussianSplatRenderer *p_renderer, LocalVector<uint64_t> &r_keys) const;
    // #1313: the visible node instances with splats that p_prepared_keys (the rows a renderer prepared) does not hold, as
    // world spheres (normal = centre, d = radius), whatever kept them out: also the ones the row builder itself skips
    // (sort identity refusal).
    void collect_unprepared_instances_for_renderer(const GaussianSplatRenderer *p_renderer,
            const LocalVector<uint64_t> &p_prepared_keys, LocalVector<Plane> &r_spheres) const;
    // The world node's cast_shadow changed: update the active submission in place (no resubmission, no bundle rebuild).
    void set_world_submission_casts_shadow(ObjectID p_owner_id, bool p_casts_shadow);
    // #1719: the world node's visibility in the tree changed: update the active submission in place (no resubmission, no
    // bundle rebuild). The HLOD route then draws and casts no world record until it is visible again.
    void set_world_submission_visible(ObjectID p_owner_id, bool p_visible);
    // #1719: whether the world of p_renderer is visible in the tree: its active submission's `visible`. True without an
    // active world submission (there is no world node to hide; the P0-absent mode has no world record anyway).
    bool is_hlod_world_visible_for_renderer(const GaussianSplatRenderer *p_renderer) const;
    // The world node moved (one-route PR-8): row 0 of the HLOD bundle follows the new placement. Only the rows change
    // (row generation): the bundle, its snapshot and the cut history stay. False, with nothing changed, when no
    // submission of p_owner_id is active or the transform is not one the route can place (the node resubmits then).
    bool update_world_submission_transform(ObjectID p_owner_id, const Transform3D &p_transform);
    // A setting of the world node changed (#1817). Wind and effectors change row 0, the rest are plain values of the renderer:
    // the world stays installed and nothing is rebuilt, so a world can be faded in every frame. With a separate render thread
    // the renderer gets them when the next frame's state is published, while that thread rests anyway: the caller never waits.
    // Only the values that changed are written: what a script set on the renderer itself stays. lod_enabled and max_splats keep
    // what the memory budget admitted, whatever p_settings says: they need a new submission, and the node asks for one when they
    // change. A refused value so keeps no other setting from the picture. False when no submission of p_owner_id is active.
    struct WorldSettings {
        Dictionary renderer_overrides; // WorldSubmission::desired_renderer_overrides.
        float hlod_tau_px = 0.0f;
        float wind_intensity = 1.0f;
        uint32_t wind_mode = INSTANCE_WIND_SEMANTIC_INHERIT;
        bool scene_effectors_enabled = false;
    };
    bool update_world_submission_settings(ObjectID p_owner_id, const WorldSettings &p_settings);
    // p_empty_world_row (the P0-absent mode, ADR one-route section 12.7, PR-1): row 0 is an empty identity row (asset 0,
    // no wind, no effectors) whatever the world submission is, and the rows exist without any world submission. The
    // bundle draws no world record against it; it only keeps WORLD_ROW == 0.
    void build_hlod_instance_rows_for_renderer(const GaussianSplatRenderer *p_renderer, LocalVector<InstanceDataGPU> &r_rows,
            LocalVector<InstanceGradingGPU> &r_grading, LocalVector<uint64_t> &r_asset_ids, LocalVector<uint64_t> &r_instance_keys,
            bool p_empty_world_row = false) const;
    // The node's HLOD-route admission state in the last main view its renderer prepared: empty when it was drawn (or
    // not visible in that view), otherwise the refusal reason (hlod_instance_reserve_exceeds_object_share). Internal,
    // not a bound API (a bound query is a public-surface change).
    String get_hlod_instance_refusal_for_node(ObjectID p_node_id) const;
    bool has_world_submission_for_renderer(const GaussianSplatRenderer *p_renderer) const;
    // Whether this renderer's world has an active world submission, its hlod_reason (the automatic route's or the paged
    // fallback's reason; empty when it names none) and whether it has a renderable payload (a V4 paged world the
    // materialize RAM budget refused has none). The P0-absent mode names a dropped world with it (renderer/hlod_objects_only.h).
    bool get_world_submission_hlod_reason_for_renderer(const GaussianSplatRenderer *p_renderer, String &r_hlod_reason,
            bool *r_renderable = nullptr) const;
    // Current hint precedence is active world > homogeneous instance submissions.
    // Conflicting instance submission hints return false with source "mixed_instance_submissions".
    bool get_submission_residency_hint_for_renderer(const GaussianSplatRenderer *p_renderer,
            int32_t *r_hint, String *r_source = nullptr) const;
    SubmissionCounts get_submission_counts() const;

    Ref<GaussianSplatRenderer> get_shared_renderer(World3D *p_world);

    // The first splat object or HLOD splat world along a ray, tested on the CPU against the scene's current state: independent of any camera,
    // of the frustum cull and of what the last frame drew. Main thread only. p_result is reset first; true on a hit.
    // Defined in gaussian_splat_ray_query.cpp.
    bool intersect_ray(const Ref<World3D> &p_world, const Ref<GaussianSplatRayQueryParameters3D> &p_parameters,
            const Ref<GaussianSplatRayQueryResult3D> &p_result);
    // Builds the search structure of every splat object of the world now, so that no later query has to. Main thread only.
    void prepare_ray_query(const Ref<World3D> &p_world);
    // Loads the HLOD world's leaves that touch p_region (global space) for intersect_ray(), in the background. Main thread
    // only. Call until it returns something other than ERR_BUSY; see the class reference for the results.
    Error prepare_ray_query_region(const Ref<World3D> &p_world, const AABB &p_region);
    // CPU memory of the loaded world leaves and of the load in progress, and its limit. Any thread.
    void get_ray_world_cache_usage(uint64_t &r_bytes, uint64_t &r_limit_bytes) const;
    uint32_t get_built_ray_index_count() const; // For tests.
    GaussianSplatRayWorldCache *get_ray_world_cache() const { return ray_world_cache; } // For tests.

protected:
    static void _bind_methods();

private:
    // #610: the components below are defined in their own headers. A .cpp that works on them includes
    // scene_director_world_registry.h; every other consumer of the director only needs this header.
    struct InstanceRecord; // scene_director_instance_store.h
    struct AssetRecord;
    class InstanceStore;
    struct SphereEffectorRecord; // scene_director_sphere_effector_store.h
    class SphereEffectorStore;
    struct WorldSubmissionRecord; // scene_director_submission_store.h
    class SubmissionStore;
    class RendererLifecycleOwner; // scene_director_renderer_lifecycle.h
    class LODCacheOwner; // scene_director_lod_cache.h
    struct SharedWorld; // scene_director_world_registry.h

    // Public only so their bookkeeping can be tested directly; defined in scene_director_deferred_work.h.
public:
    class DeferredRendererWork;
    class RendererContractWorkQueue;

private:
    static GaussianSplatSceneDirector *singleton;
    // Guards `world_origin` (main thread writes, render thread reads). Hooks run under it: they must not block.
    mutable Mutex world_origin_mutex;
    gs_world_frame::WorldOriginContext world_origin;

    // #611: a plain `Mutex` cannot answer "does this thread already hold me?",
    // so the renderer-contract boundary below had no way to check the ordering
    // rule it depends on. `ThreadOwnedMutex` is a drop-in recursive mutex that
    // records its owner; lock it with `ThreadOwnedMutexLock`, never with Godot's
    // `MutexLock` (which binds the underlying std::mutex directly and would
    // bypass the ownership record).
    // Lock order: world_submission_apply_mutex, then world_mutex, then the locks of a renderer. The render thread takes
    // world_mutex while it draws, so nobody may wait for that thread with it held: every contract of a world is applied,
    // restored or cleared after world_mutex was released (RendererContractWorkQueue, submit_world_submission()).
    // world_submission_apply_mutex may be held then: a render thread of its own never takes it. With the "safe" thread model
    // the main thread is the render thread and does take it, and then serves the queue while it waits (ContractOrderLock).
    mutable GaussianSplatting::ThreadOwnedMutex world_mutex;
    // Cache invalidation sequence, advanced by the main-thread pre-draw signal; protected by world_mutex.
    uint64_t deformation_pre_draw_epoch = 1;
    // The project settings the margin reads, as of ProjectSettings::get_version(). Protected by world_mutex.
    struct DeformationSettings {
        uint32_t version = 0; // The engine starts at 1.
        gs::settings::GSWindSettings wind;
        gs::settings::GSSphereEffectorSettings project_effector;
    } deformation_settings;
    void _on_deformation_frame_pre_draw();
    // Main thread. Connects the pre-draw invalidation to the CURRENT RenderingServer. The constructor alone is not
    // enough: the director can be created before a RenderingServer exists, or outlive one and see a new one (test
    // fixtures create one per [SceneTree] case). Without the connection the margin cache would never invalidate.
    void _ensure_deformation_pre_draw_connected();
    // #611 PR B2: serializes submit_world_submission's three-phase
    // arbitrate-under-lock -> apply-unlocked -> commit-under-lock sequence.
    //
    // LOCK ORDER: always acquired BEFORE `world_mutex`, and never while holding
    // it: submit_world_submission, update_world_submission_settings,
    // release_world_submission and teardown_world_for_scenario take it first.
    //
    // NO FRAME ACQUIRES THIS MUTEX, so a caller that holds it and waits for the
    // render thread does not wait for a thread that waits for it.
    //
    // WHY IT IS NEEDED AT ALL: with the apply moved outside `world_mutex`, two
    // concurrent submissions could interleave arbitrate/apply/commit and commit a
    // record whose contract was never the last one applied to the renderer. This
    // mutex makes the whole three-phase sequence atomic with respect to other
    // submissions, so re-validation on commit only has to defend against
    // NON-submission mutations (prune, renderer swap, teardown).
    //
    // Recursive (Godot's `Mutex`) rather than `BinaryMutex`: re-entering
    // submit_world_submission on one thread would break the phase logic, but it
    // must not self-deadlock while doing so.
    mutable Mutex world_submission_apply_mutex;
    class ContractOrderLock {
        const Mutex &mutex;

    public:
        explicit ContractOrderLock(const Mutex &p_mutex);
        ~ContractOrderLock() { mutex.unlock(); }
        ContractOrderLock(const ContractOrderLock &) = delete;
        ContractOrderLock &operator=(const ContractOrderLock &) = delete;
    };
    // #611: counts entries into _apply_world_submission_to_renderer /
    // _restore_world_submission_renderer made while the calling thread holds
    // world_mutex. Non-zero means a blocking render-thread dispatch was issued
    // from inside the critical section the render thread itself needs.
    static SafeNumeric<uint64_t> renderer_contract_lock_violations;

    // #610 S8: WorldRegistry owns the cross-scenario `worlds` map -- the
    // HashMap<RID, SharedWorld> keyed by World3D scenario RID -- together with the
    // lookup / registration / removal / iteration operations the director's
    // world-management code performs on it. It is the boundary the register /
    // world-switch / prune / teardown paths see: callers touch only these public
    // methods, never the map, mirroring S3's InstanceStore / S4's
    // SphereEffectorStore / S5's SubmissionStore / S7's RendererLifecycleOwner.
    //
    // It takes NO lock of its own: every method is called under the director's
    // single world_mutex, preserving the one ThreadOwnedMutex ownership record the
    // renderer-contract-boundary guard depends on. It holds no back-pointer to the
    // director and reaches into no SharedWorld's store internals -- it owns only the
    // map of SharedWorlds; each world owns its own instance / sphere-effector /
    // submission / renderer components (S3-S7).
    //
    // #628 PRESERVED: the registry only vends a map entry (find) and erases it
    // (erase). The prune's deferred renderer-Ref release -- moving the last
    // Ref<GaussianSplatRenderer> OUT of the entry into a caller-owned release vector
    // BEFORE erase() so ~GaussianSplatRenderer runs after world_mutex is dropped --
    // stays verbatim in _prune_world_if_unused / teardown_world_for_scenario. The
    // registry never releases a renderer Ref itself; erase() only drops an entry
    // whose renderer was already moved out.
    class WorldRegistry {
    public:
        // --- queries ---
        bool is_empty() const;
        uint32_t size() const;
        bool has(const RID &p_scenario) const;

        // Mutable / const lookup by scenario RID. Mirrors HashMap::getptr:
        // returns nullptr when no world is registered for the scenario.
        SharedWorld *find(const RID &p_scenario);
        const SharedWorld *find(const RID &p_scenario) const;

        // --- registration / removal ---
        // Insert a fresh SharedWorld for p_scenario and return a pointer to the
        // stored entry. Mirrors the inline `worlds.insert(scenario, world);
        // worlds.getptr(scenario)` idiom verbatim -- re-fetch through the map rather
        // than trusting the insert return, so the pointer is into the stored slot.
        SharedWorld *insert(const RID &p_scenario, const SharedWorld &p_world);
        // Drop the entry for p_scenario. The caller MUST already have moved any
        // renderer Ref out of the entry into a deferred-release vector (see #628
        // above); this only removes the map slot.
        void erase(const RID &p_scenario);
        // Drop every entry. Used by ~GaussianSplatSceneDirector; see
        // release_all_worlds() for the lock-safe, deferred-release equivalent used
        // while the surrounding engine is still live.
        void clear();

        // --- iteration (range-for over KeyValue<RID, SharedWorld>) ---
        // Forwarded so `for (KeyValue<RID, SharedWorld> &E : world_registry)` and
        // its const form read exactly as the former `... : worlds` loops.
        HashMap<RID, SharedWorld>::Iterator begin();
        HashMap<RID, SharedWorld>::Iterator end();
        HashMap<RID, SharedWorld>::ConstIterator begin() const;
        HashMap<RID, SharedWorld>::ConstIterator end() const;

    private:
        HashMap<RID, SharedWorld> worlds;
    };

    WorldRegistry world_registry;

    // What the render thread reads while it draws (#1811). With a separate render thread the scripts and the physics of the
    // next frame run at the same time, and world_registry already holds the state of that frame. Everything a *_for_renderer()
    // method answers comes from ONE of the two, chosen in _find_world_for_renderer(): this one on the render thread, the
    // registry on the main thread. Without a render thread nothing is copied and this is empty. Protected by world_mutex.
    //
    // It changes in one place only, _publish_drawn_state(): in frame_pre_draw, as the last receiver, after
    // RenderingServer::sync(). The render thread rests from there on until draw() has queued the frame, because only the main
    // thread can queue one (RenderingServerDefault::draw). That also holds for force_draw() and the editor's previews, which
    // do not sync before they draw. The transforms of meshes are in the RenderingServer's queue at that moment, so both show
    // the same instant.
    WorldRegistry drawn_worlds;
    uint64_t drawn_region_changes = 0; // GSRegionOverrideState::changes() of its regions.
    gs_world_frame::PreciseCoord drawn_origin; // Protected by world_origin_mutex, with its revision.
    uint64_t drawn_origin_revision = 0;
    bool drawn_origin_valid = false;
    void _publish_drawn_state();
    static void _publish_world(SharedWorld &p_world, SharedWorld &r_drawn, const GaussianSplatRenderer *p_renderer, bool p_regions_changed);
#ifdef TESTS_ENABLED
    static void _verify_drawn_state(const SharedWorld &p_world, const SharedWorld &p_drawn);
#endif
    static InstanceGradingGPU _grading_of(const SharedWorld *p_world, const InstanceRecord *p_record, const Ref<ColorGradingResource> &p_renderer_default);
    void _connect_publish_last(); // Nodes write in frame_pre_draw, too: the publication has to come after them.
    static bool _is_drawing_thread(); // A render thread of its own, not the main thread that also draws.
    // Splat indices of intersect_ray(), built on first use. Main thread only, so not under world_mutex.
    GaussianSplatRayIndexCache *ray_index_cache = nullptr;
    // World leaves for intersect_ray(), alive as long as the director. Has its own lock, taken after world_mutex.
    GaussianSplatRayWorldCache *ray_world_cache = nullptr;
    static uint64_t _ray_world_cache_limit();
    // Drops the leaves of worlds that are no longer submitted. Call after every change of a submission.
    void _drop_unused_ray_leaves();

    SharedWorld *_get_or_create_world_for_scenario(const RID &p_scenario, bool p_require_renderer = true,
            RendererContractWorkQueue *r_deferred_work = nullptr);
    SharedWorld *_get_or_create_world(World3D *p_world, bool p_require_renderer = true,
            RendererContractWorkQueue *r_deferred_work = nullptr);
    SharedWorld *_get_world_for_instance(ObjectID p_node_id, RendererContractWorkQueue *r_deferred_work = nullptr);
    // #1700: the SharedWorld of the World3D the node is in, never created. r_in_world says whether the node resolves a
    // scenario at all. For the update and unregister paths, which only act on an existing record.
    SharedWorld *_existing_world_for_instance(ObjectID p_node_id, bool &r_in_world);
    SharedWorld *_find_world_for_instance(ObjectID p_node_id);
    SharedWorld *_get_world_for_effector(ObjectID p_effector_id);
    SharedWorld *_find_world_for_effector(ObjectID p_effector_id);
    SharedWorld *_find_world_for_renderer(const GaussianSplatRenderer *p_renderer);
    const SharedWorld *_find_world_for_renderer(const GaussianSplatRenderer *p_renderer) const;
    SharedWorld *_find_world_for_world_submission(ObjectID p_owner_id);
    const SharedWorld *_find_world_for_world_submission(ObjectID p_owner_id) const;
    static void _build_sorted_sphere_effector_payload(const SharedWorld &p_world,
            LocalVector<SphereEffectorSelection> &r_out);

    // Render-thread-safe mask builder: consumes the scene-effector filter state
    // and cached ancestor chain stored on the InstanceRecord instead of reading
    // anything back from the live Node3D. The main-thread node path keeps this
    // cache fresh via update_instance_scene_effector_filter().
    static uint32_t _build_scene_effector_mask_for_record(const InstanceRecord &p_record,
            const LocalVector<SphereEffectorSelection> &p_payload);
    // The two row shapes shared by build_instance_buffer_for_renderer and build_hlod_instance_rows_for_renderer.
    static bool _world_has_hlod_submission(const SharedWorld *p_world, uint64_t p_owner);
    // The demotion callback to queue for a refusal of p_refused_snapshot, or an empty Callable when the request is stale
    // (another owner, or a newer submission with another snapshot). world_mutex held by the caller.
    static Callable _hlod_demotion_callback_locked(const SharedWorld *p_world, uint64_t p_owner,
            const Ref<GaussianSplatHlodRuntimeData> &p_refused_snapshot);
    // world_mutex held by the caller.
    static void _build_hlod_instance_rows_locked(const SharedWorld *p_world, const Ref<ColorGradingResource> &p_renderer_default,
            LocalVector<InstanceDataGPU> &r_rows, LocalVector<InstanceGradingGPU> &r_grading, LocalVector<uint64_t> &r_asset_ids,
            LocalVector<uint64_t> &r_instance_keys, bool p_empty_world_row = false);
    static void _fill_world_identity_row(const WorldSubmissionRecord &p_record,
            const LocalVector<SphereEffectorSelection> &p_payload, InstanceDataGPU &r_entry);
    static double _deformation_visibility_margin_locked(const SharedWorld *p_world,
            const InstanceDataGPU &p_fallback_row, const gs::settings::GSWindSettings &p_wind,
            const gs::settings::GSSphereEffectorSettings &p_project, uint64_t p_pre_draw_epoch);
    static void _fill_instance_row(const InstanceRecord &p_record, const LocalVector<SphereEffectorSelection> &p_payload,
            InstanceDataGPU &r_entry);

	// Single source of truth for the SharedWorld::asset_records key. The key is
	// the FULL 64-bit ObjectID; it must never be truncated to 32 bits or two
	// assets whose ObjectIDs share the low 32 bits would alias the same record.
	static uint64_t _asset_records_key(ObjectID p_asset_object_id) {
		return p_asset_object_id;
	}

	// False also for a node that is about to be freed, itself or with an ancestor: it is never drawn again.
	static bool _is_world_submission_owner_live(ObjectID p_owner_id);
	// The worlds that were refused because another one is drawn in their scenario, all scenarios in order of arrival.
	// Protected by world_mutex. An entry stays until its world is drawn, leaves the tree, is cleared or freed, so a turn is
	// never lost and never given twice. Not part of the SharedWorld: a world that waits does not keep one alive.
	struct WaitingWorld {
		RID scenario;
		ObjectID owner_id;
		Callable slot_free_callback;
		bool visible = true;
		uint64_t hidden_msec = 0; // When it was last hidden, 0 if it never had the place.
		uint64_t hold_until_msec = 0; // Shown again right after it was hidden: until then it takes no place from a hidden world.
	};
	// Showing two worlds in turns every few frames must not build their GPU data every time: a world that comes back within
	// this time has to stay visible for as long before a hidden one makes way for it.
	static constexpr uint64_t WORLD_HOLD_MSEC = 500;
	LocalVector<WaitingWorld> waiting_worlds;
	// Who gave up the place of a scenario since the next world was told, by scenario. If it submits again before that world is
	// called (reparented, clear_world() and set_world(), an undo in the editor), it keeps the place. Protected by world_mutex.
	HashMap<RID, ObjectID> returning_worlds;
	LocalVector<Callable> busy_worlds; // The renderer was busy: the next frame asks these again. Protected by world_mutex.
	// Whose turn it is: the first visible world, otherwise the first one. If a hidden world is drawn, only a visible one.
	// Nullptr if nobody waits, or a visible world is drawn. The pointer holds until waiting_worlds changes.
	const WaitingWorld *_next_waiting_world_locked(const RID &p_scenario);
	// A hidden world with runtime edits that only the renderer has keeps its place: it would lose them.
	bool _keeps_renderer_edits_locked(SharedWorld &p_world, ObjectID p_next);
	void _make_way_for_visible_world(const WorldSubmission &p_submission);
	// Every frame while a visible world waits for a hidden one: for the end of its hold, in real time and also while the game is
	// paused, or for the end of the edits.
	void _ask_held_worlds_next_frame();
	void _on_held_world_frame();
	void _wait_for_world_slot_locked(const WorldSubmission &p_submission);
	RID _stop_waiting_locked(ObjectID p_owner_id); // The scenario it waited for, or an invalid RID.
	// Has the next waiting world of the scenario called at the end of this frame's messages, if it is anybody's turn.
	void _offer_world_slot_locked(const RID &p_scenario, ObjectID p_returning = ObjectID());
	void _call_waiting_world(const RID &p_scenario);
	// Straddles SharedWorld (reads p_world.scenario) and the record, so it stays a
	// director-level projection rather than moving into SubmissionStore. The pure
	// record-only builders (store_submission / record_has_renderable_payload /
	// build_contract) live on the store; see #610 S5.
	static void _copy_world_submission_record(const SharedWorld &p_world, const WorldSubmissionRecord &p_record,
			WorldSubmission *r_submission);
	// #611: THE RENDERER-CONTRACT BOUNDARY (instrumented).
	//
	// All three of these reach a blocking render-thread dispatch
	// (`GaussianSplatRenderer::initialize`, `set_max_splats`, `apply_submission_payload`,
	// `set_file_backed_payload_source`). The render thread can simultaneously be
	// blocked acquiring `world_mutex` inside a `*_for_renderer` builder, so
	// entering any of these with `world_mutex` held is a lock-order inversion:
	// the dispatch stalls for its full timeout and the operation is then either
	// silently dropped (`set_max_splats`) or rolled back and rejected
	// (`apply_submission_payload` returns ERR_BUSY).
	//
	// This used to be prose only. It is now checked: every entry point consults
	// `world_mutex.is_held_by_current_thread()` and counts a violation. Prefer
	// `DeferredRendererWork` over calling these under the lock.
	//
	// COMPLETENESS — PR A shipped only the first two, and `register_instance`
	// reached `GaussianSplatRenderer::initialize()` directly (blocking dispatch at
	// renderer/gaussian_splat_renderer.cpp:1613-1618), bypassing both and making
	// the counter a lower bound. `_initialize_world_renderer` closes that route:
	// it is now the only way this class calls `initialize()`. Every remaining
	// `renderer->` call in the .cpp that can dispatch is either inside one of
	// these three functions, inside `DeferredRendererWork::flush()` (which runs
	// with the lock released, by construction), or in `teardown_world_for_scenario`
	// after an explicit unlock. `tests/ci/check_renderer_contract_boundary.py`
	// fails the build if a new one appears anywhere else.
	//
	// They are non-static precisely so they can reach `world_mutex`; do not make
	// them static again without moving the check somewhere it can still run.
	void _restore_world_submission_renderer(SharedWorld &p_world,
			const GaussianSplatWorldSubmissionRuntimeStateSnapshot &p_snapshot);
	bool _apply_world_submission_to_renderer(SharedWorld &p_world, const WorldSubmissionRecord &p_record,
			const GaussianSplatWorldSubmissionRuntimeStateSnapshot &p_renderer_state);
	// #611 PR B2: the apply for `submit_world_submission`, whose result gates the
	// commit/reject decision and therefore CANNOT be deferred — a destructor has
	// no way to feed a value back into a function that already chose its return
	// value, and committing optimistically to roll back later would make that
	// `bool` a lie to GaussianSplatWorld3D.
	//
	// So instead of deferring the dispatch, the caller defers the *lock*: it
	// releases `world_mutex` before calling this and re-acquires it afterwards.
	// This takes a `Ref` and a prebuilt contract rather than a `SharedWorld &`
	// precisely because no `SharedWorld *` is valid across that gap — the world
	// may be pruned, and `worlds` may rehash, invalidating every pointer into it.
	//
	// MUST be called with `world_mutex` released. That is not merely documented:
	// the boundary check inside reports a violation if it is not, exactly as the
	// two functions above do.
	Error _apply_world_submission_contract_unlocked(const Ref<GaussianSplatRenderer> &p_renderer,
			const GaussianSplatWorldSubmissionContract &p_contract);
	// #611 PR B1: the single route from this class to
	// `GaussianSplatRenderer::initialize()`. Applies the
	// not-initialized-and-not-pending guard, then either queues the call on
	// `r_deferred_work` (the correct path — dispatch happens after the caller
	// releases `world_mutex`) or, when no queue is supplied, reports the boundary
	// violation and runs it inline, preserving historical behaviour for any
	// caller that has not been threaded yet.
	void _initialize_world_renderer(SharedWorld &p_world, RendererContractWorkQueue *r_deferred_work);
	void _report_renderer_contract_lock_violation(const char *p_site) const;
	// #610 S2: `_should_prune_world` is the conjunction of four independent
	// per-concern predicates, one per state group a later decomposition slice
	// will own (instances, sphere effectors, world submission, renderer Ref).
	// Naming them decouples the prune policy from those stores so each store can
	// be extracted without the prune logic reaching into its internals.
	bool _world_has_no_instances(const SharedWorld &p_world) const;
	bool _world_has_no_sphere_effectors(const SharedWorld &p_world) const;
	bool _world_submission_idle(const SharedWorld &p_world) const;
	bool _world_renderer_unshared(const SharedWorld &p_world) const;
	bool _should_prune_world(const SharedWorld &p_world) const;
	// #611: prune an empty SharedWorld without releasing its
	// Ref<GaussianSplatRenderer> under world_mutex. The renderer's teardown blocks
	// on a render-thread dispatch, and the render thread can itself be blocked
	// acquiring world_mutex inside a *_for_renderer builder — dropping the last
	// renderer Ref while holding the lock is a lock-order inversion (deadlock).
	// Any renderer that would be freed here is MOVED into r_deferred_release, which
	// the caller MUST declare BEFORE its `ThreadOwnedMutexLock lock(world_mutex)` so
	// the Refs drop only after the lock has been released.
	void _prune_world_if_unused(const RID &p_scenario,
			LocalVector<Ref<GaussianSplatRenderer>> &r_deferred_release);
};

#endif // GAUSSIAN_SPLAT_SCENE_DIRECTOR_H
