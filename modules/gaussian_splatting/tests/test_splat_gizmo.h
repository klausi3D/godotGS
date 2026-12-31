#pragma once

#ifdef TOOLS_ENABLED

#include "test_macros.h"
#include "test_gaussian_splat_ray_query.h"
#include "scene/3d/camera_3d.h"
#include "scene/3d/mesh_instance_3d.h"
#include "scene/resources/3d/primitive_meshes.h"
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

TEST_CASE("[GaussianSplatting][Editor][SceneTree] Splat Box follows only the picked instance and cancels a face drag without editing the asset") {
    using namespace TestGaussianSplatRayQuery;
    Scene scene;
    const Vector3 centre(0.5, 0, 0);
    const Ref<GaussianSplatAsset> asset = make_asset({ make_splat(centre), make_splat(centre + Vector3(0, 0, -0.07)),
            make_splat(centre + Vector3(0.4, 0, 0)) });
    if (!scene.is_ready() || asset.is_null()) {
        FAIL("The test needs a SceneTree and synthetic splats.");
        return;
    }
    asset->set_asset_type(GaussianSplatAsset::ASSET_TYPE_STATIC);
    const Basis rotation(Vector3(0, 0, 1), Math::PI / 2);
    const Transform3D transform(rotation.scaled(Vector3(2, 2, 2)), Vector3(1, 0, 0));
    GaussianSplatNode3D *a = scene.add(asset, transform);
    GaussianSplatNode3D *b = scene.add(asset, Transform3D(rotation, Vector3(-2, 1, 0)));
    const PackedFloat32Array before = asset->get_positions();
    const uint32_t version = asset->get_payload_version();
    Ref<GaussianSplatGizmoPlugin> plugin;
    plugin.instantiate();
    const auto pick = [&](const Vector3 &p_point) {
        return plugin->pick_box(a, scene.root, p_point + Vector3(0, 0, 5), p_point - Vector3(0, 0, 5), UINT32_MAX);
    };
    CHECK(plugin->box_count(a) == -1);
    CHECK(pick(transform.xform(centre)));
    CHECK(plugin->box_count(a) == 2); // Includes a centre behind the first one.
    CHECK(plugin->box_count(b) == -1);

    Ref<EditorNode3DGizmo> gizmo;
    gizmo.instantiate();
    gizmo->set_node_3d(a);
    const Variant restore = plugin->get_handle_value(gizmo.ptr(), 1, false);
    CHECK(AABB(restore).get_center().is_equal_approx(centre));
    SubViewport *viewport = memnew(SubViewport);
    viewport->set_size(Size2i(400, 400));
    scene.root->add_child(viewport);
    scene.nodes.push_back(viewport->get_instance_id());
    Camera3D *camera = memnew(Camera3D);
    camera->set_orthogonal(6, 0.1, 20);
    camera->set_position(Vector3(0, 0, 5));
    viewport->add_child(camera);
    const Point2 drag = camera->unproject_position(transform.xform(centre + Vector3(0.6, 0, 0)));
    plugin->set_handle(gizmo.ptr(), 1, false, camera, drag);
    CHECK(plugin->box_count(a) == 3);
    plugin->commit_handle(gizmo.ptr(), 1, false, restore, true);
    CHECK(plugin->box_count(a) == 2);
    CHECK_FALSE(pick(b->get_global_transform().xform(centre)));
    CHECK(plugin->box_count(a) == -1);
    CHECK(plugin->box_count(b) == -1);
    CHECK(pick(transform.xform(centre)));
    CHECK_FALSE(pick(Vector3(8, 8, 0)));
    CHECK(plugin->box_count(a) == -1);
    CHECK(pick(transform.xform(centre)));
    CHECK(asset->get_positions() == before);
    CHECK(asset->get_payload_version() == version);
    CHECK(a->get_splat_asset() == asset);
    CHECK(b->get_splat_asset() == asset);

    Ref<GaussianSplatAsset> replacement = make_asset({ make_splat(Vector3(4, 4, 4)) });
    if (replacement.is_null()) {
        FAIL("Expected a second synthetic payload.");
        return;
    }
    replacement->set_asset_type(GaussianSplatAsset::ASSET_TYPE_STATIC);
    CHECK(asset->copy_from(replacement) == OK);
    CHECK(plugin->box_count(a) == -1);
}

TEST_CASE("[GaussianSplatting][Editor][SceneTree] Splat Box ignores a foreground instance only while its preview is disabled") {
    using namespace TestGaussianSplatRayQuery;
    Scene scene;
    const Ref<GaussianSplatAsset> asset = make_asset({ make_splat(Vector3()) });
    if (!scene.is_ready() || asset.is_null()) {
        FAIL("The test needs a SceneTree and synthetic splats.");
        return;
    }
    asset->set_asset_type(GaussianSplatAsset::ASSET_TYPE_STATIC);
    GaussianSplatNode3D *target = scene.add(asset);
    GaussianSplatNode3D *front = scene.add(asset, Transform3D(Basis(), Vector3(0, 0, 3)));
    Ref<GaussianSplatGizmoPlugin> plugin;
    plugin.instantiate();
    const auto pick = [&]() {
        return plugin->pick_box(target, scene.root, Vector3(0, 0, 10), Vector3(0, 0, -10), UINT32_MAX);
    };
    front->set_preview_enabled(false);
    CHECK(scene.pick_z());
    CHECK(scene.result->get_collider() == front); // The unfiltered runtime query still sees it.
    CHECK(pick());
    CHECK(plugin->box_count(target) == 1);
    CHECK(plugin->box_count(front) == -1);

    front->set_preview_enabled(true);
    CHECK_FALSE(pick());
    CHECK(plugin->box_count(target) == -1);
    front->set_preview_enabled(false);
    CHECK(pick());
    CHECK(plugin->box_count(target) == 1);
}

TEST_CASE("[GaussianSplatting][Editor][SceneTree] Splat Box rejects an occluding mesh without a collider and a partial splat hit") {
    using namespace TestGaussianSplatRayQuery;
    Scene scene;
    const Ref<GaussianSplatAsset> asset = make_asset({ make_splat(Vector3()) });
    if (!scene.is_ready() || asset.is_null()) {
        FAIL("The test needs a SceneTree and synthetic splats.");
        return;
    }
    GaussianSplatNode3D *target = scene.add(asset);
    Ref<GaussianSplatGizmoPlugin> plugin;
    plugin.instantiate();
    const auto pick = [&]() {
        return plugin->pick_box(target, scene.root, Vector3(0, 0, 10), Vector3(0, 0, -10), UINT32_MAX);
    };
    CHECK_FALSE(pick()); // Dynamic asset.
    asset->set_asset_type(GaussianSplatAsset::ASSET_TYPE_STATIC);
    MeshInstance3D *mesh = memnew(MeshInstance3D);
    Ref<BoxMesh> box;
    box.instantiate();
    mesh->set_mesh(box);
    mesh->set_position(Vector3(0, 0, -3));
    scene.root->add_child(mesh);
    scene.nodes.push_back(mesh->get_instance_id());
    CHECK(pick());
    mesh->set_transform(Transform3D(Basis::from_scale(Vector3(0, 1, 1)), Vector3(20, 0, 3)));
    CHECK(pick()); // A collapsed box far away cannot block every pick in the scene.
    mesh->set_transform(Transform3D(Basis(), Vector3(0, 0, 3)));
    Ref<ArrayMesh> wire;
    wire.instantiate();
    Array arrays;
    arrays.resize(Mesh::ARRAY_MAX);
    arrays[Mesh::ARRAY_VERTEX] = PackedVector3Array{ Vector3(-1, -1, 0), Vector3(1, -1, 0), Vector3(1, 1, 0),
        Vector3(-1, 1, 0), Vector3(-1, -1, 0) };
    wire->add_surface_from_arrays(Mesh::PRIMITIVE_LINE_STRIP, arrays);
    mesh->set_mesh(wire);
    CHECK(mesh->get_aabb().intersects_segment(Vector3(0, 0, 7), Vector3(0, 0, -3)));
    CHECK(pick()); // The ray crosses the empty centre of a wire rectangle.
    mesh->set_mesh(box);
    mesh->set_position(Vector3(0.15, 0, 3));
    CHECK_FALSE(pick());
    CHECK(plugin->box_count(target) == -1);
    mesh->hide();
    CHECK(pick());

    Node3D *owner = memnew(Node3D);
    scene.root->add_child(owner);
    scene.nodes.push_back(owner->get_instance_id());
    StaticChunk chunk;
    chunk.center = Vector3(0, 0, 5);
    chunk.radius = 2;
    chunk.bounds = AABB(chunk.center, Vector3()).grow(1);
    chunk.indices.push_back(0);
    GaussianSplatSceneDirector::WorldSubmission submission;
    submission.owner_id = owner->get_instance_id();
    submission.scenario = scene.world->get_scenario();
    submission.gaussian_data = make_data({ make_splat(chunk.center) });
    submission.static_chunks.push_back(chunk);
    submission.bounds = chunk.bounds;
    CHECK(scene.director->submit_world_submission(submission));
    CHECK(scene.pick_z());
    CHECK(scene.result->get_collider() == target);
    CHECK(scene.result->is_partial());
    CHECK_FALSE(pick());
    CHECK(plugin->box_count(target) == -1);
    scene.director->release_world_submission(owner->get_instance_id());
    CHECK(pick());
    plugin->clear_box();
    CHECK(plugin->box_count(target) == -1);
}

} // namespace TestSplatGizmo

#endif // TOOLS_ENABLED
