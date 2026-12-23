extern "C" int test_hlod_light_view_cut_cpp_force_link() { return 0; }
#include "test_macros.h"
#include "../core/gaussian_splat_hlod_runtime_data.h"
#include "../core/gaussian_splat_world.h"
#include "../lod/hlod_view_set.h"
#include "../renderer/hlod_light_view_cut.h"
#include "../renderer/render_frame_context_manager.h"

#include <cmath>

// Light-view world cut (one-route PR-5b, #1599; renderer/hlod_light_view_cut.h). CPU only: the light-view identities and
// their limit, the selection volume of a cascade and the shadow pass's coverage check against it (with the frame-lag and
// shifted-precomputation controls), the error metric in cascade texels (far cascades coarser) and the shared light caps
// (an over-cap light coarsens its farthest cascade first, counted). The GPU gates are in
// tests/runtime/test_hlod_resident_main_view.gd (_run_light_view_world_proof).
namespace TestHlodLightViewCut {
using namespace gs_light_view_cut;
using gs_hlod_runtime::ViewSet;

// A cascade as RendererSceneCull::_light_instance_setup_directional_shadow forms it: an orthographic box of half extent
// `p_half` and depth `p_depth`, at `p_center` along the light basis, light direction `p_dir`.
static Cascade cascade(const Vector3 &p_center, const Vector3 &p_dir, real_t p_half, real_t p_depth, real_t p_texels = 1024) {
	Cascade c;
	c.light_id = 77;
	c.cascade = 0;
	c.cascade_count = 1;
	c.projection.set_orthogonal(-p_half, p_half, -p_half, p_half, 0, p_depth);
	Transform3D light;
	light = light.looking_at(p_dir, Vector3(0, 1, 0).cross(p_dir).length() > 0.1 ? Vector3(0, 1, 0) : Vector3(1, 0, 0));
	c.transform.basis = light.basis;
	// The origin sits on the near face, toward the light: z_max of Godot's setup.
	c.transform.origin = p_center - p_dir.normalized() * (p_depth * 0.5f);
	c.texel_world_size = double(p_half) * 2.0 / double(p_texels);
	return c;
}

TEST_CASE("[GaussianSplatting][HLOD][LightView] light-view keys never collide with render views and name viewport, light and cascade") {
	const uint64_t a = light_view_key(1, 2, 0);
	CHECK(is_light_view_key(a));
	CHECK(a != light_view_key(1, 2, 1));
	CHECK(a != light_view_key(1, 3, 0));
	CHECK(a != light_view_key(4, 2, 0));
	HlodViewIdentity render;
	for (uint64_t buffers = 1; buffers < 4096; buffers += 97) {
		render.buffers = ObjectID(uint64_t(buffers * uint64_t(0x9e3779b97f4a7c15ull)));
		render.target = RID::from_uint64(5);
		render.epoch = buffers;
		CHECK_FALSE(is_light_view_key(RenderFrameContextManager::hlod_view_key(render)));
	}
}

TEST_CASE("[GaussianSplatting][HLOD][LightView] the selection volume grows the cascade box by the guard band and stays open toward the light") {
	const Vector3 dir = Vector3(0.2f, -1.0f, -0.5f).normalized();
	const Cascade c = cascade(Vector3(10, 0, -4), dir, 8, 40);
	Volume v;
	if (!selection_volume(c.projection, c.transform, c.texel_world_size, v)) {
		FAIL("selection volume of a valid orthographic cascade");
		return;
	}
	CHECK(v.guard_world == doctest::Approx(gs_shadow_face_cull::kGuardTexels * c.texel_world_size));
	CHECK(double(v.toward_light.dot(-dir)) == doctest::Approx(1.0));
	// Inside: the box centre; a point far toward the light (pancaked casters); a point just inside the guard band.
	auto inside = [&](const Vector3 &p) {
		for (const Plane &plane : v.planes) {
			if (plane.distance_to(p) > 1e-4) { return false; }
		}
		return true;
	};
	const Vector3 center = c.transform.origin + dir * 20.0f;
	CHECK(inside(center));
	CHECK(inside(center - dir * 5000.0f));
	const Vector3 side = c.transform.basis.get_column(0).normalized();
	CHECK(inside(center + side * real_t(8.0 + 0.5 * v.guard_world)));
	CHECK_FALSE(inside(center + side * real_t(8.0 + 2.0 * v.guard_world)));
	CHECK_FALSE(inside(center + dir * 100.0f)); // Beyond the far plane.
	Projection perspective;
	perspective.set_perspective(60.0f, 1.0f, 0.1f, 100.0f);
	CHECK_FALSE(selection_volume(perspective, c.transform, c.texel_world_size, v)); // Not orthographic.
	CHECK_FALSE(selection_volume(c.projection, c.transform, 0.0, v));
}

// The coverage check of every directional pass (Refusal::LIGHT_VIEW_COVERAGE_MISS). The same cascade covers itself at any
// coordinate magnitude (the float tolerance); a cascade shifted by a fraction of a texel, a frame-lagged cascade of a
// moving camera, or a turned light does not. The switch GODOTGS_TEST_LIGHT_VIEW_COVERAGE_CHECK_OFF=1 disables the check
// in the pass; the GPU gate shows that it then misses the shifted precomputation.
TEST_CASE("[GaussianSplatting][HLOD][LightView] the coverage check accepts the pass's own cascade and catches a shift, a lagged camera and a turned light") {
	const Vector3 dir = Vector3(0.1f, -1.0f, -0.6f).normalized();
	for (real_t offset : { real_t(0), real_t(3000), real_t(-20000) }) {
		CAPTURE(offset);
		const Cascade c = cascade(Vector3(offset, 2, offset * 0.5f), dir, 12, 60);
		Volume selected, actual;
		if (!selection_volume(c.projection, c.transform, c.texel_world_size, selected) ||
				!selection_volume(c.projection, c.transform, c.texel_world_size, actual)) {
			FAIL("volumes");
			return;
		}
		CHECK(covers(selected, actual));
		CHECK(coverage_excess(selected, actual) <= coverage_tolerance(selected, actual));
		// A shift of one texel along the light's x axis: outside (the tolerance is below a texel up to ~20 km here).
		Cascade shifted = c;
		shifted.transform.origin += c.transform.basis.get_column(0).normalized() * real_t(c.texel_world_size);
		Volume moved;
		if (!selection_volume(shifted.projection, shifted.transform, shifted.texel_world_size, moved)) {
			FAIL("shifted volume");
			return;
		}
		CHECK(coverage_tolerance(selected, moved) < c.texel_world_size);
		CHECK_FALSE(covers(selected, moved));
		// Frame lag: the previous frame's cascade of a camera that moved two metres.
		Cascade lagged = cascade(Vector3(offset + 2, 2, offset * 0.5f), dir, 12, 60);
		Volume previous;
		if (!selection_volume(lagged.projection, lagged.transform, lagged.texel_world_size, previous)) {
			FAIL("lagged volume");
			return;
		}
		CHECK_FALSE(covers(previous, actual));
		// A turned light: another axis, never covered (even by a larger box).
		Cascade turned = cascade(Vector3(offset, 2, offset * 0.5f), Vector3(0.12f, -1.0f, -0.6f).normalized(), 30, 120);
		Volume other;
		if (!selection_volume(turned.projection, turned.transform, turned.texel_world_size, other)) {
			FAIL("turned volume");
			return;
		}
		CHECK(std::isinf(coverage_excess(other, actual)));
		CHECK_FALSE(covers(other, actual));
	}
	// A larger selection with the same axis covers a smaller box inside it.
	const Cascade small = cascade(Vector3(0, 0, 0), dir, 4, 20);
	const Cascade large = cascade(Vector3(0, 0, 0), dir, 16, 80);
	Volume s, l;
	CHECK(selection_volume(small.projection, small.transform, small.texel_world_size, s));
	CHECK(selection_volume(large.projection, large.transform, large.texel_world_size, l));
	CHECK(covers(l, s));
	CHECK_FALSE(covers(s, l));
	CHECK_FALSE(covers(Volume(), s)); // An invalid volume covers nothing.
}

TEST_CASE("[GaussianSplatting][HLOD][LightView] cascades share their light's splat cap nearest first: the farthest is coarsened first") {
	const uint64_t used[4] = { 600, 300, 200, 50 };
	CHECK(cascade_splat_cap(1000, used, 0) == 1000);
	CHECK(cascade_splat_cap(1000, used, 1) == 400);
	CHECK(cascade_splat_cap(1000, used, 2) == 100);
	CHECK(cascade_splat_cap(1000, used, 3) == 0);
	const uint64_t greedy[2] = { 5000, 1 };
	CHECK(cascade_splat_cap(1000, greedy, 1) == 0); // Never wraps.
	CHECK(cascade_focal(0.25) == doctest::Approx(4.0));
	CHECK(cascade_focal(0.0) == 0.0);
	CHECK(std::string(world_refusal_name(WorldRefusal::VIEW_LIMIT)) == "hlod_light_view_limit");
	CHECK(std::string(world_refusal_name(WorldRefusal::NONE)) == "cast");
}

// A baked world tree (the selection runs on the real ViewSet).
static Ref<GaussianSplatHlodRuntimeData> baked_tree(uint32_t p_count) {
	Ref<GaussianData> data;
	data.instantiate();
	LocalVector<Gaussian> gaussians;
	gaussians.resize(p_count);
	for (uint32_t i = 0; i < p_count; ++i) {
		Gaussian &g = gaussians[i];
		// As test_hlod_editable_regions.cpp make_world(): a 40 x 40 grid in x and y, layered in z (half-metre spacing).
		g.position = Vector3(float(i % 40) * 0.5f, float((i / 40) % 40) * 0.5f, float(i / 1600) * 0.5f);
		g.scale = Vector3(0.03125f, 0.0625f + float(i % 3) * 0.03125f, 0.125f);
		g.opacity = 0.5f;
		g.sh_dc = Color(0.25f + float(i % 4) * 0.125f, 0.5f, 0.75f, 1.0f);
	}
	LocalVector<Vector3> sh;
	data->set_gaussian_payload(gaussians, sh, 0u, 0u, false, false);
	Ref<GaussianSplatWorld> world;
	world.instantiate();
	world->set_gaussian_data(data);
	Ref<GaussianSplatHlodRuntimeData> snapshot;
	String reason;
	if (world->bake_hlod() != OK || world->capture_hlod_runtime_snapshot(snapshot, reason) != OK) { return Ref<GaussianSplatHlodRuntimeData>(); }
	return snapshot;
}

struct LightRun {
	RenderFrameContextManager manager;
	gs_hlod_runtime::SelectionSnapshot snapshot;
	Ref<GaussianSplatHlodRuntimeData> tree;
	gs_hlod_route_clock::ServerFrame frame{ 1 };
};

// One cascade's selection exactly as prepare_hlod_light_views() forms it: the selection volume's planes, the cascade's
// texel focal length, orthographic, the light's caps reserved and the cascade's share of the splat cap on the instance.
static HlodViewOutcome select_cascade(LightRun &r_run, const Cascade &p_cascade, uint64_t p_light_splats, uint64_t p_cascade_splats,
		double p_tau = 1.0, double p_resolvable = 0.0) {
	Volume volume;
	if (!selection_volume(p_cascade.projection, p_cascade.transform, p_cascade.texel_world_size, volume)) { return HlodViewOutcome(); }
	gs_hlod_runtime::ViewSpec spec;
	spec.camera = Vector3(10, 30, 18);
	spec.frustum_enabled = true;
	for (int i = 0; i < 6; ++i) { spec.frustum[i] = volume.planes[i]; }
	spec.focal_pixels = cascade_focal(p_cascade.texel_world_size);
	spec.resolvable_pixels = gs_hlod_runtime::kResolvableSplatPixels; // What a main view asks for; the policy must drop it.
	apply_cascade_policy(spec, p_tau);
	if (p_resolvable > 0.0) { spec.resolvable_pixels = p_resolvable; } // Control only.
	spec.caps.splat_budget = p_light_splats;
	spec.caps.node_budget = uint32_t(r_run.tree->nodes.size());
	spec.caps.record_budget = 1.0e15;
	r_run.snapshot = gs_hlod_runtime::SelectionSnapshot();
	r_run.snapshot.hierarchy_revision = 1;
	r_run.snapshot.budget.physical_bytes = UINT64_MAX / 4;
	r_run.snapshot.assets.resize(1);
	r_run.snapshot.instances.resize(1);
	r_run.snapshot.assets.write[0].asset_key = 9;
	r_run.snapshot.assets.write[0].data = r_run.tree;
	gs_hlod_runtime::SnapshotInstance &instance = r_run.snapshot.instances.write[0];
	instance.instance_key = 1;
	instance.asset_index = 0;
	instance.caps = spec.caps;
	instance.caps.splat_budget = p_cascade_splats;
	RenderFrameContextManager::HlodLightViewIdentity identity;
	identity.viewport = 3;
	identity.light = p_cascade.light_id;
	identity.cascade = p_cascade.cascade;
	return r_run.manager.select_hlod_light_view(identity, uint64_t(r_run.tree->get_instance_id()), r_run.frame, r_run.snapshot, spec);
}

static double mean_height(const GaussianSplatHlodRuntimeData &p_tree, const HlodViewOutcome &p_out) {
	double sum = 0.0;
	for (uint32_t i = 0; i < p_out.record_count; ++i) { sum += double(p_tree.nodes[p_out.records[i].node].topology.height); }
	return p_out.record_count ? sum / p_out.record_count : 0.0;
}

// #1450: the resolution limit of the main view does not reach a shadow cascade. The caster draws every splat of its cut, so
// the cascade keeps the geometric cut; the control shows that the limit would coarsen exactly this cascade.
TEST_CASE("[GaussianSplatting][HLOD][LightView] a shadow cascade keeps its geometric cut, without the main view's resolution limit (#1450)") {
	LightRun run;
	run.tree = baked_tree(120000);
	if (run.tree.is_null() || run.tree->nodes.size() < 8) { FAIL("the baked tree has too few nodes for a cut"); return; }
	Cascade far = cascade(Vector3(10, 10, 18), Vector3(0.0f, -1.0f, -0.3f).normalized(), 40, 120, 128);
	const uint64_t unlimited = uint64_t(1) << 40;
	const double tau = 0.25;
	const HlodViewOutcome out = select_cascade(run, far, unlimited, unlimited, tau);
	if (!out.active()) { FAIL("the cascade did not select"); return; }
	const uint64_t splats = out.view.selected_splats;
	const double height = mean_height(*run.tree.ptr(), out);
	const HlodViewOutcome limited = select_cascade(run, far, unlimited, unlimited, tau, gs_hlod_runtime::kResolvableSplatPixels);
	if (!limited.active()) { FAIL("the control did not select"); return; }
	CHECK_MESSAGE(limited.view.selected_splats < splats, "the control does not discriminate: ", limited.view.selected_splats, " of ", splats);
	CHECK(mean_height(*run.tree.ptr(), limited) > height);
}

// Gate 4 (CPU, the real ViewSet): with the same light and volume, a cascade of larger texels selects coarser nodes; when
// the light's shared cap cannot hold both, the near cascade keeps its cut and the far one is held coarse, counted
// (budget_bound) or, without a frontier, not admitted with a reason.
TEST_CASE("[GaussianSplatting][HLOD][LightView] a far cascade selects coarser nodes, and an over-cap light coarsens its farthest cascade first") {
	LightRun run;
	run.tree = baked_tree(120000);
	if (run.tree.is_null() || run.tree->nodes.size() < 8) {
		FAIL("the baked tree has too few nodes for a cut: ", run.tree.is_null() ? -1 : int64_t(run.tree->nodes.size()));
		return;
	}
	const Vector3 dir = Vector3(0.0f, -1.0f, -0.3f).normalized();
	Cascade near = cascade(Vector3(10, 10, 18), dir, 40, 120, 4096);
	near.cascade = 0;
	near.cascade_count = 2;
	Cascade far = cascade(Vector3(10, 10, 18), dir, 40, 120, 128);
	far.cascade = 1;
	far.cascade_count = 2;
	const uint64_t unlimited = uint64_t(1) << 40;
	const HlodViewOutcome near_out = select_cascade(run, near, unlimited, unlimited);
	if (!near_out.active()) {
		FAIL("the near cascade did not select: ", near_out.fallback.reason ? near_out.fallback.reason : "");
		return;
	}
	const uint32_t near_records = near_out.record_count;
	const double near_height = mean_height(*run.tree.ptr(), near_out);
	const uint64_t near_splats = near_out.view.selected_splats;
	const HlodViewOutcome far_out = select_cascade(run, far, unlimited, unlimited);
	if (!far_out.active()) {
		FAIL("the far cascade did not select: ", far_out.fallback.reason ? far_out.fallback.reason : "");
		return;
	}
	CAPTURE(near_records);
	CAPTURE(far_out.record_count);
	CHECK(mean_height(*run.tree.ptr(), far_out) > near_height); // Coarser nodes: larger texels, same tau.
	CHECK(far_out.view.selected_splats < near_splats);
	CHECK(run.manager.hlod_bound_light_view_count() == 2);
	// Over the cap: the light's cap holds the near cascade's cut plus less than the far one needs.
	const uint64_t far_needs = far_out.view.selected_splats;
	const uint64_t light_cap = near_splats + far_needs / 2;
	run.frame = run.frame.after(1);
	const uint64_t used[2] = { 0, 0 };
	const HlodViewOutcome near_capped = select_cascade(run, near, light_cap, cascade_splat_cap(light_cap, used, 0));
	CHECK(near_capped.active());
	CHECK_FALSE(near_capped.view.budget_bound);
	CHECK(near_capped.view.selected_splats == near_splats); // The near cascade is not coarsened.
	const uint64_t used_after[2] = { near_capped.view.selected_splats, 0 };
	const HlodViewOutcome far_capped = select_cascade(run, far, light_cap, cascade_splat_cap(light_cap, used_after, 1));
	// The far cascade is coarsened (counted) or, with no complete frontier inside its share, not admitted with a reason.
	if (far_capped.active()) {
		CHECK(far_capped.view.budget_bound);
		CHECK(far_capped.view.selected_splats <= far_needs / 2);
	} else {
		CHECK(far_capped.fallback.reason != nullptr);
	}
}

TEST_CASE("[GaussianSplatting][HLOD][LightView] camera frames retire only idle shadow bindings across viewports") {
	LightRun run;
	run.tree = baked_tree(32 * 32);
	REQUIRE(run.tree.is_valid());
	if (run.tree.is_null()) { return; }
	const auto c = cascade(Vector3(8, 0, 8), Vector3(0, -1, -0.3f).normalized(), 10, 40, 256);
	const uint64_t cap = uint64_t(1) << 40;
	const auto first = select_cascade(run, c, cap, cap);
	REQUIRE(first.admit == ViewSet::ADMITTED);
	if (first.admit != ViewSet::ADMITTED) { return; }
	if (run.snapshot.views.size() != 1) {
		FAIL("Expected one cascade view, got ", run.snapshot.views.size());
		return;
	}
	const auto spec = run.snapshot.views[0];
	RenderFrameContextManager::HlodLightViewIdentity second;
	second.viewport = 0; // A legitimate viewport, not a signal that all its lights are gone.
	second.light = c.light_id;
	second.cascade = c.cascade;
	const auto later = run.manager.select_hlod_light_view(second, uint64_t(run.tree->get_instance_id()),
			run.frame.after(1), run.snapshot, spec);
	REQUIRE(later.admit == ViewSet::ADMITTED);
	const auto expiry = run.frame.after(RenderFrameContextManager::HLOD_LIGHT_VIEW_IDLE_FRAMES);
	LocalVector<uint64_t> retired;
	CHECK(run.manager.retire_idle_light_views({}, retired) == 0);
	CHECK(run.manager.retire_idle_light_views(run.frame.after(RenderFrameContextManager::HLOD_LIGHT_VIEW_IDLE_FRAMES - 1), retired) == 0);
	CHECK(run.manager.retire_idle_light_views(expiry, retired) == 1);
	CHECK(retired.size() == 1);
	CHECK(retired.has(light_view_key(3, c.light_id, c.cascade)));
	CHECK(run.manager.is_hlod_view_live(second.key()));
	CHECK(run.manager.get_hlod_view_set().view_count() == 1);
	CHECK(run.manager.retire_idle_light_views(expiry.after(1), retired) == 1);
	CHECK(retired.size() == 2);
	CHECK(retired.has(second.key()));
	CHECK(run.manager.get_hlod_view_set().view_count() == 0);
}

TEST_CASE("[GaussianSplatting][HLOD][LightView] light views are bounded apart from render views: one more is refused, a gone one is retired") {
	LightRun run;
	run.tree = baked_tree(32 * 32);
	if (run.tree.is_null()) {
		FAIL("bake failed");
		return;
	}
	const Vector3 dir = Vector3(0.0f, -1.0f, -0.3f).normalized();
	LocalVector<uint64_t> keep;
	for (uint32_t i = 0; i < RenderFrameContextManager::HLOD_MAX_LIGHT_VIEWS; ++i) {
		Cascade c = cascade(Vector3(8, 0, 8), dir, 10, 40, 256);
		c.light_id = 100 + i / 4;
		c.cascade = i % 4;
		const HlodViewOutcome out = select_cascade(run, c, uint64_t(1) << 40, uint64_t(1) << 40);
		CHECK(out.admit == ViewSet::ADMITTED);
		keep.push_back(light_view_key(3, c.light_id, c.cascade));
		CHECK(run.manager.is_hlod_view_live(keep[keep.size() - 1]));
	}
	CHECK(run.manager.hlod_bound_light_view_count() == RenderFrameContextManager::HLOD_MAX_LIGHT_VIEWS);
	// One more: refused with its own reason; no live light view was evicted for it.
	Cascade extra = cascade(Vector3(8, 0, 8), dir, 10, 40, 256);
	extra.light_id = 999;
	const HlodViewOutcome refused = select_cascade(run, extra, uint64_t(1) << 40, uint64_t(1) << 40);
	CHECK(refused.admit == ViewSet::REFUSED_VIEW_LIMIT);
	CHECK(refused.fallback.reason != nullptr);
	if (refused.fallback.reason) { CHECK(String(refused.fallback.reason) == "hlod_light_view_limit"); }
	CHECK(run.manager.hlod_bound_light_view_count() == RenderFrameContextManager::HLOD_MAX_LIGHT_VIEWS);
	CHECK_FALSE(run.manager.is_hlod_view_live(light_view_key(3, 999, 0)));
	// The render views' budget is untouched: the ViewSet holds both kinds within HLOD_MAX_ALL_VIEWS.
	CHECK(run.manager.get_hlod_view_set().view_count() == RenderFrameContextManager::HLOD_MAX_LIGHT_VIEWS);
	// The next scene render of viewport 3 names one light fewer: its four cascades are retired, the rest stay.
	const uint64_t retired_light = 100;
	LocalVector<uint64_t> next;
	for (uint64_t key : keep) {
		bool gone = false;
		for (uint32_t c = 0; c < 4; ++c) { gone = gone || key == light_view_key(3, retired_light, c); }
		if (!gone) { next.push_back(key); }
	}
	LocalVector<uint64_t> retired;
	CHECK(run.manager.retire_light_views(3, next, run.frame, &retired) == 4);
	CHECK(retired.size() == 4);
	CHECK(run.manager.hlod_bound_light_view_count() == RenderFrameContextManager::HLOD_MAX_LIGHT_VIEWS - 4);
	CHECK_FALSE(run.manager.is_hlod_view_live(light_view_key(3, retired_light, 0)));
	// Another viewport's render retires nothing of viewport 3 until its views idle past HLOD_LIGHT_VIEW_IDLE_FRAMES.
	CHECK(run.manager.retire_light_views(4, LocalVector<uint64_t>(), run.frame.after(1)) == 0);
	CHECK(run.manager.retire_light_views(4, LocalVector<uint64_t>(), run.frame.after(RenderFrameContextManager::HLOD_LIGHT_VIEW_IDLE_FRAMES)) ==
			RenderFrameContextManager::HLOD_MAX_LIGHT_VIEWS - 4);
	CHECK(run.manager.hlod_bound_light_view_count() == 0);
	CHECK(run.manager.get_hlod_view_set().view_count() == 0);
}

} // namespace TestHlodLightViewCut
