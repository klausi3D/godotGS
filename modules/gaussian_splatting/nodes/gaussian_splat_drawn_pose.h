#ifndef GAUSSIAN_SPLAT_DRAWN_POSE_H
#define GAUSSIAN_SPLAT_DRAWN_POSE_H

#include "scene/3d/node_3d.h"
#include "scene/main/scene_tree.h"

// Where a node is drawn. With physics interpolation SceneTreeFTI decides that once per frame, between two ticks, and
// hands it over through fti_update_servers_xform(); without it, it is the node's global transform. A node that owns one:
//   - sets it when it enters the tree or the world;
//   - sets it in fti_update_servers_xform(), and in NOTIFICATION_TRANSFORM_CHANGED while interpolation is off;
//   - sets its global transform when its visibility changes: SceneTreeFTI passes hidden nodes over;
//   - asks outdated() before every frame, because no notification tells when interpolation is switched. Switched on, a move
//     made before that in the same frame would get lost: SceneTreeFTI was still off and did not list it, and is on when the
//     move's NOTIFICATION_TRANSFORM_CHANGED arrives. Switched off, the last drawn pose lies between two ticks.
class GaussianSplatDrawnPose {
    Transform3D pose;
    bool interpolated = false; // Whether interpolation was on when the pose was set.

public:
    void set(const Transform3D &p_pose) {
        pose = p_pose;
        interpolated = SceneTree::is_fti_enabled();
    }
    Transform3D get(const Node3D *p_node) const { return SceneTree::is_fti_enabled() ? pose : p_node->get_global_transform(); }
    bool outdated() const { return interpolated != SceneTree::is_fti_enabled(); }
};

#endif // GAUSSIAN_SPLAT_DRAWN_POSE_H
