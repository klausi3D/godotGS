#include "gaussian_splat_node_helpers.h"

#include "gaussian_splat_node_3d.h"
#include "../core/effective_config_snapshot.h"
#include "../core/gaussian_splat_settings_manager.h"
#include "../core/gs_project_settings.h"
#include "../core/gaussian_splat_scene_director.h"
#include "../core/gaussian_streaming.h"
#include "../core/gs_project_settings.h"
#include "../core/quality_tier_config.h"
#include "../io/io_settings_utils.h"
#include "../renderer/gaussian_splat_renderer.h"
#include "../renderer/gpu_debug_utils.h"
#include "../logger/gs_logger.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/math/math_funcs.h"
#include "core/object/object.h"
#include "core/object/callable_method_pointer.h"
#include "core/os/mutex.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "core/templates/local_vector.h"
#include "core/templates/safe_refcount.h"
#include "core/variant/dictionary.h"
#include "core/variant/variant.h"
#include "../lod/lod_config.h"
#include "scene/3d/camera_3d.h"
#include "scene/main/node.h"
#include "scene/main/viewport.h"
#include "servers/rendering_server.h"

#include <cmath>

namespace {

#ifdef TESTS_ENABLED
// #1081: see GaussianSplatNodeDebugHelper::count_peer_walk_step().
SafeNumeric<uint64_t> g_peer_walk_steps;
#endif

Mutex g_renderer_settings_owner_mutex;
HashMap<ObjectID, ObjectID> g_renderer_settings_owner_lookup;

// #831: the four renderer-wide screen-space debug overlay flags, as requested by
// one node. See GaussianSplatNodeDebugHelper::push_debug_overlay_union.
struct GSDebugOverlayRequest {
    bool show_tile_grid = false;
    bool show_density_heatmap = false;
    bool show_performance_hud = false;
    bool show_residency_hud = false;

    bool operator==(const GSDebugOverlayRequest &p_other) const {
        return show_tile_grid == p_other.show_tile_grid &&
                show_density_heatmap == p_other.show_density_heatmap &&
                show_performance_hud == p_other.show_performance_hud &&
                show_residency_hud == p_other.show_residency_hud;
    }
};

// Last overlay union pushed to a given renderer, by ANY of its nodes. Keyed by
// renderer ObjectID because the state it memoizes is per-renderer: a per-node
// memo goes stale as soon as a peer writes a different union.
Mutex g_debug_overlay_push_mutex;
HashMap<ObjectID, GSDebugOverlayRequest> g_debug_overlay_last_push;

// Called with g_debug_overlay_push_mutex held, only when a renderer is seen for
// the first time (i.e. once per renderer), so the walk is not a hot path.
// ObjectIDs are never reused, so an entry whose ObjectID no longer resolves
// belongs to a freed renderer and can never be matched again.
static void _prune_dead_debug_overlay_push_records() {
    if (g_debug_overlay_last_push.size() < 8) {
        return;
    }
    LocalVector<ObjectID> dead;
    for (const KeyValue<ObjectID, GSDebugOverlayRequest> &entry : g_debug_overlay_last_push) {
        if (!ObjectDB::get_instance(entry.key)) {
            dead.push_back(entry.key);
        }
    }
    for (uint32_t i = 0; i < dead.size(); i++) {
        g_debug_overlay_last_push.erase(dead[i]);
    }
}

// #839 round 5: commit a computed union to the renderer PER COMPONENT.
//
// The memo is the record of what the union machinery last AUTHORED on this
// renderer (rounds 3/4), and it is authored one flag at a time: these four are
// independent renderer-wide diagnostics, not one value. Rounds 2-4 compared the
// whole GSDebugOverlayRequest but wrote all four flags, so ANY component moving
// re-asserted the node union over the other three. A
// GaussianSplatRenderer::set_debug_show_density_heatmap(true) taken through the
// bound API -- while every node's heatmap request is false -- was therefore
// reverted as collateral the moment some node toggled its tile grid: #831 part 2's
// clobber, one component over. Compare and write each component against its own
// last authored value instead, so a component the union never moved is left
// exactly as its last writer set it.
//
// An ABSENT record is an all-false authored record, not "unknown": the renderer's
// own defaults for all four are false (RenderDebugState), so a renderer nobody has
// pushed to has been authored all-false by construction. That makes the very first
// push write only the components it actually turns on, which closes the same hole
// at the memo-establishment boundary -- a renderer-side write made before any node
// ever pushed is no longer clobbered by that first push either.
//
// This does not make the flags uncontrollable from a node: a component the nodes
// DID author is still written on both edges, including the retraction to false
// when the last requesting node leaves (round 3's 1 -> 0 convergence).
//
// Returns true when at least one component was actually written, which is also the
// condition for the HUD fan-out: an unchanged union has nothing to tell peers.
static bool _commit_debug_overlay_union(GaussianSplatRenderer *p_renderer, const GSDebugOverlayRequest &p_request) {
    if (!p_renderer) {
        return false;
    }

    const ObjectID renderer_id = p_renderer->get_instance_id();
    GSDebugOverlayRequest authored;
    {
        MutexLock lock(g_debug_overlay_push_mutex);
        const GSDebugOverlayRequest *last = g_debug_overlay_last_push.getptr(renderer_id);
        if (last) {
            authored = *last;
        } else {
            _prune_dead_debug_overlay_push_records();
        }
        g_debug_overlay_last_push[renderer_id] = p_request;
    }

    if (authored == p_request) {
        return false;
    }
    GaussianSplatSceneDirector::rest_render_thread();

    bool wrote_any = false;
    if (p_request.show_tile_grid != authored.show_tile_grid) {
        p_renderer->set_debug_show_tile_grid(p_request.show_tile_grid);
        wrote_any = true;
    }
    if (p_request.show_density_heatmap != authored.show_density_heatmap) {
        p_renderer->set_debug_show_density_heatmap(p_request.show_density_heatmap);
        wrote_any = true;
    }
    if (p_request.show_performance_hud != authored.show_performance_hud) {
        p_renderer->set_debug_show_performance_hud(p_request.show_performance_hud);
        wrote_any = true;
    }
    if (p_request.show_residency_hud != authored.show_residency_hud) {
        p_renderer->set_debug_show_residency_hud(p_request.show_residency_hud);
        wrote_any = true;
    }
    return wrote_any;
}

// #839 round 7: the nodes BOUND to a renderer -- a strictly larger set than the
// nodes the scene director holds an instance record for.
//
// GaussianSplatNode3D::_register_shared_renderer() returns BEFORE
// _register_instance_in_director() when the node has no splat asset, no
// renderer_data and no runtime asset. Such a node is still bound to the world's
// shared renderer -- GaussianSplatNodeRendererHelper::ensure_renderer() only
// requires is_inside_world(), and GaussianSplatSceneDirector::get_shared_renderer()
// creates that renderer lazily with no data -- and it still exposes the four
// renderer-wide overlay properties. Sourcing the overlay union from
// collect_instance_node_ids_for_renderer() alone therefore handed every data-less
// node an EMPTY peer list: each one seeded the union from its own four flags
// alone, so whichever pushed last retracted the other's request. That is
// last-writer-wins -- the exact defect #831 exists to remove -- surviving in the
// one node shape the director cannot see.
//
// This is a node-layer map rather than a director registration on purpose. A
// director instance record is RENDER content: it feeds culling, LOD, transforms,
// the instance store and get_instance_count_for_renderer() (which in turn gates
// the shared-content painterly path). A node with no data is none of those
// things, and promoting it to one in order to fix a diagnostic flag would change
// behaviour far outside this contract. The binding such a node DOES have is its
// `renderer` Ref, and that -- nothing more -- is what this records.
//
// ===========================================================================
// INVARIANT (#839 round 8) -- read this before adding or moving any write.
//
//   A node has a record in g_renderer_bound_nodes for exactly as long as it is
//   BOUND to that renderer. The record's lifetime tracks the node's `renderer`
//   Ref and NOTHING ELSE. It is created when the node binds a renderer, and
//   removed ONLY when the node unbinds: it drops the Ref, leaves the tree,
//   leaves the world, or rebinds to a different renderer.
//
//   It is entirely INDEPENDENT of whether the node currently has content. A
//   node with no splat asset, no renderer_data and no runtime asset is bound
//   just as much as a loaded one -- that is the whole reason this map exists --
//   so gaining, losing or swapping content must never add or remove a record.
//
// The writes that satisfy it, and the complete set of them:
//
//   BIND   GaussianSplatNodeRendererHelper::ensure_renderer() -- the only place
//          `owner.renderer` is ever assigned. Idempotent, and re-reached on
//          every enter-tree / enter-world, so a node that detached and came
//          back re-registers itself.
//   UNBIND GaussianSplatNode3D::_unbind_renderer_binding_record(), called from
//          NOTIFICATION_EXIT_TREE, NOTIFICATION_EXIT_WORLD and
//          NOTIFICATION_PREDELETE (before `renderer.unref()`, the only place
//          the Ref is ever released) -- and from nowhere else.
//
// Round 7 hung the UNBIND off GaussianSplatNode3D::_unregister_shared_renderer()
// instead. That was wrong, and the reviewer caught it: that function removes the
// DIRECTOR'S CONTENT RECORD, and content-lifecycle paths call it on a node that
// is still bound and still in the tree -- GaussianSplatNodeAssetHelper::clear_asset()
// and GaussianSplatNodeRendererHelper::upload_asset_to_renderer() with nothing
// to upload, i.e. `set_splat_asset(null)`. Coupling the two erased the node from
// BOTH halves of the union (the director dropped its instance record, this map
// dropped its binding record) while it was still a legitimate overlay
// requester, and ensure_renderer() does not re-run on that path -- so the next
// peer's completed walk reported the vanished node's component false and the
// per-component authored memo legitimately cleared it on the renderer.
//
// The UNBIND has to be an explicit call and cannot be derived from node state:
// during NOTIFICATION_EXIT_TREE the departing node still reports
// is_inside_tree() == true (Node::_propagate_exit_tree clears the flag only
// after the notification returns), so the eligibility filter below cannot
// recognise it on its own -- exactly the reason the director's own walk removes
// the instance record explicitly too. The filter below is therefore a safety
// net for stale entries, not the mechanism.
// ===========================================================================
//
// #1081: the per-renderer record is a HashSet, so a bind or unbind is O(1)
// instead of a linear scan of every node already bound to that renderer. Its
// iteration order is the one the LocalVector it replaces had (insert appends,
// erase moves the last key into the hole, like remove_at_unordered()), and no
// consumer depends on that order anyway: the overlay union is an OR.
Mutex g_renderer_bound_nodes_mutex;
HashMap<ObjectID, HashSet<ObjectID>> g_renderer_bound_nodes;

static void _note_renderer_bound_node(ObjectID p_renderer_id, ObjectID p_node_id) {
    if (p_renderer_id == ObjectID() || p_node_id == ObjectID()) {
        return;
    }
    MutexLock lock(g_renderer_bound_nodes_mutex);
    GS_COUNT_PEER_WALK_STEP();
    g_renderer_bound_nodes[p_renderer_id].insert(p_node_id);
}

static void _forget_renderer_bound_node(ObjectID p_renderer_id, ObjectID p_node_id) {
    if (p_renderer_id == ObjectID() || p_node_id == ObjectID()) {
        return;
    }
    MutexLock lock(g_renderer_bound_nodes_mutex);
    HashSet<ObjectID> *nodes = g_renderer_bound_nodes.getptr(p_renderer_id);
    if (!nodes) {
        return;
    }
    GS_COUNT_PEER_WALK_STEP();
    nodes->erase(p_node_id);
    if (nodes->is_empty()) {
        // ObjectIDs are never reused, so a renderer whose last bound node left
        // can be dropped outright rather than accumulating an empty bucket.
        g_renderer_bound_nodes.erase(p_renderer_id);
    }
}

// The peer set the overlay union is computed over: the director's instance
// records PLUS the renderer-bound nodes it has no record for. Every added node is
// re-validated against the same eligibility the director's registration enforces
// -- alive, in the tree, in a world, and still bound to THIS renderer -- so a
// stale entry can contribute nothing even if it were to outlive its node.
static void _collect_overlay_union_peer_ids(const GaussianSplatRenderer *p_renderer,
        LocalVector<ObjectID> &r_peer_ids) {
    r_peer_ids.clear();
    if (!p_renderer) {
        return;
    }

    if (GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton()) {
        // collect_instance_node_ids_for_renderer takes world_mutex and returns
        // ObjectIDs, so the resolve below cannot act on a freed node. Every
        // caller reaches this holding no director lock -- the same contract
        // GaussianSplatNode3D::_notify_renderer_peers_shared_state_changed
        // documents for the identical walk.
        director->collect_instance_node_ids_for_renderer(p_renderer, r_peer_ids);
    }

    LocalVector<ObjectID> bound_ids;
    {
        MutexLock lock(g_renderer_bound_nodes_mutex);
        if (const HashSet<ObjectID> *nodes = g_renderer_bound_nodes.getptr(p_renderer->get_instance_id())) {
            bound_ids.reserve(nodes->size());
            for (const ObjectID &bound_id : *nodes) {
                bound_ids.push_back(bound_id);
            }
        }
    }
    if (bound_ids.is_empty()) {
        return;
    }

    // #1081: de-duplicate through a hash set. This used to scan r_peer_ids for
    // every bound id, O(k^2) per call, and every registration made every peer
    // call it, so adding N nodes cost O(N^4) overall.
    HashSet<ObjectID> listed;
    listed.reserve(r_peer_ids.size() + bound_ids.size());
    for (uint32_t i = 0; i < r_peer_ids.size(); i++) {
        GS_COUNT_PEER_WALK_STEP();
        listed.insert(r_peer_ids[i]);
    }

    for (uint32_t i = 0; i < bound_ids.size(); i++) {
        GS_COUNT_PEER_WALK_STEP();
        const ObjectID bound_id = bound_ids[i];
        if (listed.has(bound_id)) {
            continue;
        }
        GaussianSplatNode3D *node = Object::cast_to<GaussianSplatNode3D>(ObjectDB::get_instance(bound_id));
        if (!node || !node->is_inside_tree() || !node->is_inside_world()) {
            continue;
        }
        if (node->get_renderer().ptr() != p_renderer) {
            continue;
        }
        listed.insert(bound_id);
        r_peer_ids.push_back(bound_id);
    }
}

static bool _settings_owner_is_live(ObjectID p_owner_id) {
    if (p_owner_id == ObjectID()) {
        return false;
    }
    Object *owner_obj = ObjectDB::get_instance(p_owner_id);
    return Object::cast_to<GaussianSplatNode3D>(owner_obj) != nullptr;
}

static bool _claim_renderer_settings_owner(ObjectID p_renderer_id, ObjectID p_owner_id) {
    if (p_renderer_id == ObjectID() || p_owner_id == ObjectID()) {
        return false;
    }

    MutexLock lock(g_renderer_settings_owner_mutex);
    ObjectID *existing_owner = g_renderer_settings_owner_lookup.getptr(p_renderer_id);
    if (!existing_owner) {
        g_renderer_settings_owner_lookup.insert(p_renderer_id, p_owner_id);
        return true;
    }
    if (*existing_owner == p_owner_id) {
        return true;
    }
    if (!_settings_owner_is_live(*existing_owner)) {
        *existing_owner = p_owner_id;
        return true;
    }
    return false;
}

static void _release_renderer_settings_owner(ObjectID p_renderer_id, ObjectID p_owner_id) {
    if (p_renderer_id == ObjectID()) {
        return;
    }

    MutexLock lock(g_renderer_settings_owner_mutex);
    ObjectID *existing_owner = g_renderer_settings_owner_lookup.getptr(p_renderer_id);
    if (!existing_owner) {
        return;
    }
    if (*existing_owner == p_owner_id || !_settings_owner_is_live(*existing_owner)) {
        g_renderer_settings_owner_lookup.erase(p_renderer_id);
    }
}

// Read the settings-owner lease WITHOUT claiming it. _claim_renderer_settings_owner
// takes the lease when it is free, which is exactly what a read-only observer must
// not do; the HUD election below only wants to know whether a settings owner
// already exists so it can prefer that node.
static ObjectID _peek_renderer_settings_owner(ObjectID p_renderer_id) {
    if (p_renderer_id == ObjectID()) {
        return ObjectID();
    }

    MutexLock lock(g_renderer_settings_owner_mutex);
    const ObjectID *existing_owner = g_renderer_settings_owner_lookup.getptr(p_renderer_id);
    if (!existing_owner || !_settings_owner_is_live(*existing_owner)) {
        return ObjectID();
    }
    return *existing_owner;
}

// #839 round 4, thread 1: can this node host the renderer's debug HUD control?
//
// Deliberately weaker than GaussianSplatNodeRendererHelper::can_apply_renderer_settings():
// drawing a CanvasLayer of renderer-wide statistics needs a node that is in the
// tree and bound to the renderer, and nothing else. It does NOT need the node to
// own the renderer's scene data, and it does NOT need the node to have local
// source data of its own.
//
// #839 round 6: ...and it must be in p_viewport. The HUD control is a CanvasLayer
// parented to the node, and CanvasLayer::_notification(NOTIFICATION_ENTER_TREE)
// attaches itself to Node::get_viewport() (scene/main/canvas_layer.cpp), so the
// control is only ever visible in the hosting node's own viewport. A peer in a
// different viewport therefore cannot host "the" HUD on that viewport's behalf.
static bool _node_can_host_debug_hud(GaussianSplatNode3D *p_node, const GaussianSplatRenderer *p_renderer,
        const Viewport *p_viewport) {
    if (!p_node || !p_renderer || !p_viewport) {
        return false;
    }
    if (!p_node->is_inside_tree() || !p_node->is_inside_world()) {
        return false;
    }
    if (p_node->get_viewport() != p_viewport) {
        return false;
    }
    return p_node->get_renderer().ptr() == p_renderer;
}

// #839 round 4, thread 1 / round 6: elect the ONE node that draws p_renderer's
// debug HUD IN p_viewport.
//
// The election is keyed by (renderer, viewport), not by renderer alone. A
// GaussianSplatRenderer is shared per World3D
// (director->get_shared_renderer(node->get_world_3d())), and a World3D is shared
// by every viewport that does not opt into use_own_world_3d -- two SubViewports
// under the same parent inherit it by default (Viewport::find_world_3d() walks to
// the parent). Those viewports' nodes therefore resolve the SAME renderer. Under a
// renderer-only election exactly one of them wins, and because the HUD control is
// a CanvasLayer bound to its host node's viewport, the HUD then appears in that
// one viewport and is missing from every other viewport rendering the same world,
// with no way to ask for it. Keying by viewport as well gives each viewport its
// own owner; keying by viewport *and* renderer keeps the uniqueness that stops N
// peers in ONE viewport from stacking N identical overlays in the same corner.
//
// The four renderer-wide HUD flags are unioned over the renderer's peers (#831),
// so without a unique owner N peers would stack N identical overlays in the same
// corner. Round 2 used the settings-owner lease for that uniqueness, because it
// is already unique per renderer. That predicate is wrong for a renderer that a
// GaussianSplatWorld3D submission also feeds: apply_world_submission_contract()
// installs the WORLD's GaussianData as the renderer's scene data, so
// can_apply_renderer_settings() rejects every node whose data does not match it
// (render_data_orchestrator.cpp::apply_world_submission_contract ->
// gaussian_splat_node_helpers.cpp::can_apply_renderer_settings). There is then no
// eligible node at all: the flags go true on the renderer and every node refuses
// or destroys the control, so enabling a HUD renders nothing, permanently.
//
// This is a HUD-specific election, not a second lease, so there is no lifetime to
// manage and no claim to release: it is a pure function of (settings owner,
// director registration order, eligibility, viewport), evaluated identically by
// every node that asks about the same viewport. Whoever evaluates first therefore
// gets the same answer as whoever evaluates last, which is what makes "exactly one
// HUD per viewport" hold.
//
// The settings owner is PREFERRED rather than required, so on a renderer that has
// one the HUD stays on the same node it was on before this change; the first
// eligible registered node is the fallback for the world-backed case where the
// lease is unowned, and also for every viewport the (renderer-wide, hence single)
// settings owner does not live in.
static ObjectID _elect_debug_hud_owner(const GaussianSplatRenderer *p_renderer, const Viewport *p_viewport) {
    if (!p_renderer || !p_viewport) {
        return ObjectID();
    }
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!director) {
        return ObjectID();
    }

    // Same locking contract as push_debug_overlay_union(): every caller reaches
    // this holding no director lock.
    LocalVector<ObjectID> peer_ids;
    director->collect_instance_node_ids_for_renderer(p_renderer, peer_ids);

    const ObjectID settings_owner = _peek_renderer_settings_owner(p_renderer->get_instance_id());
    ObjectID first_eligible;
    for (uint32_t i = 0; i < peer_ids.size(); i++) {
        GS_COUNT_PEER_WALK_STEP();
        GaussianSplatNode3D *peer = Object::cast_to<GaussianSplatNode3D>(ObjectDB::get_instance(peer_ids[i]));
        if (!_node_can_host_debug_hud(peer, p_renderer, p_viewport)) {
            continue;
        }
        if (peer_ids[i] == settings_owner) {
            return settings_owner;
        }
        if (first_eligible == ObjectID()) {
            first_eligible = peer_ids[i];
        }
    }
    return first_eligible;
}

static GaussianSplatRenderer::DebugPreviewMode _node_debug_draw_to_renderer_preview_mode(GaussianSplatNode3D::DebugDrawMode p_mode) {
    switch (p_mode) {
        case GaussianSplatNode3D::DEBUG_DRAW_OFF:
            return GaussianSplatRenderer::DEBUG_PREVIEW_OFF;
        case GaussianSplatNode3D::DEBUG_DRAW_WIREFRAME:
            return GaussianSplatRenderer::DEBUG_PREVIEW_WIREFRAME;
        case GaussianSplatNode3D::DEBUG_DRAW_POINTS:
            return GaussianSplatRenderer::DEBUG_PREVIEW_POINTS;
        case GaussianSplatNode3D::DEBUG_DRAW_HEATMAP:
            return GaussianSplatRenderer::DEBUG_PREVIEW_HEATMAP;
        default:
            return GaussianSplatRenderer::DEBUG_PREVIEW_OFF;
    }
}

static bool _is_renderer_shared_with_other_content(GaussianSplatNode3D &p_owner) {
    Ref<GaussianSplatRenderer> renderer = p_owner.get_renderer();
    if (!renderer.is_valid()) {
        return false;
    }
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!director) {
        return false;
    }
    const GaussianSplatRenderer *renderer_ptr = renderer.ptr();
    if (director->get_instance_count_for_renderer(renderer_ptr) > 1u) {
        return true;
    }
    return director->has_world_submission_for_renderer(renderer_ptr);
}

static String _quality_preset_name(GaussianSplatNode3D::QualityPreset p_preset) {
	switch (p_preset) {
		case GaussianSplatNode3D::QUALITY_PERFORMANCE:
			return "Performance";
		case GaussianSplatNode3D::QUALITY_BALANCED:
			return "Balanced";
		case GaussianSplatNode3D::QUALITY_QUALITY:
			return "Quality";
		case GaussianSplatNode3D::QUALITY_CUSTOM:
		default:
			return "Custom";
	}
}

static String _quality_value_source_label(GaussianSplatNode3D::QualityPreset p_preset) {
	if (p_preset == GaussianSplatNode3D::QUALITY_CUSTOM) {
		return "node property";
	}
	return vformat("quality preset '%s'", _quality_preset_name(p_preset));
}

} // namespace

void GaussianSplatNodeAssetHelper::update_asset() {
    if (!owner.splat_asset.is_valid()) {
        return;
    }

    const GaussianSplatAsset::PayloadSnapshot asset_snapshot = owner.splat_asset->capture_payload_snapshot();
    owner.total_splat_count = asset_snapshot.splat_count;

    // Read import settings from asset metadata
    Dictionary import_metadata = asset_snapshot.import_metadata;
    if (import_metadata.has(StringName("enable_lod"))) {
        owner.asset_lod_enabled = (bool)import_metadata[StringName("enable_lod")];
    } else {
        owner.asset_lod_enabled = true; // Default to enabled
    }
    if (import_metadata.has(StringName("optimize_for_gpu"))) {
        owner.asset_optimize_for_gpu = (bool)import_metadata[StringName("optimize_for_gpu")];
    } else {
        owner.asset_optimize_for_gpu = true; // Default to enabled
    }

    if (GaussianSplatting::is_debug_resource_logging_enabled()) {
        GS_LOG_STREAMING_DEBUG(vformat("[ASSET-HELPER] update_asset: enable_lod=%s, optimize_for_gpu=%s",
                owner.asset_lod_enabled ? "true" : "false",
                owner.asset_optimize_for_gpu ? "true" : "false"));
    }

    const bool bounds_dirty = import_metadata.has(StringName("bounds_dirty")) && (bool)import_metadata[StringName("bounds_dirty")];

    bool used_cached_bounds = false;
    if (!bounds_dirty && import_metadata.has(StringName("bounds"))) {
        const Variant bounds_var = import_metadata[StringName("bounds")];
        if (bounds_var.get_type() == Variant::AABB) {
            AABB cached_bounds = bounds_var;
            if (cached_bounds.size != Vector3()) {
                owner.local_aabb = cached_bounds;
                used_cached_bounds = true;
            }
        }
    }

    const PackedFloat32Array &positions = asset_snapshot.positions;
    const PackedFloat32Array &scales = asset_snapshot.scales;
    bool recomputed_bounds = false;
    if (!used_cached_bounds && positions.size() >= 3) {
        Vector3 min_pos = Vector3(INFINITY, INFINITY, INFINITY);
        Vector3 max_pos = Vector3(-INFINITY, -INFINITY, -INFINITY);

        // Compute max scale extent to inflate bounds conservatively.
        // This prevents early culling of splats with large scales.
        float max_scale_extent = 0.0f;
        const int splat_count = positions.size() / 3;
        const bool has_scales = scales.size() >= splat_count * 3;

        for (int i = 0; i < splat_count; i++) {
            Vector3 pos(positions[i * 3], positions[i * 3 + 1], positions[i * 3 + 2]);
            min_pos = min_pos.min(pos);
            max_pos = max_pos.max(pos);

            if (has_scales) {
                // Conservative: use max component of scale as radius extent.
                float sx = std::abs(scales[i * 3]);
                float sy = std::abs(scales[i * 3 + 1]);
                float sz = std::abs(scales[i * 3 + 2]);
                float local_max = MAX(sx, MAX(sy, sz));
                max_scale_extent = MAX(max_scale_extent, local_max);
            }
        }

        // Inflate bounds by the maximum splat scale (conservative, avoids per-splat rotation).
        // Multiply by a factor to account for Gaussian tails visible beyond 1-sigma.
        const float scale_multiplier = 3.0f; // ~3-sigma covers 99.7% of Gaussian
        Vector3 inflation(max_scale_extent * scale_multiplier, max_scale_extent * scale_multiplier, max_scale_extent * scale_multiplier);
        min_pos -= inflation;
        max_pos += inflation;

        owner.local_aabb = AABB(min_pos, max_pos - min_pos);
        recomputed_bounds = true;
    }

    // If we recomputed bounds from raw buffers, refresh cached metadata and
    // clear bounds_dirty so later asset refreshes can use the fast cached path.
    if (recomputed_bounds && (bounds_dirty || !import_metadata.has(StringName("bounds")))) {
        import_metadata[StringName("bounds")] = owner.local_aabb;
        import_metadata[StringName("bounds_dirty")] = false;
        owner.splat_asset->set_import_metadata(import_metadata);
    }

    double total_bytes = 0.0;
    total_bytes += double(positions.size()) * sizeof(float);
    total_bytes += double(asset_snapshot.colors.size()) * sizeof(Color);
    total_bytes += double(asset_snapshot.scales.size()) * sizeof(float);
    total_bytes += double(asset_snapshot.rotations.size()) * sizeof(float);
    total_bytes += double(asset_snapshot.sh_dc_coefficients.size()) * sizeof(float);
    total_bytes += double(asset_snapshot.sh_first_order_coefficients.size()) * sizeof(float);
    total_bytes += double(asset_snapshot.sh_high_order_coefficients.size()) * sizeof(float);
    total_bytes += double(asset_snapshot.opacity_logits.size()) * sizeof(float);
    total_bytes += double(asset_snapshot.palette_ids.size()) * sizeof(int32_t);
    total_bytes += double(asset_snapshot.painterly_flags.size()) * sizeof(int32_t);
    total_bytes += double(asset_snapshot.normals.size()) * sizeof(float);
    total_bytes += double(asset_snapshot.brush_axes.size()) * sizeof(float);
    total_bytes += double(asset_snapshot.stroke_ages.size()) * sizeof(float);
    owner.gpu_memory_mb = total_bytes / (1024.0 * 1024.0);

    owner._update_bounds();
    owner._update_quality_settings();
    owner._apply_painterly_settings();
    owner._mark_render_state_dirty();
    owner._ensure_gaussian_base();
    owner._sync_gaussian_storage();
    owner._update_render_instance();
    owner._register_shared_renderer();
}

void GaussianSplatNodeAssetHelper::clear_asset() {
    owner.visible_splat_count = 0;
    owner.total_splat_count = 0;
    owner.gpu_memory_mb = 0.0f;
    owner.asset_lod_enabled = true;
    owner.asset_optimize_for_gpu = true;

    owner.renderer_helper.release_renderer_settings_ownership();
    owner._unregister_shared_renderer();
    owner.renderer_data.unref();
    owner.runtime_asset.unref();
    owner._mark_render_state_dirty();
    owner._apply_renderer_settings();

    owner.render_instance.set_visible(false);

    owner._release_gaussian_base();
}

Viewport *GaussianSplatNodeViewportHelper::find_editor_scene_viewport() const {
    Engine *engine = Engine::get_singleton();
    if (!engine || !engine->is_editor_hint()) {
        return owner.get_viewport();
    }

    Viewport *viewport = owner.get_viewport();
    Viewport *best_with_camera = nullptr;
    int32_t best_area = -1;

    for (Viewport *current = viewport; current; current = Object::cast_to<Viewport>(current->get_parent())) {
        Size2i size = current->get_visible_rect().size;
        const int32_t area = size.x * size.y;
        const bool has_camera = current->get_camera_3d() != nullptr;

#ifdef DEBUG_ENABLED
        String candidate = "[GaussianSplatNode3D] Viewport candidate '" + String(current->get_name()) + "' size=" +
                itos(size.x) + "x" + itos(size.y) + " camera=" + (has_camera ? "true" : "false") +
                " area=" + itos(area);
        GS_LOG_RENDERER_DEBUG(candidate);
#endif

        if (has_camera && area > best_area) {
            best_area = area;
            best_with_camera = current;
        }
    }

    if (best_with_camera) {
#ifdef DEBUG_ENABLED
        Size2i size = best_with_camera->get_visible_rect().size;
        String selected = "[GaussianSplatNode3D] Selected scene viewport '" + String(best_with_camera->get_name()) +
                "' size=" + itos(size.x) + "x" + itos(size.y);
        GS_LOG_RENDERER_DEBUG(selected);
#endif
        return best_with_camera;
    }

    Viewport *largest_viewport = viewport;
    best_area = -1;
    for (Viewport *current = viewport; current; current = Object::cast_to<Viewport>(current->get_parent())) {
        Size2i size = current->get_visible_rect().size;
        const int32_t area = size.x * size.y;
        if (area > best_area) {
            best_area = area;
            largest_viewport = current;
        }
    }

    return largest_viewport ? largest_viewport : viewport;
}

void GaussianSplatNodeViewportHelper::update_cached_render_target(Viewport *p_viewport) {
    if (p_viewport != owner.observed_viewport) {
        disconnect_viewport_observers();

        if (!p_viewport) {
            return;
        }

        connect_viewport_observers(p_viewport);
    } else if (!p_viewport) {
        disconnect_viewport_observers();
        return;
    }

    if (!p_viewport) {
        return;
    }

    ensure_viewport_texture_binding(p_viewport);

    // #1092: this runs every frame. Once READY, the render target and its texture
    // do not change for the viewport's lifetime: RendererViewport::viewport_initialize()
    // creates the render target once, and TextureStorage::_update_render_target()
    // keeps rt->texture across resizes. Re-query only when the viewport, its RID or
    // its visible size changed (size_changed also invalidates the cache), so a
    // steady frame makes no RenderingServer getter call and, under thread_model=2,
    // no main/render-thread sync.
    if (is_cached_render_target_current(p_viewport)) {
        return;
    }

    GaussianSplatNode3D::ViewportTextureState previous_state = owner.viewport_texture_state;
    bool ready = acquire_viewport_render_target(p_viewport);

    if (ready) {
#ifdef DEBUG_ENABLED
        if (owner.cached_viewport_render_target.is_valid() &&
                previous_state != GaussianSplatNode3D::ViewportTextureState::READY) {
            GS_LOG_RENDERER_DEBUG(vformat("[GaussianSplatNode3D] Cached viewport render target RID (rid=%s).",
                    itos(owner.cached_viewport_render_target.get_id())));
        }
#endif
        if (previous_state != GaussianSplatNode3D::ViewportTextureState::READY) {
            owner.viewport_texture_missing_reported = false;
            owner._queue_first_frame_render();
        }
    } else {
        if (owner.viewport_texture_state == GaussianSplatNode3D::ViewportTextureState::WAITING_FOR_TEXTURE) {
#ifdef DEBUG_ENABLED
            if (previous_state == GaussianSplatNode3D::ViewportTextureState::READY) {
                GS_LOG_RENDERER_DEBUG("[GaussianSplatNode3D] Viewport render target lost; waiting for recreation.");
            }
#endif
            queue_viewport_bootstrap();
            if (!owner.viewport_texture_missing_reported) {
                GS_LOG_RENDERER_WARN(vformat("[GaussianSplatNode3D] Viewport render target unavailable for node '%s'. Waiting for first frame.",
                        owner.get_name()));
                owner.viewport_texture_missing_reported = true;
            }
        }
    }
}

bool GaussianSplatNodeViewportHelper::acquire_viewport_render_target(Viewport *p_viewport) {
    if (!p_viewport) {
        owner.cached_viewport_id = ObjectID();
        owner.cached_viewport_render_target = RID();
        owner.cached_viewport_render_texture = RID();
        owner.cached_viewport_size = Vector2i();
        owner.cached_viewport_rid = RID();
        owner.cached_viewport_acquired_size = Vector2i();
        owner.viewport_texture_state = GaussianSplatNode3D::ViewportTextureState::INACTIVE;
        owner.viewport_texture_missing_reported = false;
        owner.first_frame_render_deferred = false;
        return false;
    }

    owner.cached_viewport_id = p_viewport->get_instance_id();

    Size2i viewport_size = p_viewport->get_visible_rect().size;
    if (viewport_size.x <= 0 || viewport_size.y <= 0) {
        viewport_size = Size2i(1, 1);
    }
    owner.cached_viewport_size = Vector2i(viewport_size.x, viewport_size.y);

    RID render_target;
    RID render_texture;
    RenderingServer *rs = RS::get_singleton();
    if (rs) {
        query_viewport_render_target(rs, p_viewport->get_viewport_rid(), render_target, render_texture);
    }

#ifdef DEBUG_ENABLED
    Node *parent = p_viewport->get_parent();
    String bind_message = "[GaussianSplatNode3D] Binding viewport '" + String(p_viewport->get_name()) + "' (parent='" +
            String(parent ? parent->get_name() : StringName("<null>")) + "') size=" + itos(viewport_size.x) + "x" +
            itos(viewport_size.y) + " camera=" + (p_viewport->get_camera_3d() ? "true" : "false") +
            " target_rid=" + itos(render_target.is_valid() ? int64_t(render_target.get_id()) : int64_t(-1));
    GS_LOG_RENDERER_DEBUG(bind_message);
#endif

    if (!render_target.is_valid() && owner.cached_viewport_texture.is_valid()) {
        render_texture = owner.cached_viewport_texture->get_rid();
    }

    if (render_target.is_valid()) {
        commit_acquired_render_target(p_viewport, viewport_size, render_target, render_texture);
        return true;
    }

    owner.cached_viewport_render_target = RID();
    owner.cached_viewport_render_texture = RID();
    owner.cached_viewport_rid = RID();
    owner.cached_viewport_acquired_size = Vector2i();
    owner.viewport_texture_state = GaussianSplatNode3D::ViewportTextureState::WAITING_FOR_TEXTURE;
    owner.first_frame_render_deferred = false;
    return false;
}

void GaussianSplatNodeViewportHelper::query_viewport_render_target(RenderingServer *p_rs, const RID &p_viewport_rid,
        RID &r_render_target, RID &r_render_texture) {
    r_render_target = RID();
    r_render_texture = RID();
    if (!p_rs || !p_viewport_rid.is_valid()) {
        return;
    }
#ifdef TESTS_ENABLED
    owner.viewport_render_target_query_count++;
#endif
    r_render_target = p_rs->viewport_get_render_target(p_viewport_rid);
    r_render_texture = p_rs->viewport_get_texture(p_viewport_rid);
}

bool GaussianSplatNodeViewportHelper::is_cached_render_target_current(Viewport *p_viewport) const {
    if (!p_viewport || p_viewport != owner.observed_viewport) {
        return false;
    }
    if (owner.viewport_texture_state != GaussianSplatNode3D::ViewportTextureState::READY ||
            !owner.cached_viewport_render_target.is_valid()) {
        return false;
    }
    if (owner.cached_viewport_id != p_viewport->get_instance_id() ||
            owner.cached_viewport_rid != p_viewport->get_viewport_rid()) {
        return false;
    }
    // Belt and braces next to the size_changed observer: a visible-size change
    // that did not reach on_viewport_size_changed() still forces a re-query.
    Size2i viewport_size = p_viewport->get_visible_rect().size;
    if (viewport_size.x <= 0 || viewport_size.y <= 0) {
        viewport_size = Size2i(1, 1);
    }
    return owner.cached_viewport_acquired_size == Vector2i(viewport_size.x, viewport_size.y);
}

void GaussianSplatNodeViewportHelper::commit_acquired_render_target(Viewport *p_viewport, const Vector2i &p_visible_size,
        const RID &p_render_target, const RID &p_render_texture) {
    owner.cached_viewport_id = p_viewport->get_instance_id();
    owner.cached_viewport_rid = p_viewport->get_viewport_rid();
    owner.cached_viewport_acquired_size = p_visible_size;
    owner.cached_viewport_render_target = p_render_target;
    owner.cached_viewport_render_texture = p_render_texture;
    owner.viewport_texture_state = GaussianSplatNode3D::ViewportTextureState::READY;
    owner.viewport_texture_missing_reported = false;
}

void GaussianSplatNodeViewportHelper::connect_viewport_observers(Viewport *p_viewport) {
    if (!p_viewport) {
        return;
    }

    owner.observed_viewport = p_viewport;
    owner.viewport_texture_state = GaussianSplatNode3D::ViewportTextureState::WAITING_FOR_TEXTURE;
    owner.viewport_texture_missing_reported = false;
    owner.first_frame_render_deferred = false;

    Callable size_changed_callable = callable_mp(&owner, &GaussianSplatNode3D::_on_viewport_size_changed);
    if (!p_viewport->is_connected("size_changed", size_changed_callable)) {
        p_viewport->connect("size_changed", size_changed_callable, Object::CONNECT_REFERENCE_COUNTED);
    }

    Callable exited_callable = callable_mp(&owner, &GaussianSplatNode3D::_on_observed_viewport_exited);
    if (!p_viewport->is_connected(SceneStringName(tree_exited), exited_callable)) {
        p_viewport->connect(SceneStringName(tree_exited), exited_callable, Object::CONNECT_REFERENCE_COUNTED);
    }

    ensure_viewport_texture_binding(p_viewport);
}

void GaussianSplatNodeViewportHelper::disconnect_viewport_observers() {
    if (owner.observed_viewport) {
        Callable size_changed_callable = callable_mp(&owner, &GaussianSplatNode3D::_on_viewport_size_changed);
        if (owner.observed_viewport->is_connected("size_changed", size_changed_callable)) {
            owner.observed_viewport->disconnect("size_changed", size_changed_callable);
        }

        Callable exited_callable = callable_mp(&owner, &GaussianSplatNode3D::_on_observed_viewport_exited);
        if (owner.observed_viewport->is_connected(SceneStringName(tree_exited), exited_callable)) {
            owner.observed_viewport->disconnect(SceneStringName(tree_exited), exited_callable);
        }
    }

    if (owner.cached_viewport_texture.is_valid()) {
        Callable texture_ready_callable = callable_mp(&owner, &GaussianSplatNode3D::_on_viewport_texture_ready);
        if (owner.cached_viewport_texture->is_connected("changed", texture_ready_callable)) {
            owner.cached_viewport_texture->disconnect("changed", texture_ready_callable);
        }
    }

    owner.cached_viewport_texture.unref();
    owner.observed_viewport = nullptr;
    owner.cached_viewport_id = ObjectID();
    owner.cached_viewport_render_target = RID();
    owner.cached_viewport_render_texture = RID();
    owner.cached_viewport_size = Vector2i();
    owner.cached_viewport_rid = RID();
    owner.cached_viewport_acquired_size = Vector2i();
    owner.viewport_texture_state = GaussianSplatNode3D::ViewportTextureState::INACTIVE;
    owner.viewport_bootstrap_deferred = false;
    owner.first_frame_render_deferred = false;
    owner.viewport_texture_missing_reported = false;
}

void GaussianSplatNodeViewportHelper::ensure_viewport_texture_binding(Viewport *p_viewport) {
    Ref<ViewportTexture> viewport_texture = p_viewport ? p_viewport->get_texture() : Ref<ViewportTexture>();
    if (viewport_texture == owner.cached_viewport_texture) {
        return;
    }

    Callable texture_ready_callable = callable_mp(&owner, &GaussianSplatNode3D::_on_viewport_texture_ready);

    if (owner.cached_viewport_texture.is_valid()) {
        if (owner.cached_viewport_texture->is_connected("changed", texture_ready_callable)) {
            owner.cached_viewport_texture->disconnect("changed", texture_ready_callable);
        }
    }

    owner.cached_viewport_texture = viewport_texture;

    if (owner.cached_viewport_texture.is_valid() &&
            !owner.cached_viewport_texture->is_connected("changed", texture_ready_callable)) {
        owner.cached_viewport_texture->connect("changed", texture_ready_callable, Object::CONNECT_REFERENCE_COUNTED);
    }
}

void GaussianSplatNodeViewportHelper::queue_viewport_bootstrap() {
    if (owner.viewport_bootstrap_deferred || !owner.is_inside_tree()) {
        return;
    }

    owner.viewport_bootstrap_deferred = true;
    callable_mp(&owner, &GaussianSplatNode3D::_deferred_viewport_bootstrap).call_deferred();
}

void GaussianSplatNodeViewportHelper::deferred_viewport_bootstrap() {
    if (!owner.is_inside_tree()) {
        owner.viewport_bootstrap_deferred = false;
        return;
    }

    Viewport *viewport = Engine::get_singleton()->is_editor_hint()
            ? find_editor_scene_viewport()
            : owner.get_viewport();
    update_cached_render_target(viewport);

    owner.viewport_bootstrap_deferred = false;
}

void GaussianSplatNodeViewportHelper::on_viewport_texture_ready() {
    if (!owner.is_inside_tree()) {
        return;
    }

    // Guard against double-fire: if the signal fires twice and the first
    // invocation already transitioned the state to READY, the second call
    // is a no-op.  This prevents redundant first-frame renders and avoids
    // re-entrant viewport bootstrap queues.
    if (owner.viewport_texture_state == GaussianSplatNode3D::ViewportTextureState::READY &&
            owner.cached_viewport_render_target.is_valid()) {
        return;
    }

    Viewport *viewport = owner.observed_viewport ? owner.observed_viewport : owner.get_viewport();
    if (!viewport) {
        return;
    }

    ensure_viewport_texture_binding(viewport);

    GaussianSplatNode3D::ViewportTextureState previous_state = owner.viewport_texture_state;
    bool ready = acquire_viewport_render_target(viewport);

    if (ready) {
        if (previous_state != GaussianSplatNode3D::ViewportTextureState::READY) {
            owner._queue_first_frame_render();
        }
    } else {
        queue_viewport_bootstrap();
    }
}

void GaussianSplatNodeViewportHelper::on_viewport_size_changed() {
    if (!owner.is_inside_tree()) {
        return;
    }

    if (!owner.observed_viewport) {
        return;
    }

    Size2i viewport_size = owner.observed_viewport->get_visible_rect().size;
    if (viewport_size.x <= 0 || viewport_size.y <= 0) {
        viewport_size = Size2i(1, 1);
    }

    owner.cached_viewport_size = Vector2i(viewport_size.x, viewport_size.y);
    owner.cached_viewport_render_target = RID();
    owner.cached_viewport_render_texture = RID();
    owner.cached_viewport_rid = RID();
    owner.cached_viewport_acquired_size = Vector2i();
    owner.viewport_texture_state = GaussianSplatNode3D::ViewportTextureState::WAITING_FOR_TEXTURE;
    owner.viewport_texture_missing_reported = false;
    owner.first_frame_render_deferred = false;

    ensure_viewport_texture_binding(owner.observed_viewport);
    queue_viewport_bootstrap();
}

void GaussianSplatNodeViewportHelper::on_observed_viewport_exited() {
    disconnect_viewport_observers();
}

// #839 round 4, thread 1. See _elect_debug_hud_owner() for why this is a
// HUD-specific election rather than the settings-owner lease.
//
// #839 round 6: the question this answers is "does THIS node draw the HUD for the
// viewport it lives in", not "does this node draw the renderer's only HUD". The
// control is viewport-bound (CanvasLayer), so the renderer's other viewports run
// their own election and get their own owner.
bool GaussianSplatNodeDebugHelper::can_own_debug_hud() const {
    if (!owner.renderer.is_valid()) {
        return false;
    }
    if (!owner.is_inside_tree() || !owner.is_inside_world()) {
        return false;
    }
    const Viewport *viewport = owner.get_viewport();
    if (!viewport) {
        return false;
    }
    return _elect_debug_hud_owner(owner.renderer.ptr(), viewport) == owner.get_instance_id();
}

// #831: push the four renderer-wide screen-space overlay flags (tile grid,
// density heatmap, performance HUD, residency HUD) as the UNION over every node
// bound to this node's renderer.
//
// Before #831 a shared renderer forced all four to false. That made them
// unreachable in every scene with more than one splat node -- i.e. every real
// scene -- while the node property still read back true and nothing warned.
// The suppression existed because the pre-#667 push was last-writer-wins across
// peers, but these four are whole-frame diagnostics owned by the renderer, not
// per-node appearance: their node-local default is read from, and written back
// to, one project setting, so they were never per-node values. The union is
// order-independent and idempotent -- every peer computes the same answer --
// so there is no writer to arbitrate and the settings-owner lease is not needed
// here (unlike painterly, which IS per-node appearance and stays gated).
//
// The push is edge-triggered against the last union ANY node pushed to this
// renderer (g_debug_overlay_last_push), not against a per-node memo. Without the
// edge trigger, apply_renderer_debug_settings() re-asserted the flags from
// update_splats on EVERY frame, which silently reverted any
// GaussianSplatRenderer::set_debug_show_*() call one frame after it was made.
// The memo has to be per-RENDERER because the state is per-renderer: a per-node
// memo goes stale the moment a peer (or this node's own re-entry after a detach)
// writes a different union, and would then suppress a push that is genuinely
// needed. Round 5 made the compare-and-write per COMPONENT -- see
// _commit_debug_overlay_union().
// #839 round 7: see _collect_overlay_union_peer_ids() for why the node layer has
// to track this at all. These two are the only writers.
void GaussianSplatNodeDebugHelper::register_renderer_bound_node(GaussianSplatRenderer *p_renderer,
        GaussianSplatNode3D *p_node) {
    if (!p_renderer || !p_node) {
        return;
    }
    _note_renderer_bound_node(p_renderer->get_instance_id(), p_node->get_instance_id());
}

void GaussianSplatNodeDebugHelper::unregister_renderer_bound_node(GaussianSplatRenderer *p_renderer,
        GaussianSplatNode3D *p_node) {
    if (!p_renderer || !p_node) {
        return;
    }
    _forget_renderer_bound_node(p_renderer->get_instance_id(), p_node->get_instance_id());
}

#ifdef TESTS_ENABLED
void GaussianSplatNodeDebugHelper::count_peer_walk_step() {
    g_peer_walk_steps.increment();
}

uint64_t GaussianSplatNodeDebugHelper::get_peer_walk_steps() {
    return g_peer_walk_steps.get();
}
#endif

void GaussianSplatNodeDebugHelper::push_debug_overlay_union() {
    if (!owner.renderer.is_valid()) {
        return;
    }
    // A node outside the tree/world is not registered with the director and must
    // not drive a renderer it is no longer part of.
    if (!owner.is_inside_tree() || !owner.is_inside_world()) {
        return;
    }

    GSDebugOverlayRequest request;
    request.show_tile_grid = owner.show_tile_grid;
    request.show_density_heatmap = owner.show_density_heatmap;
    request.show_performance_hud = owner.show_performance_hud;
    request.show_residency_hud = owner.show_residency_hud;

    // #839 round 7: the director's instance records are NOT the whole peer set --
    // a node with no asset/renderer_data/runtime_asset binds the renderer without
    // ever being registered. See _collect_overlay_union_peer_ids().
    LocalVector<ObjectID> peer_ids;
    _collect_overlay_union_peer_ids(owner.renderer.ptr(), peer_ids);
    const ObjectID self_id = owner.get_instance_id();
    for (uint32_t i = 0; i < peer_ids.size(); i++) {
        GS_COUNT_PEER_WALK_STEP();
        if (peer_ids[i] == self_id) {
            continue;
        }
        const GaussianSplatNode3D *peer = Object::cast_to<GaussianSplatNode3D>(ObjectDB::get_instance(peer_ids[i]));
        if (!peer) {
            continue;
        }
        request.show_tile_grid = request.show_tile_grid || peer->is_showing_tile_grid();
        request.show_density_heatmap = request.show_density_heatmap || peer->is_showing_density_heatmap();
        request.show_performance_hud = request.show_performance_hud || peer->is_showing_performance_hud();
        request.show_residency_hud = request.show_residency_hud || peer->is_showing_residency_hud();
    }

    if (!_commit_debug_overlay_union(owner.renderer.ptr(), request)) {
        return;
    }

    // #839 round 2, finding 1: the flags are renderer-wide, but the HUD control
    // is drawn by exactly ONE node -- the elected HUD owner (see
    // can_own_debug_hud; round 2 used the settings-owner lease here, which
    // round 4 replaced because it has no holder on a world-backed renderer). A
    // non-owner peer that
    // enables show_performance_hud / show_residency_hud therefore sets the
    // renderer flag and is then refused the control by the ownership check,
    // while the owner is never told anything changed. If the owner runs with
    // UPDATE_MODE_MANUAL (or is skipped by a visibility-based update mode) its
    // per-frame apply never runs either, so the flag stays enabled with no HUD
    // on screen indefinitely. Route the reconciliation to every peer -- the
    // holder among them creates the control, the rest are a no-op. Only on an
    // actual change, so the per-frame memoized path stays free.
    owner._notify_renderer_peers_debug_hud_dirty();
}

// #839 round 3, thread B: the 1 -> 0 node transition.
//
// push_debug_overlay_union() is node-relative -- it seeds the union with its
// owner's own four flags and requires that owner to be in the tree and in a
// world. Neither holds for the node that is leaving, and after it leaves there
// may be NO node left to delegate to, while the renderer itself is still alive
// because a GaussianSplatWorld3D submission holds it. In that state
// _on_renderer_peer_set_changed() previously only dropped the memo: the memo is
// consulted by the next push, and there was no next push, so the departed node's
// tile grid / heatmap / HUD request stayed enabled on the world submission until
// some unrelated node happened to register.
//
// This variant is addressed by RENDERER and seeded from nothing, so the union is
// exactly "what the nodes currently registered for this renderer ask for" -- the
// empty set gives all-false, which is the correct answer for 1 -> 0. It is
// idempotent with the per-peer route: when peers do remain they have already
// pushed the same union, and the memo compare below turns this into a no-op.
void GaussianSplatNodeDebugHelper::reconcile_debug_overlay_union_for_renderer(GaussianSplatRenderer *p_renderer) {
    if (!p_renderer) {
        return;
    }

    // Seeded all-false on purpose: there is no "self" here.
    GSDebugOverlayRequest request;

    // Same locking contract as push_debug_overlay_union(): every caller reaches
    // this holding no director lock. #839 round 7: same completed peer set, too --
    // a renderer whose only remaining nodes are data-less still has nodes, and
    // seeding the retraction from the director alone would drop their requests.
    LocalVector<ObjectID> peer_ids;
    _collect_overlay_union_peer_ids(p_renderer, peer_ids);
    for (uint32_t i = 0; i < peer_ids.size(); i++) {
        GS_COUNT_PEER_WALK_STEP();
        const GaussianSplatNode3D *peer = Object::cast_to<GaussianSplatNode3D>(ObjectDB::get_instance(peer_ids[i]));
        if (!peer) {
            continue;
        }
        request.show_tile_grid = request.show_tile_grid || peer->is_showing_tile_grid();
        request.show_density_heatmap = request.show_density_heatmap || peer->is_showing_density_heatmap();
        request.show_performance_hud = request.show_performance_hud || peer->is_showing_performance_hud();
        request.show_residency_hud = request.show_residency_hud || peer->is_showing_residency_hud();
    }

    // Per-component, exactly as on the push path: the empty node set retracts what
    // the nodes authored and only what they authored, so a renderer-side write on
    // a component no node ever requested outlives the last node (round 5).
    if (!_commit_debug_overlay_union(p_renderer, request)) {
        return;
    }

    // Whatever nodes remain must reconcile their HUD control against the union
    // that was just written -- same reason as the fan-out in
    // push_debug_overlay_union(). With zero remaining nodes this loop is empty,
    // which is the whole point: nobody is left to be told, so the write above had
    // to happen here rather than being delegated.
    for (uint32_t i = 0; i < peer_ids.size(); i++) {
        GS_COUNT_PEER_WALK_STEP();
        GaussianSplatNode3D *peer = Object::cast_to<GaussianSplatNode3D>(ObjectDB::get_instance(peer_ids[i]));
        if (!peer) {
            continue;
        }
        peer->_update_debug_hud_visibility();
    }
}

void GaussianSplatNodeDebugHelper::apply_renderer_debug_settings() {
    if (!owner.renderer.is_valid()) {
        return;
    }

    // The overlay union is lease-free (see push_debug_overlay_union): it runs
    // before the settings-owner check, so a non-owner peer reaching this
    // directly from GaussianSplatNode3D::_notification_enter_world still
    // contributes its request. (The per-frame route through
    // GaussianSplatNodeRendererHelper::apply_renderer_settings is lease-gated
    // upstream; non-owner peers otherwise push from their own setters.)
    push_debug_overlay_union();

    if (!owner.renderer_helper.can_apply_renderer_settings()) {
        // A non-owner peer still has to reconcile its own HUD control against
        // the renderer's (possibly just-unioned) state.
        owner._update_debug_hud_visibility();
        return;
    }

    owner.renderer->set_debug_overlay_opacity(owner.debug_overlay_opacity);
    // One write, in every frame the same: a render thread that is still drawing must not see the restored mode in between.
    const GaussianSplatRenderer::DebugPreviewMode preview_mode = _node_debug_draw_to_renderer_preview_mode(owner.debug_draw_mode);
    if (owner.runtime_preview_enabled) {
        owner.runtime_preview_restore_mode = preview_mode;
        owner.renderer->set_debug_preview_mode(GaussianSplatRenderer::DEBUG_PREVIEW_RUNTIME_MODIFICATIONS);
    } else {
        owner.renderer->set_debug_preview_mode(preview_mode);
    }

    owner._update_debug_hud_visibility();
}

void GaussianSplatNodeDebugHelper::set_show_tile_grid(bool p_show) {
    if (owner.show_tile_grid == p_show) {
        return;
    }

    owner.show_tile_grid = p_show;

    GaussianSplatSettingsManager::set_debug_show_tile_grid(owner.show_tile_grid);

    push_debug_overlay_union();
}

void GaussianSplatNodeDebugHelper::set_show_density_heatmap(bool p_show) {
    if (owner.show_density_heatmap == p_show) {
        return;
    }

    owner.show_density_heatmap = p_show;

    GaussianSplatSettingsManager::set_debug_show_density_heatmap(owner.show_density_heatmap);

    push_debug_overlay_union();
}

void GaussianSplatNodeDebugHelper::set_show_performance_hud(bool p_show) {
    if (owner.show_performance_hud == p_show) {
        return;
    }

    owner.show_performance_hud = p_show;

    GaussianSplatSettingsManager::set_debug_show_performance_hud(owner.show_performance_hud);

    push_debug_overlay_union();

    if (owner.show_timing_gizmo) {
        owner.update_gizmos();
    }

    owner._update_debug_hud_visibility();
}

void GaussianSplatNodeDebugHelper::set_show_lod_spheres(bool p_show) {
    if (owner.show_lod_spheres == p_show) {
        return;
    }

    owner.show_lod_spheres = p_show;
    owner.update_gizmos();
}

void GaussianSplatNodeDebugHelper::set_show_timing_gizmo(bool p_show) {
    if (owner.show_timing_gizmo == p_show) {
        return;
    }

    owner.show_timing_gizmo = p_show;
    owner.update_gizmos();
}

void GaussianSplatNodeDebugHelper::set_debug_overlay_opacity(float p_opacity) {
    float clamped = CLAMP(p_opacity, 0.0f, 1.0f);
    if (Math::is_equal_approx(owner.debug_overlay_opacity, clamped)) {
        return;
    }

    GaussianSplatSceneDirector::rest_render_thread();
    owner.debug_overlay_opacity = clamped;

    if (owner.renderer.is_valid() && owner.renderer_helper.can_apply_renderer_settings()) {
        owner.renderer->set_debug_overlay_opacity(owner.debug_overlay_opacity);
    }
}

void GaussianSplatNodeDebugHelper::set_debug_draw_mode(int p_mode) {
    const auto mode = static_cast<GaussianSplatNode3D::DebugDrawMode>(p_mode);
    if (owner.debug_draw_mode == mode) {
        return;
    }

    GaussianSplatSceneDirector::rest_render_thread();
    owner.debug_draw_mode = mode;

    if (owner.renderer.is_valid() && owner.renderer_helper.can_apply_renderer_settings()) {
        if (owner.runtime_preview_enabled) {
            owner.runtime_preview_restore_mode = _node_debug_draw_to_renderer_preview_mode(owner.debug_draw_mode);
            owner.renderer->set_debug_preview_mode(GaussianSplatRenderer::DEBUG_PREVIEW_RUNTIME_MODIFICATIONS);
        } else {
            owner.renderer->set_debug_preview_mode(_node_debug_draw_to_renderer_preview_mode(owner.debug_draw_mode));
        }
    }

    owner.update_gizmos();
}

void GaussianSplatNodeDebugHelper::set_runtime_preview_enabled(bool p_enabled) {
    if (owner.runtime_preview_enabled == p_enabled) {
        return;
    }

    GaussianSplatSceneDirector::rest_render_thread();
    owner.runtime_preview_enabled = p_enabled;

    if (owner.renderer.is_valid() && owner.renderer_helper.can_apply_renderer_settings()) {
        if (owner.runtime_preview_enabled) {
            owner.runtime_preview_restore_mode = owner.renderer->get_debug_preview_mode();
            owner.renderer->set_debug_preview_mode(GaussianSplatRenderer::DEBUG_PREVIEW_RUNTIME_MODIFICATIONS);
        } else {
            owner.renderer->set_debug_preview_mode(static_cast<GaussianSplatRenderer::DebugPreviewMode>(owner.runtime_preview_restore_mode));
        }
    }

    owner.update_gizmos();
}

void GaussianSplatNodeDebugHelper::set_show_residency_hud(bool p_show) {
    if (owner.show_residency_hud == p_show) {
        return;
    }

    owner.show_residency_hud = p_show;

    GaussianSplatSettingsManager::set_debug_show_residency_hud(owner.show_residency_hud);

    push_debug_overlay_union();

    owner._update_debug_hud_visibility();
}

void GaussianSplatNodeQualityHelper::apply_quality_preset() {
    Dictionary config;
    fill_preset_config(owner.quality_preset, config);

    auto get_float = [&](const char *p_key, float p_default) -> float {
        Variant value = config.get(p_key, Variant(p_default));
        return (float)(double)value;
    };

    auto get_int = [&](const char *p_key, int p_default) -> int {
        Variant value = config.get(p_key, Variant(p_default));
        if (value.get_type() == Variant::FLOAT) {
            return (int)((double)value);
        }
        return (int)value;
    };

    owner.lod_bias = CLAMP(get_float("lod_bias", owner.lod_bias), gs::GS_LOD_BIAS_MIN, gs::GS_LOD_BIAS_MAX);
    owner.max_splat_count = MAX(gs::GS_MIN_MAX_SPLAT_COUNT, get_int("max_splat_count", owner.max_splat_count));

    update_quality_settings();
    owner._update_instance_params_in_director();
}

void GaussianSplatNodeQualityHelper::update_quality_settings() {
    Dictionary config;
    fill_preset_config(owner.quality_preset, config);
    const Dictionary previous_effective_snapshot = owner.effective_config_snapshot;

    auto get_float = [&](const char *p_key, float p_default) -> float {
        Variant value = config.get(p_key, Variant(p_default));
        return (float)(double)value;
    };

    auto get_int = [&](const char *p_key, int p_default) -> int {
        Variant value = config.get(p_key, Variant(p_default));
        if (value.get_type() == Variant::FLOAT) {
            return (int)((double)value);
        }
        return (int)value;
    };

    auto get_bool = [&](const char *p_key, bool p_default) -> bool {
        Variant value = config.get(p_key, Variant(p_default));
        return (bool)value;
    };

    // Clamp to the canonical node lod_bias range — matches apply_quality_preset
    // and set_lod_bias. Without this, a preset-supplied lod_bias would overwrite
    // the setter-clamped value and silently escape the [GS_LOD_BIAS_MIN,
    // GS_LOD_BIAS_MAX] contract the node property + inspector advertise.
    owner.lod_bias = CLAMP(get_float("lod_bias", owner.lod_bias), gs::GS_LOD_BIAS_MIN, gs::GS_LOD_BIAS_MAX);
    owner.max_splat_count = MAX(gs::GS_MIN_MAX_SPLAT_COUNT, get_int("max_splat_count", owner.max_splat_count));

    const float min_budget_fraction = CLAMP(get_float("min_budget_fraction", 0.1f), 0.0f, 1.0f);
    const float importance_threshold = MAX(0.0f, get_float("importance_threshold", 0.1f));
    const float size_cull_threshold = MAX(0.0f, get_float("size_cull_threshold", 1.0f));
    const bool smooth_transitions = get_bool("smooth_transitions", true);
    const float transition_time = MAX(0.0f, get_float("transition_time", 0.25f));
    const float target_fps = MAX(1.0f, get_float("target_fps", 60.0f));
    const float quality_rate = MAX(0.0f, get_float("quality_rate", 0.18f));
    const bool temporal_coherence = get_bool("temporal_coherence", true);

    const int max_gpu_memory_mb = MAX(64, get_int("max_gpu_memory_mb", 512));
    const int target_gpu_memory_mb = MAX(32, get_int("target_gpu_memory_mb", 384));
    const float load_ahead_factor = MAX(0.0f, get_float("load_ahead_factor", 0.25f));
    const float unload_factor = MAX(0.1f, get_float("unload_factor", 1.05f));
    const int max_concurrent_loads = MAX(1, get_int("max_concurrent_loads", 2));
    const bool predictive_loading = get_bool("predictive_loading", true);
    const float prediction_time = MAX(0.0f, get_float("prediction_time", 0.5f));
    const int lod_level_count = CLAMP(get_int("lod_levels", 4), 1, 4);
    const float lod_distance_multiplier = MAX(1.0f, get_float("lod_multiplier", 1.8f));
    const bool adaptive_quality = get_bool("adaptive_quality", true);
    const int stream_budget_ms = MAX(1, get_int("stream_budget_ms", 2));
    const bool async_loading = get_bool("async_loading", true);
    const bool compression = get_bool("compression", true);

    ProjectSettings *ps = ProjectSettings::get_singleton();
    const String tier_preset = ps ? String(ps->get_setting("rendering/gaussian_splatting/quality/tier_preset", "custom")) : String("custom");
    const bool apply_tier_budgets = ps ? bool(ps->get_setting("rendering/gaussian_splatting/quality/tier_apply_streaming_budgets", true)) : false;
    QualityTierConfig tier_config;
    const bool has_tier_config = apply_tier_budgets && get_quality_tier_config(tier_preset, tier_config);

    int effective_max_splats = owner.max_splat_count;
    int effective_max_gpu_mb = max_gpu_memory_mb;
    int effective_target_gpu_mb = target_gpu_memory_mb;
    float effective_load_ahead = load_ahead_factor;
    float effective_unload = unload_factor;
    int effective_concurrent_loads = max_concurrent_loads;
    int effective_stream_budget_ms = stream_budget_ms;
    apply_quality_tier_limits(effective_max_splats, effective_max_gpu_mb, effective_target_gpu_mb,
            effective_load_ahead, effective_unload, effective_concurrent_loads, effective_stream_budget_ms);

    const String preset_source_label = _quality_value_source_label(owner.quality_preset);
    const String preset_default_source_label = owner.quality_preset == GaussianSplatNode3D::QUALITY_CUSTOM
            ? String("custom preset default")
            : preset_source_label;
    auto maybe_log_tier_cap = [&](const StringName &p_key, const char *p_metric,
            double p_requested, double p_effective, const String &p_source) {
        if (p_source != "tier_cap") {
            return;
        }
        const Dictionary previous_entry = GaussianEffectiveConfig::get_entry(previous_effective_snapshot, p_key);
        const double previous_value = double(previous_entry.get(StringName("value"), Variant(-1.0)));
        const String previous_source = String(previous_entry.get(StringName("source"), String()));
        if (!Math::is_equal_approx(previous_value, p_effective) || previous_source != p_source) {
            // Issue #175: the tier MIN cap is a safety ceiling that still bounds a
            // user-set value -- surface it at WARN (only fires when it actually
            // reduces the requested value) so the reduction is visible by default.
            GS_LOG_WARN_DEFAULT(vformat("[Effective Config] %s capped by tier '%s': %s -> %s",
                    String(p_metric), tier_preset, String::num_real(p_requested), String::num_real(p_effective)));
        }
    };

    String max_splats_source = owner.quality_preset == GaussianSplatNode3D::QUALITY_CUSTOM ? "node_property" : "quality_preset";
    String max_splats_source_label = preset_source_label;
    if (has_tier_config && effective_max_splats < owner.max_splat_count) {
        max_splats_source = "tier_cap";
        max_splats_source_label = vformat("capped by tier '%s'", tier_preset);
        maybe_log_tier_cap(StringName("max_splats"), "max_splats", owner.max_splat_count, effective_max_splats, max_splats_source);
    }

    String gpu_memory_source = owner.quality_preset == GaussianSplatNode3D::QUALITY_CUSTOM ? "preset_default" : "quality_preset";
    String gpu_memory_source_label = owner.quality_preset == GaussianSplatNode3D::QUALITY_CUSTOM
            ? String("custom preset default")
            : preset_source_label;
    if (has_tier_config && effective_max_gpu_mb < max_gpu_memory_mb) {
        gpu_memory_source = "tier_cap";
        gpu_memory_source_label = vformat("capped by tier '%s'", tier_preset);
        maybe_log_tier_cap(StringName("gpu_memory_mb"), "gpu_memory_mb", max_gpu_memory_mb, effective_max_gpu_mb, gpu_memory_source);
    }
    String target_gpu_memory_source = gpu_memory_source;
    String target_gpu_memory_source_label = gpu_memory_source_label;
    if (has_tier_config && effective_target_gpu_mb < target_gpu_memory_mb) {
        target_gpu_memory_source = "tier_cap";
        target_gpu_memory_source_label = vformat("capped by tier '%s'", tier_preset);
        maybe_log_tier_cap(StringName("target_gpu_memory_mb"), "target_gpu_memory_mb",
                target_gpu_memory_mb, effective_target_gpu_mb, target_gpu_memory_source);
    }
    String load_ahead_source = owner.quality_preset == GaussianSplatNode3D::QUALITY_CUSTOM ? "preset_default" : "quality_preset";
    String load_ahead_source_label = preset_default_source_label;
    if (has_tier_config && effective_load_ahead < load_ahead_factor) {
        load_ahead_source = "tier_cap";
        load_ahead_source_label = vformat("capped by tier '%s'", tier_preset);
        maybe_log_tier_cap(StringName("streaming_load_ahead_factor"), "streaming_load_ahead_factor",
                load_ahead_factor, effective_load_ahead, load_ahead_source);
    }
    String unload_source = owner.quality_preset == GaussianSplatNode3D::QUALITY_CUSTOM ? "preset_default" : "quality_preset";
    String unload_source_label = preset_default_source_label;
    if (has_tier_config && effective_unload < unload_factor) {
        unload_source = "tier_cap";
        unload_source_label = vformat("capped by tier '%s'", tier_preset);
        maybe_log_tier_cap(StringName("streaming_unload_factor"), "streaming_unload_factor",
                unload_factor, effective_unload, unload_source);
    }
    String concurrent_loads_source = owner.quality_preset == GaussianSplatNode3D::QUALITY_CUSTOM ? "preset_default" : "quality_preset";
    String concurrent_loads_source_label = preset_default_source_label;
    if (has_tier_config && effective_concurrent_loads < max_concurrent_loads) {
        concurrent_loads_source = "tier_cap";
        concurrent_loads_source_label = vformat("capped by tier '%s'", tier_preset);
        maybe_log_tier_cap(StringName("streaming_max_concurrent_loads"), "streaming_max_concurrent_loads",
                max_concurrent_loads, effective_concurrent_loads, concurrent_loads_source);
    }
    String stream_budget_source = owner.quality_preset == GaussianSplatNode3D::QUALITY_CUSTOM ? "preset_default" : "quality_preset";
    String stream_budget_source_label = preset_default_source_label;
    if (has_tier_config && effective_stream_budget_ms < stream_budget_ms) {
        stream_budget_source = "tier_cap";
        stream_budget_source_label = vformat("capped by tier '%s'", tier_preset);
        maybe_log_tier_cap(StringName("stream_budget_ms"), "stream_budget_ms",
                stream_budget_ms, effective_stream_budget_ms, stream_budget_source);
    }

    const float lod0_ratio = CLAMP(get_float("lod0_ratio", 0.25f), 0.0f, 1.0f);
    const float lod1_ratio = CLAMP(get_float("lod1_ratio", 0.5f), lod0_ratio, 1.0f);
    const float lod2_ratio = CLAMP(get_float("lod2_ratio", 0.75f), lod1_ratio, 1.0f);
    const float lod3_ratio = CLAMP(get_float("lod3_ratio", 1.0f), lod2_ratio, 1.0f);

    const float effective_distance = owner.max_render_distance > 0.0f ? owner.max_render_distance : 1000000.0f;

    auto compute_distance = [&](float p_ratio, float p_previous) {
        float value = effective_distance * p_ratio;
        return MAX(p_previous, value);
    };

    const float lod0_distance = compute_distance(lod0_ratio, 0.0f);
    const float lod1_distance = compute_distance(lod1_ratio, lod0_distance);
    const float lod2_distance = compute_distance(lod2_ratio, lod1_distance);
    float lod3_distance = compute_distance(lod3_ratio, lod2_distance);
    lod3_distance = MAX(lod3_distance, effective_distance);

    owner.max_splat_count = MAX(gs::GS_MIN_MAX_SPLAT_COUNT, effective_max_splats);
    const uint32_t max_budget = MAX(1, owner.max_splat_count);
    uint32_t min_budget = (uint32_t)(max_budget * min_budget_fraction);
    min_budget = MAX((uint32_t)1000, min_budget);
    min_budget = MIN(max_budget, min_budget);

    apply_quality_lod_config(lod0_distance, lod1_distance, lod2_distance, lod3_distance,
            effective_distance, max_budget, min_budget, importance_threshold, size_cull_threshold,
            smooth_transitions, transition_time, target_fps, quality_rate, temporal_coherence);
    apply_streaming_config_values(effective_max_gpu_mb, effective_target_gpu_mb, effective_distance,
            effective_load_ahead, effective_unload, effective_concurrent_loads, predictive_loading,
            prediction_time, lod_level_count, lod_distance_multiplier, adaptive_quality,
            effective_stream_budget_ms, async_loading, compression);

    Dictionary effective_snapshot;
    GaussianEffectiveConfig::set_entry(effective_snapshot, StringName("max_splats"),
            int64_t(owner.max_splat_count), max_splats_source, max_splats_source_label);
    GaussianEffectiveConfig::set_entry(effective_snapshot, StringName("gpu_memory_mb"),
            int64_t(effective_max_gpu_mb), gpu_memory_source, gpu_memory_source_label,
            vformat("%d MB", effective_max_gpu_mb));
    GaussianEffectiveConfig::set_entry(effective_snapshot, StringName("target_gpu_memory_mb"),
            int64_t(effective_target_gpu_mb), target_gpu_memory_source, target_gpu_memory_source_label,
            vformat("%d MB", effective_target_gpu_mb));
    GaussianEffectiveConfig::set_entry(effective_snapshot, StringName("streaming_load_ahead_factor"),
            (double)effective_load_ahead, load_ahead_source, load_ahead_source_label,
            String::num_real(effective_load_ahead));
    GaussianEffectiveConfig::set_entry(effective_snapshot, StringName("streaming_unload_factor"),
            (double)effective_unload, unload_source, unload_source_label,
            String::num_real(effective_unload));
    GaussianEffectiveConfig::set_entry(effective_snapshot, StringName("streaming_max_concurrent_loads"),
            int64_t(effective_concurrent_loads), concurrent_loads_source, concurrent_loads_source_label,
            itos(effective_concurrent_loads));
    GaussianEffectiveConfig::set_entry(effective_snapshot, StringName("stream_budget_ms"),
            int64_t(effective_stream_budget_ms),
            stream_budget_source,
            stream_budget_source_label,
            vformat("%d ms", effective_stream_budget_ms));
    GaussianEffectiveConfig::set_entry(effective_snapshot, StringName("lod_max_distance"),
            (double)owner.max_render_distance,
            "node_property",
            "node property",
            owner.max_render_distance > 0.0f ? String::num(owner.max_render_distance, 2) : String("Disabled"));
    owner.effective_config_snapshot = effective_snapshot;

    if (owner.renderer.is_valid()) {
        owner._apply_renderer_settings();
    }
}

void GaussianSplatNodeQualityHelper::apply_quality_tier_limits(int &effective_max_splats, int &effective_max_gpu_mb,
        int &effective_target_gpu_mb, float &effective_load_ahead, float &effective_unload,
        int &effective_concurrent_loads, int &effective_stream_budget_ms) const {
    ProjectSettings *ps = ProjectSettings::get_singleton();
    if (!ps) {
        return;
    }

    const String tier_preset = ps->get_setting("rendering/gaussian_splatting/quality/tier_preset", "custom");
    const bool apply_tier_budgets = ps->get_setting("rendering/gaussian_splatting/quality/tier_apply_streaming_budgets", true);
    if (!apply_tier_budgets) {
        return;
    }

    QualityTierConfig tier_config;
    if (!get_quality_tier_config(tier_preset, tier_config)) {
        return;
    }

    effective_max_splats = MIN(effective_max_splats, (int)tier_config.max_splats);
    effective_max_gpu_mb = MIN(effective_max_gpu_mb, (int)tier_config.max_gpu_memory_mb);
    effective_target_gpu_mb = MIN(effective_target_gpu_mb, (int)tier_config.target_gpu_memory_mb);
    effective_load_ahead = MIN(effective_load_ahead, tier_config.load_ahead_factor);
    effective_unload = MIN(effective_unload, tier_config.unload_factor);
    effective_concurrent_loads = MIN(effective_concurrent_loads, (int)tier_config.max_concurrent_loads);
    effective_stream_budget_ms = MIN(effective_stream_budget_ms, (int)tier_config.stream_budget_ms);
}

void GaussianSplatNodeQualityHelper::apply_quality_lod_config(float lod0_distance, float lod1_distance, float lod2_distance, float lod3_distance,
        float effective_distance, uint32_t max_budget, uint32_t min_budget, float importance_threshold, float size_cull_threshold,
        bool smooth_transitions, float transition_time, float target_fps, float quality_rate,
        bool temporal_coherence) {
    owner.lod_config.lod_bias = owner.lod_bias;
    owner.lod_config.lod0_distance = lod0_distance;
    owner.lod_config.lod1_distance = lod1_distance;
    owner.lod_config.lod2_distance = lod2_distance;
    owner.lod_config.lod3_distance = lod3_distance;
    owner.lod_config.cull_distance = MAX(lod3_distance, effective_distance);
    owner.lod_config.max_splats_per_frame = max_budget;
    owner.lod_config.min_splats_per_frame = min_budget;
    owner.lod_config.importance_threshold = importance_threshold;
    owner.lod_config.size_cull_threshold = size_cull_threshold;
    owner.lod_config.smooth_transitions = smooth_transitions;
    owner.lod_config.transition_time = transition_time;
    owner.lod_config.target_framerate = target_fps;
    owner.lod_config.quality_adjustment_rate = quality_rate;
    owner.lod_config.enable_temporal_coherence = temporal_coherence;
    owner.lod_config.enable_painterly_mode = owner.enable_painterly;
}

void GaussianSplatNodeQualityHelper::apply_streaming_config_values(int effective_max_gpu_mb, int effective_target_gpu_mb,
        float effective_distance, float effective_load_ahead, float effective_unload, int effective_concurrent_loads,
        bool predictive_loading, float prediction_time, int lod_level_count, float lod_distance_multiplier,
        bool adaptive_quality, int effective_stream_budget_ms, bool async_loading, bool compression) {
    owner.streaming_config.max_gpu_memory = (uint64_t)effective_max_gpu_mb * 1024 * 1024;
    owner.streaming_config.target_gpu_memory = MIN(owner.streaming_config.max_gpu_memory, (uint64_t)effective_target_gpu_mb * 1024 * 1024);
    owner.streaming_config.max_cpu_memory = owner.streaming_config.max_gpu_memory * 2;
    owner.streaming_config.load_ahead_distance = MAX(0.0f, effective_distance * effective_load_ahead);
    float computed_unload_distance = effective_distance * effective_unload;
    owner.streaming_config.unload_distance = MAX(owner.streaming_config.load_ahead_distance, computed_unload_distance);
    if (owner.streaming_config.unload_distance <= owner.streaming_config.load_ahead_distance) {
        owner.streaming_config.unload_distance = owner.streaming_config.load_ahead_distance + 1.0f;
    }
    owner.streaming_config.max_concurrent_loads = effective_concurrent_loads;
    owner.streaming_config.enable_predictive_loading = predictive_loading;
    owner.streaming_config.prediction_time = prediction_time;
    owner.streaming_config.num_lod_levels = lod_level_count;
    owner.streaming_config.lod_distance_multiplier = lod_distance_multiplier;
    owner.streaming_config.enable_adaptive_quality = adaptive_quality;
    owner.streaming_config.enable_painterly_mode = owner.enable_painterly;
    owner.streaming_config.painterly_seed = owner.painterly_seed;
    const float safe_blend = MAX(owner.temporal_blend, 0.01f);
    owner.streaming_config.painterly_transition_rate = 1.0f / safe_blend;
    owner.streaming_config.painterly_hold_strength = owner.edge_threshold;
    owner.streaming_config.stream_budget_ms = effective_stream_budget_ms;
    owner.streaming_config.enable_async_loading = async_loading;
    if (!async_loading) {
        WARN_PRINT_ONCE("GaussianSplat: enable_async_loading is set to false, but this flag is not currently "
                "wired to any production code path. Streaming behavior will not change. "
                "See gaussian_splat_quality_config.h for details.");
    }
    owner.streaming_config.enable_compression = compression;
}

void GaussianSplatNodeQualityHelper::fill_preset_config(int p_preset, Dictionary &config) const {
    const auto preset = static_cast<GaussianSplatNode3D::QualityPreset>(p_preset);
    switch (preset) {
        case GaussianSplatNode3D::QUALITY_PERFORMANCE:
            config["lod_bias"] = 2.0f;
            config["max_splat_count"] = 200000;
            config["min_budget_fraction"] = 0.15f;
            config["importance_threshold"] = 0.2f;
            config["size_cull_threshold"] = 1.5f;
            config["smooth_transitions"] = false;
            config["transition_time"] = 0.1f;
            config["target_fps"] = 75.0f;
            config["quality_rate"] = 0.25f;
            config["temporal_coherence"] = false;
            config["max_gpu_memory_mb"] = 256;
            config["target_gpu_memory_mb"] = 192;
            config["load_ahead_factor"] = 0.15f;
            config["unload_factor"] = 0.95f;
            config["max_concurrent_loads"] = 1;
            config["predictive_loading"] = false;
            config["prediction_time"] = 0.25f;
            config["lod_levels"] = 3;
            config["lod_multiplier"] = 1.6f;
            config["adaptive_quality"] = false;
            config["stream_budget_ms"] = 1;
            config["async_loading"] = false;
            config["compression"] = true;
            config["lod0_ratio"] = 0.15f;
            config["lod1_ratio"] = 0.35f;
            config["lod2_ratio"] = 0.6f;
            config["lod3_ratio"] = 1.0f;
            break;

        case GaussianSplatNode3D::QUALITY_BALANCED:
            config["lod_bias"] = 1.0f;
            config["max_splat_count"] = 500000;
            config["min_budget_fraction"] = 0.1f;
            config["importance_threshold"] = 0.12f;
            config["size_cull_threshold"] = 1.0f;
            config["smooth_transitions"] = true;
            config["transition_time"] = 0.25f;
            config["target_fps"] = 60.0f;
            config["quality_rate"] = 0.18f;
            config["temporal_coherence"] = true;
            config["max_gpu_memory_mb"] = 512;
            config["target_gpu_memory_mb"] = 384;
            config["load_ahead_factor"] = 0.25f;
            config["unload_factor"] = 1.05f;
            config["max_concurrent_loads"] = 2;
            config["predictive_loading"] = true;
            config["prediction_time"] = 0.5f;
            config["lod_levels"] = 4;
            config["lod_multiplier"] = 1.8f;
            config["adaptive_quality"] = true;
            config["stream_budget_ms"] = 2;
            config["async_loading"] = true;
            config["compression"] = true;
            config["lod0_ratio"] = 0.25f;
            config["lod1_ratio"] = 0.5f;
            config["lod2_ratio"] = 0.75f;
            config["lod3_ratio"] = 1.0f;
            break;

        case GaussianSplatNode3D::QUALITY_QUALITY:
            config["lod_bias"] = 0.75f;
            config["max_splat_count"] = 1000000;
            config["min_budget_fraction"] = 0.05f;
            config["importance_threshold"] = 0.08f;
            config["size_cull_threshold"] = 0.6f;
            config["smooth_transitions"] = true;
            config["transition_time"] = 0.35f;
            config["target_fps"] = 60.0f;
            config["quality_rate"] = 0.1f;
            config["temporal_coherence"] = true;
            config["max_gpu_memory_mb"] = 768;
            config["target_gpu_memory_mb"] = 640;
            config["load_ahead_factor"] = 0.35f;
            config["unload_factor"] = 1.2f;
            config["max_concurrent_loads"] = 3;
            config["predictive_loading"] = true;
            config["prediction_time"] = 0.75f;
            config["lod_levels"] = 4;
            config["lod_multiplier"] = 2.0f;
            config["adaptive_quality"] = true;
            config["stream_budget_ms"] = 3;
            config["async_loading"] = true;
            config["compression"] = false;
            config["lod0_ratio"] = 0.35f;
            config["lod1_ratio"] = 0.65f;
            config["lod2_ratio"] = 0.9f;
            config["lod3_ratio"] = 1.0f;
            break;

        case GaussianSplatNode3D::QUALITY_CUSTOM:
        default:
            config["lod_bias"] = owner.lod_bias;
            config["max_splat_count"] = owner.max_splat_count;
            config["min_budget_fraction"] = 0.1f;
            config["importance_threshold"] = 0.1f;
            config["size_cull_threshold"] = 1.0f;
            config["smooth_transitions"] = true;
            config["transition_time"] = 0.25f;
            config["target_fps"] = 60.0f;
            config["quality_rate"] = 0.18f;
            config["temporal_coherence"] = true;
            config["max_gpu_memory_mb"] = 512;
            config["target_gpu_memory_mb"] = 384;
            config["load_ahead_factor"] = 0.25f;
            config["unload_factor"] = 1.05f;
            config["max_concurrent_loads"] = 2;
            config["predictive_loading"] = true;
            config["prediction_time"] = 0.5f;
            config["lod_levels"] = 4;
            config["lod_multiplier"] = 1.8f;
            config["adaptive_quality"] = true;
            config["stream_budget_ms"] = 2;
            config["async_loading"] = true;
            config["compression"] = true;
            config["lod0_ratio"] = 0.25f;
            config["lod1_ratio"] = 0.5f;
            config["lod2_ratio"] = 0.75f;
            config["lod3_ratio"] = 1.0f;
            break;
    }
}

void GaussianSplatNodeVisibilityHelper::clear_parent_visibility_tracking() {
    if (owner.parent_visibility_target) {
        Callable callable_with_bool = callable_mp(&owner, &GaussianSplatNode3D::_on_parent_visibility_changed_with_bool);
        if (owner.parent_visibility_target->is_connected("visibility_changed", callable_with_bool)) {
            owner.parent_visibility_target->disconnect("visibility_changed", callable_with_bool);
        }

        Callable callable_no_arg = callable_mp(&owner, &GaussianSplatNode3D::_on_parent_visibility_changed);
        if (owner.parent_visibility_target->is_connected("visibility_changed", callable_no_arg)) {
            owner.parent_visibility_target->disconnect("visibility_changed", callable_no_arg);
        }
    }

    owner.parent_visibility_target = nullptr;
    owner.parent_visible = true;
}

void GaussianSplatNodeVisibilityHelper::update_parent_visibility_tracking() {
    if (owner.update_mode != GaussianSplatNode3D::UPDATE_MODE_WHEN_PARENT_VISIBLE) {
        clear_parent_visibility_tracking();
        return;
    }

    if (!owner.is_inside_tree()) {
        clear_parent_visibility_tracking();
        owner.parent_visible = true;
        return;
    }

    Node *parent = owner.get_parent();
    if (owner.parent_visibility_target == parent && owner.parent_visibility_target) {
        update_parent_visibility_state();
        return;
    }

    clear_parent_visibility_tracking();

    if (!parent) {
        owner.parent_visible = true;
        return;
    }

    if (!parent->has_signal("visibility_changed")) {
        update_parent_visibility_state();
        return;
    }

    Error err = parent->connect("visibility_changed", callable_mp(&owner, &GaussianSplatNode3D::_on_parent_visibility_changed_with_bool));
    if (err != OK) {
        err = parent->connect("visibility_changed", callable_mp(&owner, &GaussianSplatNode3D::_on_parent_visibility_changed));
    }

    if (err == OK) {
        owner.parent_visibility_target = parent;
    }

    update_parent_visibility_state();
}

void GaussianSplatNodeVisibilityHelper::update_parent_visibility_state() {
    bool new_parent_visible = true;

    Node *parent = owner.get_parent();
    if (parent) {
        if (Node3D *parent_node3d = Object::cast_to<Node3D>(parent)) {
            new_parent_visible = parent_node3d->is_visible_in_tree();
        }
    }

    owner.parent_visible = new_parent_visible;
}

void GaussianSplatNodeVisibilityHelper::on_parent_visibility_changed_with_bool(bool p_visible) {
    (void)p_visible;
    on_parent_visibility_changed();
}

void GaussianSplatNodeVisibilityHelper::on_parent_visibility_changed() {
    update_parent_visibility_state();

    if (owner.update_mode == GaussianSplatNode3D::UPDATE_MODE_WHEN_PARENT_VISIBLE) {
        owner._update_visibility();
    }
}

bool GaussianSplatNodeRendererHelper::can_apply_renderer_settings() const {
    if (!owner.renderer.is_valid()) {
        return false;
    }
    if (!owner.is_inside_tree() || !owner.is_inside_world()) {
        return false;
    }

    if (!owner._has_local_source_data()) {
        return false;
    }

    const ObjectID renderer_id = owner.renderer->get_instance_id();
    const ObjectID node_id = owner.get_instance_id();
    if (renderer_id == ObjectID() || node_id == ObjectID()) {
        return false;
    }

    // A renderer that a GaussianSplatWorld3D submission feeds belongs to that
    // world: its contract (apply_world_submission_contract) sets max_splats,
    // LOD, frustum culling, async upload and the streaming overrides, and no
    // node may hold the settings lease while it is live. The check below cannot
    // say this on its own: it infers the owner from the renderer's resident
    // GaussianData, which only an in-memory world installs. A paged V4 world
    // (and a file-backed one) carries none, so an object node next to it used
    // to claim the lease and write its quality preset's max_splat_count
    // (Balanced: 500000) over the world's cap every frame. Releasing here also
    // covers the object-first order: the lease the node took while it was
    // alone is dropped on the first apply after the world submits, and it is
    // claimable again once the world's submission is gone.
    if (GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton()) {
        if (director->has_world_submission_for_renderer(owner.renderer.ptr())) {
            _release_renderer_settings_owner(renderer_id, node_id);
            return false;
        }
    }

    const auto &scene_state = owner.renderer->get_scene_state();
    if (scene_state.gaussian_data.is_valid()) {
        const bool owns_scene_data = owner.renderer_data.is_valid() && scene_state.gaussian_data == owner.renderer_data;
        const bool owns_scene_asset = scene_state.active_asset.is_valid() &&
                ((owner.splat_asset.is_valid() && scene_state.active_asset == owner.splat_asset) ||
                        (owner.runtime_asset.is_valid() && scene_state.active_asset == owner.runtime_asset));
        if (!owns_scene_data && !owns_scene_asset) {
            _release_renderer_settings_owner(renderer_id, node_id);
            return false;
        }
    }

    return _claim_renderer_settings_owner(renderer_id, node_id);
}

void GaussianSplatNodeRendererHelper::release_renderer_settings_ownership() {
    settings_written = 0; // Another node or a world may write them from here on.
    if (!owner.renderer.is_valid()) {
        return;
    }
    const ObjectID renderer_id = owner.renderer->get_instance_id();
    const ObjectID node_id = owner.get_instance_id();
    _release_renderer_settings_owner(renderer_id, node_id);
}

void GaussianSplatNodeRendererHelper::ensure_renderer() {
    owner._ensure_gaussian_base();

    if (!owner.is_inside_world()) {
        release_renderer_settings_ownership();
        return;
    }
    if (!owner.renderer.is_valid()) {
        GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
        if (director) {
            owner.renderer = director->get_shared_renderer(owner.get_world_3d().ptr());
            // A new renderer reference begins a fresh data-ready window;
            // any prior flag value referred to the previous reference and
            // is no longer meaningful. The conditional push below re-arms
            // the flag if it actually pushes. (Bot P2 on PR #245: tree-
            // exit must NOT reset this flag because the renderer
            // reference persists; only renderer-reference change should.)
            owner.grading_pushed_for_current_data = false;
            if (owner.renderer.is_valid()) {
                // A new renderer reference has none of this node's painterly
                // state, so an authored material has to be pushed once. Armed
                // ONLY when the node actually holds one: arming unconditionally
                // would push an empty Ref into a renderer this node may be
                // joining as a peer, clearing a material another node or a
                // script legitimately set.
                if (owner.painterly_material.is_valid()) {
                    owner.painterly_material_push_pending = true;
                }
                apply_renderer_settings();
                owner._replay_color_grading_if_pending();
            }
        }
    }

    // #839 round 7: this -- not _register_instance_in_director() -- is where a
    // node becomes bound to a renderer, and it is the ONLY binding a node with no
    // asset / renderer_data / runtime_asset ever gets: _register_shared_renderer()
    // returns before the director sees it. Record the binding so the overlay union
    // can walk a complete peer set. Idempotent, and reached on every enter-tree /
    // enter-world, so a node that detached and came back re-registers itself.
    if (owner.renderer.is_valid()) {
        GaussianSplatNodeDebugHelper::register_renderer_bound_node(owner.renderer.ptr(), &owner);
    }

    owner._sync_gaussian_storage();
}

uint64_t GaussianSplatNodeRendererHelper::_settings_key(bool p_renderer_shared, bool p_painterly_shared) const {
    const auto &lod = owner.lod_config;
    const auto &streaming = owner.streaming_config;
    const float reals[] = { owner.lod_bias, owner.max_render_distance, owner.edge_threshold, owner.stroke_opacity, owner.stroke_width,
        owner.temporal_blend, owner.debug_overlay_opacity, streaming.load_ahead_distance, lod.lod0_distance, lod.cull_distance };
    const uint32_t flags = uint32_t(p_renderer_shared) | uint32_t(p_painterly_shared) << 1 | uint32_t(owner.asset_lod_enabled) << 2 |
            uint32_t(owner.use_frustum_culling) << 3 | uint32_t(owner.asset_optimize_for_gpu) << 4 | uint32_t(owner.enable_painterly) << 5 |
            uint32_t(owner.runtime_preview_enabled) << 6 | uint32_t(streaming.enable_predictive_loading) << 7 |
            uint32_t(streaming.enable_adaptive_quality) << 8 | uint32_t(!p_painterly_shared && owner.painterly_material_push_pending) << 9;
    uint64_t key = hash_djb2_one_64(uint64_t(owner.renderer->get_instance_id()));
    for (const float real : reals) { key = hash_djb2_one_64(hash_murmur3_one_float(real), key); }
    key = hash_djb2_one_64(uint64_t(owner.max_splat_count), key);
    key = hash_djb2_one_64(uint64_t(owner.debug_draw_mode), key);
    key = hash_djb2_one_64(streaming.max_gpu_memory, key);
    key = hash_djb2_one_64(streaming.num_lod_levels, key);
    return hash_djb2_one_64(flags, key);
}

void GaussianSplatNodeRendererHelper::apply_renderer_settings() {
    if (!owner.renderer.is_valid()) {
        return;
    }
    if (!can_apply_renderer_settings()) {
        settings_written = 0; // Another node or a world writes them now.
        return;
    }

    uint32_t local_splat_count = 0;
    if (owner.renderer_data.is_valid()) {
        local_splat_count = owner.renderer_data->get_count();
    } else if (owner.splat_asset.is_valid()) {
        local_splat_count = owner.splat_asset->get_splat_count();
    }

    uint32_t renderer_splat_count = 0;
    const auto &scene_state = owner.renderer->get_scene_state();
    if (scene_state.gaussian_data.is_valid()) {
        renderer_splat_count = scene_state.gaussian_data->get_count();
    }

    const bool renderer_shared = renderer_splat_count > 0 && renderer_splat_count != local_splat_count;
    // This runs in every frame, while a separate render thread draws. The same values again change nothing; new ones have to
    // wait until the frame before is drawn. Compared with what this node wrote last, not with what the renderer holds: a
    // value that it refuses (max_splats on the HLOD route) would differ for ever, and the two threads would take turns.
    const bool painterly_shared = _is_renderer_shared_with_other_content(owner);
    const uint64_t settings = _settings_key(renderer_shared, painterly_shared);
    if (settings != settings_written) {
        GaussianSplatSceneDirector::rest_render_thread();
        owner.renderer->invalidate_cached_render(); // Again: a frame that ended after the setter's call has filled the cache.
        settings_written = settings;
    }
    if (renderer_shared) {
        WARN_PRINT_ONCE("[GaussianSplatNode3D] max_splat_count is renderer-wide and was ignored on a non-owner peer of a shared GaussianSplatRenderer. The first node to claim the renderer owns max_splat_count for the renderer's lifetime.");
    } else {
        owner.renderer->set_max_splats(owner.max_splat_count);
    }
    // Use asset-level LOD setting from import metadata (defaults to true)
    owner.renderer->set_lod_enabled(owner.asset_lod_enabled);
    owner.renderer->set_lod_bias(owner.lod_bias);
    owner.renderer->set_lod_max_distance(owner.max_render_distance);
    owner.renderer->set_frustum_culling(owner.use_frustum_culling);
    // Use asset-level GPU optimization setting from import metadata (defaults to true)
    owner.renderer->set_async_upload_enabled(owner.asset_optimize_for_gpu);
    // #329: painterly is a RENDERER-WIDE effect driven from node-local properties,
    // so it is P2-gated exactly like the debug overlays in
    // apply_renderer_debug_settings(): while the renderer is shared with other
    // content the node-local values must not reach it, and painterly is forced
    // off. Every painterly *property setter* on GaussianSplatNode3D already
    // refuses to run while shared (set_edge_threshold, set_stroke_opacity,
    // set_stroke_width, set_temporal_blend, set_painterly_seed), and
    // _validate_property hides `painterly/*` on a shared renderer — but this
    // push ran with the P1 lease check only, so the first node to claim the
    // lease kept writing its painterly state renderer-wide anyway. That is what
    // "Shared renderer preserves local painterly and color grading state"
    // caught at test_gaussian_splat_node.h:1698.
    //
    // Node-local state is deliberately NOT cleared: set_enable_painterly keeps
    // recording the user's choice while shared (the node still reports
    // is_painterly_enabled() == true), and the peer-set convergence hook
    // re-applies it when the node is alone again.
    owner.renderer->set_painterly_enabled(painterly_shared ? false : owner.enable_painterly);
    if (!painterly_shared) {
        owner.renderer->set_painterly_edge_threshold(owner.edge_threshold);
        owner.renderer->set_painterly_stroke_opacity(owner.stroke_opacity);
        owner.renderer->set_painterly_stroke_length(owner.stroke_width);
        owner.renderer->set_painterly_gamma(MAX(owner.temporal_blend, 0.01f));
        // #997/#851: the material is the input that decides whether a painterly
        // frame is painterly at all -- RasterStage falls back to the baseline
        // with PAINTERLY_MATERIAL_UNAVAILABLE when the renderer has none. It
        // rides the same P2 gate as the four knobs above.
        //
        // EDGE-TRIGGERED, unlike those four knobs, and deliberately so. This
        // function runs on EVERY frame (update_splats() calls it before the
        // render_state_dirty check) and on every force_update(). An
        // unconditional push -- or a push conditioned on "the renderer differs
        // from me", which is the same thing whenever the node holds no material
        // -- makes the node clear the renderer's material every frame for any
        // node that never authored one. That breaks
        // GaussianSplatRenderer.painterly_material, the script route that was
        // the ONLY route before `painterly/material` was bound: the renderer is
        // cleared one frame after the script sets it and painterly silently
        // falls back to the baseline raster. Caught in independent review on
        // #1028 by running both binaries, and asserted by phase E of the
        // painterly runtime scenario until PR-11b removed it with the
        // screen-space pass (painterly is refused since, OD-4a).
        //
        // So the node writes only when the NODE changed something: an explicit
        // set_painterly_material(), a newly acquired renderer reference, or the
        // convergence hook releasing this node from non-owner-peer status.
        // A renderer-set material survives untouched otherwise.
        //
        // Known asymmetry, not fixed here: the four scalars above are still
        // unconditional, so a script calling set_painterly_edge_threshold() is
        // still clobbered. Moving all five to edge-triggered pushes is a
        // separate change with its own evidence (it changes #329's P2
        // convergence contract for every painterly control at once).
        if (owner.painterly_material_push_pending) {
            owner.renderer->set_painterly_material(owner.painterly_material);
            owner.painterly_material_push_pending = false;
        }
    }
    // Per-instance color grading — routed through the scene director. The director
    // stores grading on the node's InstanceRecord, then the director's build step
    // produces one InstanceGradingGPU row per instance indexed by
    // SplatRefGPU.instance_id. No shared-renderer gate needed: peers no longer
    // share a single color_grading slot.
    if (GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton()) {
        director->update_instance_color_grading(owner.get_instance_id(), owner.color_grading);
    }
    {
        GaussianStreamingSystem::ConfigOverrides overrides;

        // Item 1 (perf): VRAMBudgetConfig/LODConfig::load_from_project_settings() each do ~19 string-keyed
        // ProjectSettings lookups. They were called every frame PER NODE (~19 x active-nodes/frame), a
        // measured CPU-bound hotspot. These read GLOBAL project settings (identical for every node), so we
        // cache the project-settings-derived base and refresh it at most once per REFRESH_FRAMES frames,
        // then layer the per-node overrides on top. Staleness for live project-setting edits is therefore
        // bounded to REFRESH_FRAMES frames REGARDLESS of node count (a frame-based gate, not a call counter
        // — relevant only in-editor; gameplay project settings are fixed).
        static thread_local VRAMBudgetConfig cached_vram_base;
        static thread_local LODConfig cached_lod_base;
        static thread_local uint64_t cached_settings_frame = 0;
        static thread_local bool cached_settings_valid = false;
        constexpr uint64_t REFRESH_FRAMES = 30;
        const uint64_t now_frame = Engine::get_singleton()->get_process_frames();
        if (!cached_settings_valid || (now_frame - cached_settings_frame) >= REFRESH_FRAMES) {
            cached_vram_base = VRAMBudgetConfig::load_from_project_settings();
            cached_lod_base = LODConfig();
            cached_lod_base.load_from_project_settings();
            cached_settings_frame = now_frame;
            cached_settings_valid = true;
        }

        overrides.override_prefetch = true;
        overrides.predictive_prefetch_enabled = owner.streaming_config.enable_predictive_loading;
        overrides.prefetch_lookahead_distance = owner.streaming_config.load_ahead_distance;

        VRAMBudgetConfig vram_config = cached_vram_base;
        uint32_t budget_mb = uint32_t(owner.streaming_config.max_gpu_memory / (1024 * 1024));
        vram_config.budget_mb = MAX(64u, budget_mb);
        vram_config.min_chunks = MIN(vram_config.min_chunks, vram_config.max_chunks);
        overrides.override_vram_budget = true;
        overrides.vram_budget_config = vram_config;

        LODConfig lod_override = cached_lod_base;
        lod_override.enabled = owner.streaming_config.enable_adaptive_quality;
        lod_override.num_levels = CLAMP((int)owner.streaming_config.num_lod_levels, 2, 8);
        lod_override.base_threshold = MAX(1.0f, owner.lod_config.lod0_distance);
        lod_override.max_distance = MAX(lod_override.base_threshold * 2.0f, owner.lod_config.cull_distance);
        overrides.override_lod_config = true;
        overrides.lod_config = lod_override;

        owner.renderer->set_streaming_config_overrides(overrides);
    }
    owner.debug_helper.apply_renderer_debug_settings();
}

void GaussianSplatNodeRendererHelper::upload_asset_to_renderer() {
#ifndef GS_SILENCE_LOGS
    // DEBUG: Track upload calls
    static int upload_call_count = 0;
    upload_call_count++;
    if (GaussianSplattingIO::is_data_log_enabled()) {
        GS_LOG_RENDERER_DEBUG(vformat("[UPLOAD_ASSET #%d] Called, renderer.is_valid=%s, splat_asset.is_valid=%s, procedural_data=%s",
            upload_call_count,
            owner.renderer.is_valid() ? "true" : "false",
            owner.splat_asset.is_valid() ? "true" : "false",
            owner.renderer_data.is_valid() ? "true" : "false"));
    }
#endif

    if (owner.splat_asset.is_null() && owner.renderer_data.is_null()) {
        release_renderer_settings_ownership();
        owner._unregister_shared_renderer();
        owner.renderer_data.unref();
        owner.visible_splat_count = 0;
        owner.total_splat_count = 0;
        owner.gpu_memory_mb = 0.0f;
        return;
    }

    if (owner.renderer_data.is_valid()) {
        owner.total_splat_count = owner.renderer_data->get_count();
        owner.gpu_memory_mb = owner.renderer_data->get_memory_usage() / (1024.0f * 1024.0f);
    } else if (owner.splat_asset.is_valid()) {
        owner.total_splat_count = owner.splat_asset->get_splat_count();
    }

    owner._register_shared_renderer();
    owner._sync_gaussian_storage();
}

void GaussianSplatNodeRendererHelper::mark_render_state_dirty() {
    owner.render_state_dirty = true;
    if (owner.renderer.is_valid()) {
        owner.renderer->invalidate_cached_render();
    }
}
