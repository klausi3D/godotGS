#pragma once

#ifdef TOOLS_ENABLED

#include "test_macros.h"
#include "../editor/gaussian_splat_gizmo_plugin.h"
#include "../nodes/gaussian_splat_bake_volume_3d.h"
#include "../nodes/sphere_effector_3d.h"

namespace TestSplatGizmo {

// Observe the lines that redraw actually submits for drawing and picking.
class OutlineRecorder : public GaussianSplatGizmoPlugin {
public:
    Vector<Vector3> lines;

    void draw_influence_outline(EditorNode3DGizmo *p_gizmo, const Vector<Vector3> &p_lines) override {
        lines = p_lines;
        GaussianSplatGizmoPlugin::draw_influence_outline(p_gizmo, p_lines);
    }

    void capture(Node3D *p_node) {
        Ref<EditorNode3DGizmo> gizmo;
        gizmo.instantiate();
        gizmo->set_node_3d(p_node);
        gizmo->set_selected(false);
        lines.clear();
        redraw(gizmo.ptr());
    }
};

TEST_CASE("[GaussianSplatting][Editor] Sphere effector gizmo uses the world radius under nonuniform scale") {
    Ref<OutlineRecorder> plugin;
    plugin.instantiate();
    Node3D *other = memnew(Node3D);
    CHECK_FALSE(plugin->has_gizmo(other));
    memdelete(other);

    SphereEffector3D *effector = memnew(SphereEffector3D);
    CHECK(plugin->has_gizmo(effector));
    effector->set_scale(Vector3(2, 0.5, 3));
    effector->set_radius(4);
    plugin->capture(effector);
    CHECK_FALSE(plugin->lines.is_empty());
    Vector3 extent;
    for (const Vector3 &point : plugin->lines) {
        const Vector3 offset = effector->get_transform().basis.xform(point);
        CHECK(Math::is_equal_approx(offset.length(), real_t(4)));
        extent = extent.max(offset.abs());
    }
    CHECK(extent.is_equal_approx(Vector3(4, 4, 4)));
    effector->set_radius(0);
    plugin->capture(effector);
    CHECK(plugin->lines.is_empty());
    memdelete(effector);
}

TEST_CASE("[GaussianSplatting][Editor] Bake gizmos follow the box or the overriding convex hull") {
    Ref<OutlineRecorder> plugin;
    plugin.instantiate();
    GaussianSplatBakeVolume3D *volumes[] = {
        memnew(GaussianSplatRegionVolume3D),
        memnew(GaussianSplatWindVolume3D),
        memnew(GaussianSplatDynamicIslandVolume3D),
    };
    for (GaussianSplatBakeVolume3D *volume : volumes) {
        CHECK(plugin->has_gizmo(volume));
        volume->set_volume_size(Vector3(2, 4, 6));
        plugin->capture(volume);
        CHECK(plugin->lines.size() == 24);
        for (const Vector3 &point : plugin->lines) {
            CHECK(point.abs() == Vector3(1, 2, 3));
        }

        PackedVector3Array hull = { Vector3(), Vector3(1, 0, 0), Vector3(0, 1, 0) };
        volume->set_hull_points(hull);
        plugin->capture(volume);
        CHECK(plugin->lines.is_empty());

        hull.push_back(Vector3(0, 0, 1));
        volume->set_hull_points(hull);
        plugin->capture(volume);
        CHECK(plugin->lines.size() == 12);
        for (const Vector3 &corner : hull) {
            bool found = false;
            for (const Vector3 &point : plugin->lines) {
                found = found || point.is_equal_approx(corner);
            }
            CHECK(found);
        }
        memdelete(volume);
    }
}

} // namespace TestSplatGizmo

#endif // TOOLS_ENABLED
