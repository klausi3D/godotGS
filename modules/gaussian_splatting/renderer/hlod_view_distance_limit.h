#pragma once

#include "core/math/plane.h"
#include "core/math/vector3.h"

#include <cmath>

// The HLOD cut honours max_render_distance (GaussianSplatWorld3D quality/max_render_distance: the renderer's
// lod_max_distance as typed, GaussianSplatRenderer::get_hlod_view_distance_limit(); not divided by lod_bias, which acts
// through tau on this route). Before, the cut's frustum was
// the camera projection alone, so nodes past the limit were selected, streamed, charged to the overlap budget and drawn.
// The cut is the only place that applies the limit on this route: the depth pass's per-splat distance cull
// (depth_compute.glsl, max_distance_sq) is off for HLOD draw entries (gpu_sorting_pipeline.cpp, hlod_relative), so
// the two cannot disagree at the border (#1815: it divided by lod_bias, measured radially and cut orthographic views).
//
// The limit moves the cut's far plane in to the limit along the view direction when it is nearer than the camera's own
// far plane. A node whose bounding ball lies entirely beyond the plane is then neither selected nor streamed, like a
// chunk beyond the limit on the chunk route. Along the view direction, not radially: a point within the limit is always
// inside the plane, so the plane never drops a node the limit keeps; towards the frustum's edges it keeps more than a
// radial limit would. A radial test needs the selector (lod/hlod_runtime_selection.*, in the Tier A tree key), which this
// does not change: it only changes the far plane the publisher passes in. Pure, so it is a CPU doctest
// (tests/test_hlod_view_distance_limit.cpp); GaussianSplatRenderer::prepare_hlod_frame() applies it.
namespace gs_hlod_view_distance {

// p_far: the world-space far plane of the cut's frustum (normal pointing away from the camera, as
// Projection::get_projection_plane() returns it). p_limit <= 0, or not finite: no limit (LOD off or distance 0).
// p_orthographic: no limit either. An orthographic camera's distance is not a viewing distance: the editor's
// orthographic views stand about 2,000 m back (node_3d_editor_plugin.cpp), so any limit below that would empty them.
// Returns the far plane to use: p_far itself when the limit is not nearer than it, or when the plane cannot be trusted.
inline Plane far_plane_at_limit(const Plane &p_far, const Vector3 &p_camera, double p_limit, bool p_orthographic = false) {
	if (p_orthographic || !(p_limit > 0.0) || !std::isfinite(p_limit)) { return p_far; }
	const double length = double(p_far.normal.length());
	if (!(length > 0.0) || !std::isfinite(length)) { return p_far; }
	const Vector3 normal = p_far.normal / real_t(length);
	// Signed distance of the camera to the far plane: negative while the camera is in front of it.
	const double camera_side = (double(normal.dot(p_camera)) - double(p_far.d) / length);
	if (!std::isfinite(camera_side) || !(camera_side < 0.0) || p_limit >= -camera_side) { return p_far; }
	return Plane(normal, real_t(double(normal.dot(p_camera)) + p_limit));
}

} // namespace gs_hlod_view_distance
