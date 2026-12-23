#ifndef GS_HLOD_LIGHT_VIEW_CUT_H
#define GS_HLOD_LIGHT_VIEW_CUT_H

// Light-view world cut (one-route PR-5b, #1599; instanced-HLOD ADR 10.2). Device-free; shared by the renderer, the
// RenderingServer hook (servers/rendering/renderer_scene_cull.cpp) and the CPU doctests.
//
// Every directional cascade gets its own HLOD world cut: its own ViewSet view (RenderFrameContextManager light bindings,
// keyed by viewport, light and cascade, independent of RenderSceneBuffersRD), its own draw records, caps and generation,
// and its own residency owner (ADR A7a). It never indexes the main view's rows.
//
// Frame N, no lag (owner decision 2026-12-01, variant (a)). RendererSceneCull::_render_scene() forms the cascades of THIS
// scene render (_light_instance_setup_directional_shadow: the current camera, light direction and split settings) before
// any shadow pass of it, and hands them to the module through GaussianSplatStorage::gaussian_prepare_light_views()
// before it sets up the shadow maps. Each HLOD renderer selects and admits its light-view cuts there: the frame boundary,
// before any shadow pass latches (ADR 10.2, #1545). The math is Godot's own, reused, not copied: the projection and
// transform below are exactly what light_instance_set_shadow_transform() hands the shadow pass.
//
// Selection volume of a cascade (selection_volume()). The pass rasters an orthographic box; casters in front of its near
// plane are pancaked, not clipped (hlod_shadow_face_cull.h), so the volume is the box's four sides and far plane, open
// toward the light (its near plane moved kTowardLight metres toward the light, as Godot culls mesh casters with
// z_max + 1e6). Each side and the far plane move out by the face cull's guard band (kGuardTexels texels of the cascade):
// a node the selector drops lies entirely outside the grown box, so View::box_outside() drops each of its records as well.
//
// Coverage check (covers()). Each shadow pass compares its actual light box with the volume its cut was selected for. The
// pass's own selection volume (the same construction from the pass's projection and transform) must lie inside the
// selected one: the same toward-light axis (normals within kAxisCosine), and every corner of the pass's grown box inside
// the selected side and far planes, each within a float tolerance. A miss is counted per face (render stat
// hlod_light_view_coverage_miss) and refuses the pass (Refusal::LIGHT_VIEW_COVERAGE_MISS): never a silent partial shadow.
//
// Tolerance, derived. Both volumes are formed in real_t from Projection/Transform3D inputs by the same code. The box and
// the planes are formed in the light's own frame (magnitudes of the cascade's extent) and then moved by the transform's
// origin (magnitude up to M, the largest corner coordinate or plane offset): one rounding of <= ulp(M) <= eps32 * M for
// each corner coordinate and each plane offset. A plane test n.p - d then cancels two such values (two more roundings)
// and the unit normal adds one. So the distance of a corner that lies on a plane of the identical volume reads at most
// 4 * eps32 * M outside; the check allows kToleranceUlps = 8 times eps32 * M (twice that). eps32 = 2^-23 also bounds a
// double build. At M = 1 km that is 1 mm, at 20 km 19 mm: below the texel of any cascade a GodotGS world uses there, so it
// hides no real deviation; a frame-lagged or shifted cascade moves its box by whole texels (Godot snaps the box to
// 4-texel units), which the check reports.
//
// Error metric (ADR 10.2): an orthographic view in texels of its cascade: focal_pixels = 1 / texel_world_size, so a node's
// screen error is eps * s / texel_world_size, compared against tau (the HLOD route's tau, in texels). Far cascades have
// larger texels and therefore select coarser nodes.
//
// Caps (ADR 10.2, "far cascades coarsen first"). One light's cascades share its caps: cascade_caps() gives cascade i what
// the nearer cascades did not use. An over-cap light therefore coarsens its farthest cascade first; a cascade that is
// budget bound or not admitted is counted (render stats).

#include "hlod_shadow_face_cull.h"

#include "core/math/math_defs.h"
#include "core/math/plane.h"
#include "core/math/projection.h"
#include "core/math/transform_3d.h"
#include "core/templates/local_vector.h"

#include <cfloat>
#include <cmath>
#include <cstdint>

namespace gs_light_view_cut {

// Godot's directional cascade limit (RendererSceneRender::MAX_DIRECTIONAL_LIGHT_CASCADES).
static constexpr uint32_t kMaxCascades = 4;
// The near plane's distance toward the light. Godot culls mesh casters with the same open bound (z_max + 1e6).
static constexpr double kTowardLight = 1.0e6;
// Coverage: the cosine two toward-light axes must reach to be the same axis (about 0.03 degrees). Axes formed from the
// same light basis agree to float rounding (1 - cos < 1e-12).
static constexpr double kAxisCosine = 1.0 - 1.0e-7;
// Coverage tolerance in units of eps32 * M (see the file comment).
static constexpr double kToleranceUlps = 8.0;

// One directional cascade, exactly as RendererSceneCull formed it for this scene render's shadow pass.
struct Cascade {
	uint64_t light_id = 0; // The light's scene instance RID id: what the shadow hook names the light by (p_light).
	uint32_t cascade = 0; // The shadow pass index Godot hands the hook for it.
	uint32_t cascade_count = 0;
	Projection projection; // light_instance_get_shadow_camera(light, cascade).
	Transform3D transform; // light_instance_get_shadow_transform(light, cascade).
	double texel_world_size = 0.0; // Cull::Shadow::Cascade::shadow_texel_size: metres per shadow-map texel.
};

// The cascades of one scene render (one viewport and camera), in the order the cull formed them.
struct FrameCascades {
	uint64_t viewport_id = 0;
	LocalVector<Cascade> cascades;
};

// ViewSet key of a light view. The top bit is set; RenderFrameContextManager::hlod_view_key() clears it, so a light view
// and a main view never share a key.
inline uint64_t light_view_key(uint64_t p_viewport, uint64_t p_light, uint32_t p_cascade) {
	uint64_t h = p_viewport * 0x9e3779b97f4a7c15ull;
	h ^= p_light + 0x632be59bd9b4e019ull + (h << 6) + (h >> 2);
	h ^= uint64_t(p_cascade) + 0x85ebca77c2b2ae63ull + (h << 6) + (h >> 2);
	return h | (uint64_t(1) << 63);
}

inline bool is_light_view_key(uint64_t p_key) { return (p_key >> 63) != 0; }

// The cascade's selection volume in Godot's plane convention (outward normals; inside where distance_to() <= 0), in
// Projection::Planes order: near (toward the light), far, left, top, right, bottom.
struct Volume {
	Plane planes[6];
	Vector3 toward_light; // The near plane's outward normal.
	Vector3 corners[8]; // The grown box (near face first), for the coverage check of the pass that uses it.
	double guard_world = 0.0;
	double magnitude = 0.0; // M of the tolerance.
	bool valid = false;
};

inline bool selection_volume(const Projection &p_projection, const Transform3D &p_transform, double p_texel_world_size,
		Volume &r_volume, double p_guard_texels = gs_shadow_face_cull::kGuardTexels) {
	r_volume = Volume();
	if (!p_projection.is_orthogonal() || !(p_texel_world_size > 0.0) || !std::isfinite(p_texel_world_size)) { return false; }
	const double guard = p_guard_texels * p_texel_world_size;
	double magnitude = 0.0;
	for (int i = 0; i < 6; ++i) {
		Plane plane = p_transform.xform(p_projection.get_projection_plane(Projection::Planes(i)));
		if (!plane.normal.is_finite() || !std::isfinite(double(plane.d)) || plane.normal.length_squared() < real_t(0.5)) { return false; }
		plane.normal.normalize();
		plane.d += real_t(i == Projection::PLANE_NEAR ? kTowardLight : guard);
		r_volume.planes[i] = plane;
		if (i != Projection::PLANE_NEAR) { magnitude = std::fmax(magnitude, std::fabs(double(plane.d))); }
	}
	r_volume.toward_light = r_volume.planes[Projection::PLANE_NEAR].normal;
	// Corners of the grown box: the pass box's corners, each moved out by the guard along its two side normals and the far
	// normal (the near face stays where the pass box has it: the volume is open toward the light anyway).
	Vector3 box[8];
	if (!p_projection.get_endpoints(p_transform, box)) { return false; }
	// get_endpoints() order (core/math/projection.cpp): far face first (0-3), then near (4-7); left for 0, 1, 4, 5 and
	// right otherwise; top for even corners, bottom for odd ones. Each corner moves out along the normals of its planes.
	for (int c = 0; c < 8; ++c) {
		const Projection::Planes x_side = (c & 2) ? Projection::PLANE_RIGHT : Projection::PLANE_LEFT;
		const Projection::Planes y_side = (c & 1) ? Projection::PLANE_BOTTOM : Projection::PLANE_TOP;
		Vector3 grown = box[c] + (r_volume.planes[x_side].normal + r_volume.planes[y_side].normal) * real_t(guard);
		if (c < 4) { grown += r_volume.planes[Projection::PLANE_FAR].normal * real_t(guard); }
		r_volume.corners[c] = grown;
		for (int a = 0; a < 3; ++a) { magnitude = std::fmax(magnitude, std::fabs(double(grown[a]))); }
	}
	r_volume.guard_world = guard;
	r_volume.magnitude = magnitude;
	r_volume.valid = std::isfinite(magnitude);
	return r_volume.valid;
}

// The tolerance of covers() for these two volumes (see the file comment).
inline double coverage_tolerance(const Volume &p_selected, const Volume &p_actual) {
	return kToleranceUlps * double(FLT_EPSILON) * std::fmax(1.0, std::fmax(p_selected.magnitude, p_actual.magnitude));
}

// Largest distance by which the actual volume leaves the selected one (<= 0: contained); +INFINITY when the toward-light
// axes differ or a volume is invalid.
inline double coverage_excess(const Volume &p_selected, const Volume &p_actual) {
	if (!p_selected.valid || !p_actual.valid) { return INFINITY; }
	if (double(p_selected.toward_light.dot(p_actual.toward_light)) < kAxisCosine) { return INFINITY; }
	double excess = -INFINITY;
	for (int c = 0; c < 8; ++c) {
		for (int i = Projection::PLANE_FAR; i <= Projection::PLANE_BOTTOM; ++i) {
			excess = std::fmax(excess, double(p_selected.planes[i].distance_to(p_actual.corners[c])));
		}
	}
	return excess;
}

inline bool covers(const Volume &p_selected, const Volume &p_actual) {
	return coverage_excess(p_selected, p_actual) <= coverage_tolerance(p_selected, p_actual);
}

// Splat cap of cascade `p_index` of a light whose cascades share `p_light_splats`: what the nearer cascades did not use.
inline uint64_t cascade_splat_cap(uint64_t p_light_splats, const uint64_t *p_used_by_nearer, uint32_t p_index) {
	uint64_t remaining = p_light_splats;
	for (uint32_t i = 0; i < p_index; ++i) { remaining -= remaining < p_used_by_nearer[i] ? remaining : p_used_by_nearer[i]; }
	return remaining;
}

// Pixels (texels) per metre of the cascade's orthographic view: the error metric's focal length.
inline double cascade_focal(double p_texel_world_size) {
	return p_texel_world_size > 0.0 && std::isfinite(p_texel_world_size) ? 1.0 / p_texel_world_size : 0.0;
}

// How a shadow cascade selects its world cut, applied to its view request (gs_hlod_runtime::ViewSpec or CutRequest). A depth
// pass: fade is a binary predicate of the caster, never a blend. No resolution limit (#1450, CutRequest::resolvable_pixels):
// the caster has no per-splat size test, so it draws every splat of its cut and a light view has no hole to close; a
// coarser caster would only change the shadows.
template <typename Request>
inline void apply_cascade_policy(Request &r_request, double p_tau) {
	r_request.orthographic = true;
	r_request.tau_pixels = p_tau;
	r_request.resolvable_pixels = 0.0;
	r_request.crossfade = false;
	r_request.fade_frames = 0u;
}

// Why a cascade's world part did not cast (render stat hlod_light_view_last_refusal and the face's world outcome).
enum class WorldRefusal : uint8_t {
	NONE = 0,
	NO_CUT, // No light-view cut was committed for this pass's light and cascade in this RS frame.
	LOADING, // The cut's residency is still loading (ADR 14.2).
	NOT_ADMITTED, // The caps or budget hold no complete frontier, or the ViewSet refused the view.
	VIEW_LIMIT, // More light views than RenderFrameContextManager::HLOD_MAX_LIGHT_VIEWS.
	NO_ANCHOR, // No main view published the caster anchor and rows yet.
	FAILED, // Invalid input, a stale bundle or a non-resident drawn node.
};

inline const char *world_refusal_name(WorldRefusal p_refusal) {
	switch (p_refusal) {
		case WorldRefusal::NONE:
			return "cast";
		case WorldRefusal::NO_CUT:
			return "hlod_light_view_no_cut";
		case WorldRefusal::LOADING:
			return "hlod_light_view_loading";
		case WorldRefusal::NOT_ADMITTED:
			return "hlod_light_view_not_admitted";
		case WorldRefusal::VIEW_LIMIT:
			return "hlod_light_view_limit";
		case WorldRefusal::NO_ANCHOR:
			return "hlod_light_view_no_anchor";
		case WorldRefusal::FAILED:
			return "hlod_light_view_failed";
	}
	return "hlod_light_view_failed";
}

} // namespace gs_light_view_cut

#endif // GS_HLOD_LIGHT_VIEW_CUT_H
