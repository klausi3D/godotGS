#ifndef SCENE_DIRECTOR_WORLD_REGISTRY_H
#define SCENE_DIRECTOR_WORLD_REGISTRY_H

// SharedWorld and the inline WorldRegistry methods of GaussianSplatSceneDirector (#610 S8). This is the
// one include for the director's .cpp files: it pulls in every component header.

#include "gaussian_splat_scene_director.h"
#include "scene_director_deferred_work.h"
#include "scene_director_instance_store.h"
#include "gaussian_splat_scene_director.h"
#include "scene_director_instance_store.h"
#include "scene_director_renderer_lifecycle.h"
#include "scene_director_sphere_effector_store.h"
#include "scene_director_submission_store.h"

struct GaussianSplatSceneDirector::SharedWorld {
    RID scenario;
    RendererLifecycleOwner renderer_owner;
    InstanceStore instance_store;
    SphereEffectorStore sphere_effector_store;
    SubmissionStore submission_store;
    // Shared by the world's direct frame_pre_draw callbacks. Protected by world_mutex, owned/pruned with this world.
    struct DeformationVisibilityCache {
        bool valid = false;
        uint64_t pre_draw_epoch = 0;
        uint64_t row_generation = 0; // InstanceStore::margin_generation().
        uint64_t effector_generation = 0;
        bool wind_enabled = false;
        float wind_strength = 0.0f;
        gs::settings::GSSphereEffectorSettings project_effector;
        double margin = 0.0;
        uint64_t rows_built = 0; // Since the world exists: the work the margin costs, whatever the machine.
    };
    mutable DeformationVisibilityCache deformation_visibility_cache;
    // #610 S9: the per-instance LOD-walk memoization + the walk itself.

    // The rest is used in GaussianSplatSceneDirector::drawn_worlds only: what the render thread reads while it draws.
    bool drawn = false;
    const GaussianSplatRenderer *drawn_for = nullptr; // Instead of renderer_owner, whose references decide about pruning.
    ObjectID drawn_for_id; // The same renderer: another one can get the address of a freed one.
    InstanceGradingGPU drawn_default_grading = {};
    LocalVector<RegionOverrideGPU> drawn_world_regions;
};

inline bool GaussianSplatSceneDirector::WorldRegistry::is_empty() const { return worlds.is_empty(); }
inline uint32_t GaussianSplatSceneDirector::WorldRegistry::size() const { return worlds.size(); }
inline bool GaussianSplatSceneDirector::WorldRegistry::has(const RID &p_scenario) const { return worlds.has(p_scenario); }
inline GaussianSplatSceneDirector::SharedWorld * GaussianSplatSceneDirector::WorldRegistry::find(const RID &p_scenario) { return worlds.getptr(p_scenario); }
inline const GaussianSplatSceneDirector::SharedWorld * GaussianSplatSceneDirector::WorldRegistry::find(const RID &p_scenario) const { return worlds.getptr(p_scenario); }
inline GaussianSplatSceneDirector::SharedWorld * GaussianSplatSceneDirector::WorldRegistry::insert(const RID &p_scenario, const GaussianSplatSceneDirector::SharedWorld &p_world) {
    worlds.insert(p_scenario, p_world);
    return worlds.getptr(p_scenario);
}
inline void GaussianSplatSceneDirector::WorldRegistry::erase(const RID &p_scenario) { worlds.erase(p_scenario); }
inline void GaussianSplatSceneDirector::WorldRegistry::clear() { worlds.clear(); }
inline HashMap<RID, GaussianSplatSceneDirector::SharedWorld>::Iterator GaussianSplatSceneDirector::WorldRegistry::begin() { return worlds.begin(); }
inline HashMap<RID, GaussianSplatSceneDirector::SharedWorld>::Iterator GaussianSplatSceneDirector::WorldRegistry::end() { return worlds.end(); }
inline HashMap<RID, GaussianSplatSceneDirector::SharedWorld>::ConstIterator GaussianSplatSceneDirector::WorldRegistry::begin() const { return worlds.begin(); }
inline HashMap<RID, GaussianSplatSceneDirector::SharedWorld>::ConstIterator GaussianSplatSceneDirector::WorldRegistry::end() const { return worlds.end(); }

#endif // SCENE_DIRECTOR_WORLD_REGISTRY_H
