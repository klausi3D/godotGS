#ifdef TOOLS_ENABLED

#include "gaussian_splat_gizmo_plugin.h"
#include "core/config/project_settings.h"
#include "core/math/convex_hull.h"
#include "core/math/math_defs.h"
#include "editor/editor_node.h"
#include "editor/settings/editor_settings.h"
#include "editor/editor_undo_redo_manager.h"
#include "core/math/triangle_mesh.h"
#include "scene/3d/camera_3d.h"
#include "scene/3d/mesh_instance_3d.h"
#include "../core/gaussian_splat_ray_query.h"
#include "../core/gaussian_splat_scene_director.h"
#include "scene/resources/3d/box_shape_3d.h"
#include "scene/resources/3d/sphere_shape_3d.h"
#include "scene/resources/texture.h"

#include "../core/gs_vector_alloc.h"
#include "../nodes/gaussian_splat_bake_volume_3d.h"
#include "../nodes/gaussian_splat_node_3d.h"
#include "../nodes/sphere_effector_3d.h"

GaussianSplatGizmoPlugin::GaussianSplatGizmoPlugin() {
    create_materials();
}

void GaussianSplatGizmoPlugin::create_materials() {
    // Bounds material (wireframe box)
    bounds_material.instantiate();
    bounds_material->set_shading_mode(StandardMaterial3D::SHADING_MODE_UNSHADED);
    bounds_material->set_flag(BaseMaterial3D::FLAG_ALBEDO_FROM_VERTEX_COLOR, true);
    bounds_material->set_albedo(Color(0.5, 0.7, 1.0, 0.3));
    bounds_material->set_transparency(StandardMaterial3D::TRANSPARENCY_ALPHA);

    // Selected bounds material
    bounds_material_selected.instantiate();
    bounds_material_selected->set_shading_mode(StandardMaterial3D::SHADING_MODE_UNSHADED);
    bounds_material_selected->set_flag(BaseMaterial3D::FLAG_ALBEDO_FROM_VERTEX_COLOR, true);
    bounds_material_selected->set_albedo(Color(1.0, 0.8, 0.2, 0.6));
    bounds_material_selected->set_transparency(StandardMaterial3D::TRANSPARENCY_ALPHA);

    // LOD visualization materials
    const Color lod_colors[3] = {
        Color(0.2, 1.0, 0.2, 0.25),
        Color(1.0, 0.8, 0.2, 0.2),
        Color(1.0, 0.3, 0.2, 0.15)
    };
    for (int i = 0; i < 3; i++) {
        lod_sphere_materials[i].instantiate();
        lod_sphere_materials[i]->set_shading_mode(StandardMaterial3D::SHADING_MODE_UNSHADED);
        lod_sphere_materials[i]->set_flag(BaseMaterial3D::FLAG_ALBEDO_FROM_VERTEX_COLOR, true);
        lod_sphere_materials[i]->set_albedo(lod_colors[i]);
        lod_sphere_materials[i]->set_transparency(StandardMaterial3D::TRANSPARENCY_ALPHA);
    }

    // Statistics overlay material
    statistics_material.instantiate();
    statistics_material->set_shading_mode(StandardMaterial3D::SHADING_MODE_UNSHADED);
    statistics_material->set_flag(BaseMaterial3D::FLAG_ALBEDO_FROM_VERTEX_COLOR, true);
    statistics_material->set_albedo(Color(1.0, 1.0, 1.0, 0.9));

    // Performance overlay materials
    performance_material_good.instantiate();
    performance_material_good->set_shading_mode(StandardMaterial3D::SHADING_MODE_UNSHADED);
    performance_material_good->set_albedo(Color(0.2, 0.9, 0.2, 0.8));
    performance_material_good->set_transparency(StandardMaterial3D::TRANSPARENCY_ALPHA);

    performance_material_warning.instantiate();
    performance_material_warning->set_shading_mode(StandardMaterial3D::SHADING_MODE_UNSHADED);
    performance_material_warning->set_albedo(Color(0.95, 0.75, 0.2, 0.85));
    performance_material_warning->set_transparency(StandardMaterial3D::TRANSPARENCY_ALPHA);

    performance_material_critical.instantiate();
    performance_material_critical->set_shading_mode(StandardMaterial3D::SHADING_MODE_UNSHADED);
    performance_material_critical->set_albedo(Color(0.95, 0.25, 0.15, 0.9));
    performance_material_critical->set_transparency(StandardMaterial3D::TRANSPARENCY_ALPHA);

    // Preview materials
    preview_wire_material.instantiate();
    preview_wire_material->set_shading_mode(StandardMaterial3D::SHADING_MODE_UNSHADED);
    preview_wire_material->set_albedo(Color(0.7, 0.9, 1.0, 0.8));
    preview_wire_material->set_transparency(StandardMaterial3D::TRANSPARENCY_ALPHA);

    preview_point_material.instantiate();
    preview_point_material->set_shading_mode(StandardMaterial3D::SHADING_MODE_UNSHADED);
    preview_point_material->set_flag(BaseMaterial3D::FLAG_ALBEDO_FROM_VERTEX_COLOR, true);
    preview_point_material->set_albedo(Color(0.9, 0.9, 1.0));
    preview_point_material->set_transparency(StandardMaterial3D::TRANSPARENCY_ALPHA);

    const Color heatmap_colors[3] = {
        Color(0.0, 0.6, 1.0, 0.9),
        Color(1.0, 0.8, 0.2, 0.9),
        Color(1.0, 0.2, 0.1, 0.9)
    };
    for (int i = 0; i < 3; i++) {
        preview_heatmap_materials[i].instantiate();
        preview_heatmap_materials[i]->set_shading_mode(StandardMaterial3D::SHADING_MODE_UNSHADED);
        preview_heatmap_materials[i]->set_albedo(heatmap_colors[i]);
        preview_heatmap_materials[i]->set_transparency(StandardMaterial3D::TRANSPARENCY_ALPHA);
    }
}

bool GaussianSplatGizmoPlugin::has_gizmo(Node3D *p_spatial) {
    return Object::cast_to<GaussianSplatNode3D>(p_spatial) ||
            Object::cast_to<SphereEffector3D>(p_spatial) ||
            Object::cast_to<GaussianSplatBakeVolume3D>(p_spatial);
}

String GaussianSplatGizmoPlugin::get_gizmo_name() const {
    return "GaussianSplat";
}

int GaussianSplatGizmoPlugin::get_priority() const {
    return -1; // Default priority
}

namespace {

Vector<Vector3> effector_lines(const SphereEffector3D *p_effector) {
    // The shader measures distance in world metres. Undo the gizmo transform's
    // basis so a scaled parent cannot stretch or enlarge the sphere.
    const real_t radius = p_effector->get_radius();
    const Basis basis = p_effector->is_inside_tree() ? p_effector->get_global_transform().basis : p_effector->get_transform().basis;
    if (radius <= 0 || !basis.is_finite() || basis.determinant() == 0) {
        return {};
    }
    const Basis to_local = basis.inverse();
    Vector<Vector3> lines;
    constexpr int segments = 48;
    for (int axis = 0; axis < 3; ++axis) {
        Vector3 previous = to_local.get_column(axis) * radius;
        for (int i = 1; i <= segments; ++i) {
            const real_t angle = Math::TAU * i / segments;
            Vector3 point;
            point[axis] = Math::cos(angle) * radius;
            point[(axis + 1) % 3] = Math::sin(angle) * radius;
            const Vector3 next = to_local.xform(point);
            if (!next.is_finite()) {
                return {};
            }
            lines.push_back(previous);
            lines.push_back(next);
            previous = next;
        }
    }
    return lines;
}

Vector<Vector3> bake_volume_lines(const GaussianSplatBakeVolume3D *p_volume) {
    Vector<Vector3> lines;
    const PackedVector3Array hull = p_volume->get_hull_points();
    if (hull.is_empty()) {
        const Vector3 size = p_volume->get_volume_size();
        const AABB box(-size * 0.5, size);
        for (int i = 0; i < 12; ++i) {
            Vector3 a, b;
            box.get_edge(i, a, b);
            lines.push_back(a);
            lines.push_back(b);
        }
        return lines;
    }

    // The baker uses the convex hull instead of the box and rejects invalid hulls.
    for (const Vector3 &point : hull) {
        if (!point.is_finite()) {
            return {};
        }
    }
    Geometry3D::MeshData mesh;
    if (hull.size() < 4 || ConvexHullComputer::convex_hull(hull, mesh) != OK || mesh.faces.size() < 4) {
        return {};
    }
    for (const Geometry3D::MeshData::Edge &edge : mesh.edges) {
        lines.push_back(mesh.vertices[edge.vertex_a]);
        lines.push_back(mesh.vertices[edge.vertex_b]);
    }
    return lines;
}

} // namespace

void GaussianSplatGizmoPlugin::draw_influence_outline(EditorNode3DGizmo *p_gizmo, const Vector<Vector3> &p_lines) {
    if (p_lines.is_empty()) {
        return;
    }
    p_gizmo->add_lines(p_lines, p_gizmo->is_selected() ? bounds_material_selected : preview_wire_material);
    p_gizmo->add_collision_segments(p_lines);
}

void GaussianSplatGizmoPlugin::redraw(EditorNode3DGizmo *p_gizmo) {
    p_gizmo->clear();

    Node3D *node = p_gizmo->get_node_3d();
    if (const SphereEffector3D *effector = Object::cast_to<SphereEffector3D>(node)) {
        draw_influence_outline(p_gizmo, effector_lines(effector));
        return;
    }
    if (const GaussianSplatBakeVolume3D *volume = Object::cast_to<GaussianSplatBakeVolume3D>(node)) {
        draw_influence_outline(p_gizmo, bake_volume_lines(volume));
        return;
    }
    GaussianSplatNode3D *splat_node = Object::cast_to<GaussianSplatNode3D>(node);
    if (!splat_node) {
        return;
    }

    if (p_gizmo->is_selected() && box_count(splat_node) >= 0) {
        _draw_box(p_gizmo);
    }

    // Always draw bounds if enabled or selected
    if (splat_node->is_showing_bounds() || p_gizmo->is_selected()) {
        draw_bounds(p_gizmo, splat_node);
    }

    // Draw LOD radius indicator
    if (splat_node->is_showing_lod_spheres() || p_gizmo->is_selected()) {
        draw_lod_radius(p_gizmo, splat_node);
    }

    // Draw statistics overlay and performance metrics
    if (splat_node->is_showing_statistics() || splat_node->is_showing_timing_gizmo()) {
        draw_statistics(p_gizmo, splat_node);
    }

    // Draw splat preview (simplified representation)
    if (should_draw_splat_preview(splat_node, p_gizmo->is_selected())) {
        draw_splat_preview(p_gizmo, splat_node);
    }
}

bool GaussianSplatGizmoPlugin::should_draw_splat_preview(const GaussianSplatNode3D *p_node, bool p_selected) {
    // Splats are composited at the end of the frame, so these lines always sit on
    // top of them (#1220). Drawing them for every unselected node covered the view.
    return p_node != nullptr && p_selected && p_node->is_preview_enabled() &&
            p_node->get_splat_asset().is_valid() &&
            p_node->get_debug_draw_mode() != GaussianSplatNode3D::DEBUG_DRAW_OFF;
}

float GaussianSplatGizmoPlugin::compute_preview_cross_half_extent(const Vector<Vector3> &p_points) {
    const float min_half_extent = 0.01f;
    const int count = p_points.size();
    if (count == 0) {
        return min_half_extent;
    }

    // Per-axis 5th-95th percentile. The raw AABB includes floaters: on an 8M-splat
    // outdoor scan it was 5256 m long, which made every arm 52.6 m (#1220).
    // Drop floor(5 %) of the samples at each end, so exactly 5 % of floaters on
    // one side are all excluded (ceil(0.95 * (count - 1)) kept the first one).
    const int trim = count / 20;
    const int lo = trim;
    const int hi = count - 1 - trim;
    float longest = 0.0f;
    Vector<float> axis_values;
    if (!gs_resize_or_fail(axis_values, count, "GaussianSplatGizmoPlugin::compute_preview_cross_half_extent")) {
        return min_half_extent;
    }
    for (int axis = 0; axis < 3; axis++) {
        float *w = axis_values.ptrw();
        for (int i = 0; i < count; i++) {
            w[i] = p_points[i][axis];
        }
        axis_values.sort();
        longest = MAX(longest, axis_values[hi] - axis_values[lo]);
    }
    return MAX(min_half_extent, longest * 0.01f);
}

void GaussianSplatGizmoPlugin::draw_bounds(EditorNode3DGizmo *p_gizmo, GaussianSplatNode3D *p_node) {
    AABB aabb = p_node->get_aabb();
    if (aabb.size == Vector3()) {
        return;
    }

    Vector<Vector3> lines;
    Vector3 min_pos = aabb.position;
    Vector3 max_pos = aabb.position + aabb.size;

    // Draw box edges
    // Bottom face
    lines.push_back(Vector3(min_pos.x, min_pos.y, min_pos.z));
    lines.push_back(Vector3(max_pos.x, min_pos.y, min_pos.z));

    lines.push_back(Vector3(max_pos.x, min_pos.y, min_pos.z));
    lines.push_back(Vector3(max_pos.x, min_pos.y, max_pos.z));

    lines.push_back(Vector3(max_pos.x, min_pos.y, max_pos.z));
    lines.push_back(Vector3(min_pos.x, min_pos.y, max_pos.z));

    lines.push_back(Vector3(min_pos.x, min_pos.y, max_pos.z));
    lines.push_back(Vector3(min_pos.x, min_pos.y, min_pos.z));

    // Top face
    lines.push_back(Vector3(min_pos.x, max_pos.y, min_pos.z));
    lines.push_back(Vector3(max_pos.x, max_pos.y, min_pos.z));

    lines.push_back(Vector3(max_pos.x, max_pos.y, min_pos.z));
    lines.push_back(Vector3(max_pos.x, max_pos.y, max_pos.z));

    lines.push_back(Vector3(max_pos.x, max_pos.y, max_pos.z));
    lines.push_back(Vector3(min_pos.x, max_pos.y, max_pos.z));

    lines.push_back(Vector3(min_pos.x, max_pos.y, max_pos.z));
    lines.push_back(Vector3(min_pos.x, max_pos.y, min_pos.z));

    // Vertical edges
    lines.push_back(Vector3(min_pos.x, min_pos.y, min_pos.z));
    lines.push_back(Vector3(min_pos.x, max_pos.y, min_pos.z));

    lines.push_back(Vector3(max_pos.x, min_pos.y, min_pos.z));
    lines.push_back(Vector3(max_pos.x, max_pos.y, min_pos.z));

    lines.push_back(Vector3(max_pos.x, min_pos.y, max_pos.z));
    lines.push_back(Vector3(max_pos.x, max_pos.y, max_pos.z));

    lines.push_back(Vector3(min_pos.x, min_pos.y, max_pos.z));
    lines.push_back(Vector3(min_pos.x, max_pos.y, max_pos.z));

    Ref<Material> material = p_gizmo->is_selected() ? bounds_material_selected : bounds_material;
    p_gizmo->add_lines(lines, material, false);

    // Add collision for selection
    Vector<Vector3> collision_segments;
    collision_segments.append_array(lines);
    p_gizmo->add_collision_segments(collision_segments);
}

void GaussianSplatGizmoPlugin::draw_lod_radius(EditorNode3DGizmo *p_gizmo, GaussianSplatNode3D *p_node) {
    float max_distance = p_node->get_max_render_distance();
    if (max_distance <= 0.0f) {
        return;
    }

    // Draw circles at different LOD distances
    const int segments = 48;
    const float lod_distances[] = { max_distance * 0.25f, max_distance * 0.5f, max_distance };
    const Vector3 center = p_node->get_aabb().get_center();

    for (int lod = 0; lod < 3; lod++) {
        Vector<Vector3> circle_points;
        float radius = MAX(0.01f, lod_distances[lod]);

        for (int i = 1; i <= segments; i++) {
            float prev_angle = ((i - 1) / float(segments)) * Math::TAU;
            float angle = (i / float(segments)) * Math::TAU;
            Vector3 from(center.x + radius * cos(prev_angle), center.y, center.z + radius * sin(prev_angle));
            Vector3 to(center.x + radius * cos(angle), center.y, center.z + radius * sin(angle));
            circle_points.push_back(from);
            circle_points.push_back(to);
        }

        if (lod_sphere_materials[lod].is_valid()) {
            p_gizmo->add_lines(circle_points, lod_sphere_materials[lod], false);
        } else {
            p_gizmo->add_lines(circle_points, bounds_material, false);
        }
    }
}

void GaussianSplatGizmoPlugin::draw_statistics(EditorNode3DGizmo *p_gizmo, GaussianSplatNode3D *p_node) {
    Dictionary stats = p_node->get_statistics();
    Vector3 center = p_node->get_aabb().get_center();

    if (p_node->is_showing_statistics() && statistics_material.is_valid()) {
        Vector<Vector3> cross_lines;
        const float cross_extent = MAX(0.1f, p_node->get_aabb().get_longest_axis_size() * 0.05f);
        cross_lines.push_back(center + Vector3(0, cross_extent, 0));
        cross_lines.push_back(center - Vector3(0, cross_extent, 0));
        cross_lines.push_back(center + Vector3(cross_extent, 0, 0));
        cross_lines.push_back(center - Vector3(cross_extent, 0, 0));
        cross_lines.push_back(center + Vector3(0, 0, cross_extent));
        cross_lines.push_back(center - Vector3(0, 0, cross_extent));
        p_gizmo->add_lines(cross_lines, statistics_material, true);
    }

    if (p_node->is_showing_timing_gizmo()) {
        auto get_material_for_time = [this](float p_ms) -> Ref<StandardMaterial3D> {
            if (p_ms <= 16.0f) {
                return performance_material_good;
            }
            if (p_ms <= 33.0f) {
                return performance_material_warning;
            }
            return performance_material_critical;
        };

        // Timing gizmo (#1084). A time that is absent, or still at its zero
        // initialiser, was not measured: its bar is not drawn rather than drawn
        // as a 0 ms reading.
        float update_ms = stats.has(StringName("update_time_ms")) ? float(stats[StringName("update_time_ms")]) : 0.0f;
        float render_ms = stats.has(StringName("render_time_ms")) ? float(stats[StringName("render_time_ms")]) : 0.0f;
        float sort_ms = stats.has(StringName("sort_time_ms")) ? float(stats[StringName("sort_time_ms")]) : 0.0f;

        Vector3 aabb_size = p_node->get_aabb().get_size();
        const float max_height = MAX(0.25f, aabb_size.y * 0.6f);
        const float base_height = MAX(0.05f, aabb_size.y * 0.3f);
        const float spacing = MAX(0.1f, aabb_size.x * 0.2f);

        struct MetricBar {
            float ms;
            float offset;
        } bars[3] = {
            { update_ms, -spacing },
            { render_ms, 0.0f },
            { sort_ms, spacing }
        };

        for (int i = 0; i < 3; i++) {
            if (!(bars[i].ms > 0.0f)) {
                continue;
            }
            float normalized = CLAMP(bars[i].ms / 50.0f, 0.0f, 1.0f);
            float bar_height = base_height + normalized * max_height;
            Vector<Vector3> bar_lines;
            Vector3 base = center + Vector3(bars[i].offset, aabb_size.y * 0.5f, 0);
            bar_lines.push_back(base);
            bar_lines.push_back(base + Vector3(0, bar_height, 0));
            bar_lines.push_back(base + Vector3(-spacing * 0.2f, bar_height * 0.2f, 0));
            bar_lines.push_back(base + Vector3(spacing * 0.2f, bar_height * 0.2f, 0));

            Ref<StandardMaterial3D> mat = get_material_for_time(bars[i].ms);
            if (mat.is_valid()) {
                p_gizmo->add_lines(bar_lines, mat, false);
            }
        }
    }
}

void GaussianSplatGizmoPlugin::draw_splat_preview(EditorNode3DGizmo *p_gizmo, GaussianSplatNode3D *p_node) {
    GaussianSplatNode3D::DebugDrawMode mode = p_node->get_debug_draw_mode();

    if (mode == GaussianSplatNode3D::DEBUG_DRAW_WIREFRAME) {
        AABB aabb = p_node->get_aabb();
        Vector<Vector3> wire_lines;
        Vector3 min_pos = aabb.position;
        Vector3 max_pos = aabb.position + aabb.size;

        // Reuse bounds drawing logic but with preview material to avoid selection tint.
        const Vector3 corners[8] = {
            Vector3(min_pos.x, min_pos.y, min_pos.z),
            Vector3(max_pos.x, min_pos.y, min_pos.z),
            Vector3(max_pos.x, max_pos.y, min_pos.z),
            Vector3(min_pos.x, max_pos.y, min_pos.z),
            Vector3(min_pos.x, min_pos.y, max_pos.z),
            Vector3(max_pos.x, min_pos.y, max_pos.z),
            Vector3(max_pos.x, max_pos.y, max_pos.z),
            Vector3(min_pos.x, max_pos.y, max_pos.z)
        };

        const int edges[12][2] = {
            {0, 1}, {1, 2}, {2, 3}, {3, 0},
            {4, 5}, {5, 6}, {6, 7}, {7, 4},
            {0, 4}, {1, 5}, {2, 6}, {3, 7}
        };

        for (int i = 0; i < 12; i++) {
            wire_lines.push_back(corners[edges[i][0]]);
            wire_lines.push_back(corners[edges[i][1]]);
        }

        if (preview_wire_material.is_valid()) {
            p_gizmo->add_lines(wire_lines, preview_wire_material, false);
        } else {
            p_gizmo->add_lines(wire_lines, bounds_material, false);
        }
        return;
    }

    Ref<GaussianSplatAsset> asset = p_node->get_splat_asset();
    if (!asset.is_valid() || asset->get_splat_count() == 0) {
        return;
    }

    const int max_preview_points = 1000;
    int splat_count = asset->get_splat_count();
    int step = MAX(1, splat_count / max_preview_points);

    PackedFloat32Array positions = asset->get_positions();
    PackedColorArray colors = asset->get_colors();

    if (positions.size() < 3) {
        return;
    }

    // Size the crosses from the points the loops below draw (same stride and cap),
    // not from the node AABB, which floaters inflate (#1220; robust bounds: #1213).
    Vector<Vector3> sampled_points;
    for (int i = 0; i < splat_count && sampled_points.size() < max_preview_points; i += step) {
        const int idx = i * 3;
        if (idx + 2 >= positions.size()) {
            break;
        }
        const Vector3 point(positions[idx], positions[idx + 1], positions[idx + 2]);
        if (point.is_finite()) {
            sampled_points.push_back(point);
        }
    }
    const float cross_size = compute_preview_cross_half_extent(sampled_points);

    if (mode == GaussianSplatNode3D::DEBUG_DRAW_POINTS) {
        Vector<Vector3> point_lines;
        for (int i = 0; i < splat_count && point_lines.size() / 6 < max_preview_points; i += step) {
            int idx = i * 3;
            if (idx + 2 >= positions.size()) {
                break;
            }
            Vector3 point(positions[idx], positions[idx + 1], positions[idx + 2]);
            point_lines.push_back(point - Vector3(cross_size, 0, 0));
            point_lines.push_back(point + Vector3(cross_size, 0, 0));
            point_lines.push_back(point - Vector3(0, cross_size, 0));
            point_lines.push_back(point + Vector3(0, cross_size, 0));
            point_lines.push_back(point - Vector3(0, 0, cross_size));
            point_lines.push_back(point + Vector3(0, 0, cross_size));
        }

        if (!point_lines.is_empty()) {
            Ref<StandardMaterial3D> mat = preview_point_material.is_valid() ? preview_point_material : bounds_material;
            p_gizmo->add_lines(point_lines, mat, false);
        }
        return;
    }

    if (mode == GaussianSplatNode3D::DEBUG_DRAW_HEATMAP) {
        Vector<Vector3> heatmap_lines[3];
        for (int i = 0; i < splat_count && (heatmap_lines[0].size() + heatmap_lines[1].size() + heatmap_lines[2].size()) / 6 < max_preview_points; i += step) {
            int idx = i * 3;
            if (idx + 2 >= positions.size()) {
                break;
            }

            Vector3 point(positions[idx], positions[idx + 1], positions[idx + 2]);
            float intensity = 0.0f;
            if (i < colors.size()) {
                intensity = colors[i].get_luminance();
            } else {
                intensity = float(i) / float(splat_count);
            }
            int bucket = intensity < 0.33f ? 0 : (intensity < 0.66f ? 1 : 2);

            Vector<Vector3> &target = heatmap_lines[bucket];
            target.push_back(point - Vector3(cross_size, 0, 0));
            target.push_back(point + Vector3(cross_size, 0, 0));
            target.push_back(point - Vector3(0, cross_size, 0));
            target.push_back(point + Vector3(0, cross_size, 0));
            target.push_back(point - Vector3(0, 0, cross_size));
            target.push_back(point + Vector3(0, 0, cross_size));
        }

        for (int i = 0; i < 3; i++) {
            if (!heatmap_lines[i].is_empty()) {
                Ref<StandardMaterial3D> mat = preview_heatmap_materials[i].is_valid() ? preview_heatmap_materials[i] : bounds_material;
                p_gizmo->add_lines(heatmap_lines[i], mat, false);
            }
        }
    }
}

// A null triangle cache is normal for points and wires. Keep the conservative fallback
// for a surface that does contain faces but could not provide its triangle data.
static bool mesh_has_box_faces(const Ref<Mesh> &p_mesh) {
    for (int i = 0; i < p_mesh->get_surface_count(); ++i) {
        const Mesh::PrimitiveType type = p_mesh->surface_get_primitive_type(i);
        if (type == Mesh::PRIMITIVE_TRIANGLES || type == Mesh::PRIMITIVE_TRIANGLE_STRIP) {
            const int count = (p_mesh->surface_get_format(i) & Mesh::ARRAY_FORMAT_INDEX) ?
                    p_mesh->surface_get_array_index_len(i) : p_mesh->surface_get_array_len(i);
            if (count >= 3) {
                return true;
            }
        }
    }
    return false;
}

// SceneDirector tests splats only. Editor meshes often have no physics body. Test the actual
// triangles on the finite segment up to the hit, including meshes whose bounds enclose the eye.
static bool mesh_blocks_box(Node *p_root, const Ref<World3D> &p_world, uint32_t p_layers, const Vector3 &p_from, const Vector3 &p_to) {
    MeshInstance3D *instance = Object::cast_to<MeshInstance3D>(p_root);
    if (instance && instance->is_visible_in_tree() && instance->get_world_3d() == p_world &&
            (instance->get_layer_mask() & p_layers) && instance->get_mesh().is_valid()) {
        const Transform3D transform = instance->get_global_transform();
        const AABB bounds = instance->get_aabb();
        if ((!transform.is_finite() || transform.xform(bounds).intersects_segment(p_from, p_to)) &&
                mesh_has_box_faces(instance->get_mesh())) {
            if (!transform.is_finite() || transform.basis.determinant() == 0) {
                return true;
            }
            const Transform3D inverse = transform.affine_inverse();
            const Vector3 from = inverse.xform(p_from);
            const Vector3 to = inverse.xform(p_to);
            if (bounds.intersects_segment(from, to)) {
                const Ref<TriangleMesh> triangles = instance->get_mesh()->generate_triangle_mesh();
                Vector3 point, normal;
                if (triangles.is_null() || triangles->intersect_segment(from, to, point, normal)) {
                    return true;
                }
            }
        }
    }
    for (int i = 0; i < p_root->get_child_count(true); ++i) {
        if (mesh_blocks_box(p_root->get_child(i, true), p_world, p_layers, p_from, p_to)) {
            return true;
        }
    }
    return false;
}

bool GaussianSplatGizmoPlugin::supports_box(GaussianSplatNode3D *p_node) {
    if (!p_node || !p_node->is_inside_world() || !p_node->is_visible_in_tree() || !p_node->is_preview_enabled()) {
        return false;
    }
    const Ref<GaussianSplatAsset> asset = p_node->get_splat_asset();
    // Bound the synchronous centre scan during a drag. Gizmo and ray must agree on scale.
    const Transform3D transform = p_node->get_global_transform();
    const uint32_t count = asset.is_valid() ? asset->get_splat_count() : 0;
    return count > 0 && count <= 1000000 && asset->get_asset_type() == GaussianSplatAsset::ASSET_TYPE_STATIC &&
            transform.is_finite() && transform.basis.determinant() > 0 && transform.basis.is_conformal();
}

void GaussianSplatGizmoPlugin::clear_box() {
    if (selection.node.is_null()) {
        return;
    }
    GaussianSplatNode3D *node = ObjectDB::get_instance<GaussianSplatNode3D>(selection.node);
    selection = Selection();
    if (node && node->is_inside_tree()) {
        node->update_gizmos();
    }
}

int GaussianSplatGizmoPlugin::box_count(GaussianSplatNode3D *p_node) const {
    if (!p_node || p_node->get_instance_id() != selection.node || !supports_box(p_node)) {
        return -1;
    }
    const Ref<GaussianSplatAsset> asset = p_node->get_splat_asset();
    return asset->get_instance_id() == selection.asset && asset->get_payload_version() == selection.version ? selection.count : -1;
}

// Preview visibility is editor-only. Exclude individual instances before the ray
// accumulates opacity, including a disabled scene root with visible descendants.
static void collect_disabled_previews(Node *p_root, const Ref<World3D> &p_world, TypedArray<Node> &r_exclude) {
    GaussianSplatNode3D *node = Object::cast_to<GaussianSplatNode3D>(p_root);
    if (node && !node->is_preview_enabled() && node->is_inside_world() && node->get_world_3d() == p_world) {
        r_exclude.push_back(node);
    }
    for (int i = 0; i < p_root->get_child_count(true); ++i) {
        collect_disabled_previews(p_root->get_child(i, true), p_world, r_exclude);
    }
}

bool GaussianSplatGizmoPlugin::pick_box(GaussianSplatNode3D *p_node, Node *p_root, const Vector3 &p_from, const Vector3 &p_to, uint32_t p_layers) {
    clear_box();
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!director || !p_root || !supports_box(p_node) || (p_root != p_node && !p_root->is_ancestor_of(p_node))) {
        return false;
    }
    const Ref<GaussianSplatAsset> asset = p_node->get_splat_asset();
    const uint32_t version = asset->get_payload_version();
    Ref<GaussianSplatRayQueryResult3D> hit;
    hit.instantiate();
    const Ref<World3D> world = p_node->get_world_3d();
    TypedArray<Node> exclude;
    collect_disabled_previews(p_root, world, exclude);
    if (!director->intersect_ray(world, GaussianSplatRayQueryParameters3D::create(p_from, p_to, UINT32_MAX, exclude), hit) ||
            hit->is_partial() || hit->get_collider() != p_node || hit->get_splat_index() < 0 ||
            mesh_blocks_box(p_root, world, p_layers, p_from, hit->get_position())) {
        return false;
    }
    const PackedFloat32Array positions = asset->get_positions();
    const int64_t offset = int64_t(hit->get_splat_index()) * 3;
    if (offset + 2 >= positions.size() || asset->get_payload_version() != version) {
        return false;
    }
    const Vector3 marker(positions[offset], positions[offset + 1], positions[offset + 2]);
    selection.node = p_node->get_instance_id();
    selection.asset = asset->get_instance_id();
    selection.version = version;
    selection.marker = marker;
    _resize_box(p_node, AABB(marker, Vector3()).grow(0.1));
    return box_count(p_node) > 0;
}

void GaussianSplatGizmoPlugin::_resize_box(GaussianSplatNode3D *p_node, const AABB &p_box) {
    const Ref<GaussianSplatAsset> asset = p_node->get_splat_asset();
    const PackedFloat32Array positions = asset->get_positions();
    if (!p_box.is_finite() || positions.size() != int64_t(asset->get_splat_count()) * 3 || box_count(p_node) < 0) {
        clear_box();
        return;
    }
    selection.box = p_box;
    selection.count = 0;
    const float *xyz = positions.ptr();
    for (int i = 0; i < positions.size(); i += 3) {
        if (p_box.has_point(Vector3(xyz[i], xyz[i + 1], xyz[i + 2]))) {
            ++selection.count;
        }
    }
    p_node->update_gizmos();
}

void GaussianSplatGizmoPlugin::_draw_box(EditorNode3DGizmo *p_gizmo) {
    Vector<Vector3> lines, handles;
    for (int i = 0; i < 12; ++i) {
        Vector3 a, b;
        selection.box.get_edge(i, a, b);
        lines.push_back(a);
        lines.push_back(b);
    }
    for (int axis = 0; axis < 3; ++axis) {
        Vector3 arm;
        arm[axis] = 0.025;
        lines.push_back(selection.marker - arm);
        lines.push_back(selection.marker + arm);
        Vector3 face = selection.box.get_center();
        face[axis] = selection.box.position[axis];
        handles.push_back(face);
        face[axis] += selection.box.size[axis];
        handles.push_back(face);
    }
    p_gizmo->add_lines(lines, preview_point_material, false, Color(0.1, 1, 1));
    p_gizmo->add_handles(handles, get_material("splat_box"));
}

String GaussianSplatGizmoPlugin::get_handle_name(const EditorNode3DGizmo *, int, bool) const {
    return TTR("Splat Box");
}

Variant GaussianSplatGizmoPlugin::get_handle_value(const EditorNode3DGizmo *, int, bool) const {
    return selection.box;
}

void GaussianSplatGizmoPlugin::set_handle(const EditorNode3DGizmo *p_gizmo, int p_id, bool, Camera3D *p_camera, const Point2 &p_point) {
    GaussianSplatNode3D *node = Object::cast_to<GaussianSplatNode3D>(p_gizmo->get_node_3d());
    if (p_id < 0 || p_id >= 6 || box_count(node) < 0) {
        return;
    }
    const Transform3D inverse = node->get_global_transform().affine_inverse();
    const Vector3 ray = inverse.basis.xform(p_camera->project_ray_normal(p_point)).normalized();
    const Vector3 offset = inverse.xform(p_camera->project_ray_origin(p_point)) - selection.box.get_center();
    // Closest point on the axis through the two opposite faces. Ignore an end-on drag.
    const int axis = p_id / 2;
    const real_t denominator = 1 - ray[axis] * ray[axis];
    if (denominator < CMP_EPSILON) {
        return;
    }
    const real_t coordinate = selection.box.get_center()[axis] + (offset[axis] - ray[axis] * offset.dot(ray)) / denominator;
    Vector3 low = selection.box.position;
    Vector3 high = selection.box.get_end();
    if (p_id % 2) {
        high[axis] = MAX(coordinate, low[axis] + real_t(0.001));
    } else {
        low[axis] = MIN(coordinate, high[axis] - real_t(0.001));
    }
    _resize_box(node, AABB(low, high - low));
}

void GaussianSplatGizmoPlugin::commit_handle(const EditorNode3DGizmo *p_gizmo, int, bool, const Variant &p_restore, bool p_cancel) {
    GaussianSplatNode3D *node = Object::cast_to<GaussianSplatNode3D>(p_gizmo->get_node_3d());
    if (p_cancel && box_count(node) >= 0 && p_restore.get_type() == Variant::AABB) {
        _resize_box(node, p_restore);
    }
}

int GaussianSplatGizmoPlugin::subgizmos_intersect_ray(const EditorNode3DGizmo *p_gizmo, Camera3D *p_camera, const Vector2 &p_point) const {
    // Handle sub-gizmo selection if needed
    return -1;
}

Vector<int> GaussianSplatGizmoPlugin::subgizmos_intersect_frustum(const EditorNode3DGizmo *p_gizmo, const Camera3D *p_camera, const Vector<Plane> &p_frustum) const {
    // Handle frustum selection if needed
    return Vector<int>();
}

Transform3D GaussianSplatGizmoPlugin::get_subgizmo_transform(const EditorNode3DGizmo *p_gizmo, int p_id) const {
    return Transform3D();
}

void GaussianSplatGizmoPlugin::set_subgizmo_transform(const EditorNode3DGizmo *p_gizmo, int p_id, Transform3D p_transform) {
    // Handle sub-gizmo transformation if needed
}

void GaussianSplatGizmoPlugin::commit_subgizmos(const EditorNode3DGizmo *p_gizmo, const Vector<int> &p_ids, const Vector<Transform3D> &p_restore, bool p_cancel) {
    // Handle sub-gizmo commit if needed
}

#endif // TOOLS_ENABLED
