#pragma once

#include "test_tile_overlap_total_order.h"
#include "test_renderer_pipeline.h"
#include "../interfaces/gpu_sorting_pipeline.h"
#include "../renderer/gpu_pass_timing.h"
#include "../renderer/sort_order_contract.h"

#include <cstring>

namespace TestHlodNoPresort {
using namespace GaussianSplatting;
using namespace GaussianSplatting::GpuPassTiming;

struct Controls {
	Controls() { GSSortOrderTestControl::reset(); GSTileOrderTestControl::reset(); }
	~Controls() { GSSortOrderTestControl::reset(); GSTileOrderTestControl::reset(); }
};

static Ref<::GaussianData> fixture(bool p_equal, bool p_collision = false) {
	if (p_equal && !p_collision) { return TestTileOverlapTotalOrder::_make_fixture(TestTileOverlapTotalOrder::Order::IDENTITY); }
	Vector<Gaussian> splats;
	if (splats.resize(p_collision ? 257 : 1024) != OK) { return Ref<::GaussianData>(); }
	for (int i = 0; i < splats.size(); i++) {
		Gaussian g = {};
		g.position = p_collision ? Vector3(0, 0, -8) : Vector3((i % 32 - 16) * 0.05f, (i / 32 - 16) * 0.05f, -8.0f - i * 0.001f);
		g.scale = Vector3(0.08f, 0.08f, 0.08f);
		g.rotation = Quaternion();
		g.opacity = 0.6f;
		g.sh_dc = Color((i & 1) ? 1.2f : -1.2f, -1.2f, (i & 1) ? -1.2f : 1.2f);
		splats.write[i] = g;
	}
	Ref<::GaussianData> data;
	data.instantiate();
	data->set_gaussians(splats);
	return data;
}

// Both arms use the same scene, buffers and binary. Every sample proves route activity, projection,
// tile sorting and the depth-stage receipt before comparing pixels. The equal-depth arm also runs
// the existing low-16-only mutant, with the SAME image predicate as production.
static void run(bool p_equal, uint32_t p_order_mode = TILE_ORDER_TEST_MODE_PRODUCTION, bool p_collision = false, uint32_t p_key_bits = 64u) {
	using namespace TestTileOverlapTotalOrder;
	RenderingDevice *rd = _device();
	if (!rd) { return; }
	Controls controls;
	GSSortOrderTestControl::permute_splat_slots.store(p_equal);
	GSTileOrderTestControl::order_test_mode.store(p_order_mode);
	GSSortOrderTestControl::force_depth_tie_zero.store(p_collision);
	Ref<::GaussianData> data = fixture(p_equal, p_collision);
	if (data.is_null()) { FAIL("#1180 fixture allocation failed"); return; }
	TestGaussianSplatting::GsTestRouteRender route(ROUTE_CASE, data, RESOLUTION, Transform3D(), _projection(), "#1180");
	route.use_real_frames();
	if (!route.warm_up(20000000)) { FAIL(route.get_failure()); return; }
	const Ref<GaussianSplatRenderer> &renderer = route.get_renderer();
	Ref<TileRenderer> tile = renderer->get_tile_renderer();
	GaussianSplatRenderer::FrameStateProvider provider(renderer.ptr());
	GPUSortingPipeline *pipeline = provider.get_sorting_pipeline();
	if (!pipeline || tile.is_null() || tile->get_hlod_overlap_sort_key_bits() != 64u) {
		FAIL("#1180 needs the active pipeline and effective 64-bit tile keys"); return;
	}
	struct KeyConfigGuard {
		uint32_t key = g_gpu_sorting_config.key_bits, tile = g_gpu_sorting_config.tile_bits, depth = g_gpu_sorting_config.depth_bits;
		~KeyConfigGuard() { g_gpu_sorting_config.key_bits = key; g_gpu_sorting_config.tile_bits = tile; g_gpu_sorting_config.depth_bits = depth; }
	} key_guard;
	if (p_key_bits == 32u) { g_gpu_sorting_config.key_bits = 32u; g_gpu_sorting_config.tile_bits = 16u; g_gpu_sorting_config.depth_bits = 16u; }
	RID target = _create_readback_texture(rd);
	if (!target.is_valid()) { FAIL("#1180 readback target allocation failed"); return; }
	Vector<uint8_t> reference;
	uint32_t equal_depth_pairs = 0, equal_key_pairs = 0, truncated_pairs = 0;
	uint64_t differing_pixels = 0, holes = 0;
	const uint64_t permutations_before = GSSortOrderTestControl::permuted_splat_pairs.load();
	for (int frame = 0; frame < 8; frame++) {
		const bool old = p_key_bits == 32u || ((!p_equal || p_collision) && (frame & 1) != 0);
		GSSortOrderTestControl::force_hlod_presort.store(old && p_key_bits == 64u);
		const SortStageReport before = pipeline->get_depth_sort_report();
		TileOrderStatsGPU stats_before, stats_after;
		if (!tile->test_read_tile_order_stats(stats_before)) { FAIL("#1180 order counters unavailable"); break; }
		route.render_frame();
		if (!route.route_drew()) { FAIL("#1180 active HLOD route did not draw"); break; }
		const SortStageReport after = pipeline->get_depth_sort_report();
		const FrameDispatchRecord receipt = frame_dispatch_record(rd, current_frame_serial());
		CHECK(receipt.route == ROUTE_HLOD_FUSED);
		CHECK(tile->get_hlod_overlap_sort_key_bits() == p_key_bits);
		CHECK(receipt.is_coherent(receipt.serial, receipt.dispatched_pass_mask));
		CHECK((receipt.dispatched_pass_mask & (1u << PASS_PROJECTION)) != 0u);
		CHECK((receipt.dispatched_pass_mask & (1u << PASS_OVERLAP_SORT)) != 0u);
		CHECK(((receipt.dispatched_pass_mask & (1u << PASS_PRESORT)) != 0u) == old);
		CHECK(((receipt.omitted_pass_mask & (1u << PASS_PRESORT)) != 0u) == !old);
		CHECK(after.sorts - before.sorts == (old ? 1u : 0u));
		CHECK(after.omissions - before.omissions == (old ? 0u : 1u));
		CHECK(after.state == (old ? SortStabilityState::STABLE : SortStabilityState::OMITTED));
		CHECK(pipeline->get_last_instance_visible_splat_count() > 0u);
		// The public metrics say the same: still a GPU-sorted frame, the omission named, its zero time no defect.
		const Dictionary render_stats = renderer->get_render_stats();
		const Dictionary metrics = render_stats.get("production_metrics", Dictionary());
		const Dictionary validation = render_stats.get("production_metrics_validation", Dictionary());
		const Array issues = validation.get("issues", Array());
		CHECK(metrics.has("stage_sort_presort_omitted"));
		CHECK(bool(metrics.get("stage_sort_presort_omitted", old)) == !old);
		CHECK_FALSE(issues.has("sort_ms_placeholder"));
		CHECK_FALSE(issues.has("sort_ms_on_omitted_presort"));
		CHECK(String(render_stats.get("sort_effective_mode", "")) == "gpu");
		CHECK(bool(renderer->get_last_sort_metrics().get("presort_omitted", old)) == !old);
		if (!tile->test_read_tile_order_stats(stats_after)) { FAIL("#1180 order counters unreadable"); break; }
		CHECK(stats_after.passes > stats_before.passes);
		if (p_collision) {
			CHECK((stats_after.key_overflow > stats_before.key_overflow) == !old); // Counted on the identity route only.
		} else {
			CHECK(stats_after.key_overflow == stats_before.key_overflow);
		}
		equal_depth_pairs += stats_after.equal_depth_pairs - stats_before.equal_depth_pairs;
		equal_key_pairs += stats_after.equal_key_pairs - stats_before.equal_key_pairs;
		truncated_pairs += stats_after.truncated_tie_equal - stats_before.truncated_tie_equal;
		if (!renderer->copy_final_texture_to_target(target, RESOLUTION)) { FAIL("#1180 final texture copy failed"); break; }
		const Vector<uint8_t> pixels = rd->texture_get_data(target, 0);
		if (pixels.size() != RESOLUTION.x * RESOLUTION.y * 4) { FAIL("#1180 image unavailable"); break; }
		bool has_colour = false;
		for (int p = 0; p < pixels.size(); p += 4) {
			has_colour = has_colour || pixels[p] != 0u || pixels[p + 1] != 0u || pixels[p + 2] != 0u;
		}
		CHECK_MESSAGE(has_colour, "#1180 drew an empty image");
		if (frame == 0) { reference = pixels; }
		else {
			for (int p = 0; p < pixels.size(); p += 4) {
				if (std::memcmp(pixels.ptr() + p, reference.ptr() + p, 4) != 0) { differing_pixels++; }
				// A run over the cap may blend in another order, but never leaves a hole where the pre-sorted frame draws.
				const bool lit = pixels[p] > 24u || pixels[p + 1] > 24u || pixels[p + 2] > 24u;
				const bool reference_dark = reference[p] == 0u && reference[p + 1] == 0u && reference[p + 2] == 0u;
				const bool reference_lit = reference[p] > 24u || reference[p + 1] > 24u || reference[p + 2] > 24u;
				const bool dark = pixels[p] == 0u && pixels[p + 1] == 0u && pixels[p + 2] == 0u;
				if ((lit && reference_dark) || (reference_lit && dark)) { holes++; }
			}
		}
	}
	rd->free(target);
	route.check_no_path_b();
	MESSAGE("#1180 equal_depth_pairs ", equal_depth_pairs, ", equal_key_pairs ", equal_key_pairs, ", differing pixels ", differing_pixels, ", holes ", holes);
	CHECK(holes == 0u);
	if (p_equal) {
		CHECK(equal_depth_pairs > 0u);
		CHECK(equal_key_pairs > 0u);
		CHECK(GSSortOrderTestControl::permuted_splat_pairs.load() > permutations_before);
	} else if (p_key_bits == 64u) {
		CHECK(equal_depth_pairs == 0u); // Exact image parity is claimed only without normalized depth ties.
	}
	if (p_order_mode == TILE_ORDER_TEST_MODE_TIE_TRUNCATED_16) {
		CHECK(truncated_pairs > 0u);
		CHECK(differing_pixels > 0u); // Applied mutant must flip the very same static-image predicate.
	} else if (!p_collision) { // Over the cap the order is undecided: drawn and counted, not identical.
		CHECK(differing_pixels == 0u);
	}
}

// Many instances of one asset at one depth, as in a planted field seen straight from above: the same splat of
// every instance has the same depth and the same low asset bits. The tie in the tile key must keep them apart.
static void run_instances() {
	using namespace TestTileOverlapTotalOrder;
	RenderingDevice *rd = _device();
	if (!rd) { return; }
	Controls controls;
	constexpr int INSTANCES = 1100; // Over 4 * 256: an unfolded 14-bit local index leaves two rank bits in the tie.
	Vector<Gaussian> splats;
	if (splats.resize(4) != OK) { FAIL("#1180 instance payload allocation failed"); return; }
	for (int i = 0; i < splats.size(); i++) {
		Gaussian g = {};
		g.position = Vector3(i * 0.1f, 0, -8);
		g.scale = Vector3(0.08f, 0.08f, 0.08f);
		g.rotation = Quaternion();
		g.opacity = 0.6f;
		g.sh_dc = Color((i & 1) ? 1.2f : -1.2f, -1.2f, (i & 1) ? -1.2f : 1.2f);
		splats.write[i] = g;
	}
	Ref<::GaussianData> data;
	data.instantiate();
	data->set_gaussians(splats);
	Ref<GaussianSplatAsset> asset;
	asset.instantiate();
	if (asset->populate_from_gaussian_data(data) != OK) { FAIL("#1180 instance asset failed"); return; }
	TestGaussianSplatting::GsTestRouteRender route(asset, Transform3D(), RESOLUTION, Transform3D(), _projection(), "#1180 instances");
	route.use_real_frames();
	struct Nodes {
		LocalVector<GaussianSplatNode3D *> list;
		~Nodes() {
			for (GaussianSplatNode3D *node : list) { node->get_parent()->remove_child(node); memdelete(node); }
		}
	} nodes;
	for (int i = 1; i < INSTANCES; i++) {
		GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
		node->set_splat_asset(asset);
		SceneTree::get_singleton()->get_root()->add_child(node);
		nodes.list.push_back(node);
	}
	if (!route.warm_up(60000000)) { FAIL(route.get_failure()); return; }
	const Ref<GaussianSplatRenderer> &renderer = route.get_renderer();
	Ref<TileRenderer> tile = renderer->get_tile_renderer();
	GaussianSplatRenderer::FrameStateProvider provider(renderer.ptr());
	GPUSortingPipeline *pipeline = provider.get_sorting_pipeline();
	if (tile.is_null() || !pipeline) { FAIL("#1180 instance renderer incomplete"); return; }
	// The nodes register over several frames; the premise is that all of them are drawn.
	const TestGaussianSplatting::GSPumpOutcome all = TestGaussianSplatting::gs_pump_until([&]() {
		route.render_frame();
		return route.route_drew() && pipeline->get_last_instance_visible_splat_count() == uint32_t(INSTANCES * 4);
	}, 60000000);
	if (!all.ready()) { FAIL("#1180 premise: not every instance is drawn (", pipeline->get_last_instance_visible_splat_count(), "): ", all.describe()); return; }
	TileOrderStatsGPU before, after;
	if (!tile->test_read_tile_order_stats(before)) { FAIL("#1180 order counters unavailable"); return; }
	route.render_frame();
	CHECK(route.route_drew());
	if (!tile->test_read_tile_order_stats(after)) { FAIL("#1180 order counters unreadable"); return; }
	CHECK(pipeline->get_depth_sort_report().state == SortStabilityState::OMITTED);
	MESSAGE("#1180 instances: equal_depth_pairs ", after.equal_depth_pairs - before.equal_depth_pairs, ", equal_key_pairs ",
			after.equal_key_pairs - before.equal_key_pairs, ", key_overflow ", after.key_overflow - before.key_overflow, ", longest run ", after.longest_run);
	CHECK(after.passes > before.passes);
	CHECK(after.equal_depth_pairs - before.equal_depth_pairs >= uint32_t(INSTANCES - 1));
	CHECK(after.key_overflow == before.key_overflow);
	CHECK(after.longest_run <= 16u); // Without the fold at least INSTANCES / 4 records share one key.
}
} // namespace TestHlodNoPresort

TEST_CASE("[GaussianSplatting] #1180 chunk and HLOD32 retain depth pre-sort") {
	using namespace GaussianSplatting;
	CHECK(depth_presort_required(false, 64u));
	CHECK(depth_presort_required(false, 32u));
	CHECK(depth_presort_required(true, 32u));
	CHECK_FALSE(depth_presort_required(true, 64u));
}

TEST_CASE("[GaussianSplatting] #1180 omitted pre-sort is distinct from unmeasured and stable") {
	using namespace GaussianSplatting;
	SortStageReport depth, overlap;
	depth.record_omitted();
	CHECK(depth.state == SortStabilityState::OMITTED);
	CHECK(depth.sorts == 0u);
	CHECK(depth.omissions == 1u);
	CHECK(evaluate_sort_order_contract(depth, overlap, 3u).state == SortStabilityState::NOT_MEASURED);
	overlap.record(true, "tile radix");
	CHECK(evaluate_sort_order_contract(depth, overlap, 3u).state == SortStabilityState::STABLE);
	overlap.record(false, "unstable");
	CHECK(evaluate_sort_order_contract(depth, overlap, 3u).withheld_order_contract == 3u);
}

TEST_CASE("[GaussianSplatting] #1180 missing pre-sort timing requires an explicit HLOD omission") {
	using namespace TestHlodNoPresort;
	FrameDispatchRecords frames;
	frames.begin_frame(1, ROUTE_HLOD_FUSED);
	for (uint32_t i = 0; i < PIPELINE_PASS_COUNT; i++) {
		if (HLOD_REQUIRED_PASSES_MASK & (1u << i)) { frames.record_dispatch(1, Pass(i)); }
	}
	CHECK(HLOD_REQUIRED_PASSES_MASK == 0x2eau);
	CHECK_FALSE(frames.get(1).is_coherent(1, HLOD_REQUIRED_PASSES_MASK));
	frames.record_omission(1, PASS_PRESORT);
	CHECK(frames.get(1).is_coherent(1, HLOD_REQUIRED_PASSES_MASK));
	// A frame that did dispatch the pre-sort (HLOD32) cannot also carry the receipt.
	FrameDispatchRecord hlod32 = frames.get(1);
	hlod32.dispatched_pass_mask |= 1u << PASS_PRESORT;
	CHECK_FALSE(hlod32.is_coherent(1, hlod32.dispatched_pass_mask));
	hlod32.omitted_pass_mask = 0;
	CHECK(hlod32.is_coherent(1, hlod32.dispatched_pass_mask));
	FrameDispatchRecord chunk = frames.get(1);
	chunk.route = ROUTE_STANDALONE_CULL;
	CHECK_FALSE(chunk.is_coherent(1, HLOD_REQUIRED_PASSES_MASK));
	chunk.omitted_pass_mask = 0;
	chunk.dispatched_pass_mask = BV04B_PASSES_MASK & ~(1u << PASS_PRESORT);
	CHECK_FALSE(chunk.is_coherent(1, chunk.dispatched_pass_mask));
	chunk.dispatched_pass_mask = BV04B_PASSES_MASK;
	CHECK(chunk.is_coherent(1, chunk.dispatched_pass_mask));
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] #1180 HLOD dispatches no pre-sort and equal-depth images survive splat-slot permutation") {
	TestHlodNoPresort::run(true);
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] #1180 low-bits-only mutant changes equal-depth images under splat-slot permutation") {
	TestHlodNoPresort::run(true, GaussianSplatting::TILE_ORDER_TEST_MODE_TIE_TRUNCATED_16);
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] #1180 old and new HLOD images match without equal tile depths") {
	TestHlodNoPresort::run(false);
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] #1180 oversized runs of equal keys are drawn and counted, never blanked") {
	TestHlodNoPresort::run(true, GaussianSplatting::TILE_ORDER_TEST_MODE_PRODUCTION, true);
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] #1180 many instances of one asset at one depth stay under the run cap") {
	TestHlodNoPresort::run_instances();
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] #1180 HLOD32 still dispatches depth pre-sort") {
	TestHlodNoPresort::run(false, GaussianSplatting::TILE_ORDER_TEST_MODE_PRODUCTION, false, 32u);
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] #1180 chunk frames still dispatch depth pre-sort") {
	using namespace TestHlodNoPresort;
	using namespace TestGaussianSplatting;
	Controls controls;
	if (!TestTileOverlapTotalOrder::_device()) { return; }
	GsTestPresentTarget target(TestTileOverlapTotalOrder::RESOLUTION);
	if (!target.is_valid()) { FAIL(target.get_failure()); return; }
	Ref<::GaussianData> data = fixture(false);
	if (data.is_null()) { FAIL("#1180 chunk fixture allocation failed"); return; }
	ScopedWorldStreamingRenderer world;
	if (!setup_world_streaming_renderer(data, make_single_static_chunk(data->get_count(), data->get_aabb()), world, true)) {
		FAIL("#1180 chunk world unavailable: ", world.failure); return;
	}
	const Ref<GaussianSplatRenderer> &renderer = world.renderer;
	RenderSceneDataRD scene;
	scene.cam_projection = TestTileOverlapTotalOrder::_projection();
	RenderDataRD render;
	render.scene_data = &scene;
	render.render_buffers = target.get_buffers();
	GaussianSplatRenderer::FrameStateProvider provider(renderer.ptr());
	GPUSortingPipeline *pipeline = provider.get_sorting_pipeline();
	if (!pipeline) { FAIL("#1180 chunk sorting pipeline missing"); return; }
	const GSPumpOutcome ready = gs_pump_until([&]() {
		world.tree->process(0.0);
		renderer->render_scene_instance(&render);
		gs_end_real_frame(renderer->get_device_state().rd);
		return renderer->has_rendered_content() && pipeline->get_depth_sort_report().sorts > 0u;
	}, 20000000);
	if (!ready.ready()) { FAIL("#1180 chunk pre-sort never became active: ", ready.describe()); return; }
	for (int frame = 0; frame < 4; frame++) {
		scene.cam_transform.origin.x += 0.01f; // A fresh chunk sort, beyond the exact-camera cache.
		const uint64_t before = pipeline->get_depth_sort_report().sorts;
		world.tree->process(0.0);
		renderer->render_scene_instance(&render);
		gs_end_real_frame(renderer->get_device_state().rd);
		const auto receipt = frame_dispatch_record(renderer->get_device_state().rd, current_frame_serial());
		CHECK_FALSE(renderer->get_instance_pipeline_buffers().hlod_relative);
		CHECK(receipt.route == ROUTE_STANDALONE_CULL);
		CHECK((receipt.dispatched_pass_mask & (1u << PASS_PRESORT)) != 0u);
		CHECK(receipt.omitted_pass_mask == 0u);
		CHECK(pipeline->get_depth_sort_report().sorts == before + 1u);
		CHECK(pipeline->get_depth_sort_report().state == SortStabilityState::STABLE);
	}
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] #1180 a missing total-order pass is counted and the frame is still drawn") {
	using namespace TestHlodNoPresort;
	using namespace TestTileOverlapTotalOrder;
	Controls controls;
	if (!_device()) { return; }
	Ref<::GaussianData> data = fixture(false);
	if (data.is_null()) { FAIL("#1180 recorder fixture allocation failed"); return; }
	TestGaussianSplatting::GsTestRouteRender route(ROUTE_CASE, data, RESOLUTION, Transform3D(), _projection(), "#1180 recorder failure");
	route.use_real_frames();
	if (!route.warm_up(20000000)) { FAIL(route.get_failure()); return; }
	const Ref<GaussianSplatRenderer> &renderer = route.get_renderer();
	Ref<TileRenderer> tile = renderer->get_tile_renderer();
	if (tile.is_null()) { FAIL("#1180 tile renderer missing"); return; }
	const uint64_t before = tile->get_tile_order_pass_missing_frames();
	GSTileOrderTestControl::refuse_order_pass.store(true);
	route.render_frame();
	CHECK(tile->get_tile_order_pass_missing_frames() == before + 1u);
	CHECK(route.route_drew());
	CHECK(renderer->has_rendered_content());
	GSTileOrderTestControl::refuse_order_pass.store(false);
	route.render_frame();
	CHECK(route.route_drew());
	CHECK(tile->get_tile_order_pass_missing_frames() == before + 1u); // The next frame runs the pass again.
	route.check_no_path_b();
}
