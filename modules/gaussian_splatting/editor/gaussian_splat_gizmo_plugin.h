#ifndef GAUSSIAN_SPLAT_GIZMO_PLUGIN_H
#define GAUSSIAN_SPLAT_GIZMO_PLUGIN_H

#ifdef TOOLS_ENABLED

#include "editor/scene/3d/node_3d_editor_plugin.h"
#include "scene/resources/material.h"
#include "scene/resources/texture.h"

#include "../nodes/gaussian_splat_node_3d.h"

class GaussianSplatGizmoPlugin : public EditorNode3DGizmoPlugin {
    GDCLASS(GaussianSplatGizmoPlugin, EditorNode3DGizmoPlugin);

private:
    // Gizmo materials
    Ref<StandardMaterial3D> bounds_material;
    Ref<StandardMaterial3D> bounds_material_selected;
    Ref<StandardMaterial3D> lod_sphere_materials[3];
    Ref<StandardMaterial3D> statistics_material;
    Ref<StandardMaterial3D> performance_material_good;
    Ref<StandardMaterial3D> performance_material_warning;
    Ref<StandardMaterial3D> performance_material_critical;
    Ref<StandardMaterial3D> preview_wire_material;
    Ref<StandardMaterial3D> preview_point_material;
    Ref<StandardMaterial3D> preview_heatmap_materials[3];

    // Transient, editor-only state. Never attach selection to a shared resource.
    struct Selection {
        ObjectID node;
        ObjectID asset;
        uint32_t version = 0;
        Vector3 marker;
        AABB box;
        int count = 0;
    } selection;

    void _resize_box(GaussianSplatNode3D *p_node, const AABB &p_box);
    void _draw_box(EditorNode3DGizmo *p_gizmo);

    void create_materials();

protected:
    static void _bind_methods() {}
    virtual void draw_influence_outline(EditorNode3DGizmo *p_gizmo, const Vector<Vector3> &p_lines);

public:
    GaussianSplatGizmoPlugin();

    bool has_gizmo(Node3D *p_spatial) override;
    String get_gizmo_name() const override;
    int get_priority() const override;

    void redraw(EditorNode3DGizmo *p_gizmo) override;
    int subgizmos_intersect_ray(const EditorNode3DGizmo *p_gizmo, Camera3D *p_camera, const Vector2 &p_point) const override;
    Vector<int> subgizmos_intersect_frustum(const EditorNode3DGizmo *p_gizmo, const Camera3D *p_camera, const Vector<Plane> &p_frustum) const override;
    Transform3D get_subgizmo_transform(const EditorNode3DGizmo *p_gizmo, int p_id) const override;
    void set_subgizmo_transform(const EditorNode3DGizmo *p_gizmo, int p_id, Transform3D p_transform) override;
    void commit_subgizmos(const EditorNode3DGizmo *p_gizmo, const Vector<int> &p_ids, const Vector<Transform3D> &p_restore, bool p_cancel) override;

    // The toolbar owns activation. A failed pick clears the previous box.
    static bool supports_box(GaussianSplatNode3D *p_node);
    bool pick_box(GaussianSplatNode3D *p_node, Node *p_root, const Vector3 &p_from, const Vector3 &p_to, uint32_t p_layers);
    void clear_box();
    int box_count(GaussianSplatNode3D *p_node) const; // -1 without a current box on this instance.
    String get_handle_name(const EditorNode3DGizmo *p_gizmo, int p_id, bool p_secondary) const override;
    Variant get_handle_value(const EditorNode3DGizmo *p_gizmo, int p_id, bool p_secondary) const override;
    void set_handle(const EditorNode3DGizmo *p_gizmo, int p_id, bool p_secondary, Camera3D *p_camera, const Point2 &p_point) override;
    void commit_handle(const EditorNode3DGizmo *p_gizmo, int p_id, bool p_secondary, const Variant &p_restore, bool p_cancel) override;

    // Custom helpers
    void draw_bounds(EditorNode3DGizmo *p_gizmo, GaussianSplatNode3D *p_node);
    void draw_lod_radius(EditorNode3DGizmo *p_gizmo, GaussianSplatNode3D *p_node);
    void draw_statistics(EditorNode3DGizmo *p_gizmo, GaussianSplatNode3D *p_node);
    // Virtual so a test can observe whether redraw() reaches the preview.
    virtual void draw_splat_preview(EditorNode3DGizmo *p_gizmo, GaussianSplatNode3D *p_node);

    // #1220: the Wireframe/Points/Heatmap preview draws only while the node is
    // selected, like the GeometryInstance3D and particle gizmos upstream.
    static bool should_draw_splat_preview(const GaussianSplatNode3D *p_node, bool p_selected);
    // #1220: half-arm of a Points/Heatmap preview cross. 1 % of the longest axis of
    // the 5th-95th percentile box of the sampled points, never less than 0.01, so a
    // few far floaters cannot inflate it the way they inflate the raw AABB.
    static float compute_preview_cross_half_extent(const Vector<Vector3> &p_points);
};

#endif // TOOLS_ENABLED

#endif // GAUSSIAN_SPLAT_GIZMO_PLUGIN_H
