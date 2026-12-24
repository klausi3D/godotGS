extern "C" int test_hlod_view_distance_limit_cpp_force_link() { return 0; }
#include "test_macros.h"
#include "../lod/hlod_runtime_selection.h"
#include "../renderer/hlod_view_distance_limit.h"
#include "../nodes/gaussian_splat_world_3d.h"

#include <limits>

// The HLOD cut honours max_render_distance: the publisher moves the cut's far plane in to the limit
// (renderer/hlod_view_distance_limit.h). These cases drive the plane rule, then the production selector
// (CutHistory::select) with the planes the publisher builds.
namespace TestHlodViewDistanceLimit {

static Vector<Plane> view_planes(const Transform3D &p_camera, float p_far) {
	Projection p;
	p.set_perspective(70.0f, 16.0f / 9.0f, 0.05f, p_far);
	return p.get_projection_planes(p_camera);
}

TEST_CASE("[GaussianSplatting][HLOD] max_render_distance moves the cut's far plane in to the limit along the view, never out") {
	// A turned and moved camera, so the plane's offset is not its distance from the origin.
	const Transform3D camera(Basis(Vector3(0, 1, 0), 0.7f), Vector3(30, 4, -12));
	const Vector3 forward = -camera.basis.get_column(2).normalized();
	const Vector<Plane> planes = view_planes(camera, 400.0f);
	if (planes.size() != 6) { FAIL("planes missing"); return; }
	const Plane far = planes[Projection::PLANE_FAR];
	const Plane limited = gs_hlod_view_distance::far_plane_at_limit(far, camera.origin, 50.0);
	CHECK(limited.distance_to(camera.origin + forward * 49.9f) < 0.0f);
	CHECK(limited.distance_to(camera.origin + forward * 50.1f) > 0.0f);
	CHECK(limited.distance_to(camera.origin + forward * 50.0f) == doctest::Approx(0.0).epsilon(1.0e-4));
	CHECK(limited.normal.is_equal_approx(far.normal));
	// A point at the limit's radius towards the frustum's edge lies inside: the plane never drops what the limit keeps.
	const Vector3 edge = (forward + camera.basis.get_column(0).normalized() * 0.6f).normalized();
	CHECK(limited.distance_to(camera.origin + edge * 49.9f) < 0.0f);
	// At the camera's own far distance the plane may move in by the projection's rounding, never out.
	const Plane at_far = gs_hlod_view_distance::far_plane_at_limit(far, camera.origin, 400.0);
	CHECK(at_far.distance_to(camera.origin) >= far.distance_to(camera.origin) - 1.0e-4f); // the camera is behind both planes
	CHECK(at_far.distance_to(camera.origin) == doctest::Approx(-400.0).epsilon(1.0e-5));
	// No limit, a limit beyond the camera's far plane (the planes of a 400 m projection lie at about 400.08 m), and values
	// that are no limit leave the plane as it is.
	for (const double none : { 0.0, -5.0, 401.0, 1.0e9, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN() }) {
		const Plane same = gs_hlod_view_distance::far_plane_at_limit(far, camera.origin, none);
		CHECK(same.normal == far.normal);
		CHECK(same.d == far.d);
	}
	// A camera behind the far plane (a plane it cannot be in front of) is not trusted either.
	const Plane flipped(-far.normal, -far.d);
	const Plane kept = gs_hlod_view_distance::far_plane_at_limit(flipped, camera.origin, 50.0);
	CHECK(kept.normal == flipped.normal);
	CHECK(kept.d == flipped.d);
}

// A root over four leaves on the view axis at 20, 60, 103 and 300 m (radius 5 each). The root's error asks for refinement
// at any distance here, so the cut is the visible leaves.
static void axis_tree(GaussianSplatHlodRuntimeData &r_data) {
	const float depth[4] = { 20.0f, 60.0f, 103.0f, 300.0f };
	r_data.nodes.resize(5);
	for (int i = 0; i < 5; ++i) {
		auto &n = r_data.nodes.write[i];
		n.bounds_center = i == 0 ? Vector3(0, 0, -160) : Vector3(0, 0, -depth[i - 1]);
		n.topology.radius = i == 0 ? 160.0f : 5.0f;
		n.topology.payload_count = i == 0 ? 2 : 4;
		n.topology.geometric_error = i == 0 ? 1000.0f : 0.0f;
		if (i == 0) { n.topology.first_child = 1; n.topology.child_count = 4; }
	}
	r_data.prepare_placement_reserve();
}

TEST_CASE("[GaussianSplatting][HLOD] the cut selects no node that lies entirely beyond max_render_distance, and keeps one that reaches inside") {
	GaussianSplatHlodRuntimeData data;
	axis_tree(data);
	gs_hlod_runtime::CutHistory history;
	if (!history.reserve(5)) { FAIL("cut workspace unavailable"); return; }
	gs_hlod_runtime::CutRequest r;
	r.camera = Vector3();
	r.focal_pixels = 1000;
	r.tau_pixels = 1;
	r.record_budget = 1.0e9;
	r.splat_budget = 1000;
	r.node_budget = 5;
	r.frustum_enabled = true;
	const Vector<Plane> planes = view_planes(Transform3D(), 400.0f);
	if (planes.size() != 6) { FAIL("planes missing"); return; }
	auto cut_with = [&](double p_limit) {
		for (int i = 0; i < 6; ++i) { r.frustum[i] = planes[i]; }
		r.frustum[Projection::PLANE_FAR] = gs_hlod_view_distance::far_plane_at_limit(planes[Projection::PLANE_FAR], r.camera, p_limit);
		history.invalidate();
		const auto cut = history.select(data, r);
		Vector<uint32_t> nodes;
		if (cut.status != gs_hlod_runtime::CutHistory::COMPLETE) { return nodes; }
		for (uint32_t i = 0; i < cut.selected_count; ++i) { nodes.push_back(history.selected_node(i)); }
		nodes.sort();
		return nodes;
	};
	// Control: without a limit every leaf inside the camera's 400 m is selected.
	const Vector<uint32_t> all = cut_with(0.0);
	CHECK(all.size() == 4);
	// 100 m: the leaf at 300 m and the one wholly past 100 m go; the one at 103 m (reaching to 98 m) stays.
	const Vector<uint32_t> limited = cut_with(100.0);
	if (limited.size() != 3) { FAIL("100 m limit: ", limited.size(), " nodes selected, expected 3"); return; }
	CHECK(limited[0] == 1);
	CHECK(limited[1] == 2);
	CHECK(limited[2] == 3);
	// 50 m: the leaf at 60 m reaches only to 55 m, so the near leaf alone.
	const Vector<uint32_t> near = cut_with(50.0);
	if (near.size() != 1) { FAIL("50 m limit: ", near.size(), " nodes selected, expected 1"); return; }
	CHECK(near[0] == 1);
}

TEST_CASE("[GaussianSplatting][HLOD] max_render_distance sets no limit for an orthographic view, and none by default (#1815)") {
	// The editor's orthographic views stand about 2,000 m back: a limit would empty them.
	const Transform3D camera(Basis(), Vector3(0, 0, 2000));
	Projection ortho;
	ortho.set_orthogonal(50.0f, 1.0f, 0.05f, 4000.0f);
	const Vector<Plane> planes = ortho.get_projection_planes(camera);
	if (planes.size() != 6) { FAIL("planes missing"); return; }
	const Plane far = planes[Projection::PLANE_FAR];
	const Plane same = gs_hlod_view_distance::far_plane_at_limit(far, camera.origin, 1000.0, true);
	CHECK(same.normal == far.normal);
	CHECK(same.d == far.d);
	// The control: the same plane with a perspective flag moves in to 1,000 m.
	const Plane moved = gs_hlod_view_distance::far_plane_at_limit(far, camera.origin, 1000.0, false);
	CHECK(moved.distance_to(camera.origin) == doctest::Approx(-1000.0).epsilon(1.0e-5));
	// A world nobody configured is not cut.
	GaussianSplatWorld3D *world = memnew(GaussianSplatWorld3D);
	CHECK(world->get_max_render_distance() == 0.0f);
	memdelete(world);
}

} // namespace TestHlodViewDistanceLimit
