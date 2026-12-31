#ifndef SCENE_DIRECTOR_INSTANCE_STORE_H
#define SCENE_DIRECTOR_INSTANCE_STORE_H

// InstanceStore (S3) of GaussianSplatSceneDirector (#610). Only the code that works on it includes this header;
// gaussian_splat_scene_director.h carries the forward declaration.

#include "gaussian_splat_scene_director.h"
#include "../resources/color_grading_resource.h"
#include "../resources/gaussian_splat_region_override.h"

struct GaussianSplatSceneDirector::InstanceRecord {
    ObjectID node_id;
    Transform3D transform;
    float opacity = 1.0f;
    float lod_bias = 0.0f;
    float wind_intensity = 1.0f;
    uint32_t wind_mode = INSTANCE_WIND_INHERIT;
	Vector3 wind_direction = Vector3();
	float wind_frequency = 1.0f;
	float effect_position_scale = 1.0f;
	float effect_opacity_scale = 1.0f;
	// Full 64-bit ObjectID of the asset Node3D. Must NOT be truncated to
	// 32 bits: two assets whose ObjectIDs collide in the low 32 bits would
	// otherwise alias the same InstanceStore::asset_records entry.
	uint64_t asset_id = 0;
	uint32_t flags = 0;
    uint32_t last_lod = 0;
    bool casts_shadow = false;
    // Scene visibility: parent, tree and the node's max render distance. One-route PR-4: the HLOD route's rows, shadow
    // caster keys and (registered) asset set follow this alone, so an object outside the camera frustum keeps its row and
    // can cast into a light view.
    bool visible = true;
    // The node's own CPU camera-frustum cull (GaussianSplatNode3D::_update_visibility). Every other consumer draws only
    // `visible && !frustum_culled`, exactly what `visible` meant before the split (GaussianSplatSceneDirector setter).
    bool frustum_culled = false;
    bool has_desired_residency_hint = false;
    int32_t desired_residency_hint = SUBMISSION_RESIDENCY_HINT_RESIDENT;
    bool dirty = true;
    Ref<ColorGradingResource> color_grading;
    Ref<GSRegionOverrideState> region_overrides;
    // Cached only on registration/removal/asset replacement, under world_mutex.
    uint32_t sort_identity_flags = 0;
    String sort_identity_refusal;

    // Scene-effector filter state — cached on registration / setters so the
    // render thread never has to read these from the live Node3D.
    bool scene_effectors_enabled = true;
    uint32_t scene_effector_layer_mask = 1u;
    bool scene_effector_scope_filter_present = false;
    bool scene_effector_scope_filter_valid = true;
    ObjectID scene_effector_scope_root_id;
    LocalVector<ObjectID> scene_tree_ancestor_ids;

    bool unpublished = false; // InstanceStore: its index is in `changed`.
    // In the drawn state only (SharedWorld::drawn): the values behind the two references above, as of the frame.
    InstanceGradingGPU drawn_grading = {};
    LocalVector<RegionOverrideGPU> drawn_regions;
};

// Retained-asset payload keyed by the FULL 64-bit asset ObjectID. Moved out
// of SharedWorld and into InstanceStore (below) as part of #610 S3, which
// groups every instance/asset-lifetime field behind one owned component.
struct GaussianSplatSceneDirector::AssetRecord {
    Ref<GaussianSplatAsset> asset;
    Ref<GaussianData> data;
    uint32_t refcount = 0;
    uint32_t edited_version = 0;
    // DATA-001: the asset's payload_version at the time `data` was built. A DYNAMIC
    // asset re-populated at runtime bumps payload_version (edited_version does not, in
    // exports), so this lets retain_asset/refresh_asset rebuild the cached data.
    uint32_t payload_version = 0;
    bool stale = false; // The asset's arrays were set; rebuild_stale_assets() makes `data` again.
    // Of the asset's import metadata, read when it registers or reports a change. The render thread must not ask the asset:
    // that takes its lock, and the asset holds it while it tells its nodes about a change, which may wait for that thread.
    bool full_fidelity = false;
    bool allows_object_detail = false; // Same world_mutex and generation as the registered payload.
};

// #610 S3: InstanceStore owns the per-scenario instance records, the
// node->slot lookup, the instance/asset generation counters and the
// asset-retention table. It is the boundary the prune predicate
// (_world_has_no_instances) and the sibling decomposition slices see:
// callers touch only these public methods, never the fields -- that is what
// lets S4/S5/S8 be extracted independently.
//
// It takes NO lock of its own: every method is called under the director's
// single world_mutex, preserving the one ThreadOwnedMutex ownership record
// the renderer-contract-boundary guard depends on.
//
// InstanceRecord::last_lod stays 0: the walk that changed it went with the chunk route.
class GaussianSplatSceneDirector::InstanceStore {
public:
    // --- instance queries ---
    bool is_empty() const { return instances.is_empty(); }
    uint32_t instance_count() const { return instances.size(); }
    bool has_instance(ObjectID p_node_id) const { return instance_lookup.has(p_node_id); }
    uint64_t generation() const { return instance_generation; }
    // The generation of what the deformation margin reads from the records (_deformation_visibility_margin_locked): wind
    // intensity and mode, effect_position_scale, and the effector filter. It counts every bump except those of
    // bump_generation_same_margin(), so a new kind of change invalidates the margin unless someone proves that it need not.
    uint64_t margin_generation() const { return instance_generation - same_margin_bumps; }
    uint64_t asset_generation() const { return instance_asset_generation; }
    // The canonical consumers' asset generation: every asset_generation() bump plus a frustum flip, which those consumers
    // draw as a visibility change (`visible && !frustum_culled`). The HLOD route ignores frustum flips (owner decision 34).
    uint64_t canonical_asset_generation() const { return instance_canonical_asset_generation; }

    const InstanceRecord *find(ObjectID p_node_id) const {
        const uint32_t *index_ptr = instance_lookup.getptr(p_node_id);
        if (!index_ptr || *index_ptr >= instances.size()) {
            return nullptr;
        }
        return &instances[*index_ptr];
    }
    InstanceRecord *find_mutable(ObjectID p_node_id) {
        uint32_t *index_ptr = instance_lookup.getptr(p_node_id);
        if (!index_ptr || *index_ptr >= instances.size()) {
            return nullptr;
        }
        _note_change(*index_ptr);
        return &instances[*index_ptr];
    }
    // Read-only view for the render-path builders.
    const LocalVector<InstanceRecord> &records() const { return instances; }
    // Mutable view for the S9-owned render-thread LOD walk, which edits
    // last_lod / dirty in place. Callers MUST NOT push or remove through
    // this handle -- membership changes go through append() / remove() so
    // instance_lookup stays consistent.
    LocalVector<InstanceRecord> &mutable_records() { return instances; }

    // --- instance mutations (keep instance_lookup consistent) ---
    void append(const InstanceRecord &p_record) {
        instance_lookup[p_record.node_id] = instances.size();
        instances.push_back(p_record);
        instances[instances.size() - 1].unpublished = false;
        _note_change(instances.size() - 1);
    }
    // Swap-remove the record for p_node_id, fixing up the moved record's
    // lookup slot. Returns false (and leaves r_asset_id untouched) when the
    // node is absent; otherwise sets r_asset_id to the removed record's
    // asset_id so the caller can release the matching asset record.
    bool remove(ObjectID p_node_id, uint64_t &r_asset_id) {
        uint32_t *index_ptr = instance_lookup.getptr(p_node_id);
        if (!index_ptr || *index_ptr >= instances.size()) {
            return false;
        }
        const uint32_t index = *index_ptr;
        r_asset_id = instances[index].asset_id;
        const uint32_t last_index = instances.size() - 1;
        if (index != last_index) {
            instances[index] = instances[last_index];
            instance_lookup[instances[index].node_id] = index;
            instances[index].unpublished = false; // Its old index says nothing about this one.
            _note_change(index);
        }
        instances.remove_at(last_index);
        instance_lookup.erase(p_node_id);
        return true;
    }

    // Saturating generation bumps (skip 0, the "unset" sentinel). Defined in
    // the .cpp so they can reuse the file-local saturating-increment helper.
    void bump_generation();
    // For a change to records that leaves every input of margin_generation() as it was: a move, a visibility flip.
    void bump_generation_same_margin();
    void bump_asset_generation(); // Also bumps canonical_asset_generation().
    void bump_canonical_asset_generation(); // A frustum flip: the canonical consumers only.

    void rebuild_sort_identity();

    // --- asset retention (retain/refresh/release policy moved out of the
    // director; see the .cpp definitions) ---
    bool retain_asset(const Ref<GaussianSplatAsset> &p_asset, uint64_t p_asset_id);
    bool refresh_asset(const Ref<GaussianSplatAsset> &p_asset, uint64_t p_asset_id, bool p_may_wait = true);
    void release_asset(uint64_t p_asset_id);
    // #2028: setters on an asset that is drawn come in groups, and between two of them the arrays do not belong together.
    // refresh_asset() only notes such an asset. This makes its copy, once, before a picture or a ray query reads it.
    void rebuild_stale_assets();

    // --- asset queries ---
    const AssetRecord *find_asset(uint64_t p_asset_id) const { return asset_records.getptr(p_asset_id); }
    bool has_asset(uint64_t p_asset_id) const { return asset_records.has(p_asset_id); }
    uint32_t asset_count() const { return asset_records.size(); }
    bool assets_empty() const { return asset_records.is_empty(); }
    const HashMap<uint64_t, AssetRecord> &assets() const { return asset_records; }

    // Drop every instance, lookup slot and asset record. Used by
    // teardown_world_for_scenario, which erases the whole world entry right
    // after; the generation counters are intentionally left untouched,
    // matching the prior inline teardown.
    void clear() {
        instances.clear();
        instance_lookup.clear();
        asset_records.clear();
        changed.clear();
        assets_changed = true;
    }

    // Brings the drawn state of this store up to date: the records that changed since the last call, and what p_freeze()
    // reads behind them. The render thread must rest (GaussianSplatSceneDirector::_publish_drawn_state). r_drawn has no
    // lookup by node: the render path walks the records.
    template <typename F>
    void publish_to(InstanceStore &r_drawn, const F &p_freeze) {
        r_drawn.instances.resize(instances.size());
        for (uint32_t index : changed) {
            if (index >= instances.size() || !instances[index].unpublished) { continue; } // Removed since, or a second entry.
            instances[index].unpublished = false;
            InstanceRecord &drawn = r_drawn.instances[index];
            // The render thread's LOD walk keeps its state in the drawn record.
            const bool same_node = drawn.node_id == instances[index].node_id;
            const bool same_asset = same_node && drawn.asset_id == instances[index].asset_id;
            const uint32_t last_lod = drawn.last_lod;
            const bool same_regions = same_node && drawn.region_overrides == instances[index].region_overrides;
            LocalVector<RegionOverrideGPU> regions = std::move(drawn.drawn_regions);
            drawn = instances[index];
            if (same_asset) { drawn.last_lod = last_lod; } // Another asset starts over.
            if (same_regions) { drawn.drawn_regions = std::move(regions); }
            p_freeze(drawn, same_regions);
            ++r_drawn.records_published;
        }
        changed.clear();
        if (assets_changed) {
            r_drawn.asset_records = asset_records;
            assets_changed = false;
        }
        // The render thread bumps its own generation, too (the LOD walk). A sum of two counters that only rise never comes
        // back to a value it had before.
        r_drawn.instance_generation = instance_generation + r_drawn.drawn_bumps;
        r_drawn.same_margin_bumps = same_margin_bumps;
        r_drawn.instance_asset_generation = instance_asset_generation;
        r_drawn.instance_canonical_asset_generation = instance_canonical_asset_generation;
        r_drawn.drawn = true;
    }
    void note_all() { // For a drawn state that starts empty. From here on changes are noted.
        changes_are_noted = true;
        for (uint32_t i = 0; i < instances.size(); ++i) { _note_change(i); }
        assets_changed = true;
    }
    bool has_drawn_state() const { return changes_are_noted; } // Of a live store.
    uint32_t get_changes_noted() const { return changed.size(); }
    uint64_t get_records_published() const { return records_published; } // Of a drawn store: the work so far.

private:
    void _note_change(uint32_t p_index) {
        if (!changes_are_noted || instances[p_index].unpublished) { return; } // The main thread draws: nobody would empty the list.
        instances[p_index].unpublished = true;
        if (changed.size() > 2 * instances.size() + 64) { // Many came and went without a frame, as in a minimised window.
            changed.clear();
            for (uint32_t i = 0; i < instances.size(); ++i) {
                if (instances[i].unpublished) { changed.push_back(i); }
            }
            return;
        }
        changed.push_back(p_index);
    }
    static bool _populate_gaussian_data_from_asset(const Ref<GaussianSplatAsset> &p_asset, Ref<GaussianData> &r_data);
    // #798 review round 4: drop a record's cached payload after a FAILED rebuild,
    // so a failed retain/refresh evicts the stale GaussianData instead of leaving
    // the render path drawing it. See the .cpp definition for the full rationale.
    void _evict_asset_data(AssetRecord &r_record);

    LocalVector<InstanceRecord> instances;
    LocalVector<uint32_t> changed; // Has the index of every record with `unpublished`, and old ones that publish_to() skips.
    bool changes_are_noted = false;
    bool assets_changed = true;
    bool has_stale_assets = false;
    bool drawn = false; // This is a drawn state, filled by publish_to().
    uint64_t drawn_bumps = 0;
    uint64_t records_published = 0;
    HashMap<ObjectID, uint32_t> instance_lookup;
    uint64_t instance_generation = 1;
    uint64_t same_margin_bumps = 0;
    uint64_t instance_asset_generation = 1;
    uint64_t instance_canonical_asset_generation = 1;
    HashMap<uint64_t, AssetRecord> asset_records;
};

#endif // SCENE_DIRECTOR_INSTANCE_STORE_H
