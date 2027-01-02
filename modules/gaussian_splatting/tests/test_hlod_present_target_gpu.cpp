// PR-11a-2b: the HLOD route driven positively in the doctest GPU harness, on a real present target
// (gs_test_present_target.h). Before this file the harness had no render target, so every main view of the route refused
// with resource_ledger_warmup_or_unavailable and a resident world was drawn by path (b) instead
// (test_hlod_runtime_gpu_identity.cpp, "resident World3D preserves canonical output while the targetless HLOD ledger is
// unavailable"). Here the same kind of scene gets a target and the route draws it, from frame 0 on (PR-11a-3b-1: path (b)
// is never entered, not even during the warm-up):
//   - C2b: a resident World3D without an HLOD tree (the automatic in-core tree, one-route PR-6);
//   - C1: a node scene (GaussianSplatNode3D, the objects-only bundle, one-route PR-1);
// and the two forcing cases that #1610/#1616 could not reach without a target:
//   - the world origin shift (hlod_world_origin_shifted);
//   - the multi-transform instance domain of render_instanced (unsupported_instance_transform_domain).
#include "test_macros.h"
#include "../lod/hlod_resident_auto_tree.h"
#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_asset.h"
#include "../core/gaussian_splat_manager.h"
#include "../core/gaussian_splat_scene_director.h"
#include "../core/gaussian_splat_world.h"
#include "../core/gaussian_splat_hlod_runtime_data.h"
#include "../core/gaussian_splat_hlod_tree.h"
#include "../core/gaussian_splat_world_frame.h"
#include "../interfaces/gpu_sorting_pipeline.h"
#include "../io/gaussian_splat_world_io.h"
#ifdef TOOLS_ENABLED
#include "../io/resource_importer_gsplatworld.h"
#include "../io/resource_importer_ply.h"
#endif
#include "../lod/lod_config.h"
#include "../nodes/gaussian_splat_node_3d.h"
#include "../nodes/gaussian_splat_world_3d.h"
#include "../renderer/device_vram_ledger.h"
#include "../renderer/gaussian_splat_renderer.h"
#include "../renderer/quantization_config.h"
#include "../renderer/tile_renderer.h"
#include "gs_realscan_merge.h"
#include "gs_test_present_target.h"
#include "gs_test_pump.h"
#include "gs_test_real_frame.h"
#include "gs_test_route_render.h"
#include "gs_test_storage_fixture.h"
#include "synthetic_ply_writer.h"
#include "core/config/project_settings.h"
#include "core/error/error_macros.h"
#include "core/io/dir_access.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_saver.h"
#include "core/os/os.h"
#include "scene/main/scene_tree.h"
#include "scene/main/viewport.h"
#include "scene/main/window.h"
#include "servers/rendering/renderer_compositor.h"
#include "servers/rendering/rendering_server_globals.h"
#include "servers/rendering/renderer_rd/storage_rd/light_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/render_data_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/render_scene_data_rd.h"

namespace TestHlodPresentTarget {

static const Size2i VIEW_SIZE(64, 64);

class ScopedSortDevice {
	GaussianSplatManager *manager = nullptr;
	RenderingDevice *previous = nullptr;
	bool owned = false;

public:
	explicit ScopedSortDevice(RenderingDevice *p_rd) {
		manager = GaussianSplatManager::get_singleton();
		if (!manager) {
			manager = memnew(GaussianSplatManager);
			owned = true;
		}
		previous = manager->set_primary_rendering_device_for_testing(p_rd);
	}
	~ScopedSortDevice() {
		manager->set_primary_rendering_device_for_testing(previous);
		if (owned) { memdelete(manager); }
	}
};

// Per-chunk quantization off, as the other GPU route cases run it.
struct DefaultRouteSettings {
	bool quantized_before = g_quantization_config.per_chunk_quantization;
	DefaultRouteSettings() { g_quantization_config.per_chunk_quantization = false; }
	~DefaultRouteSettings() { g_quantization_config.per_chunk_quantization = quantized_before; }
};

// Five splats in a row, 4 m in front of the default camera.
static Ref<GaussianData> wall_data() {
	Ref<GaussianData> data;
	data.instantiate();
	LocalVector<Gaussian> splats;
	splats.resize(5);
	for (uint32_t i = 0; i < splats.size(); ++i) {
		splats[i].position = Vector3(-0.5f + float(i) * 0.25f, 0.125f, -4.0f);
		splats[i].scale = Vector3(0.125f, 0.125f, 0.125f);
		splats[i].rotation = Quaternion();
		splats[i].opacity = 0.75f;
	}
	LocalVector<Vector3> sh;
	data->set_gaussian_payload(splats, sh, 0u, 0u, false, false);
	return data;
}

// p_count > 4 (final review M-A): further rows of eight, 0.01 apart; the first four splats are the default object's.
static Ref<GaussianSplatAsset> object_asset(uint32_t p_count = 4, const Vector3 &p_dc = Vector3(1, 1, 1)) {
	Ref<GaussianSplatAsset> asset;
	asset.instantiate();
	asset->set_splat_count(p_count);
	PackedFloat32Array positions, scales, rotations, dc, opacity;
	for (uint32_t i = 0; i < p_count; ++i) {
		positions.push_back(0.1f * float(i % 8u));
		positions.push_back(0.01f * float(i / 8u));
		positions.push_back(0.0f);
		for (int a = 0; a < 3; ++a) {
			scales.push_back(0.05f);
			dc.push_back(p_dc[a]);
		}
		rotations.push_back(0.0f);
		rotations.push_back(0.0f);
		rotations.push_back(0.0f);
		rotations.push_back(1.0f);
		opacity.push_back(6.0f);
	}
	asset->set_positions(positions);
	asset->set_scales(scales);
	asset->set_rotations(rotations);
	asset->set_sh_dc_coefficients(dc);
	asset->set_opacity_logits(opacity);
	return asset;
}

// A SceneTree scene with the director: optionally a resident world without a tree (C2b) and optionally one object (C1).
struct Scene {
	SceneTree *tree = SceneTree::get_singleton();
	GaussianSplatSceneDirector *owned_director = nullptr;
	Ref<GaussianSplatWorld> world;
	GaussianSplatWorld3D *world_node = nullptr;
	GaussianSplatNode3D *object = nullptr;
	String failure;

	// p_world_resource: the world to submit instead of a resident one built from wall_data() (a loaded paged package).
	// p_world_max_splats: the world node's max_splat_count before its first submission (0: the node's default).
	Scene(bool p_world, bool p_object, const Ref<GaussianSplatWorld> &p_world_resource = Ref<GaussianSplatWorld>(),
			int p_world_max_splats = 0) {
		if (!tree || !tree->get_root()) {
			failure = "SceneTree root required";
			return;
		}
		if (!GaussianSplatSceneDirector::get_singleton()) { owned_director = memnew(GaussianSplatSceneDirector); }
		if (p_world) {
			if (p_world_resource.is_valid()) {
				world = p_world_resource;
			} else {
				world.instantiate();
				world->set_gaussian_data(wall_data());
			}
			world_node = memnew(GaussianSplatWorld3D);
			world_node->set_auto_apply_on_ready(false);
			if (p_world_max_splats > 0) { world_node->set_max_splat_count(p_world_max_splats); }
			world_node->set_world(world);
			tree->get_root()->add_child(world_node);
		}
		if (p_object) {
			object = memnew(GaussianSplatNode3D);
			object->set_splat_asset(object_asset());
			object->set_position(Vector3(0.25f, 0.0f, -4.0f));
			tree->get_root()->add_child(object);
		}
		tree->process(0.0);
		if (world_node) { world_node->apply_world(); }
	}
	~Scene() {
		for (Node *node : { static_cast<Node *>(object), static_cast<Node *>(world_node) }) {
			if (node) {
				tree->get_root()->remove_child(node);
				memdelete(node);
			}
		}
		if (tree) { tree->process(0.0); }
		world.unref();
		if (owned_director) { memdelete(owned_director); }
	}
	Ref<GaussianSplatRenderer> renderer() const {
		if (world_node) { return world_node->get_renderer(); }
		return object ? object->get_renderer() : Ref<GaussianSplatRenderer>();
	}
};

// One main view of VIEW_SIZE on the present target, camera at the origin looking down -Z.
struct View {
	RenderSceneDataRD scene;
	RenderDataRD render;
	explicit View(const TestGaussianSplatting::GsTestPresentTarget &p_target) {
		scene.cam_transform = Transform3D();
		scene.cam_projection.set_perspective(70.0f, 1.0f, 0.1f, 100.0f);
		render.scene_data = &scene;
		render.render_buffers = p_target.get_buffers();
	}
};

// Audit 2026-12-13 (Lane H): every frame a case renders ends as a real frame (gs_test_real_frame.h): the device swaps,
// the engine counts the frame drawn and the compositor begins the next server frame, and the fixture asserts that all
// three clocks advanced. Before, the whole suite rendered every "frame" into one device, engine and compositor frame, so
// retirement, deferred frees and frame identities were never exercised (audit A4-1).
static bool end_frame(const Ref<GaussianSplatRenderer> &p_renderer) {
	return TestGaussianSplatting::gs_end_real_frame(p_renderer.is_valid() ? p_renderer->get_device_state().rd : nullptr);
}

// The fixture's own contract, with a control for each clock: each clock is checked across its own boundary, and a frame
// that skips one boundary is reported, naming that clock. A fixture whose checks could not see a missing boundary would
// make every converted case's "the frame advanced" vacuous.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] real-frame fixture: every frame clock advances across its own boundary, and a skipped boundary is reported") {
	using namespace TestGaussianSplatting;
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !RenderingServer::get_singleton() || !RSG::rasterizer || !Engine::get_singleton()) {
		FAIL("WorldSceneTree GPU harness with a device and a compositor required");
		return;
	}
	// Two full frames first.
	for (int frame = 0; frame < 2; ++frame) {
		const GsFrameClocks before = gs_read_frame_clocks(true);
		CHECK_MESSAGE(gs_end_real_frame(rd), "full frame ", frame);
		const GsFrameClocks after = gs_read_frame_clocks();
		CHECK_MESSAGE(after.device_slot == before.engine_drawn, "device slot ", after.device_slot, " engine before ", before.engine_drawn);
		CHECK(after.engine_drawn == before.engine_drawn + 1);
		CHECK(after.compositor == before.compositor + 1);
	}
	// Control 0: no frame end at all. Every clock is reported.
	{
		const GsFrameClocks before = gs_read_frame_clocks(true);
		const String failure = gs_frame_advance_failure(before, gs_read_frame_clocks());
		CHECK_MESSAGE(failure.contains("device slot"), failure);
		CHECK_MESSAGE(failure.contains("engine frames drawn"), failure);
		CHECK_MESSAGE(failure.contains("compositor frame"), failure);
	}
	// Control 1: no swap (directly after a full frame, so the device stamp is one engine frame behind).
	{
		const GsFrameClocks before = gs_read_frame_clocks(true);
		Engine::get_singleton()->increment_frames_drawn();
		RSG::rasterizer->begin_frame(0.0);
		const String failure = gs_frame_advance_failure(before, gs_read_frame_clocks());
		CHECK_MESSAGE(failure.contains("device slot"), "a missing swap was not reported: '", failure, "'");
		CHECK_MESSAGE(!failure.contains("engine frames drawn"), failure);
		CHECK_MESSAGE(!failure.contains("compositor frame"), failure);
	}
	CHECK(gs_end_real_frame(rd));
	// Control 1b: no swap after a synchronous readback. The readback restarts the device frame and stamps it with the current
	// engine frame, so the index is the expected one without any swap; only the probe buffer sees the missing boundary.
	{
		Vector<uint8_t> zero;
		zero.resize(16);
		zero.fill(0);
		const RID buffer = rd->storage_buffer_create(zero.size(), zero);
		if (!buffer.is_valid()) {
			FAIL("readback control buffer unavailable");
			return;
		}
		const bool read = rd->buffer_get_data(buffer).size() == zero.size();
		rd->free(buffer);
		CHECK_MESSAGE(read, "premise: the readback returned no data");
		const GsFrameClocks before = gs_read_frame_clocks(true);
		Engine::get_singleton()->increment_frames_drawn();
		RSG::rasterizer->begin_frame(0.0);
		const GsFrameClocks after = gs_read_frame_clocks();
		CHECK_MESSAGE(after.device_slot == before.engine_drawn, "premise: the readback did not stamp the index a swap would leave (", after.device_slot,
				", engine ", before.engine_drawn, ")");
		const String failure = gs_frame_advance_failure(before, after);
		CHECK_MESSAGE(failure.contains("device slot"), "a missing swap after a readback was not reported: '", failure, "'");
		CHECK_MESSAGE(!failure.contains("engine frames drawn"), failure);
		CHECK_MESSAGE(!failure.contains("compositor frame"), failure);
	}
	// Control 1c: a full frame after a readback is not reported.
	CHECK(gs_end_real_frame(rd));
	// A reading without the probe cannot prove a swap and is reported.
	CHECK(gs_frame_advance_failure(gs_read_frame_clocks(), gs_read_frame_clocks()).contains("not armed"));
	// Control 2: no engine frame count.
	{
		const GsFrameClocks before = gs_read_frame_clocks(true);
		rd->swap_buffers(false);
		RSG::rasterizer->begin_frame(0.0);
		const String failure = gs_frame_advance_failure(before, gs_read_frame_clocks());
		CHECK_MESSAGE(failure.contains("engine frames drawn"), "a missing increment_frames_drawn was not reported: '", failure, "'");
		CHECK_MESSAGE(!failure.contains("device slot"), failure);
		CHECK_MESSAGE(!failure.contains("compositor frame"), failure);
	}
	CHECK(gs_end_real_frame(rd)); // Back to a full frame, so the next control starts one engine frame ahead of the stamp.
	// Control 3: no compositor begin_frame.
	{
		const GsFrameClocks before = gs_read_frame_clocks(true);
		rd->swap_buffers(false);
		Engine::get_singleton()->increment_frames_drawn();
		const String failure = gs_frame_advance_failure(before, gs_read_frame_clocks());
		CHECK_MESSAGE(failure.contains("compositor frame"), "a missing begin_frame was not reported: '", failure, "'");
		CHECK_MESSAGE(!failure.contains("device slot"), failure);
		CHECK_MESSAGE(!failure.contains("engine frames drawn"), failure);
	}
	// A renderer drawing on another device is reported instead of being advanced.
	CHECK_FALSE(gs_advance_real_frame(reinterpret_cast<RenderingDevice *>(uintptr_t(1))).is_empty());
	CHECK(gs_end_real_frame(rd));
}

static uint64_t refused_by(const Ref<GaussianSplatRenderer> &p_renderer, const String &p_reason) {
	const uint64_t *count = p_renderer->get_resource_state().hlod_refused_views_by_reason.getptr(p_reason);
	return count ? *count : 0u;
}

// Captures the engine's warnings that name one refusal key (note_hlod_view_refusal warns once per world and key).
struct ScopedRefusalWarnings : public ErrorHandlerList {
	String key;
	int count = 0;
	static void capture(void *p_userdata, const char *, const char *, int, const char *p_error, const char *p_message, bool,
			ErrorHandlerType p_type) {
		if (p_type != ERR_HANDLER_WARNING) { return; }
		ScopedRefusalWarnings *self = static_cast<ScopedRefusalWarnings *>(p_userdata);
		const String text = String::utf8(p_error ? p_error : "") + String::utf8(p_message ? p_message : "");
		if (text.contains("The HLOD route refused a view (" + self->key + ")")) { ++self->count; }
	}
	explicit ScopedRefusalWarnings(const String &p_key) :
			key(p_key) {
		errfunc = capture;
		userdata = this;
		add_error_handler(this);
	}
	~ScopedRefusalWarnings() { remove_error_handler(this); }
};

// Pumps main views until the route is active and has drawn. Returns the failure, empty on success.
static String pump_until_active(SceneTree *p_tree, const Ref<GaussianSplatRenderer> &p_renderer, View &p_view) {
	const auto active = TestGaussianSplatting::gs_pump_until([&]() {
		p_tree->process(0.0);
		p_renderer->render_scene_instance(&p_view.render);
		end_frame(p_renderer);
		const auto &state = p_renderer->get_resource_state();
		return state.hlod_frame_active && state.hlod_reason == String("active") && p_renderer->has_rendered_content();
	});
	if (active.ready()) { return String(); }
	const auto &state = p_renderer->get_resource_state();
	return vformat("the HLOD route never became active on the present target (reason %s, last rebuild %s, builds %d, capacity %d, "
				   "splat reserve %d) %s",
			state.hlod_reason, state.hlod_last_rebuild_reason, int64_t(state.hlod_bundle_builds), int64_t(state.hlod_relative_capacity),
			int64_t(state.hlod_route_splat_reserve), active.describe());
}

// Where path (b) stood when the route became active: its entries (resident_direct_entries, every entry into the resident
// direct publisher) and its full packs (resident_atlas_pack_count).
struct PathBMark {
	uint64_t entries = 0;
	uint64_t packs = 0;
	static PathBMark of(const Ref<GaussianSplatRenderer> &p_renderer) {
		const auto &state = p_renderer->get_resource_state();
		return PathBMark{ state.resident_direct_entries, state.resident_atlas_pack_count };
	}
};

// The properties of one active main view of the route; path (b) is the resident direct publisher
// (resident_instance_contract_publisher.cpp, publish_resident_direct_data_contract): it is never entered after p_mark (the
// mark taken before the scene's first frame for C2b and C1, PR-11a-3b-1).
static void check_active_view(const Ref<GaussianSplatRenderer> &p_renderer, const PathBMark &p_mark, const String &p_what) {
	const auto &state = p_renderer->get_resource_state();
	uint64_t route_bytes = 0;
	CHECK_MESSAGE(state.hlod_reason == String("active"), p_what, ": reason ", state.hlod_reason);
	CHECK_MESSAGE(state.hlod_frame_active, p_what);
	CHECK_MESSAGE(p_renderer->get_hlod_owned_byte_upper_bound(route_bytes), p_what, ": the route's byte ledger is unavailable");
	CHECK_MESSAGE(route_bytes > 0, p_what);
	CHECK_MESSAGE(p_renderer->get_instance_pipeline_buffers().hlod_relative, p_what, ": the bound contract is not the route's");
	CHECK_MESSAGE(p_renderer->has_rendered_content(), p_what);
	CHECK_MESSAGE(p_renderer->get_sorting_state().sorted_splat_count > 0, p_what);
	CHECK_MESSAGE(state.resident_direct_entries == p_mark.entries, p_what, ": path (b) was entered (",
			state.resident_direct_entries - p_mark.entries, " entries)");
	CHECK_MESSAGE(state.resident_atlas_pack_count == p_mark.packs, p_what, ": path (b) packed (",
			state.resident_atlas_pack_count - p_mark.packs, " packs)");
}

TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: a resident World3D without a tree draws through the active HLOD route (C2b)") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(true, false);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	// C2b: the world has no tree of its own; the node bakes the automatic in-core tree and submits it.
	CHECK_FALSE(scene.world->has_hlod_tree());
	CHECK(scene.world_node->get_hlod_auto_tree_world_for_testing().is_valid());
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const PathBMark before = PathBMark::of(renderer);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	CHECK(renderer->get_device_state().rd == rd);
	// PR-11a-3b-1 (#1613): the route provisions its ledger and sizes its sort buffers before its first publication, so
	// path (b) is not entered during the warm-up either.
	const PathBMark at_activation = PathBMark::of(renderer);
	CHECK_MESSAGE(at_activation.entries == before.entries, "path (b) before the route became active: ",
			at_activation.entries - before.entries, " entries, ", at_activation.packs - before.packs, " packs");
	for (int frame = 0; frame < 3; ++frame) {
		scene.tree->process(0.0);
		if (!target.clear_to_black()) { FAIL("the present target could not be cleared"); return; }
		renderer->render_scene_instance(&view.render);
		end_frame(renderer);
		const String what = vformat("C2b frame %d", frame);
		const int64_t lit = target.count_lit_pixels();
		CHECK_MESSAGE(lit > 0, what, ": the presented target shows no splat (lit pixels ", lit, ")");
		check_active_view(renderer, before, what);
		const auto &state = renderer->get_resource_state();
		CHECK_MESSAGE(state.hlod_snapshot.is_valid(), what);
		CHECK_MESSAGE(!state.hlod_objects_only, what);
		CHECK_MESSAGE(state.hlod_world_draw_records > 0, what);
		CHECK_MESSAGE(renderer->get_sorting_state().sorted_splat_count == 5, what, ": sorted ", renderer->get_sorting_state().sorted_splat_count);
	}
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree][RequiresGPU] present target: a node scene draws through the active HLOD route as an objects-only bundle (C1)") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("SceneDirector SceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(false, true);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("the node did not obtain its shared renderer"); return; }
	View view(target);
	const PathBMark before = PathBMark::of(renderer);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const PathBMark at_activation = PathBMark::of(renderer);
	CHECK_MESSAGE(at_activation.entries == before.entries, "path (b) before the route became active: ",
			at_activation.entries - before.entries, " entries, ", at_activation.packs - before.packs, " packs");
	for (int frame = 0; frame < 3; ++frame) {
		scene.tree->process(0.0);
		if (!target.clear_to_black()) { FAIL("the present target could not be cleared"); return; }
		renderer->render_scene_instance(&view.render);
		end_frame(renderer);
		const String what = vformat("C1 frame %d", frame);
		const int64_t lit = target.count_lit_pixels();
		CHECK_MESSAGE(lit > 0, what, ": the presented target shows no splat (lit pixels ", lit, ")");
		check_active_view(renderer, before, what);
		const auto &state = renderer->get_resource_state();
		CHECK_MESSAGE(state.hlod_objects_only, what);
		CHECK_MESSAGE(state.hlod_world_draw_records == 0, what);
		CHECK_MESSAGE(state.hlod_instance_draw_records > 0, what);
		CHECK_MESSAGE(renderer->get_sorting_state().sorted_splat_count == 4, what, ": sorted ", renderer->get_sorting_state().sorted_splat_count);
	}
}

// #2035: the bundle of this object is larger than the 512 MiB from which a world's tree streams. Objects have no tree, so that
// budget took every object of the scene away. It is also over the 500,000 splats a default node used to allow.
// Mutation: hlod_owned_cap_for(false, route_limit) in try_publish_hlod_objects_only_contract(). Red: hlod_candidate_memory_limit.
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree][RequiresGPU] present target: a default node draws an object that is larger than the budget of a whole world tree") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("SceneDirector SceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(false, true);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("the node did not obtain its shared renderer"); return; }
	{
		// Four splats to see, the others as small as dust.
		static constexpr int COUNT = 3100000;
		Ref<GaussianSplatAsset> asset;
		asset.instantiate();
		asset->set_splat_count(COUNT);
		PackedFloat32Array positions, scales, rotations, dc, opacity;
		positions.resize(COUNT * 3);
		scales.resize(COUNT * 3);
		rotations.resize(COUNT * 4);
		dc.resize(COUNT * 3);
		opacity.resize(COUNT);
		positions.fill(0.0f);
		scales.fill(0.0005f);
		rotations.fill(0.0f);
		dc.fill(1.0f);
		opacity.fill(6.0f);
		float *position = positions.ptrw(), *rotation = rotations.ptrw(), *scale = scales.ptrw();
		for (int i = 0; i < COUNT; ++i) {
			position[i * 3] = 0.0005f * float(i % 2000);
			position[i * 3 + 1] = 0.0005f * float(i / 2000);
			rotation[i * 4 + 3] = 1.0f;
		}
		for (int i = 0; i < 12; ++i) { scale[i] = 0.05f; }
		asset->set_positions(positions);
		asset->set_scales(scales);
		asset->set_rotations(rotations);
		asset->set_sh_dc_coefficients(dc);
		asset->set_opacity_logits(opacity);
		scene.object->set_splat_asset(asset);
	}
	View view(target);
	const auto &state = renderer->get_resource_state();
	const auto active = TestGaussianSplatting::gs_pump_until([&]() {
		scene.tree->process(0.0);
		renderer->render_scene_instance(&view.render);
		end_frame(renderer);
		return state.hlod_frame_active && state.hlod_relative.bytes > GaussianSplatHlodRuntimeData::WHOLE_TREE_GPU_BYTE_BUDGET;
	});
	if (!active.ready()) { FAIL("the large object is not drawn (reason ", state.hlod_reason, ", bundle ", state.hlod_relative.bytes, " bytes) ", active.describe()); return; }
	if (!target.clear_to_black()) { FAIL("the present target could not be cleared"); return; }
	renderer->render_scene_instance(&view.render);
	end_frame(renderer);
	CHECK(target.count_lit_pixels() > 0);
	CHECK(state.hlod_objects_only);
	CHECK(state.hlod_instance_refused_objects == 0);
	CHECK(state.hlod_instance_admitted_objects == 1);
	scene.object->process_gaussian_render();
	const PackedStringArray warnings = scene.object->get_configuration_warnings();
	CHECK_MESSAGE(warnings.is_empty(), String(" | ").join(warnings));
}

// #2045: the sorter follows the objects of the scene, not the 4,000,000 splats a default node allows (109 MiB alone).
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree][RequiresGPU] present target: a small scene of a default node draws under a small memory budget and grows without a dark frame") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	ProjectSettings *ps = ProjectSettings::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ps) { FAIL("SceneDirector SceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	static const char *BUDGET_KEY = "rendering/gaussian_splatting/hlod/route_vram_budget_mb";
	struct RouteBudget {
		ProjectSettings *ps = ProjectSettings::get_singleton();
		bool had = ps->has_setting(BUDGET_KEY);
		Variant previous = had ? ps->get_setting(BUDGET_KEY) : Variant();
		~RouteBudget() {
			if (had) { ps->set_setting(BUDGET_KEY, previous); } else { ps->clear(BUDGET_KEY); }
		}
	} route_budget;
	ps->set_setting(BUDGET_KEY, 100);
	Scene scene(false, true);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("the node did not obtain its shared renderer"); return; }
	CHECK(scene.object->get_max_splat_count() == 4000000);
	View view(target);
	const auto &state = renderer->get_resource_state();
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL("under 100 MiB: ", failure); return; }
	if (!target.clear_to_black()) { FAIL("the present target could not be cleared"); return; }
	renderer->render_scene_instance(&view.render);
	end_frame(renderer);
	CHECK(target.count_lit_pixels() > 0);
	const auto &sorter = renderer->get_subsystem_state().sorting_pipeline;
	const uint32_t first = sorter->get_buffer_handles().capacity;
	CHECK_MESSAGE(first <= 524288u, "the sorter holds ", first, " splats for a scene of four");

	// The scene outgrows the first sorter. Every frame of that draws objects.
	ps->set_setting(BUDGET_KEY, 0);
	GaussianSplatNode3D *second = memnew(GaussianSplatNode3D);
	second->set_splat_asset(object_asset(600000));
	scene.tree->get_root()->add_child(second);
	int frames = 0, dark = 0;
	const auto grown = TestGaussianSplatting::gs_pump_until([&]() {
		scene.tree->process(0.0);
		renderer->render_scene_instance(&view.render);
		end_frame(renderer);
		++frames;
		dark += state.hlod_frame_active && state.hlod_instance_draw_records > 0 ? 0 : 1;
		return state.hlod_instance_admitted_objects == 2;
	});
	CHECK_MESSAGE(grown.ready(), "the second object was never drawn (reason ", state.hlod_reason, ") ", grown.describe());
	CHECK_MESSAGE(dark == 0, dark, " of ", frames, " frames drew nothing");
	CHECK(sorter->get_buffer_handles().capacity >= 600004u);
	scene.tree->get_root()->remove_child(second);
	memdelete(second);
}

struct DetailSetting {
	ProjectSettings *settings = ProjectSettings::get_singleton();
	StringName key = "rendering/gaussian_splatting/lod/automatic_object_detail";
	bool had = settings->has_setting(key);
	Variant previous = had ? settings->get_setting(key) : Variant();
	~DetailSetting() {
		if (had) { settings->set_setting(key, previous); } else { settings->clear(key); }
	}
};

// #2035: keep the original data and check a real draw after each cap transition.
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree][RequiresGPU] present target: object detail restores the source after pressure") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	ProjectSettings *ps = ProjectSettings::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ps) { FAIL("SceneDirector SceneTree GPU harness required"); return; }
	DetailSetting detail;
	ps->set_setting(detail.key, true);
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(false, true);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("the node did not obtain its shared renderer"); return; }
	View view(target);
	const auto &state = renderer->get_resource_state();
	const Ref<GaussianSplatAsset> source = object_asset(1200);
	scene.object->set_splat_asset(source);
	scene.object->set_quality_preset(GaussianSplatNode3D::QUALITY_CUSTOM);
	for (int cap : { 1000, 4000, 1000 }) {
		scene.object->set_max_splat_count(cap);
		const bool reduced = cap == 1000;
		const auto active = TestGaussianSplatting::gs_pump_until([&]() {
			scene.tree->process(0.0);
			renderer->render_scene_instance(&view.render);
			end_frame(renderer);
			return state.hlod_frame_active && state.hlod_instance_region.detail_divisor == (reduced ? 2u : 1u) &&
					state.hlod_instance_region.source_row_splats == 1200 && state.hlod_instance_admitted_objects == 1;
		});
		if (!active.ready()) { FAIL("detail change failed at ", cap, " reason ", state.hlod_reason, " ", active.describe()); return; }
		if (!target.clear_to_black()) { FAIL("the present target could not be cleared"); return; }
		renderer->render_scene_instance(&view.render);
		end_frame(renderer);
		CHECK(target.count_lit_pixels() > 0);
		CHECK(state.hlod_instance_refused_objects == 0);
		CHECK(state.hlod_instance_region.reduced_rows == uint32_t(reduced));
		CHECK(state.hlod_instance_region.detail_unmerged_chunks == 0);
		CHECK(state.hlod_instance_region.records > 0);
		CHECK((reduced ? state.hlod_instance_region.records <= 600 : state.hlod_instance_region.records == 1200));
		CHECK(source->get_splat_count() == 1200);
	}

	// 8000 raw records at 176 bytes cannot fit in 1 MiB. The view itself
	// can take all of them. The atlas must select the level on its own.
	struct AtlasLimit {
		ProjectSettings *settings = ProjectSettings::get_singleton();
		StringName key = "rendering/gaussian_splatting/resident/atlas_vram_budget_override_mb";
		bool had = settings->has_setting(key);
		Variant previous = had ? settings->get_setting(key) : Variant();
		~AtlasLimit() {
			if (had) { settings->set_setting(key, previous); } else { settings->clear(key); }
		}
	} limit;
	scene.object->set_max_splat_count(10000);
	ps->set_setting(limit.key, 1);
	scene.object->set_splat_asset(object_asset(8000));
	const auto constrained = TestGaussianSplatting::gs_pump_until([&]() {
		scene.tree->process(0.0);
		renderer->render_scene_instance(&view.render);
		end_frame(renderer);
		return state.hlod_frame_active && state.hlod_instance_region.detail_divisor == 2 &&
				state.hlod_instance_region.source_row_splats == 8000 && state.hlod_instance_admitted_objects == 1;
	});
	if (!constrained.ready()) { FAIL("atlas limit failed ", state.hlod_reason, " ", constrained.describe()); return; }
	CHECK(renderer->get_max_splats() == 10000);
	CHECK(state.hlod_instance_region.records <= 4000);
	// #2046: both replacement levels fit the atlas, even though the source does not.
	const uint64_t before_changes = state.max_splats_refusals;
	const auto draw_object = [&]() -> int64_t {
		if (!target.clear_to_black()) { FAIL("the present target could not be cleared"); return -1; }
		renderer->render_scene_instance(&view.render);
		end_frame(renderer);
		CHECK(state.hlod_frame_active);
		return target.count_lit_pixels();
	};
	const int64_t lit_before = draw_object();
	REQUIRE(lit_before > 0);
	for (int cap : { 2000, 10000 }) {
		const uint32_t divisor = cap == 2000 ? 4u : 2u;
		scene.object->set_max_splat_count(cap);
		const auto changed = TestGaussianSplatting::gs_pump_until([&]() {
			scene.tree->process(0.0);
			renderer->render_scene_instance(&view.render);
			end_frame(renderer);
			return renderer->get_max_splats() == cap && state.hlod_frame_active &&
					state.hlod_instance_region.detail_divisor == divisor && state.hlod_instance_admitted_objects == 1;
		});
		if (!changed.ready()) { FAIL("atlas detail change failed at ", cap, " reason ", state.hlod_reason, " ", changed.describe()); return; }
		const int64_t lit = draw_object();
		CHECK(lit > 0);
		if (cap == 10000) { CHECK(lit == lit_before); }
		CHECK(state.hlod_instance_region.source_row_splats == 8000);
		CHECK(state.hlod_instance_region.detail_divisor == divisor);
		CHECK(state.hlod_instance_region.records > 0);
		CHECK(state.hlod_instance_region.records <= 8000u / divisor);
		CHECK(state.max_splats_refusals == before_changes);
	}

	// No world snapshot changes hands. Turning off LOD would require all 8000 records.
	auto contract = renderer->snapshot_world_submission_runtime_state();
	REQUIRE(contract.hlod_snapshot.is_null());
	REQUIRE(state.hlod_objects_only);
	REQUIRE(contract.lod_enabled);
	const RID atlas = state.hlod_relative.buffers.atlas_gaussian_buffer;
	REQUIRE(atlas.is_valid());
	contract.lod_enabled = false;
	CHECK(renderer->restore_world_submission_runtime_state(contract) == ERR_INVALID_PARAMETER);
	CHECK(state.max_splats_refusals == before_changes + 1);
	CHECK(state.max_splats_last_refusal == String("world_contract:max_splats_above_route_reserve"));
	CHECK(renderer->get_lod_enabled());
	CHECK(renderer->get_max_splats() == 10000);
	CHECK(state.hlod_relative.buffers.atlas_gaussian_buffer == atlas);
	CHECK(draw_object() == lit_before);
	CHECK(state.hlod_instance_region.detail_divisor == 2);

	const uint64_t refusals = state.max_splats_refusals;
	renderer->set_lod_enabled(false);
	CHECK(renderer->get_lod_enabled());
	CHECK(state.max_splats_refusals == refusals + 1);
	CHECK(draw_object() == lit_before);
	CHECK(state.hlod_instance_region.detail_divisor == 2);
	ps->set_setting(limit.key, 0);
	const auto restored = TestGaussianSplatting::gs_pump_until([&]() {
		scene.tree->process(0.0);
		renderer->render_scene_instance(&view.render);
		end_frame(renderer);
		return state.hlod_frame_active && state.hlod_instance_region.detail_divisor == 1 &&
				state.hlod_instance_region.records == 8000 && state.hlod_instance_admitted_objects == 1;
	});
	CHECK_MESSAGE(restored.ready(), state.hlod_reason, " ", restored.describe());
}

// #2046: beside a world the objects are merged into their share of the limit, and the world goes on drawing. Its contract with a
// lower limit that no level fits is taken, as with the setting off.
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree][RequiresGPU] present target: object detail fits the objects beside a world and refuses no lower limit of the world") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	ProjectSettings *ps = ProjectSettings::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ps) { FAIL("SceneDirector SceneTree GPU harness required"); return; }
	DetailSetting detail;
	ps->set_setting(detail.key, false);
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(true, true, Ref<GaussianSplatWorld>(), 2000);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("the world did not obtain its shared renderer"); return; }
	View view(target);
	const auto &state = renderer->get_resource_state();
	const auto shows = [&](uint32_t p_admitted, uint32_t p_refused, bool p_reduced) {
		const auto reached = TestGaussianSplatting::gs_pump_until([&]() {
			scene.tree->process(0.0);
			renderer->render_scene_instance(&view.render);
			end_frame(renderer);
			return state.hlod_frame_active && !state.hlod_objects_only && state.hlod_instance_admitted_objects == p_admitted &&
					state.hlod_instance_refused_objects == p_refused && (state.hlod_instance_region.detail_divisor > 1) == p_reduced;
		});
		CHECK_MESSAGE(reached.ready(), "setting ", bool(ps->get_setting(detail.key)), ", limit ", renderer->get_max_splats(), ": drawn ", state.hlod_instance_admitted_objects,
				", left out ", state.hlod_instance_refused_objects, ", divisor ", state.hlod_instance_region.detail_divisor, ", reason ", state.hlod_reason, " ", reached.describe());
		CHECK(state.hlod_world_draw_records > 0);
		CHECK((state.hlod_instance_draw_records > 0) == (p_admitted > 0));
	};
	scene.object->set_splat_asset(object_asset(3000));
	shows(0, 1, false);
	ps->set_setting(detail.key, true);
	shows(1, 0, true);
	CHECK(state.hlod_instance_region.row_splats <= 2000);

	// A second object that keeps all its 1200 splats.
	const Ref<GaussianSplatAsset> whole = object_asset(1200);
	Dictionary metadata;
	metadata["enable_lod"] = false;
	whole->set_import_metadata(metadata);
	GaussianSplatNode3D *second = memnew(GaussianSplatNode3D);
	second->set_splat_asset(whole);
	second->set_position(Vector3(-0.75f, 0.0f, -4.0f));
	scene.tree->get_root()->add_child(second);
	scene.world_node->set_max_splat_count(3000);
	scene.world_node->apply_world();
	shows(2, 0, true);
	GaussianSplatRenderer::WorldSubmissionRuntimeStateSnapshot contract = renderer->snapshot_world_submission_runtime_state();
	REQUIRE(contract.hlod_snapshot.is_valid());
	contract.max_splats = 1000;
	contract.view_max_splats = 1000;
	CHECK_MESSAGE(renderer->restore_world_submission_runtime_state(contract) == OK, state.max_splats_last_refusal);
	CHECK(renderer->get_max_splats() == 1000);
	scene.tree->get_root()->remove_child(second);
	memdelete(second);
}

// #2046: a file without an order in space. Each chunk is a run of 65,536 splats from all over the object. Merged like that, each
// is coarser than needed, so the splats are split by place first.
// Mutation: take the runs of the file when merging. Red: every chunk is as wide as the object.
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree][RequiresGPU] present target: object detail splits a large object by place, not by the order of its file") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	ProjectSettings *ps = ProjectSettings::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ps) { FAIL("SceneDirector SceneTree GPU harness required"); return; }
	DetailSetting detail;
	ps->set_setting(detail.key, true);
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(false, true);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("the node did not obtain its shared renderer"); return; }
	View view(target);
	const auto &state = renderer->get_resource_state();
	static constexpr int COUNT = 150000; // Three chunks.
	PackedVector3Array positions, scales;
	PackedColorArray colors;
	PackedFloat32Array opacities;
	TypedArray<Quaternion> rotations;
	for (int i = 0; i < COUNT; ++i) {
		const int at = int((int64_t(i) * 48271) % COUNT); // Every place once, in no order.
		positions.push_back(Vector3((at % 500) * 0.004f - 1.0f, (at / 500) * 0.004f - 0.6f, 0.0f));
		scales.push_back(Vector3(0.003f, 0.003f, 0.003f));
		colors.push_back(Color(1, 1, 1));
		opacities.push_back(0.9f);
		rotations.push_back(Quaternion());
	}
	scene.object->set_quality_preset(GaussianSplatNode3D::QUALITY_CUSTOM);
	scene.object->set_max_splat_count(COUNT / 2);
	scene.object->set_splat_data(positions, colors, scales, opacities, rotations);
	const auto drawn = TestGaussianSplatting::gs_pump_until([&]() {
		scene.tree->process(0.0);
		renderer->render_scene_instance(&view.render);
		end_frame(renderer);
		return state.hlod_frame_active && state.hlod_instance_region.detail_divisor == 2 && state.hlod_instance_admitted_objects == 1 &&
				state.hlod_instance_region.source_row_splats == uint64_t(COUNT);
	});
	if (!drawn.ready()) { FAIL("not drawn, reason ", state.hlod_reason, ", divisor ", state.hlod_instance_region.detail_divisor, " ", drawn.describe()); return; }
	CHECK(state.hlod_instance_region.chunk_count == 3);
	CHECK(state.hlod_instance_region.records <= uint32_t(COUNT / 2));
	const auto &chunks = state.hlod_relative.shadow_instance_geometry;
	CHECK(chunks.size() == 3);
	for (const auto &chunk : chunks) {
		// The box of the bounding sphere. The object is 2.0 x 1.2 m: a run of the file would give 2.33.
		CHECK_MESSAGE(chunk.bounds.size.x < 1.9f, "a chunk is ", chunk.bounds.size.x, " m wide");
	}
}

#ifdef TOOLS_ENABLED
// #2046: a file imported with the default options asks for all its splats, and set_splat_data() makes a dynamic asset. The
// setting reaches both. Only an import without LOD keeps every splat, so the limit leaves it out.
// Mutation: ask for a static asset or for no full fidelity in _allows_object_detail(), or hand the asset's LOD flag to the
// renderer as it is. Red: the object is not drawn.
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree][RequiresGPU] present target: object detail reaches an imported file and script data, and an import without LOD keeps every splat") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	ProjectSettings *ps = ProjectSettings::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ps) { FAIL("SceneDirector SceneTree GPU harness required"); return; }
	const String stem = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_present_detail_%d", int64_t(OS::get_singleton()->get_ticks_usec())));
	struct Files {
		String stem;
		~Files() {
			for (const char *end : { ".ply", ".gsplatcache", "_default.res", "_no_lod.res" }) { DirAccess::remove_absolute(stem + end); }
		}
	} files{ stem };
	LocalVector<Gaussian> splats;
	PackedVector3Array positions, scales;
	PackedColorArray colors;
	PackedFloat32Array opacities;
	TypedArray<Quaternion> rotations;
	for (int i = 0; i < 1200; ++i) {
		Gaussian g;
		g.position = Vector3(0.1f * float(i % 8), 0.01f * float(i / 8), 0.0f);
		g.scale = Vector3(0.05f, 0.05f, 0.05f);
		g.rotation = Quaternion();
		g.opacity = 0.9f;
		g.sh_dc = Color(0.25f, 0.25f, 0.25f, 1.0f);
		splats.push_back(g);
		if (i < 1100) { // Another number than the file has, so the frames below cannot mistake one for the other.
			positions.push_back(g.position);
			scales.push_back(g.scale);
			colors.push_back(Color(1, 1, 1));
			opacities.push_back(g.opacity);
			rotations.push_back(g.rotation);
		}
	}
	if (!TestGaussianSplatting::write_gaussian_ply(stem + ".ply", splats, false, false)) { FAIL("the source file could not be written"); return; }
	const auto imported = [&](const char *p_name, bool p_lod) {
		Ref<ResourceImporterPLY> importer;
		importer.instantiate();
		List<ResourceImporter::ImportOption> defaults;
		importer->get_import_options(stem + ".ply", &defaults, 0);
		HashMap<StringName, Variant> options;
		for (const ResourceImporter::ImportOption &option : defaults) { options[option.option.name] = option.default_value; }
		if (!p_lod) { options["quality/enable_lod"] = false; }
		Variant metadata;
		if (importer->import(ResourceUID::INVALID_ID, stem + ".ply", stem + p_name, options, nullptr, nullptr, &metadata) != OK) { return Ref<GaussianSplatAsset>(); }
		return Ref<GaussianSplatAsset>(ResourceLoader::load(stem + p_name + ".res", "", ResourceFormatLoader::CACHE_MODE_IGNORE));
	};
	const Ref<GaussianSplatAsset> file = imported("_default", true);
	const Ref<GaussianSplatAsset> no_lod = imported("_no_lod", false);
	if (file.is_null() || no_lod.is_null()) { FAIL("the import failed"); return; }
	// The premise: this is the import that asks for all splats.
	CHECK(file->get_import_quality_preset() == String("ultra"));
	CHECK(int(file->get_import_metadata().get("max_splats", -1)) == 0);

	DetailSetting detail;
	ps->set_setting(detail.key, false);
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(false, true);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("the node did not obtain its shared renderer"); return; }
	View view(target);
	const auto &state = renderer->get_resource_state();
	const auto frame = [&]() {
		scene.tree->process(0.0);
		renderer->render_scene_instance(&view.render);
		end_frame(renderer);
		scene.object->process_gaussian_render();
	};
	const auto left_out = [&](const String &p_what) {
		const auto refused = TestGaussianSplatting::gs_pump_until([&]() {
			frame();
			return String(" | ").join(scene.object->get_configuration_warnings()).contains("need 1200 splats, and the limit is 1000");
		});
		CHECK_MESSAGE(refused.ready(), p_what, ": not left out, divisor ", state.hlod_instance_region.detail_divisor, " ", refused.describe());
	};
	const auto drawn_coarser = [&](const String &p_what, uint32_t p_splats, uint32_t p_objects, uint32_t p_most_records) {
		const auto drawn = TestGaussianSplatting::gs_pump_until([&]() {
			frame();
			return state.hlod_frame_active && state.hlod_instance_region.detail_divisor == 2 && state.hlod_instance_admitted_objects == p_objects &&
					state.hlod_instance_region.source_row_splats == p_splats;
		});
		if (!drawn.ready()) { FAIL_CHECK(p_what, ": not drawn, reason ", state.hlod_reason, ", divisor ", state.hlod_instance_region.detail_divisor, ", splats ", state.hlod_instance_region.source_row_splats, ", LOD ", renderer->get_lod_enabled(), " ", drawn.describe()); return; }
		if (!target.clear_to_black()) { FAIL_CHECK("the present target could not be cleared"); return; }
		frame();
		CHECK_MESSAGE(target.count_lit_pixels() > 0, p_what);
		CHECK_MESSAGE(state.hlod_instance_region.records <= p_most_records, p_what);
		CHECK_MESSAGE(state.hlod_instance_region.detail_unmerged_chunks == 0, p_what);
		CHECK_MESSAGE(state.hlod_instance_refused_objects == 0, p_what);
	};
	scene.object->set_quality_preset(GaussianSplatNode3D::QUALITY_CUSTOM);
	scene.object->set_max_splat_count(1000);
	scene.object->set_splat_asset(file);
	left_out("imported file, setting off");
	ps->set_setting(detail.key, true);
	drawn_coarser("imported file", 1200, 1, 600);
	scene.object->set_splat_asset(no_lod);
	left_out("import without LOD");
	// It switches nothing off for the other objects, although its node sets the renderer up.
	GaussianSplatNode3D *second = memnew(GaussianSplatNode3D);
	second->set_splat_asset(file);
	second->set_position(Vector3(-0.75f, 0.0f, -4.0f));
	scene.tree->get_root()->add_child(second);
	scene.object->set_max_splat_count(1800);
	drawn_coarser("imported file beside an import without LOD", 2400, 2, 1800);
	CHECK(state.hlod_instance_region.reduced_rows == 1);
	// No level fits now: the import without LOD alone needs more. The lower limit counts all the same, as with the setting off.
	// Mutation: refuse a limit that no level fits in detail_replacement(). Red: the limit stays at 1800.
	const uint64_t refusals = state.max_splats_refusals;
	scene.object->set_max_splat_count(1000);
	const auto lowered = TestGaussianSplatting::gs_pump_until([&]() {
		frame();
		return renderer->get_max_splats() == 1000 && state.hlod_instance_region.detail_divisor == 1 && state.hlod_instance_refused_objects == 2;
	});
	CHECK_MESSAGE(lowered.ready(), "the limit is ", renderer->get_max_splats(), ", divisor ", state.hlod_instance_region.detail_divisor, ", left out ", state.hlod_instance_refused_objects, " ", lowered.describe());
	CHECK_MESSAGE(state.max_splats_refusals == refusals, "refused: ", state.max_splats_last_refusal);
	scene.tree->get_root()->remove_child(second);
	memdelete(second);
	scene.object->set_max_splat_count(1000);
	scene.object->set_splat_data(positions, colors, scales, opacities, rotations);
	drawn_coarser("script data", 1100, 1, 550);
}
#endif // TOOLS_ENABLED

// #2035: a node says why it is not drawn, whose limit that is, and stops saying it once it is drawn.
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree][RequiresGPU] present target: a node that the view limit or the memory budget keeps from being drawn says so") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	ProjectSettings *ps = ProjectSettings::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ps) { FAIL("SceneDirector SceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	struct NotDrawnMessages : public ErrorHandlerList {
		int count = 0;
		String last;
		static void capture(void *p_userdata, const char *, const char *, int, const char *p_error, const char *p_message, bool, ErrorHandlerType p_type) {
			const String text = String::utf8(p_error ? p_error : "") + String::utf8(p_message ? p_message : "");
			if (p_type != ERR_HANDLER_WARNING || !text.contains("Not drawn:")) { return; }
			++static_cast<NotDrawnMessages *>(p_userdata)->count;
			static_cast<NotDrawnMessages *>(p_userdata)->last = text;
		}
		NotDrawnMessages() {
			errfunc = capture;
			userdata = this;
			add_error_handler(this);
		}
		~NotDrawnMessages() { remove_error_handler(this); }
	} messages;
	static const char *BUDGET_KEY = "rendering/gaussian_splatting/lod/hlod_whole_tree_vram_budget_mb";
	struct ObjectsBudget {
		ProjectSettings *ps = ProjectSettings::get_singleton();
		bool had = ps->has_setting(BUDGET_KEY);
		Variant previous = had ? ps->get_setting(BUDGET_KEY) : Variant();
		~ObjectsBudget() {
			if (had) { ps->set_setting(BUDGET_KEY, previous); } else { ps->clear(BUDGET_KEY); }
		}
	} objects_budget;
	Scene scene(false, true);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("the node did not obtain its shared renderer"); return; }
	View view(target);
	const auto &state = renderer->get_resource_state();
	scene.object->set_name("Statue");
	const auto frames = [&](int p_count) {
		for (int i = 0; i < p_count; ++i) {
			scene.tree->process(0.0);
			renderer->render_scene_instance(&view.render);
			end_frame(renderer);
			scene.object->process_gaussian_render();
		}
		return String(" | ").join(scene.object->get_configuration_warnings());
	};
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	CHECK(frames(2).is_empty());

	// The view limit. The least a node may set is 1000.
	scene.object->set_splat_asset(object_asset(1200));
	scene.object->set_quality_preset(GaussianSplatNode3D::QUALITY_CUSTOM);
	scene.object->set_max_splat_count(1000);
	const auto refused = TestGaussianSplatting::gs_pump_until([&]() { return !frames(1).is_empty(); });
	if (!refused.ready()) { FAIL("the node over the limit never warned (reason ", state.hlod_reason, ", refused ", state.hlod_instance_refused_objects, ") ", refused.describe()); return; }
	const String limit_warning = frames(5);
	CHECK_MESSAGE(limit_warning.contains("need 1200 splats, and the limit is 1000"), limit_warning);
	CHECK_MESSAGE(limit_warning.contains("The limit is that of \"Statue\""), limit_warning);
	CHECK_MESSAGE(messages.count == 1, messages.count, " messages in all frames");
	CHECK_MESSAGE(messages.last.contains("\"Statue\": Not drawn:"), messages.last);
	scene.object->set_max_splat_count(4000);
	const auto drawn = TestGaussianSplatting::gs_pump_until([&]() { return frames(1).is_empty() && state.hlod_instance_draw_records > 0; });
	CHECK_MESSAGE(drawn.ready(), "the node under the limit still warns: ", frames(1), " ", drawn.describe());

	// The memory budget: a project that sets one keeps it for its objects, too.
	ps->set_setting(BUDGET_KEY, 1);
	scene.object->set_max_splat_count(100000);
	scene.object->set_splat_asset(object_asset(8000));
	const auto dark = TestGaussianSplatting::gs_pump_until([&]() { return !frames(1).is_empty(); });
	if (!dark.ready()) { FAIL("the node over the memory budget never warned (reason ", state.hlod_reason, ") ", dark.describe()); return; }
	const String memory_warning = frames(5);
	CHECK_MESSAGE(memory_warning.contains("the 1 MiB of video memory"), memory_warning);
	CHECK_MESSAGE(messages.count == 1, "a second message for the same node: ", messages.last);
	ps->set_setting(BUDGET_KEY, 0);
	const auto back = TestGaussianSplatting::gs_pump_until([&]() { return frames(1).is_empty() && state.hlod_instance_draw_records > 0; });
	CHECK_MESSAGE(back.ready(), "the node within the budget still warns: ", frames(1), " ", back.describe());
}

// PR-11a-3b-1: frame 0 of a fresh scene, exactly one frame, no pump. The route must draw it: active with its own contract
// bound, the expected sorted count, lit pixels on the target (a synchronous readback) and no entry into path (b). Not
// has_rendered_content(): it follows the asynchronous visible count, so it cannot judge one frame.
static void check_frame_zero_drawn_by_route(const Scene &p_scene, const TestGaussianSplatting::GsTestPresentTarget &p_target,
		bool p_objects_only, uint32_t p_sorted, const String &p_what) {
	const Ref<GaussianSplatRenderer> renderer = p_scene.renderer();
	View view(p_target);
	const PathBMark before = PathBMark::of(renderer);
	p_scene.tree->process(0.0);
	if (!p_target.clear_to_black()) { FAIL("the present target could not be cleared"); return; }
	renderer->render_scene_instance(&view.render);
	end_frame(renderer);
	const auto &state = renderer->get_resource_state();
	const int64_t lit = p_target.count_lit_pixels();
	CHECK_MESSAGE((state.hlod_frame_active && state.hlod_reason == String("active")), p_what, ": reason ", state.hlod_reason, ", active=",
			state.hlod_frame_active);
	CHECK_MESSAGE(renderer->get_instance_pipeline_buffers().hlod_relative, p_what, ": the bound contract is not the route's");
	CHECK_MESSAGE(state.hlod_objects_only == p_objects_only, p_what, ": objects_only=", state.hlod_objects_only);
	CHECK_MESSAGE(renderer->get_sorting_state().sorted_splat_count == p_sorted, p_what, ": sorted ", renderer->get_sorting_state().sorted_splat_count);
	CHECK_MESSAGE(lit > 0, p_what, ": the presented target shows no splat (lit pixels ", lit, ")");
	CHECK_MESSAGE(state.resident_direct_entries == before.entries, p_what, ": path (b) was entered ",
			state.resident_direct_entries - before.entries, " times on frame 0");
	CHECK_MESSAGE(state.resident_atlas_pack_count == before.packs, p_what, ": path (b) packed on frame 0");
}

TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: the first frame of a resident World3D draws through the route, never path (b)") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(true, false);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	if (scene.renderer().is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	check_frame_zero_drawn_by_route(scene, target, false, 5u, "C2b frame 0");
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree][RequiresGPU] present target: the first frame of a node scene draws through the objects-only bundle, never path (b)") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("SceneDirector SceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(false, true);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	if (scene.renderer().is_null()) { FAIL("the node did not obtain its shared renderer"); return; }
	check_frame_zero_drawn_by_route(scene, target, true, 4u, "C1 frame 0");
}

// GS-COMBINED-1 variant A on PR-11a-3b-1: a world without an HLOD snapshot next to node instances,
// on a view of the tile renderer's initial size (render_resource_orchestrator.cpp creates it at 1280x720, the size of the
// gate's window). The grid from initialize() matches the view and the objects' overlap growth creates the storage, so the
// per-view provisioner keeps both and never calls provision_hlod_route(); before the fix nothing set the route's sort mode
// and prepare_hlod_scratch() refused every frame (tile_capacity_warmup_or_memory_limit), a refusal no later frame changed.
// Bound: frame 0 (the PR-11a-3b-1 contract), then a few more frames that must all stay active with no such refusal.
static const Size2i TILE_INITIAL_VIEW_SIZE(1280, 720);

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree][RequiresGPU] present target: objects next to a world without an HLOD snapshot draw from frame 0 at the tile renderer's initial view size") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("SceneDirector SceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(TILE_INITIAL_VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	struct NoAutoTree { // The only world in memory without a snapshot is one without a tree, over the automatic tree's budget.
		gs_hlod_resident_auto_tree::Budget none;
		NoAutoTree() {
			none.max_splats = 0;
			gs_hlod_resident_auto_tree::set_budget_override_for_test(&none);
		}
		~NoAutoTree() { gs_hlod_resident_auto_tree::set_budget_override_for_test(nullptr); }
	} no_auto_tree;
	ScopedSortDevice manager_device(rd);
	Scene scene(true, true);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	const String refusal = "tile_capacity_warmup_or_memory_limit";
	const uint64_t refused_before = refused_by(renderer, refusal);
	check_frame_zero_drawn_by_route(scene, target, true, 4u, "objects next to a snapshot-less world, frame 0");
	const auto &state = renderer->get_resource_state();
	CHECK_MESSAGE(!state.hlod_snapshot.is_valid(), "premise: the world has no HLOD snapshot");
	CHECK_MESSAGE(state.hlod_world_producer_reason.begins_with("hlod_world_without_snapshot"), "premise: world producer reason ",
			state.hlod_world_producer_reason);
	const Ref<TileRenderer> tile = renderer->get_tile_renderer();
	CHECK_MESSAGE((tile.is_valid() && tile->get_provisioned_viewport() == Vector2i(TILE_INITIAL_VIEW_SIZE)),
			"premise: the tile grid is the view's size, so the provisioner keeps it");
	const PathBMark before = PathBMark::of(renderer);
	View view(target);
	for (int frame = 1; frame <= 4; ++frame) {
		scene.tree->process(0.0);
		renderer->render_scene_instance(&view.render);
		end_frame(renderer);
		check_active_view(renderer, before, vformat("objects next to a snapshot-less world, frame %d", frame));
		CHECK_MESSAGE(state.hlod_instance_draw_records > 0, "frame ", frame, ": no instance draw records");
		// #1313 (A1/A3): the submitted world draws nothing on this route and is a dropped source; only the objects are sorted.
		const Dictionary stats = renderer->get_render_stats();
		CHECK_MESSAGE(int64_t(stats.get("world_drawn_splats", -1)) == 0, "frame ", frame, ": world ", stats.get("world_drawn_splats", -1));
		CHECK_MESSAGE(int64_t(stats.get("dropped_sources", -1)) == 1, "frame ", frame, ": dropped ", stats.get("dropped_sources", -1));
		const Array sources = stats.get("sort_input_sources", Array());
		CHECK_MESSAGE((sources.size() == 1 && sources.has("objects")), "frame ", frame, ": sources ", sources);
	}
	CHECK_MESSAGE(refused_by(renderer, refusal) == refused_before, "the route refused ", refused_by(renderer, refusal) - refused_before,
			" views with ", refusal);
}

// A script may edit the splats of a world drawn from memory at any time, also from a thread of its own. Here it does so between
// the layout of the chunks and the copy of their splats. The bounds in the chunk table, which the culler reads, must be those of
// the splats that were copied. Read from the live storage they are those of the state before, and a count that shrinks meanwhile
// ends the program.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] a world drawn from memory: splats edited during the publication have the bounds of what is drawn") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	struct NoAutoTree {
		gs_hlod_resident_auto_tree::Budget none;
		NoAutoTree() {
			none.max_splats = 0;
			gs_hlod_resident_auto_tree::set_budget_override_for_test(&none);
		}
		~NoAutoTree() { gs_hlod_resident_auto_tree::set_budget_override_for_test(nullptr); }
	} no_auto_tree;
	ScopedSortDevice manager_device(rd);
	Scene scene(true, false);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	auto &state = renderer->get_resource_state();
	View view(target);
	const Ref<GaussianData> data = scene.world->get_gaussian_data();
	const auto move_all = [&](float p_z) {
		PackedVector3Array positions;
		for (int i = 0; i < data->get_count(); ++i) { positions.push_back(Vector3(-0.5f + float(i) * 0.25f, 0.125f, p_z)); }
		data->set_positions(positions);
	};
	const auto drawn_chunk = [&](ChunkMetaGPU &r_chunk) {
		scene.tree->process(0.0);
		renderer->render_scene_instance(&view.render);
		const Vector<uint8_t> bytes = state.resident_chunk_meta_buffer.is_valid() ? rd->buffer_get_data(state.resident_chunk_meta_buffer) : Vector<uint8_t>();
		end_frame(renderer);
		if (bytes.size() != int64_t(sizeof(ChunkMetaGPU))) { return false; }
		memcpy(&r_chunk, bytes.ptr(), sizeof(ChunkMetaGPU));
		return true;
	};
	ChunkMetaGPU chunk;
	if (!drawn_chunk(chunk)) { FAIL("premise: one chunk drawn from memory, reason ", state.hlod_reason); return; }
	CHECK_MESSAGE(chunk.bounds_center_local[2] == doctest::Approx(-4.0f), "premise: the first state, z ", chunk.bounds_center_local[2]);

	const uint64_t packs = state.resident_atlas_pack_count;
	int edits = 0;
	state.resident_test_before_chunk_copy = [&]() {
		++edits;
		move_all(-12.0f);
	};
	move_all(-8.0f); // A new state, so the next frame publishes again.
	const bool drawn = drawn_chunk(chunk);
	state.resident_test_before_chunk_copy = nullptr;
	if (!drawn) { FAIL("the edited world was not published"); return; }
	CHECK_MESSAGE((edits == 1 && state.resident_atlas_pack_count == packs + 1), "premise: one publication with the edit in it, edits ", edits);
	CHECK_MESSAGE(chunk.bounds_center_local[2] == doctest::Approx(-12.0f), "the splats are at z -12, their bounds at ", chunk.bounds_center_local[2]);
	CHECK(chunk.splat_count == 5u);
}

// Forcing control for the sort-capacity condition (PR-11a-3b-1): the sort buffers are released before frame 0, so only the
// route's own allocation can make that frame draw. Without the release, a sorter refresh could have sized them already and
// a route that never sizes its buffers for a whole-tree world without objects would still look green.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: a whole-tree world without objects sizes its own sort buffers on its first frame") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(true, false);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	const Ref<GPUSortingPipeline> sorting = renderer->get_subsystem_state().sorting_pipeline;
	if (sorting.is_null()) { FAIL("the renderer has no sorting pipeline before its first frame"); return; }
	sorting->release_sort_buffers();
	if (sorting->get_buffer_handles().valid) { FAIL("forcing premise: the sort buffers are still valid after the release"); return; }
	check_frame_zero_drawn_by_route(scene, target, false, 5u, "whole-tree frame 0 after the sort buffers were released");
	const auto &state = renderer->get_resource_state();
	CHECK_MESSAGE(state.hlod_snapshot.is_valid(), "the world has its automatic tree");
	CHECK_MESSAGE(state.hlod_instance_region.row_splats == 0u, "premise: no node rows (", state.hlod_instance_region.row_splats, " row splats)");
	CHECK_MESSAGE(!state.hlod_streaming, "premise: the whole tree, not a streamed one");
	const SortBufferHandles handles = renderer->get_subsystem_state().sorting_pipeline->get_buffer_handles();
	CHECK_MESSAGE(handles.valid, "the route did not allocate its sort buffers");
	CHECK_MESSAGE(state.hlod_relative_capacity > 0u, "the route recorded no draw budget");
	CHECK_MESSAGE(handles.capacity >= state.hlod_relative_capacity, "sort capacity ", handles.capacity, " < the route's budget ",
			state.hlod_relative_capacity);
}

// PR-11a-3b-1: an identity or generation that moves while the candidate is built (forced once by failure 5 at the
// candidate's readiness check) rebuilds in the same frame: the frame stays the route's. The discarded candidate is not a
// bundle build (hlod_bundle_builds counts stored bundles), so one frame adds exactly one build and one same-frame rebuild.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: a readiness change during publication rebuilds in the same frame") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(true, false);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	auto &state = renderer->get_resource_state();
	const uint64_t rebuilds = state.hlod_same_frame_rebuilds;
	const uint64_t builds = state.hlod_bundle_builds;
	renderer->test_set_hlod_publication_failure(5, true);
	check_frame_zero_drawn_by_route(scene, target, false, 5u, "frame 0 with one readiness change");
	const uint64_t hits = state.hlod_test_failure_hits.load();
	renderer->test_set_hlod_publication_failure(0);
	CHECK_MESSAGE(hits == 1u, "forcing premise: the readiness check refused ", hits, " times (expected exactly once)");
	CHECK_MESSAGE(state.hlod_same_frame_rebuilds - rebuilds == 1u, "same-frame rebuilds: ", state.hlod_same_frame_rebuilds - rebuilds);
	CHECK_MESSAGE(state.hlod_bundle_builds - builds == 1u, "bundle builds: ", state.hlod_bundle_builds - builds);
}

// Draws a loaded paged world on the present target and checks the active route (shared by the save_hlod_paged() and the
// importer-option cases, and the merged out-of-core package). The sorted splat count must lie in [p_min_sorted, p_max_sorted].
static void check_paged_world_draws(const TestGaussianSplatting::GsTestPresentTarget &target, const Ref<GaussianSplatWorld> &paged,
		int64_t p_min_sorted = 5, int64_t p_max_sorted = 5) {
	{
		Scene scene(true, false, paged);
		if (!scene.failure.is_empty()) { FAIL(scene.failure); }
		const Ref<GaussianSplatRenderer> renderer = scene.failure.is_empty() ? scene.renderer() : Ref<GaussianSplatRenderer>();
		if (scene.failure.is_empty() && renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); }
		if (renderer.is_valid()) {
			View view(target);
			const PathBMark before = PathBMark::of(renderer);
			const String failure = pump_until_active(scene.tree, renderer, view);
			if (!failure.is_empty()) {
				FAIL(failure);
			} else {
				const PathBMark at_activation = PathBMark::of(renderer);
				MESSAGE("path (b) before the route became active: ", at_activation.entries - before.entries, " entries, ",
						at_activation.packs - before.packs, " packs");
				for (int frame = 0; frame < 3; ++frame) {
					scene.tree->process(0.0);
					if (!target.clear_to_black()) { FAIL("the present target could not be cleared"); break; }
					renderer->render_scene_instance(&view.render);
					end_frame(renderer);
					const String what = vformat("paged frame %d", frame);
					const int64_t lit = target.count_lit_pixels();
					CHECK_MESSAGE(lit > 0, what, ": the presented target shows no splat (lit pixels ", lit, ")");
					check_active_view(renderer, at_activation, what);
					const auto &state = renderer->get_resource_state();
					CHECK_MESSAGE((state.hlod_snapshot.is_valid() && state.hlod_snapshot->is_paged()), what, ": the route does not draw the paged snapshot");
					CHECK_MESSAGE(!state.hlod_objects_only, what);
					CHECK_MESSAGE(state.hlod_world_draw_records > 0, what, ": no world node was drawn");
					const int64_t sorted = int64_t(renderer->get_sorting_state().sorted_splat_count);
					CHECK_MESSAGE((sorted >= p_min_sorted && sorted <= p_max_sorted), what, ": sorted ", sorted);
					// Never loaded into memory: the world is still the paged package.
					CHECK_MESSAGE(paged->has_hlod_paged_source(), what);
					CHECK_MESSAGE(!paged->has_resident_gaussian_data(), what);
				}
			}
		}
	}
}

// N1 (#1549): a V4 paged package - the large-world format, read on demand, never loaded into memory - draws through the
// active HLOD route on the present target with no setting changed: its nodes are read from the file, packed and drawn,
// and path (b) (the resident direct publisher) is never entered after the warm-up. The world stays paged throughout.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: a paged V4 World3D draws its nodes through the active HLOD route") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	// The package: the same five splats, baked and written as V4, then loaded the way a scene loads it.
	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_present_paged_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
	Ref<GaussianSplatWorld> paged;
	{
		Ref<GaussianSplatWorld> source;
		source.instantiate();
		source->set_gaussian_data(wall_data());
		if (source->bake_hlod() != OK || source->save_hlod_paged(path) != OK) { FAIL("the V4 package could not be written"); return; }
		Error err = ERR_BUG;
		ResourceFormatLoaderGaussianSplatWorld loader;
		paged = loader.load(path, "", &err);
		if (err != OK || paged.is_null() || !paged->has_hlod_paged_source()) {
			FAIL("the V4 package did not load as a paged world");
			DirAccess::remove_absolute(path);
			return;
		}
	}
	check_paged_world_draws(target, paged);
	paged.unref();
	DirAccess::remove_absolute(path);
}

#ifdef TOOLS_ENABLED
// N1b (#1549): the paged V4 output option of the world importer. A plain streamable source imported with it is a paged
// package that draws through the active HLOD route - unlike a file from importer version 7 of the same source, whose tree
// the route refuses (hlod_file_backed_tree_needs_paged_bake).
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: a world imported with the paged V4 option draws through the active HLOD route") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	const String stem = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_present_import_v4_%d", int64_t(OS::get_singleton()->get_ticks_usec())));
	const String source_path = stem + "_source.gsplatworld";
	const String save_base = stem + "_imported";
	Ref<GaussianSplatWorld> paged;
	{
		Ref<GaussianSplatWorld> source;
		source.instantiate();
		source->set_gaussian_data(wall_data());
		if (ResourceSaver::save(source, source_path) != OK) { FAIL("the plain source could not be written"); return; }
		Ref<ResourceImporterGSplatWorld> importer;
		importer.instantiate();
		const HashMap<StringName, Variant> options;
		const Error import_err = importer->import(ResourceUID::INVALID_ID, source_path, save_base, options, nullptr, nullptr, nullptr);
		Error err = ERR_BUG;
		ResourceFormatLoaderGaussianSplatWorld loader;
		if (import_err == OK) { paged = loader.load(save_base + ".gsplatworld", "", &err); }
		if (import_err != OK || err != OK || paged.is_null() || !paged->has_hlod_paged_source()) {
			FAIL("the paged V4 import did not produce a paged world (import error ", int(import_err), ")");
			DirAccess::remove_absolute(source_path);
			DirAccess::remove_absolute(save_base + ".gsplatworld");
			return;
		}
	}
	check_paged_world_draws(target, paged);
	paged.unref();
	DirAccess::remove_absolute(source_path);
	DirAccess::remove_absolute(save_base + ".gsplatworld");
}

// 2.2b: the same option on a plain GSQ world, which only the out-of-core builder reads. The import used to refuse it.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: a GSQ world imported with the paged V4 option out of core draws through the active HLOD route") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	const String stem = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_present_import_gsq_%d", int64_t(OS::get_singleton()->get_ticks_usec())));
	const String source_path = stem + "_source.gsplatworld";
	const String save_base = stem + "_imported";
	auto cleanup = [&]() {
		DirAccess::remove_absolute(source_path);
		DirAccess::remove_absolute(save_base + ".gsplatworld");
	};
	// A wall 4 m in front of the camera, above one leaf so the package has interior nodes.
	constexpr int64_t SPLATS = 20000;
	String reason;
	if (!gs_realscan_merge::write_synthetic_tile(source_path, 41, Vector3(0.0f, 0.0f, -4.0f), 0.6f, SPLATS, reason, 2)) {
		FAIL("synthetic tile: ", reason);
		cleanup();
		return;
	}
	Ref<GaussianSplatWorld> paged;
	{
		Ref<ResourceImporterGSplatWorld> importer;
		importer.instantiate();
		const HashMap<StringName, Variant> options;
		Variant metadata;
		ResourceImporterGSplatWorld::set_lossless_gsq_bytes_for_test(0); // a small source would be stored exactly
		const Error import_err = importer->import(ResourceUID::INVALID_ID, source_path, save_base, options, nullptr, nullptr, &metadata);
		ResourceImporterGSplatWorld::set_lossless_gsq_bytes_for_test(-1);
		Error err = ERR_BUG;
		ResourceFormatLoaderGaussianSplatWorld loader;
		if (import_err == OK) { paged = loader.load(save_base + ".gsplatworld", "", &err); }
		if (import_err != OK || err != OK || paged.is_null() || !paged->has_hlod_paged_source() || metadata.get_type() != Variant::DICTIONARY) {
			FAIL("the paged V4 import of a GSQ world did not produce a paged world (import error ", int(import_err), ")");
			cleanup();
			return;
		}
		CHECK(String(Dictionary(metadata).get("paged_v4_builder", "")) == "out_of_core");
		CHECK(String(Dictionary(metadata).get("paged_v4_codec", "")) == "gsq"); // so the frames below decode GSQ pages
		CHECK(paged->get_hlod_tree().nodes.size() > 1);
	}
	check_paged_world_draws(target, paged, 1, SPLATS);
	paged.unref();
	cleanup();
}
#endif // TOOLS_ENABLED

// #1549/#1471: the out-of-core route for worlds too large for the import option. Plain GSQ tiles -> the streaming merge the
// real-scan tool runs (gs_realscan_merge.h, verified within the GSQ tolerance) -> GaussianSplatHlodAutoTree::build() -> a
// paged V4 package, which draws through the active HLOD route. The CPU half, with the forcing controls of the
// verification, is test_realscan_merge.h.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: a world merged from tiles and baked out of core draws through the active HLOD route") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	const String dir = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_present_merged_%d", int64_t(OS::get_singleton()->get_ticks_usec())));
	const String scratch = dir.path_join("scratch");
	if (DirAccess::make_dir_recursive_absolute(scratch) != OK) { FAIL("cannot create ", dir); return; }
	const String tile_a = dir.path_join("tile_a.gsplatworld"), tile_b = dir.path_join("tile_b.gsplatworld");
	const String merged = dir.path_join("merged.gsplatworld"), v4 = dir.path_join("merged_v4.gsplatworld");
	auto cleanup = [&]() {
		for (const String &p : { tile_a, tile_b, merged, v4, v4.get_basename() + ".manifest.json" }) {
			DirAccess::remove_absolute(p);
		}
		DirAccess::remove_absolute(scratch);
		DirAccess::remove_absolute(dir);
	};
	// Two walls 4 m in front of the camera, facing it; the second tile also as a copy turned 180 degrees and raised.
	String reason;
	if (!gs_realscan_merge::write_synthetic_tile(tile_a, 21, Vector3(-0.35f, -0.2f, -4.0f), 0.3f, 2000, reason, 2) ||
			!gs_realscan_merge::write_synthetic_tile(tile_b, 22, Vector3(0.35f, -0.2f, -4.0f), 0.3f, 2000, reason, 2)) {
		FAIL("synthetic tiles: ", reason);
		cleanup();
		return;
	}
	LocalVector<gs_realscan_merge::Input> inputs;
	inputs.resize(2);
	inputs[0].path = tile_a;
	inputs[1].path = tile_b;
	inputs[1].copies.resize(2);
	inputs[1].copies[1].yaw_deg = 180.0f;
	inputs[1].copies[1].offset = Vector3(0.0f, 0.5f, 0.0f);
	Dictionary report;
	if (gs_realscan_merge::merge(inputs, merged, report, reason) != OK || gs_realscan_merge::verify(inputs, merged, report, reason) != OK) {
		FAIL("merge: ", reason);
		cleanup();
		return;
	}
	CHECK(String(report["verify_status"]) == "within_tolerance");
	CHECK(int64_t(report["verify_paired"]) == 6000);
	const Dictionary bake = gs_realscan_merge::bake_paged(merged, v4, scratch);
	if (int(bake.get("error", FAILED)) != OK) {
		FAIL("auto-tree build: ", String(bake.get("reason", "")));
		cleanup();
		return;
	}
	Ref<GaussianSplatWorld> paged;
	{
		Error err = ERR_BUG;
		ResourceFormatLoaderGaussianSplatWorld loader;
		paged = loader.load(v4, "", &err);
		if (err != OK || paged.is_null() || !paged->has_hlod_paged_source()) {
			FAIL("the merged V4 package did not load as a paged world");
			cleanup();
			return;
		}
	}
	check_paged_world_draws(target, paged, 1, 6000);
	paged.unref();
	cleanup();
}

// 2.2a: the same out-of-core builder from an uncompressed plain v3 world, the format the importer, the exports and
// GaussianSplatWorld.save() write, with arbitrary float positions (no GSQ lattice). Its V4 package must draw like any other.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: an uncompressed v3 world baked out of core draws through the active HLOD route") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	const String dir = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_present_raw_v3_%d", int64_t(OS::get_singleton()->get_ticks_usec())));
	const String scratch = dir.path_join("scratch");
	if (DirAccess::make_dir_recursive_absolute(scratch) != OK) { FAIL("cannot create ", dir); return; }
	const String tile = dir.path_join("tile.gsplatworld"), raw = dir.path_join("raw.gsplatworld"), v4 = dir.path_join("raw_v4.gsplatworld");
	auto cleanup = [&]() {
		for (const String &p : { tile, raw, v4, v4.get_basename() + ".manifest.json" }) {
			DirAccess::remove_absolute(p);
		}
		DirAccess::remove_absolute(scratch);
		DirAccess::remove_absolute(dir);
	};
	// A wall 4 m in front of the camera, above one leaf so the package has interior nodes.
	constexpr int64_t SPLATS = 20000;
	String reason;
	if (!gs_realscan_merge::write_synthetic_tile(tile, 31, Vector3(0.0f, 0.0f, -4.0f), 0.6f, SPLATS, reason, 2)) {
		FAIL("synthetic tile: ", reason);
		cleanup();
		return;
	}
	{
		ResourceFormatLoaderGaussianSplatWorld loader;
		Error err = ERR_BUG;
		Ref<GaussianSplatWorld> world = loader.load_resident(tile, &err);
		const Ref<GaussianData> data = world.is_valid() ? world->get_gaussian_data() : Ref<GaussianData>();
		LocalVector<Gaussian> gaussians;
		LocalVector<Vector3> sh;
		uint32_t first = 0, high = 0;
		if (data.is_null() || !data->capture_chunk_snapshot(0, SPLATS, gaussians, sh, first, high)) {
			FAIL("the synthetic tile did not load resident");
			cleanup();
			return;
		}
		for (uint32_t i = 0; i < gaussians.size(); ++i) {
			gaussians[i].position += Vector3(1.0f, 1.0f, 1.0f) * (float(i % 97u) * 1.0e-5f);
		}
		Ref<GaussianData> moved;
		moved.instantiate();
		moved->set_gaussian_payload(gaussians, sh, first, high, false, false);
		Ref<GaussianSplatWorld> source;
		source.instantiate();
		source->set_gaussian_data(moved);
		source->set_bounds(moved->get_aabb());
		if (source->save_to_file(raw) != OK) {
			FAIL("the uncompressed v3 world could not be written");
			cleanup();
			return;
		}
	}
	const Dictionary bake = gs_realscan_merge::bake_paged(raw, v4, scratch);
	if (int(bake.get("error", FAILED)) != OK) {
		FAIL("auto-tree build: ", String(bake.get("reason", "")));
		cleanup();
		return;
	}
	CHECK(String(bake.get("source_format", "")) == "plain_v3_uncompressed");
	CHECK(int64_t(bake.get("node_count", 0)) > 1);
	Ref<GaussianSplatWorld> paged;
	{
		Error err = ERR_BUG;
		ResourceFormatLoaderGaussianSplatWorld loader;
		paged = loader.load(v4, "", &err);
		if (err != OK || paged.is_null() || !paged->has_hlod_paged_source()) {
			FAIL("the V4 package did not load as a paged world");
			cleanup();
			return;
		}
	}
	check_paged_world_draws(target, paged, 1, SPLATS);
	paged.unref();
	cleanup();
}

// Moved here from #1610/#1616: the shifted-origin frame is not verified on a GPU, so the route refuses it
// (resident_instance_contract_publisher.cpp, prepare_hlod_frame). Like every refusal since #1610 it is loud (key, counter,
// one warning per world and key), draws no world splat, and, refused before the objects are admitted, no object either.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: a shifted world origin refuses the view loudly and draws neither the world nor its objects") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	const String key = "hlod_world_origin_shifted";
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(true, true);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (!director || renderer.is_null()) { FAIL("director and the world's renderer required"); return; }
	struct OriginRestore {
		GaussianSplatSceneDirector *director;
		~OriginRestore() { director->set_world_origin(gs_world_frame::PreciseCoord()); }
	} origin_restore{ director };
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	// Both producers are on the route before the shift: the world and the object.
	CHECK(renderer->get_resource_state().hlod_world_draw_records > 0);
	CHECK(renderer->get_resource_state().hlod_instance_draw_records > 0);
	const uint64_t refused_before = refused_by(renderer, key);
	const uint64_t views_before = renderer->get_resource_state().hlod_refused_views;
	const double shifted[3] = { 1024.0, 0.0, 0.0 };
	gs_world_frame::PreciseCoord origin;
	if (!gs_world_frame::PreciseCoord::from_doubles(shifted, origin)) { FAIL("origin not representable"); return; }
	if (!director->set_world_origin(origin)) { FAIL("the director refused the origin"); return; }
	constexpr int FRAMES = 3;
	{
		ScopedRefusalWarnings warnings(key);
		for (int frame = 0; frame < FRAMES; ++frame) {
			scene.tree->process(0.0);
			if (!target.clear_to_black()) { FAIL("the present target could not be cleared"); return; }
			renderer->render_scene_instance(&view.render);
			end_frame(renderer);
			const auto &state = renderer->get_resource_state();
			const String what = vformat("shifted frame %d", frame);
			CHECK_MESSAGE(renderer->get_visible_splat_count() == 0, what);
			CHECK_MESSAGE(!renderer->has_rendered_content(), what);
			CHECK_MESSAGE(target.count_lit_pixels() == 0, what, ": the refused view drew splats (lit pixels ", target.count_lit_pixels(), ")");
			CHECK_MESSAGE(state.hlod_reason == key, what, ": reason ", state.hlod_reason);
			CHECK_MESSAGE(state.hlod_last_refusal_reason == key, what);
			CHECK_MESSAGE(!state.hlod_frame_active, what);
			CHECK_MESSAGE(state.hlod_world_draw_records == 0, what);
			CHECK_MESSAGE(state.hlod_instance_draw_records == 0, what);
			CHECK_MESSAGE(refused_by(renderer, key) == refused_before + uint64_t(frame + 1), what);
		}
		CHECK(renderer->get_resource_state().hlod_refused_views == views_before + FRAMES);
		CHECK_MESSAGE(warnings.count == 1, "one warning per world and key, got ", warnings.count);
	}
	// The world keeps its route : back at the origin it draws again.
	CHECK(renderer->get_resource_state().hlod_snapshot.is_valid());
	director->set_world_origin(gs_world_frame::PreciseCoord());
	const String recovered = pump_until_active(scene.tree, renderer, view);
	CHECK_MESSAGE(recovered.is_empty(), "after the origin returned: ", recovered);
}

// #1313 (GS-COMBINED-1 A1-A3): the per-source counters a main view publishes in the render stats come from the draw list
// the route uploaded. They follow the scene: the world's 5 splats and the object's 4 while both are in view, 0 object splats
// and no "objects" sort source once the object leaves the frustum, the refusal key and both producers dropped on a refused
// view. The splat composite count sees a second composite into the same viewport in the same server frame.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: the render stats count the splats each producer drew, from the uploaded list") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton() || !RenderingServer::get_singleton() || !RSG::rasterizer) {
		FAIL("WorldSceneTree GPU harness with a RenderingServer required");
		return;
	}
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(true, true);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (!director || renderer.is_null()) { FAIL("director and the world's renderer required"); return; }
	struct OriginRestore {
		GaussianSplatSceneDirector *director;
		~OriginRestore() { director->set_world_origin(gs_world_frame::PreciseCoord()); }
	} origin_restore{ director };
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const int64_t object_key = int64_t(scene.object->get_instance_id());
	// One main view; p_end_frame ends it as a real frame. The composite count is keyed by the compositor frame, which moves only
	// at RendererCompositor::begin_frame: the fixture asserts that it advanced by exactly one.
	auto render_frame = [&](bool p_end_frame = true) {
		scene.tree->process(0.0);
		renderer->render_scene_instance(&view.render);
		const Dictionary stats = renderer->get_render_stats();
		if (p_end_frame) { end_frame(renderer); }
		return stats;
	};
	auto object_splats = [&](const Dictionary &p_stats) -> int64_t {
		const Variant by_instance = p_stats.get("object_drawn_splats_by_instance", Variant());
		if (by_instance.get_type() != Variant::DICTIONARY) { return -1; }
		const Dictionary entries = by_instance;
		return entries.has(object_key) ? int64_t(entries[object_key]) : int64_t(-1);
	};
	for (int frame = 0; frame < 3; ++frame) {
		const Dictionary stats = render_frame();
		const String what = vformat("world + object frame %d", frame);
		CHECK_MESSAGE(String(stats.get("route_skip_reason", "<absent>")) == "none", what, ": ", stats.get("route_skip_reason", "<absent>"));
		CHECK_MESSAGE(int64_t(stats.get("world_drawn_splats", -1)) == 5, what, ": world ", stats.get("world_drawn_splats", -1));
		CHECK_MESSAGE(object_splats(stats) == 4, what, ": object ", object_splats(stats));
		const Array sources = stats.get("sort_input_sources", Array());
		CHECK_MESSAGE((sources.size() == 2 && sources.has("world") && sources.has("objects")), what, ": sources ", sources);
		CHECK_MESSAGE(int64_t(stats.get("dropped_sources", -1)) == 0, what);
		CHECK_MESSAGE(int64_t(stats.get("splat_composite_passes_frame", -1)) == 1, what, ": composites ",
				stats.get("splat_composite_passes_frame", -1));
		CHECK_MESSAGE(int64_t(stats.get("ledger_bytes", -1)) > 0, what);
		CHECK_MESSAGE(int64_t(stats.get("device_allocated_bytes", -1)) > 0, what);
		CHECK_MESSAGE(int64_t(stats.get("ledger_budget_bytes", -1)) > 0, what);
		// lights_dropped is published only when the light storage was read (fail closed: unmeasured is absent, never 0).
		// This harness has no RD light storage, so the count must be absent here; where it exists, nothing is dropped.
		const bool lights_measured = RendererRD::LightStorage::get_singleton() != nullptr;
		CHECK_MESSAGE(stats.has("lights_dropped") == lights_measured, what, ": lights_dropped published without a measurement");
		if (lights_measured) { CHECK(int64_t(stats.get("lights_dropped", -1)) == 0); }
	}
	{
		// A second main view of the same viewport in the same compositor frame composites a second time; the next frame counts
		// from zero again.
		const Dictionary first = render_frame(false);
		CHECK(int64_t(first.get("splat_composite_passes_frame", -1)) == 1);
		const Dictionary second = render_frame();
		CHECK_MESSAGE(int64_t(second.get("splat_composite_passes_frame", -1)) == 2, "two composites in one compositor frame: ",
				second.get("splat_composite_passes_frame", -1));
		const Dictionary next = render_frame();
		CHECK_MESSAGE(int64_t(next.get("splat_composite_passes_frame", -1)) == 1, "composites of the frame after: ",
				next.get("splat_composite_passes_frame", -1));
	}
	// The object leaves the frustum (behind the camera): it draws nothing and is no sort source; the world is unchanged.
	scene.object->set_position(Vector3(0.25f, 0.0f, 4.0f));
	bool left = false;
	Dictionary out_of_view;
	for (int frame = 0; frame < 30 && !left; ++frame) {
		out_of_view = render_frame();
		left = object_splats(out_of_view) == 0;
	}
	CHECK_MESSAGE(left, "the object behind the camera still reports ", object_splats(out_of_view), " drawn splats");
	CHECK(int64_t(out_of_view.get("world_drawn_splats", -1)) == 5);
	const Array world_only = out_of_view.get("sort_input_sources", Array());
	CHECK_MESSAGE((world_only.size() == 1 && world_only.has("world")), "sources ", world_only);
	CHECK(String(out_of_view.get("route_skip_reason", "<absent>")) == "none");
	CHECK_MESSAGE(int64_t(out_of_view.get("dropped_sources", -1)) == 0, "an object outside the view is not dropped");
	// A refused view: the key, no world splat, and both producers dropped.
	scene.object->set_position(Vector3(0.25f, 0.0f, -4.0f));
	const double shifted[3] = { 1024.0, 0.0, 0.0 };
	gs_world_frame::PreciseCoord origin;
	if (!gs_world_frame::PreciseCoord::from_doubles(shifted, origin)) { FAIL("origin not representable"); return; }
	if (!director->set_world_origin(origin)) { FAIL("the director refused the origin"); return; }
	const Dictionary refused = render_frame();
	CHECK_MESSAGE(String(refused.get("route_skip_reason", "<absent>")) == "hlod_world_origin_shifted", "reason ",
			refused.get("route_skip_reason", "<absent>"));
	CHECK(int64_t(refused.get("world_drawn_splats", -1)) == 0);
	CHECK_MESSAGE(object_splats(refused) == 0, "object ", object_splats(refused));
	CHECK_MESSAGE(int64_t(refused.get("dropped_sources", -1)) == 2, "dropped ", refused.get("dropped_sources", -1));
	CHECK(Array(refused.get("sort_input_sources", Array())).is_empty());
}

// #1313: a list the route admitted and uploaded but the tile stage did not draw. The stats must not keep the counts the
// upload left: nothing drawn, both producers dropped, the refusal as the reason, no composite. The second half holds the world
// idle: its objects draw without an active frame, so hlod_mark_tile_stage_refused does not apply and only the end of the view
// (settle_hlod_view_sources) can see the loss.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: a view the tile stage refuses reports its producers as dropped, never as drawn") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(true, true);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const Ref<TileRenderer> tile = renderer->get_tile_renderer();
	if (tile.is_null()) { FAIL("no tile renderer"); return; }
	const auto &state = renderer->get_resource_state();
	const int64_t object_key = int64_t(scene.object->get_instance_id());
	float x = 0.25f;
	auto render_frame = [&](bool p_fail_raster) {
		scene.object->set_position(Vector3(x += 0.001f, 0.0f, -4.0f)); // A new image each frame: no cached render is reused.
		scene.tree->process(0.0);
		if (p_fail_raster) { tile->_test_fail_next_raster_dispatch(); }
		renderer->render_scene_instance(&view.render);
		CHECK_MESSAGE(!tile->_test_raster_failure_pending(), "premise: the frame never reached the raster dispatch");
		const Dictionary stats = renderer->get_render_stats();
		end_frame(renderer);
		return stats;
	};
	auto check = [&](const Dictionary &p_stats, const String &p_what, const String &p_reason, int p_world, int p_object, int p_dropped,
						 int p_composites) {
		const String reason = p_stats.get("route_skip_reason", "<absent>");
		CHECK_MESSAGE(reason == p_reason, p_what, ": reason ", reason);
		CHECK_MESSAGE(int64_t(p_stats.get("world_drawn_splats", -1)) == p_world, p_what, ": world ", p_stats.get("world_drawn_splats", -1));
		const Dictionary objects = p_stats.get("object_drawn_splats_by_instance", Dictionary());
		CHECK_MESSAGE(int64_t(objects.get(object_key, -1)) == p_object, p_what, ": objects ", objects);
		CHECK_MESSAGE(int64_t(p_stats.get("dropped_sources", -1)) == p_dropped, p_what, ": dropped ", p_stats.get("dropped_sources", -1));
		CHECK_MESSAGE(int64_t(p_stats.get("splat_composite_passes_frame", -1)) == p_composites, p_what, ": composites ",
				p_stats.get("splat_composite_passes_frame", -1));
		const Array sources = p_stats.get("sort_input_sources", Array());
		CHECK_MESSAGE(sources.has("world") == (p_world > 0), p_what, ": sources ", sources);
		CHECK_MESSAGE(sources.has("objects") == (p_object > 0), p_what, ": sources ", sources);
	};
	const String tile_refusal = "hlod_tile_stage_refused:tile_render_failed";
	check(render_frame(false), "drawn", "none", 5, 4, 0, 1);
	const uint64_t refused_frames = state.hlod_tile_stage_refused_frames;
	check(render_frame(true), "tile refusal", tile_refusal, 0, 0, 2, 0);
	CHECK(state.hlod_tile_stage_refused_frames == refused_frames + 1);
	check(render_frame(false), "drawn again", "none", 5, 4, 0, 1);

	renderer->test_set_hlod_hold_world_idle(true);
	const Dictionary idle = render_frame(false);
	const Dictionary idle_refused = render_frame(true);
	renderer->test_set_hlod_hold_world_idle(false);
	check(idle, "idle world", "hlod_test_world_held_idle", 0, 4, 1, 1);
	check(idle_refused, "idle world, tile refusal", "hlod_test_world_held_idle", 0, 0, 2, 0);
}

// #1313 (GS-COMBINED-1 B1): the values behind the budget keys. A real 1 MiB buffer the route does not own raises
// device_allocated_bytes by exactly its size and leaves the ledger sum alone; the ledger sum is the sum of its categories and
// the budget is the GS share of this device's heap. One drop signal in the tile renderer's statistics buffer, read back by
// the route's own poll, is exactly one truncated main view.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: the budget stats follow the device allocation and count a dropped frame once") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(true, true);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	auto render_frame = [&]() {
		scene.tree->process(0.0);
		renderer->render_scene_instance(&view.render);
		const Dictionary stats = renderer->get_render_stats();
		end_frame(renderer);
		return stats;
	};
	auto number = [](const Dictionary &p_stats, const char *p_key) { return int64_t(p_stats.get(p_key, -1)); };
	Dictionary before;
	for (int frame = 0; frame < 8; ++frame) { before = render_frame(); } // The warm-up's retired buffers leave the device.
	const Dictionary settled = render_frame();
	const int64_t device_bytes = number(settled, "device_allocated_bytes");
	const int64_t ledger_bytes = number(settled, "ledger_bytes");
	CHECK_MESSAGE(device_bytes == number(before, "device_allocated_bytes"), "premise: the device allocation is steady");
	const Dictionary ledger = settled.get("device_vram_ledger", Dictionary());
	const Array live = Dictionary(ledger.get("live", Dictionary())).values();
	int64_t live_sum = 0;
	for (int i = 0; i < live.size(); ++i) { live_sum += int64_t(live[i]); }
	CHECK_MESSAGE((ledger_bytes > 0 && ledger_bytes == live_sum), "ledger ", ledger_bytes, ", categories ", live_sum);
	// GS-COMBINED-1 B1: no route byte is missing from the sum. Each category is what its owner holds on the device, so the
	// sorter's internal buffers and the compositor scratch are in it.
	const Dictionary categories = ledger.get("live", Dictionary());
	const Dictionary owned = settled.get("hlod_route_live_bytes_by_source", Dictionary());
	CHECK_MESSAGE((number(owned, "sort") > 0 && number(categories, "sort") == number(owned, "sort")), "sort category ", number(categories, "sort"),
			", owned ", number(owned, "sort"));
	CHECK_MESSAGE((number(owned, "tile_buffers") > 0 && number(categories, "overlap") == number(owned, "tile_buffers")), "overlap category ",
			number(categories, "overlap"), ", owned ", number(owned, "tile_buffers"));
	CHECK_MESSAGE((number(owned, "compositor") > 0 && number(categories, "target_textures") == number(owned, "target_textures") + number(owned, "compositor")),
			"texture category ", number(categories, "target_textures"), ", owned ", number(owned, "target_textures"), " + ", number(owned, "compositor"));
	CHECK_MESSAGE(ledger_bytes >= number(settled, "hlod_route_live_bytes"), "ledger ", ledger_bytes, " below the route's own ",
			number(settled, "hlod_route_live_bytes"));
	const int64_t share = int64_t(DeviceVramLedger::gs_limit_for_device(rd->get_device_memory_budget(),
			GaussianSplatHlodRuntimeData::UNKNOWN_HEAP_GS_BYTE_LIMIT));
	CHECK_MESSAGE(number(settled, "ledger_budget_bytes") == share, "budget ", number(settled, "ledger_budget_bytes"), ", share ", share);

	constexpr uint32_t foreign_bytes = 1u << 20;
	const RID foreign = rd->storage_buffer_create(foreign_bytes);
	if (!foreign.is_valid()) { FAIL("the foreign buffer could not be created"); return; }
	const Dictionary beside = render_frame();
	rd->free(foreign);
	CHECK_MESSAGE(number(beside, "device_allocated_bytes") == device_bytes + int64_t(foreign_bytes), "device ", device_bytes, " -> ",
			number(beside, "device_allocated_bytes"));
	CHECK_MESSAGE(number(beside, "ledger_bytes") == ledger_bytes, "ledger ", ledger_bytes, " -> ", number(beside, "ledger_bytes"));

	const Ref<TileRenderer> tile = renderer->get_tile_renderer();
	if (tile.is_null() || !tile->_test_debug_stats().overflow_statistics_buffer.is_valid()) { FAIL("no overflow statistics buffer"); return; }
	const int64_t clean = number(render_frame(), "silent_truncation_frames");
	CHECK_MESSAGE(clean == 0, "premise: truncated frames before the drop (-1: no readback yet): ", clean);
	const uint32_t drop = GaussianSplatting::OVERFLOW_DROP_SIGNAL_BINNING;
	rd->buffer_update(tile->_test_debug_stats().overflow_statistics_buffer,
			uint32_t(offsetof(TileRenderer::OverflowStatsSnapshot, overflow_drop_signal)), sizeof(drop), &drop);
	int64_t truncated = clean;
	for (int frame = 0; frame < 30 && truncated == clean; ++frame) { truncated = number(render_frame(), "silent_truncation_frames"); }
	CHECK_MESSAGE(truncated == 1, "truncated frames after one drop signal: ", truncated);
	for (int frame = 0; frame < 5; ++frame) { truncated = number(render_frame(), "silent_truncation_frames"); }
	CHECK_MESSAGE(truncated == 1, "the one drop was counted again: ", truncated);
}

// #530: a view refreshes the GPU metrics twice (after the raster stage, then in finalize_frame_metrics) and publishes the
// second result. The synchronous readbacks of a frame split its own markers over several captured sets, so no rendered frame
// of this harness is complete by itself (its resolve sees the last segment only). The case therefore writes one complete set
// of markers, for the passes the frame really dispatched, through the device's real timestamp pool.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: a complete GPU frame time survives both metrics refreshes of a view and no later frame") {
	using namespace GaussianSplatting::GpuPassTiming;
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(true, true);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	scene.tree->process(0.0);
	renderer->render_scene_instance(&view.render);

	const uint64_t serial = current_frame_serial();
	const uint32_t dispatched = frame_dispatch_record(rd, serial).dispatched_pass_mask;
	if ((dispatched & HLOD_REQUIRED_PASSES_MASK) != HLOD_REQUIRED_PASSES_MASK) { FAIL("premise: no full HLOD frame, mask ", dispatched); return; }
	constexpr uint32_t work_bytes = 16u << 20; // Work between the markers, so that every duration is above 0.
	const RID work = rd->storage_buffer_create(work_bytes);
	if (!work.is_valid()) { FAIL("the work buffer could not be created"); return; }
	auto mark = [&](const char *p_suffix) {
		for (uint32_t pass = 0; pass < PIPELINE_PASS_COUNT; ++pass) {
			if ((dispatched >> pass) & 1u) { rd->capture_timestamp(String(label_prefix(Pass(pass))) + String::num_uint64(serial) + p_suffix); }
		}
	};
	mark("_Begin");
	rd->buffer_clear(work, 0, work_bytes);
	mark("_End");
	rd->free(work);

	auto refresh_after_raster = [&]() { renderer->update_gpu_pass_metrics_from_tile_renderer(); };
	auto published = [&]() { renderer->test_finalize_frame_metrics(); return renderer->get_render_stats(); };
	bool captured = false;
	for (int frame = 0; frame < 8 && !captured; ++frame) { // The device reads a frame's markers back when its slot comes round.
		end_frame(renderer);
		for (uint32_t i = 0; i < rd->get_captured_timestamps_count() && !captured; ++i) {
			captured = rd->get_captured_timestamp_name(i) == String(label_prefix(PASS_RASTER)) + String::num_uint64(serial) + "_End";
		}
	}
	if (!captured) { FAIL("premise: the device never returned the markers"); return; }
	refresh_after_raster();
	const Dictionary stats = published();
	CHECK_MESSAGE(bool(stats.get("gpu_frame_valid", false)), "the second refresh of the view lost the complete sample: ", stats.get("gpu_pass_timing", Variant()));
	CHECK(int64_t(stats.get("gpu_timing_frame_serial", -1)) == int64_t(serial));
	const double frame_ms = double(stats.get("gpu_frame_ms", 0.0));
	CHECK(frame_ms > 0.0);

	end_frame(renderer);
	refresh_after_raster();
	const Dictionary later = published();
	CHECK_MESSAGE(!bool(later.get("gpu_frame_valid", true)), "the sample of serial ", serial, " was valid again in the next frame");
	CHECK_MESSAGE(double(later.get("gpu_frame_ms", 0.0)) == frame_ms, "the last total stays readable, marked invalid");
}

// Moved here from #1610/#1616: render_instanced admits only the one identity transform the product passes
// (gaussian_splat_renderer.cpp, _try_render_resident_frame). Any other instance domain (a moved transform, or more than
// one) is refused (render_instancing_orchestrator.cpp): counted, and the idle bundle is bound, so no world splat is drawn.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: a non-identity or repeated instance transform refuses the view and draws no world splat") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	const String key = "unsupported_instance_transform_domain";
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(true, false);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const Transform3D view_transform = view.scene.cam_transform.affine_inverse();
	const Projection projection = view.scene.cam_projection;
	struct Domain {
		const char *name;
		LocalVector<Transform3D> transforms;
	};
	Domain moved{ "one moved transform", {} };
	moved.transforms.push_back(Transform3D(Basis(), Vector3(0.5f, 0.0f, 0.0f)));
	Domain repeated{ "two identity transforms", {} };
	repeated.transforms.push_back(Transform3D());
	repeated.transforms.push_back(Transform3D());
	for (Domain *domain : { &moved, &repeated }) {
		const String name = domain->name;
		const String failure = pump_until_active(scene.tree, renderer, view);
		if (!failure.is_empty()) { FAIL(name, ": ", failure); return; }
		if (!renderer->get_resource_state().has_hlod_prepared_bundle()) { FAIL(name, ": no prepared bundle"); return; }
		const uint64_t refused_before = refused_by(renderer, key);
		if (!target.clear_to_black()) { FAIL("the present target could not be cleared"); return; }
		renderer->render_instanced(&view.render, view_transform, projection,
				projection, domain->transforms);
		end_frame(renderer);
		const auto &state = renderer->get_resource_state();
		CHECK_MESSAGE(state.hlod_reason == key, name, ": reason ", state.hlod_reason);
		CHECK_MESSAGE(state.hlod_last_refusal_reason == key, name);
		CHECK_MESSAGE(!state.hlod_frame_active, name);
		// One refused main view per instance the call was handed.
		CHECK_MESSAGE(refused_by(renderer, key) == refused_before + domain->transforms.size(), name);
		CHECK_MESSAGE(!renderer->has_rendered_content(), name);
		CHECK_MESSAGE(target.count_lit_pixels() == 0, name, ": the refused view drew splats (lit pixels ", target.count_lit_pixels(), ")");
		CHECK_MESSAGE(renderer->get_visible_splat_count() == 0, name);
		// The world keeps its route: the refusal is the view's.
		CHECK_MESSAGE(state.hlod_snapshot.is_valid(), name);
	}
}

// PR-11a-3b-2 (N4): every injected publication refusal on a route-owned frame (a world with a node next to it) brakes
// loudly: the concrete key stays in hlod_reason, the brake counts the frame and names its cause, path (b) is never entered,
// and the world draws nothing. The node is drawn through an objects-only bundle without the world, except where the same
// failure refuses that bundle too (failure 4 fails every bundle's second buffer): then the frame is empty. Afterwards the
// route recovers with the world.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: a refused publication brakes loudly, holds or draws the objects, and never enters path (b)") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(true, true);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	if (scene.object->get_renderer() != renderer) { FAIL("premise: the node and the world share one renderer"); return; }
	View view(target);
	auto &state = renderer->get_resource_state();
	struct ClearFailure {
		Ref<GaussianSplatRenderer> renderer;
		~ClearFailure() { renderer->test_set_hlod_publication_failure(0); }
	} clear_failure{ renderer };
	const PathBMark before = PathBMark::of(renderer);
	auto world_active = [&]() {
		return state.hlod_frame_active && state.hlod_reason == String("active") && !state.hlod_objects_only && state.hlod_world_draw_records > 0;
	};
	const auto warm = TestGaussianSplatting::gs_pump_until([&]() {
		scene.tree->process(0.0);
		renderer->render_scene_instance(&view.render);
		end_frame(renderer);
		return world_active();
	});
	if (!warm.ready()) { FAIL("the world route never became active: ", state.hlod_reason, " ", warm.describe()); return; }
	struct Mode {
		int failure;
		const char *reason;
		const char *cause;
		bool objects_drawn;
	};
	const Mode modes[] = {
		{ 1, "hlod_sort_allocation_failed", "sort_allocation_failed", true },
		{ 2, "resource_ledger_warmup_or_unavailable", "resource_ledger_unavailable", true },
		{ 3, "hlod_candidate_memory_limit", "candidate_memory_limit", true },
		{ 4, "hlod_candidate_allocation_failed", "candidate_allocation_failed", false },
		// A readiness change that persists: the same-frame rebuild sees it again.
		{ 5, "hlod_candidate_readiness_or_memory_failed", "same_frame_rebuild_failed", true },
		// #1669 item 3: the snapshot class and the row/pack class, the remaining fall-throughs of a route-owned frame.
		{ 6, "hlod_snapshot_no_longer_current", "snapshot_no_longer_current", true },
		{ 7, "hlod_world_row_unavailable", "rows_unavailable", true },
		// #1670 review: the pack refusal and the rows_refusal() refusal of the world's rows.
		{ 8, "hlod_instance_asset_unavailable", "rows_unavailable", true },
		{ 9, "hlod_bundle_row_asset_not_packed", "rows_unavailable", true },
	};
	for (const Mode &mode : modes) {
		const String what = vformat("failure %d (%s)", mode.failure, mode.reason);
		const uint64_t brakes = state.hlod_emergency_brake_frames;
		renderer->test_set_hlod_publication_failure(mode.failure);
		renderer->release_hlod_resources(); // The failures sit in the candidate build: force one.
		scene.tree->process(0.0);
		if (!target.clear_to_black()) { FAIL("the present target could not be cleared"); return; }
		renderer->render_scene_instance(&view.render);
		end_frame(renderer);
		const int64_t lit = target.count_lit_pixels();
		const int64_t hits = renderer->test_get_hlod_publication_failure_hits();
		CHECK_MESSAGE(hits > 0, what, ": the failure seam was not reached");
		CHECK_MESSAGE(state.hlod_emergency_brake_frames == brakes + 1, what, ": brake frames ", state.hlod_emergency_brake_frames - brakes);
		CHECK_MESSAGE(state.hlod_emergency_brake_reason == String("hlod_emergency_brake:") + mode.cause, what, ": ", state.hlod_emergency_brake_reason);
		CHECK_MESSAGE(state.resident_direct_entries == before.entries, what, ": path (b) was entered (last cause ", state.resident_direct_last_reason, ")");
		CHECK_MESSAGE(state.resident_atlas_pack_count == before.packs, what, ": path (b) packed");
		CHECK_MESSAGE(state.hlod_world_draw_records == 0u, what, ": the refused world drew ", state.hlod_world_draw_records, " records");
		if (mode.objects_drawn) {
			CHECK_MESSAGE(state.hlod_emergency_brake_action == String("objects_only"), what, ": action ", state.hlod_emergency_brake_action);
			CHECK_MESSAGE(state.hlod_objects_only, what, ": no objects-only bundle");
			CHECK_MESSAGE(state.hlod_frame_active, what, ": the objects-only view was not admitted (", state.hlod_reason, ")");
			CHECK_MESSAGE(state.hlod_instance_draw_records > 0u, what);
			CHECK_MESSAGE(lit > 0, what, ": the node was not drawn (lit pixels ", lit, ")");
		} else {
			CHECK_MESSAGE(state.hlod_emergency_brake_action == String("empty"), what, ": action ", state.hlod_emergency_brake_action);
			CHECK_MESSAGE(state.hlod_reason == String(mode.reason), what, ": reason ", state.hlod_reason);
			CHECK_MESSAGE(!state.hlod_frame_active, what);
			CHECK_MESSAGE(!renderer->is_instance_contract_ready(), what, ": a contract is still bound");
			CHECK_MESSAGE(lit == 0, what, ": an empty frame drew ", lit, " lit pixels");
		}
		renderer->test_set_hlod_publication_failure(0);
		const auto recovered = TestGaussianSplatting::gs_pump_until([&]() {
			scene.tree->process(0.0);
			renderer->render_scene_instance(&view.render);
			end_frame(renderer);
			return world_active();
		});
		CHECK_MESSAGE(recovered.ready(), what, ": the world route did not recover (", state.hlod_reason, ") ", recovered.describe());
		CHECK_MESSAGE(state.resident_direct_entries == before.entries, what, ": path (b) was entered during the recovery");
	}
	// #1670 review M1: a brake that persists over several frames builds the objects-only bundle once and reuses it while the
	// world candidate keeps failing (failure 3, candidate memory): no rebuild per frame. The world bundle replaces it on recovery.
	{
		const String what = "persisting brake (failure 3)";
		renderer->test_set_hlod_publication_failure(3);
		renderer->release_hlod_resources(); // The failure sits in the candidate build: force one.
		for (int frame = 0; frame < 3; ++frame) {
			const String frame_what = vformat("%s, frame %d", what, frame);
			const uint64_t brakes = state.hlod_emergency_brake_frames;
			const uint64_t builds = state.hlod_bundle_builds;
			scene.tree->process(0.0);
			if (!target.clear_to_black()) { FAIL("the present target could not be cleared"); return; }
			renderer->render_scene_instance(&view.render);
			end_frame(renderer);
			const int64_t lit = target.count_lit_pixels();
			CHECK_MESSAGE(state.hlod_emergency_brake_frames == brakes + 1, frame_what, ": brake frames ", state.hlod_emergency_brake_frames - brakes);
			CHECK_MESSAGE(state.hlod_emergency_brake_action == String("objects_only"), frame_what, ": action ", state.hlod_emergency_brake_action);
			CHECK_MESSAGE(state.hlod_objects_only, frame_what, ": no objects-only bundle");
			CHECK_MESSAGE(state.hlod_world_draw_records == 0u, frame_what, ": the refused world drew ", state.hlod_world_draw_records, " records");
			CHECK_MESSAGE(lit > 0, frame_what, ": the node was not drawn (lit pixels ", lit, ")");
			CHECK_MESSAGE(state.resident_direct_entries == before.entries, frame_what, ": path (b) was entered");
			if (frame == 0) {
				CHECK_MESSAGE(state.hlod_bundle_builds == builds + 1, frame_what, ": bundle builds ", state.hlod_bundle_builds - builds);
			} else {
				CHECK_MESSAGE(state.hlod_bundle_builds == builds, frame_what, ": the objects-only bundle was rebuilt (",
						state.hlod_bundle_builds - builds, " builds) instead of reused");
			}
		}
		renderer->test_set_hlod_publication_failure(0);
		const auto recovered = TestGaussianSplatting::gs_pump_until([&]() {
			scene.tree->process(0.0);
			renderer->render_scene_instance(&view.render);
			end_frame(renderer);
			return world_active();
		});
		CHECK_MESSAGE(recovered.ready(), what, ": the world route did not recover (", state.hlod_reason, ") ", recovered.describe());
		CHECK_MESSAGE(!state.hlod_objects_only, what, ": the objects-only bundle outlived the world's");
		CHECK_MESSAGE(state.resident_direct_entries == before.entries, what, ": path (b) was entered during the recovery");
	}
	// Owner decision 8: a bundle whose contract went stale and whose rebuild failed in the same frame is never bound. The
	// prepared bundle is not released first: the brake sees it, must not hold it, and (failure 4 refuses every bundle) leaves
	// the frame empty. PR-11a-3c2: the stale source is the quantization layout (the contract check's quantization branch);
	// it was a max_splats change, which no longer rebuilds anything inside the route's splat reserve, and set_max_splats(1)
	// is refused below the world's coarsest cut (5 splats).
	{
		const String what = "stale bundle (quantization change, failure 4)";
		if (!state.has_hlod_prepared_bundle()) { FAIL("premise: a prepared bundle exists before the quantization change"); return; }
		const uint64_t brakes = state.hlod_emergency_brake_frames;
		const bool quantized_before = g_quantization_config.per_chunk_quantization;
		renderer->test_set_hlod_publication_failure(4);
		g_quantization_config.per_chunk_quantization = !quantized_before;
		scene.tree->process(0.0);
		if (!target.clear_to_black()) { FAIL("the present target could not be cleared"); return; }
		renderer->render_scene_instance(&view.render);
		end_frame(renderer);
		const int64_t lit = target.count_lit_pixels();
		renderer->test_set_hlod_publication_failure(0);
		g_quantization_config.per_chunk_quantization = quantized_before;
		CHECK_MESSAGE(state.hlod_emergency_brake_frames == brakes + 1, what, ": brake frames ", state.hlod_emergency_brake_frames - brakes,
				" (", state.hlod_reason, ")");
		CHECK_MESSAGE(state.hlod_emergency_brake_action == String("empty"), what, ": action ", state.hlod_emergency_brake_action,
				" (a stale bundle was held)");
		CHECK_MESSAGE(!state.hlod_frame_active, what);
		CHECK_MESSAGE(!renderer->is_instance_contract_ready(), what, ": a contract is still bound");
		CHECK_MESSAGE(lit == 0, what, ": the refused frame drew ", lit, " lit pixels");
		CHECK_MESSAGE(state.resident_direct_entries == before.entries, what, ": path (b) was entered");
		const auto recovered = TestGaussianSplatting::gs_pump_until([&]() {
			scene.tree->process(0.0);
			renderer->render_scene_instance(&view.render);
			end_frame(renderer);
			return world_active();
		});
		CHECK_MESSAGE(recovered.ready(), what, ": the world route did not recover (", state.hlod_reason, ") ", recovered.describe());
	}
	// Owner decision 8 at the brake itself: the publication keeps a current prepared bundle (no rebuild) and its sort refuses
	// (failure 1); just before the brake decides, the grading defaults change (test_hlod_before_emergency_brake), so the
	// prepared bundle reaches the brake stale. The brake must not hold it and must not even ask publish_hlod_bundle() to bind
	// it (that function would release it: hlod_test_stale_bundle_bind_refusals, its second guard).
	{
		const String what = "bundle stale at the brake (grading change, failure 1)";
		if (!state.has_hlod_prepared_bundle() || !renderer->is_hlod_prepared_contract_current()) {
			FAIL("premise: a current prepared bundle before the frame");
			return;
		}
		const uint64_t brakes = state.hlod_emergency_brake_frames;
		const uint64_t stale_binds = state.hlod_test_stale_bundle_bind_refusals;
		bool hook_ran = false;
		renderer->test_hlod_before_emergency_brake = [&]() {
			state.instance_grading_defaults_generation.fetch_add(1, std::memory_order_relaxed);
			hook_ran = true;
		};
		state.hlod_test_brake_saw_stale_bundle = false;
		renderer->test_set_hlod_publication_failure(1);
		scene.tree->process(0.0);
		if (!target.clear_to_black()) { FAIL("the present target could not be cleared"); return; }
		renderer->render_scene_instance(&view.render);
		end_frame(renderer);
		const int64_t lit = target.count_lit_pixels();
		renderer->test_set_hlod_publication_failure(0);
		renderer->test_hlod_before_emergency_brake = nullptr;
		CHECK_MESSAGE(hook_ran, what, ": the brake was not reached (", state.hlod_reason, ")");
		CHECK_MESSAGE(state.hlod_test_brake_saw_stale_bundle, what, ": premise: the brake did not see a stale prepared bundle");
		CHECK_MESSAGE(state.hlod_emergency_brake_frames == brakes + 1, what, ": brake frames ", state.hlod_emergency_brake_frames - brakes);
		CHECK_MESSAGE(state.hlod_emergency_brake_reason == String("hlod_emergency_brake:sort_allocation_failed"), what, ": ",
				state.hlod_emergency_brake_reason);
		CHECK_MESSAGE(state.hlod_emergency_brake_action != String("held"), what, ": the stale bundle was held");
		CHECK_MESSAGE(state.hlod_test_stale_bundle_bind_refusals == stale_binds, what,
				": the brake asked publish_hlod_bundle() to bind the stale bundle");
		CHECK_MESSAGE(state.hlod_world_draw_records == 0u, what, ": the stale world drew ", state.hlod_world_draw_records, " records");
		if (state.hlod_emergency_brake_action == String("objects_only")) {
			CHECK_MESSAGE(state.hlod_objects_only, what);
		} else {
			CHECK_MESSAGE(state.hlod_emergency_brake_action == String("empty"), what, ": action ", state.hlod_emergency_brake_action);
			CHECK_MESSAGE(!renderer->is_instance_contract_ready(), what, ": a contract is still bound");
			CHECK_MESSAGE(lit == 0, what, ": the refused frame drew ", lit, " lit pixels");
		}
		CHECK_MESSAGE(state.resident_direct_entries == before.entries, what, ": path (b) was entered");
		const auto recovered = TestGaussianSplatting::gs_pump_until([&]() {
			scene.tree->process(0.0);
			renderer->render_scene_instance(&view.render);
			end_frame(renderer);
			return world_active();
		});
		CHECK_MESSAGE(recovered.ready(), what, ": the world route did not recover (", state.hlod_reason, ") ", recovered.describe());
	}
}

// PR-11a-3b-2 (N4c), owner decision 7: the forcing control of the path (b) gate. test_force_path_b_once() sends one
// route-owned frame the route refused (an injected memory refusal on a world without objects: the brake leaves it empty)
// to path (b) anyway. The counter moves, the entry names its cause, and the route harness's predicate (the one every
// migrated case asserts through check_no_path_b()) turns false. No red case is committed for it.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] a forced path (b) entry is counted and fails the route harness predicate") {
	Projection projection;
	projection.set_perspective(70.0f, 1.0f, 0.1f, 100.0f);
	TestGaussianSplatting::GsTestRouteRender route(TestGaussianSplatting::GsRouteCase::C2B_WORLD, wall_data(), VIEW_SIZE, Transform3D(), projection,
			"forced path (b)");
	if (!route.is_valid()) { FAIL(route.get_failure()); return; }
	route.use_real_frames();
	if (!route.warm_up()) { FAIL(route.get_failure()); return; }
	const Ref<GaussianSplatRenderer> renderer = route.get_renderer();
	auto &state = renderer->get_resource_state();
	CHECK(route.no_path_b_holds());
	const uint64_t entries = state.resident_direct_entries;
	struct ClearFailure {
		Ref<GaussianSplatRenderer> renderer;
		~ClearFailure() { renderer->test_set_hlod_publication_failure(0); }
	} clear_failure{ renderer };
	renderer->test_set_hlod_publication_failure(3);
	renderer->release_hlod_resources();
	renderer->test_force_path_b_once();
	route.render_frame();
	renderer->test_set_hlod_publication_failure(0);
	CHECK_MESSAGE(state.resident_direct_entries == entries + 1, "the forced frame did not enter path (b): ", state.resident_direct_entries - entries);
	CHECK(state.resident_direct_last_reason == String("hlod_candidate_memory_limit"));
	CHECK(route.path_b_entries_since_start() == 1u);
	CHECK_FALSE(route.no_path_b_holds());
	// The force is one frame only: the route recovers and path (b) is not entered again.
	const auto recovered = TestGaussianSplatting::gs_pump_until([&]() {
		route.render_frame();
		return route.route_drew();
	});
	CHECK_MESSAGE(recovered.ready(), "the route did not recover after the forced frame (", state.hlod_reason, ") ", recovered.describe());
	CHECK(route.path_b_entries_since_start() == 1u);
}

// PR-11a-3b-2 (N5), Package F1 F-2: a frame the edited world's route cannot serve draws the scene's other instances through
// an objects-only bundle without the world (before, path (b) packed them). The committed edit here cannot be laid over the
// world's capture (hlod_edit_rebase_refused), so the route refuses the world on every frame until the edit is dropped.
TEST_CASE("[GaussianSplatting][HLOD][Edit][World][SceneTree][RequiresGPU] present target: a frame the edited route cannot serve draws the other instances through the objects-only bundle") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(true, true);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	auto &state = renderer->get_resource_state();
	const PathBMark before = PathBMark::of(renderer);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	if (state.hlod_snapshot.is_null() || state.hlod_objects_only) { FAIL("premise: the world route draws the world"); return; }
	// A committed edit of this world (same owner and world keys, same capture revision) that does not lay over the capture.
	Ref<GaussianSplatHlodRuntimeData> edit;
	edit.instantiate();
	edit->edit_revision = 1;
	edit->source_world = state.hlod_snapshot->source_world;
	edit->source_revision = state.hlod_snapshot->source_revision;
	struct DropEdit {
		GaussianSplatRenderer *renderer;
		~DropEdit() { renderer->get_resource_state().hlod_committed_edit.unref(); }
	} drop_edit{ renderer.ptr() };
	state.hlod_committed_edit = edit;
	state.hlod_edit_owner_key = state.hlod_owner_key;
	state.hlod_edit_world_key = state.hlod_world_key;
	if (!renderer->hlod_edit_committed_here()) { FAIL("premise: the edit is not committed for this world"); return; }
	// #1670 review M1: the objects-only bundle is built on the first edited frame and reused afterwards (no rebuild per frame).
	for (int frame = 0; frame < 3; ++frame) {
		const String what = vformat("edited frame %d", frame);
		const uint64_t builds = state.hlod_bundle_builds;
		const uint64_t blanks = state.hlod_edit_blank_frames;
		const uint64_t objects_frames = state.hlod_edit_objects_only_frames;
		scene.tree->process(0.0);
		if (!target.clear_to_black()) { FAIL("the present target could not be cleared"); return; }
		renderer->render_scene_instance(&view.render);
		end_frame(renderer);
		const int64_t lit = target.count_lit_pixels();
		CHECK_MESSAGE(state.hlod_edit_blank_frames == blanks + 1, what, ": blank frames ", state.hlod_edit_blank_frames - blanks);
		CHECK_MESSAGE(state.hlod_edit_objects_only_frames == objects_frames + 1, what, ": objects-only frames ",
				state.hlod_edit_objects_only_frames - objects_frames, " (reason ", state.hlod_reason, ")");
		CHECK_MESSAGE(state.hlod_objects_only, what, ": no objects-only bundle");
		CHECK_MESSAGE(state.hlod_instance_draw_records > 0u, what);
		CHECK_MESSAGE(state.hlod_world_draw_records == 0u, what, ": the unedited world drew ", state.hlod_world_draw_records, " records");
		CHECK_MESSAGE(lit > 0, what, ": the other instance was not drawn (lit pixels ", lit, ")");
		CHECK_MESSAGE(state.resident_direct_entries == before.entries, what, ": path (b) was entered (last cause ", state.resident_direct_last_reason, ")");
		CHECK_MESSAGE(state.resident_atlas_pack_count == before.packs, what, ": path (b) packed");
		if (frame == 0) {
			CHECK_MESSAGE(state.hlod_bundle_builds > builds, what, ": the objects-only bundle was not built");
		} else {
			CHECK_MESSAGE(state.hlod_bundle_builds == builds, what, ": the objects-only bundle was rebuilt (",
					state.hlod_bundle_builds - builds, " builds) instead of reused");
		}
	}
}

// PR-11a-3b-2 (owner decision 9, the counter-probe): a valid target, then a frame without one, then the target again. The
// middle frame is refused with hlod_view_no_render_target and reports no old image as its success (nothing bound, sorted or
// rendered, nothing drawn into the target); the third frame draws again, freshly (the target was cleared before it).
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: a frame without a render target draws nothing and passes off no old image, and the next target frame draws afresh") {
	Projection projection;
	projection.set_perspective(70.0f, 1.0f, 0.1f, 100.0f);
	TestGaussianSplatting::GsTestRouteRender route(TestGaussianSplatting::GsRouteCase::C2B_WORLD, wall_data(), VIEW_SIZE, Transform3D(), projection,
			"target, no target, target");
	if (!route.is_valid()) { FAIL(route.get_failure()); return; }
	route.use_real_frames();
	if (!route.warm_up()) { FAIL(route.get_failure()); return; }
	const Ref<GaussianSplatRenderer> renderer = route.get_renderer();
	const auto &state = renderer->get_resource_state();
	const TestGaussianSplatting::GsTestPresentTarget &target = route.get_target();
	// 1. A valid target: drawn.
	if (!target.clear_to_black()) { FAIL("the present target could not be cleared"); return; }
	route.render_frame();
	CHECK(route.route_drew());
	CHECK(target.count_lit_pixels() > 0);
	// 2. No render target.
	const uint64_t refused = state.hlod_view_no_render_target_frames;
	const uint64_t frame_before = renderer->get_frame_state().frame_counter;
	if (!target.clear_to_black()) { FAIL("the present target could not be cleared"); return; }
	RenderDataRD none;
	none.scene_data = route.get_scene_data();
	none.render_buffers = Ref<RenderSceneBuffersRD>();
	renderer->render_scene_instance(&none);
	end_frame(renderer);
	CHECK(state.hlod_reason == String("hlod_view_no_render_target"));
	CHECK(state.hlod_view_no_render_target_frames == refused + 1);
	CHECK_FALSE(state.hlod_frame_active);
	CHECK_FALSE(renderer->is_instance_contract_ready());
	CHECK_FALSE(renderer->get_instance_pipeline_buffers().hlod_relative);
	CHECK_FALSE(renderer->has_rendered_content());
	CHECK(renderer->get_sorting_state().sorted_splat_count == 0);
	CHECK(target.count_lit_pixels() == 0);
	// 3. The target again: a fresh frame of the route.
	if (!target.clear_to_black()) { FAIL("the present target could not be cleared"); return; }
	route.render_frame();
	CHECK(renderer->get_frame_state().frame_counter > frame_before);
	CHECK_MESSAGE((state.hlod_frame_active && state.hlod_reason == String("active")), "reason ", state.hlod_reason);
	CHECK(renderer->get_instance_pipeline_buffers().hlod_relative);
	CHECK(renderer->get_sorting_state().sorted_splat_count == 5);
	CHECK(target.count_lit_pixels() > 0);
	route.check_no_path_b();
}

// PR-11a-3c1: the lit pixels of the presented target inside rows [p_first_row, p_end_row) (RGBA8, read back from the device);
// -1 when the target cannot be read. The world (wall_data(), y = 0.125 at 4 m) and a spawned object 1.5 m below it land in
// disjoint row bands of the 64 x 64 view, so each band is an oracle of its own producer, independent of the route's counters.
static int64_t lit_pixels_in_rows(const TestGaussianSplatting::GsTestPresentTarget &p_target, int p_first_row, int p_end_row) {
	const Vector<uint8_t> bytes = p_target.read_pixels();
	if (bytes.is_empty()) { return -1; }
	const Size2i size = p_target.get_size();
	int64_t lit = 0;
	for (int y = MAX(0, p_first_row); y < MIN(size.y, p_end_row); ++y) {
		for (int x = 0; x < size.x; ++x) {
			const int64_t i = (int64_t(y) * size.x + x) * 4;
			if (bytes[i + 0] != 0 || bytes[i + 1] != 0 || bytes[i + 2] != 0) { ++lit; }
		}
	}
	return lit;
}

// The rows with lit pixels, as "row:count" pairs (failure diagnostics only).
static String lit_row_list(const TestGaussianSplatting::GsTestPresentTarget &p_target) {
	String rows;
	for (int y = 0; y < p_target.get_size().y; ++y) {
		const int64_t lit = lit_pixels_in_rows(p_target, y, y + 1);
		if (lit != 0) { rows += vformat("%d:%d ", y, lit); }
	}
	return rows;
}

// The target's rows run bottom-up (row 0 is the bottom of the view), measured on an RTX 3090 with lit_row_list().
static const int WORLD_ROWS_BEGIN = 22, WORLD_ROWS_END = 48; // wall_data() at y = 0.125: rows 28..37.
static const int OBJECT_ROWS_BEGIN = 0, OBJECT_ROWS_END = 22; // an object at y = -1.5: rows 12..17.

// A paged V4 package of wall_data(): its world always streams, so a bundle rebuild starts a new streamer with an empty atlas.
static Ref<GaussianSplatWorld> paged_wall_world(const String &p_path) {
	Ref<GaussianSplatWorld> source;
	source.instantiate();
	source->set_gaussian_data(wall_data());
	if (source->bake_hlod() != OK || source->save_hlod_paged(p_path) != OK) { return Ref<GaussianSplatWorld>(); }
	Error err = ERR_BUG;
	ResourceFormatLoaderGaussianSplatWorld loader;
	Ref<GaussianSplatWorld> paged = loader.load(p_path, "", &err);
	if (err != OK || paged.is_null() || !paged->has_hlod_paged_source()) { return Ref<GaussianSplatWorld>(); }
	return paged;
}

#ifdef TOOLS_ENABLED
// N1 (plan 2.2b): what a user gets from a normal import. The world is imported with the options the importer offers for a new
// file, drawn alone, and then a splat object is added. Both must be in the image, on the HLOD route.
// The second arm is a file as importer version 7 wrote it, the third the empty world of an import that failed: no route draws
// them, alone, hidden and shown again, or next to the object, and hlod_reason says why. They are the controls that this image
// check can see a missing world.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: a world imported with default settings draws together with a splat object; an old file and a failed import are refused with their reason") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	const String stem = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_present_default_%d", int64_t(OS::get_singleton()->get_ticks_usec())));
	const String source_path = stem + "_source.gsplatworld";
	{
		Ref<GaussianSplatWorld> source;
		source.instantiate();
		source->set_gaussian_data(wall_data());
		if (ResourceSaver::save(source, source_path) != OK) { FAIL("the plain source could not be written"); return; }
	}
	enum Arm { DEFAULT, OLD_FILE, FAILED_IMPORT };
	for (const Arm arm : { DEFAULT, OLD_FILE, FAILED_IMPORT }) {
		const bool refused = arm != DEFAULT;
		const String what = arm == DEFAULT ? "default import" : arm == OLD_FILE ? "old streamable file" : "failed import";
		const String refusal = arm == OLD_FILE ? gs_hlod_auto_route::FILE_BACKED_TREE_REASON : gs_hlod_auto_route::IMPORT_FAILED_REASON;
		const String save_base = stem + vformat("_%d", int(arm));
		Ref<GaussianSplatWorld> world;
		{
			ResourceFormatLoaderGaussianSplatWorld loader;
			Error err = OK, import_err = OK;
			String import_source = source_path;
			if (refused) {
				import_source = save_base + "_source.gsplatworld";
				Ref<GaussianSplatWorld> source = loader.load_resident(source_path, &err);
				if (err == OK && arm == OLD_FILE) { err = source->bake_hlod(); }
				if (err == OK && arm == FAILED_IMPORT) {
					Dictionary too_much;
					too_much["note"] = String("x").repeat(17 << 20); // a package takes 16 MiB
					source->set_metadata(too_much);
				}
				if (err == OK) {
					err = ResourceFormatSaverGaussianSplatWorld().save_with_payload_mode(source, arm == OLD_FILE ? save_base + ".gsplatworld" : import_source,
							ResourceFormatSaverGaussianSplatWorld::SAVE_PAYLOAD_STREAMABLE_UNCOMPRESSED);
				}
			}
			if (err == OK && arm != OLD_FILE) {
				Ref<ResourceImporterGSplatWorld> importer;
				importer.instantiate();
				import_err = importer->import(ResourceUID::INVALID_ID, import_source, save_base, HashMap<StringName, Variant>(), nullptr, nullptr, nullptr);
			}
			if (import_err == OK && err == OK) { world = loader.load(save_base + ".gsplatworld", "", &err); }
			if (arm == FAILED_IMPORT) { DirAccess::remove_absolute(import_source); }
			if (import_err != OK || err != OK || world.is_null()) { FAIL(what, ": import error ", int(import_err), ", load error ", int(err)); }
		}
		if (world.is_valid()) {
			Scene scene(true, false, world);
			const Ref<GaussianSplatRenderer> renderer = scene.failure.is_empty() ? scene.renderer() : Ref<GaussianSplatRenderer>();
			if (renderer.is_null()) {
				FAIL(what, ": scene: ", scene.failure.is_empty() ? String("World3D did not obtain its shared renderer") : scene.failure);
			} else {
				View view(target);
				const auto &state = renderer->get_resource_state();
				const auto frame = [&]() {
					scene.tree->process(0.0);
					if (!target.clear_to_black()) { return false; }
					renderer->render_scene_instance(&view.render);
					return end_frame(renderer);
				};
				if (refused) {
					for (const String phase : { "alone", "hidden", "shown again" }) {
						scene.world_node->set_visible(phase != "hidden");
						for (int i = 0; i < 30; ++i) {
							CHECK(frame());
							const int64_t lit = lit_pixels_in_rows(target, WORLD_ROWS_BEGIN, WORLD_ROWS_END);
							CHECK_MESSAGE(lit == 0, what, " ", phase, ", frame ", i, ": ", lit, " lit pixels");
						}
						if (phase != "hidden") {
							const String reason = renderer->get_render_stats().get("hlod_reason", "");
							CHECK_MESSAGE(reason == refusal, what, " ", phase, ": reason ", reason);
						}
					}
				} else {
					const auto alone = TestGaussianSplatting::gs_pump_until([&]() {
						return frame() && lit_pixels_in_rows(target, WORLD_ROWS_BEGIN, WORLD_ROWS_END) > 0;
					});
					if (!alone.ready()) { FAIL(what, ": the world alone never drew (reason ", state.hlod_reason, ") ", alone.describe()); }
				}
				CHECK_MESSAGE(state.hlod_frame_active == !refused, what, " alone: HLOD route active ", state.hlod_frame_active);
				GaussianSplatNode3D *object = memnew(GaussianSplatNode3D);
				object->set_splat_asset(object_asset());
				object->set_position(Vector3(0.0f, -1.5f, -4.0f));
				scene.tree->get_root()->add_child(object);
				const auto both = TestGaussianSplatting::gs_pump_until([&]() {
					return frame() && state.hlod_frame_active && state.hlod_reason == String("active") &&
							lit_pixels_in_rows(target, OBJECT_ROWS_BEGIN, OBJECT_ROWS_END) > 0;
				});
				if (!both.ready()) { FAIL(what, ": the object never drew (reason ", state.hlod_reason, ") ", both.describe()); }
				for (int i = 0; i < 5 && both.ready(); ++i) {
					CHECK(frame());
					const int64_t world_lit = lit_pixels_in_rows(target, WORLD_ROWS_BEGIN, WORLD_ROWS_END);
					CHECK_MESSAGE(lit_pixels_in_rows(target, OBJECT_ROWS_BEGIN, OBJECT_ROWS_END) > 0, what, ", frame ", i, ": the object is not drawn");
					CHECK_MESSAGE((state.hlod_frame_active && renderer->get_instance_pipeline_buffers().hlod_relative), what, ", frame ", i, ": not the HLOD route");
					CHECK_MESSAGE(state.hlod_instance_draw_records > 0, what, ", frame ", i);
					const int64_t world_splats = int64_t(renderer->get_render_stats().get("world_drawn_splats", -1));
					if (refused) {
						CHECK_MESSAGE(world_lit == 0, what, ", frame ", i, ": the control lost its meaning, the world draws ", world_lit, " pixels");
						CHECK_MESSAGE(state.hlod_objects_only, what, ", frame ", i);
						CHECK_MESSAGE(world_splats == 0, what, ", frame ", i, ": ", world_splats, " world splats");
					} else {
						CHECK_MESSAGE(world_lit > 0, what, ", frame ", i, ": the world is not drawn next to the object");
						CHECK_MESSAGE(!state.hlod_objects_only, what, ", frame ", i);
						CHECK_MESSAGE(state.hlod_world_draw_records > 0, what, ", frame ", i);
						CHECK_MESSAGE(world_splats == 5, what, ", frame ", i, ": ", world_splats, " world splats");
					}
				}
				scene.tree->get_root()->remove_child(object);
				memdelete(object);
				scene.tree->process(0.0);
			}
		}
		world.unref();
		DirAccess::remove_absolute(save_base + ".gsplatworld");
	}
	DirAccess::remove_absolute(source_path);
}
#endif // TOOLS_ENABLED

// N-c1-1 (PR-11a-3c1, plan section 2.1): an object spawned into a streamed world whose instance tail cannot take it rebuilds
// the whole bundle (FULL_REBUILD). The candidate is built next to the old bundle and becomes drawable before the old one is
// released, so the world draws in EVERY frame of the spawn: lit pixels in the world's rows and world draw records > 0. Before
// c1 the old bundle was released first and the new streamer started with an empty atlas: the world vanished for the frames
// its root took to load (red-team P-B2), with the objects drawing alone.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: an object spawned into a streamed world rebuilds the bundle next to the old one and the world draws in every frame") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_present_spawn_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
	Ref<GaussianSplatWorld> paged = paged_wall_world(path);
	if (paged.is_null()) {
		FAIL("the V4 package could not be written or loaded as a paged world");
		DirAccess::remove_absolute(path);
		return;
	}
	{
		Scene scene(true, false, paged);
		const Ref<GaussianSplatRenderer> renderer = scene.failure.is_empty() ? scene.renderer() : Ref<GaussianSplatRenderer>();
		if (!scene.failure.is_empty() || renderer.is_null()) {
			FAIL("scene: ", scene.failure.is_empty() ? String("World3D did not obtain its shared renderer") : scene.failure);
		} else {
			View view(target);
			const String failure = pump_until_active(scene.tree, renderer, view);
			const auto &state = renderer->get_resource_state();
			if (!failure.is_empty()) {
				FAIL(failure);
			} else if (!state.hlod_streaming) {
				FAIL("forcing premise: the paged world does not stream");
			} else {
				// Control frame: the world's rows are lit, the object's rows are not (no object yet).
				scene.tree->process(0.0);
				if (!target.clear_to_black()) { FAIL("the present target could not be cleared"); }
				renderer->render_scene_instance(&view.render);
				end_frame(renderer);
				const int64_t world_before = lit_pixels_in_rows(target, WORLD_ROWS_BEGIN, WORLD_ROWS_END);
				const int64_t object_before = lit_pixels_in_rows(target, OBJECT_ROWS_BEGIN, OBJECT_ROWS_END);
				CHECK_MESSAGE(world_before > 0, "control: the world's rows are not lit before the spawn (", world_before, ")");
				CHECK_MESSAGE(object_before == 0, "control: the object's rows are lit before the spawn (", object_before, ")");
				const uint64_t builds = state.hlod_bundle_builds;
				const uint64_t absent_before = state.hlod_world_absent_frames;
				GaussianSplatNode3D *object = memnew(GaussianSplatNode3D);
				object->set_splat_asset(object_asset());
				object->set_position(Vector3(0.0f, -1.5f, -4.0f));
				scene.tree->get_root()->add_child(object);
				int frames = 0, worldless = 0, first_worldless = -1;
				int64_t first_worldless_lit = 0;
				uint64_t first_worldless_records = 0;
				String first_worldless_reason;
				const auto spawned = TestGaussianSplatting::gs_pump_until([&]() {
					scene.tree->process(0.0);
					if (!target.clear_to_black()) { return false; }
					renderer->render_scene_instance(&view.render);
					end_frame(renderer);
					const int64_t world_lit = lit_pixels_in_rows(target, WORLD_ROWS_BEGIN, WORLD_ROWS_END);
					if (world_lit <= 0 || state.hlod_world_draw_records == 0) {
						if (first_worldless < 0) {
							first_worldless = frames;
							first_worldless_lit = world_lit;
							first_worldless_records = state.hlod_world_draw_records;
							first_worldless_reason = state.hlod_reason;
						}
						++worldless;
					}
					++frames;
					return state.hlod_bundle_builds > builds && state.hlod_frame_active && state.hlod_reason == String("active") &&
							lit_pixels_in_rows(target, OBJECT_ROWS_BEGIN, OBJECT_ROWS_END) > 0;
				});
				if (!spawned.ready()) {
					FAIL("the spawned object never drew next to the world after a bundle rebuild (reason ", state.hlod_reason, ", builds +",
							state.hlod_bundle_builds - builds, ", instance draw records ", state.hlod_instance_draw_records, ", world draw records ",
							state.hlod_world_draw_records, ", admission refusals ", state.hlod_object_admission_refusals, ", object rows lit ",
							lit_pixels_in_rows(target, OBJECT_ROWS_BEGIN, OBJECT_ROWS_END), ", all rows lit ", lit_pixels_in_rows(target, 0, VIEW_SIZE.y),
							", primes ", state.hlod_candidate_root_primes, "/", state.hlod_candidate_root_prime_failures, ", lit rows ", lit_row_list(target), ") ",
							spawned.describe());
				}
				CHECK_MESSAGE(state.hlod_last_rebuild_reason.begins_with("resources_changed:asset_set_not_streamed"),
						"forcing premise: the spawn rebuilt for ", state.hlod_last_rebuild_reason);
				CHECK_MESSAGE(worldless == 0, worldless, " of ", frames, " spawn frames drew no world; the first was frame ", first_worldless,
						" (world-row lit pixels ", first_worldless_lit, ", world draw records ", first_worldless_records, ", reason ",
						first_worldless_reason, ")");
				// The route's own count agrees with the pixels (render stat hlod_world_absent_frames).
				CHECK_MESSAGE(state.hlod_world_absent_frames == absent_before, "hlod_world_absent_frames rose by ",
						state.hlod_world_absent_frames - absent_before, " during the spawn");
				CHECK_MESSAGE(state.hlod_candidate_root_primes > 0, "the streamed candidate's root was never primed");
				scene.tree->get_root()->remove_child(object);
				memdelete(object);
				scene.tree->process(0.0);
			}
		}
	}
	paged.unref();
	DirAccess::remove_absolute(path);
}

// The pixels of a colour channel in the band of the object above the wall.
static int colour_above_wall(const TestGaussianSplatting::GsTestPresentTarget &p_target, int p_channel) {
	const Vector<uint8_t> pixels = p_target.read_pixels();
	int found = 0;
	for (int i = WORLD_ROWS_END * VIEW_SIZE.x * 4; i + 3 < pixels.size(); i += 4) {
		const int own = pixels[i + p_channel];
		found += int(own > 20 && own > 2 * pixels[i + (p_channel + 1) % 3] && own > 2 * pixels[i + (p_channel + 2) % 3]);
	}
	return found;
}

// #2048: an object that hides, returns, changes its shadow or leaves packs nothing: same atlas, no build, right in the next frame.
// What was edited, loaded again or made anew in the meantime is packed, and its old splats are never seen.
// Mutations: never keep the region (red: builds and atlas); compare the asset ID alone (red: the old colour shows); leave the
// change to the view (red: no shadow in that frame).
static void check_atlas_kept(const Ref<GaussianSplatWorld> &p_world, bool p_streamed, bool p_detail) {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	ProjectSettings *ps = ProjectSettings::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ps) { FAIL("SceneDirector SceneTree GPU harness required"); return; }
	DetailSetting detail;
	ps->set_setting(detail.key, p_detail);
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(p_world.is_valid(), true, p_world);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("no shared renderer"); return; }
	scene.object->set_position(Vector3(0, -1.5f, -4));
	scene.object->set_cast_shadow(true);
	static const Vector3 RED(2, -2, -2), GREEN(-2, 2, -2), BLUE(-2, -2, 2);
	const Ref<GaussianSplatAsset> asset = object_asset(4, RED);
	GaussianSplatNode3D *other = memnew(GaussianSplatNode3D);
	other->set_splat_asset(asset);
	other->set_position(Vector3(0, 1.75f, -4));
	other->set_cast_shadow(false);
	scene.tree->get_root()->add_child(other);
	View view(target);
	const auto &state = renderer->get_resource_state();
	const auto draw = [&]() {
		scene.tree->process(0.0);
		if (!target.clear_to_black()) { return false; }
		renderer->render_scene_instance(&view.render);
		return end_frame(renderer) && state.hlod_frame_active && lit_pixels_in_rows(target, OBJECT_ROWS_BEGIN, OBJECT_ROWS_END) > 0 &&
				(!p_world.is_valid() || lit_pixels_in_rows(target, WORLD_ROWS_BEGIN, WORLD_ROWS_END) > 0);
	};
	const auto shows = [&](int p_channel, const String &p_what) {
		int wrong = 0;
		const auto reached = TestGaussianSplatting::gs_pump_until([&]() {
			const bool drawn = draw();
			for (int c = 0; c < 3; ++c) { wrong += int(c != p_channel && colour_above_wall(target, c) > 0); }
			return drawn && colour_above_wall(target, p_channel) > 0 && state.hlod_route_ledger.retiring_bytes() == 0 && !state.hlod_pending_candidate.active;
		});
		CHECK_MESSAGE(reached.ready(), p_what, ": reason ", state.hlod_reason, " ", reached.describe());
		CHECK_MESSAGE(wrong == 0, p_what, ": old splats in ", wrong, " frames");
	};
	shows(0, "first");
	CHECK(state.hlod_streaming == p_streamed);
	CHECK(state.hlod_objects_only != p_world.is_valid());

	const uint64_t builds = state.hlod_bundle_builds;
	const RID atlas = state.hlod_relative.buffers.atlas_gaussian_buffer;
	bool light_first = false;
	const auto kept = [&](const String &p_what, bool p_drawn, int p_casts) {
		const uint64_t keeps = state.hlod_instance_region_keeps;
		if (light_first) {
			// The shadow passes of a frame come before its view. They cast the objects of now and the world of the last view.
			scene.tree->process(0.0);
			const gs_shadow_caster::Refusal refusal = renderer->refresh_hlod_shadow_rows();
			CHECK_MESSAGE(refusal == gs_shadow_caster::Refusal::NONE, p_what, ": no shadow, ", String(gs_shadow_caster::refusal_reason(refusal)));
			CHECK_MESSAGE(renderer->prepare_hlod_light_view_casters(), p_what);
			CHECK_MESSAGE(state.hlod_shadow_light_view.casters.size() == 1u + uint32_t(p_casts), p_what, ": casters ", state.hlod_shadow_light_view.casters.size());
			CHECK_MESSAGE((state.hlod_shadow_light_view.world_records > 0) == p_world.is_valid(), p_what);
			CHECK_MESSAGE(state.hlod_instance_region_keeps == keeps + 1, p_what, ": in the shadow pass");
		}
		CHECK_MESSAGE(draw(), p_what, ": a gap, reason ", state.hlod_reason);
		CHECK_MESSAGE((colour_above_wall(target, 0) > 0) == p_drawn, p_what);
		CHECK_MESSAGE(state.hlod_instance_region_keeps == keeps + 1, p_what);
		CHECK_MESSAGE(state.hlod_bundle_builds == builds, p_what, ": built for ", state.hlod_last_rebuild_reason);
		CHECK_MESSAGE(state.hlod_relative.buffers.atlas_gaussian_buffer == atlas, p_what);
		CHECK_MESSAGE(state.hlod_instance_region.unused_assets == uint32_t(!p_drawn), p_what);
		const auto &casts = state.hlod_shadow_caster_record.row_casts;
		CHECK_MESSAGE(casts.size() == (p_drawn ? 3u : 2u), p_what, ": rows ", casts.size());
		if (p_drawn && casts.size() == 3) { CHECK_MESSAGE(int(casts[2]) == p_casts, p_what); }
		CHECK_MESSAGE(draw(), p_what, ": the frame after it, reason ", state.hlod_reason);
		CHECK_MESSAGE(state.hlod_instance_region_keeps == keeps + 1, p_what, ": again without a change");
	};
	for (int round = 0; round < 4; ++round) {
		light_first = round % 2 == 1;
		other->set_visible(false);
		kept("hidden", false, 0);
		other->set_visible(true);
		kept("shown", true, 0);
		other->set_cast_shadow(true);
		kept("shadow on", true, 1);
		other->set_cast_shadow(false);
		kept("shadow off", true, 0);
	}

	light_first = false;
	// Edited while hidden: the same asset, other splats.
	other->set_visible(false);
	kept("hidden before the edit", false, 0);
	CHECK(asset->copy_from(object_asset(4, GREEN)) == OK);
	other->set_visible(true);
	shows(1, "edited while hidden");
	// Gone, and a new object with another asset in its place.
	scene.tree->get_root()->remove_child(other);
	memdelete(other);
	CHECK_MESSAGE(draw(), "removed: a gap, reason ", state.hlod_reason);
	CHECK(colour_above_wall(target, 1) == 0);
	other = memnew(GaussianSplatNode3D);
	other->set_splat_asset(object_asset(4, BLUE));
	other->set_position(Vector3(0, 1.75f, -4));
	scene.tree->get_root()->add_child(other);
	shows(2, "made anew");
	scene.tree->get_root()->remove_child(other);
	memdelete(other);
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree][RequiresGPU] present target: an object without a world hides, returns and changes its shadow without packing (#2048)") {
	check_atlas_kept(Ref<GaussianSplatWorld>(), false, false);
	check_atlas_kept(Ref<GaussianSplatWorld>(), false, true);
}

TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: an object beside a world hides, returns and changes its shadow without packing (#2048)") {
	Ref<GaussianSplatWorld> resident;
	resident.instantiate();
	resident->set_gaussian_data(wall_data());
	check_atlas_kept(resident, false, false);
	check_atlas_kept(resident, false, true);
	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_present_keep_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
	Ref<GaussianSplatWorld> paged = paged_wall_world(path);
	if (paged.is_null()) {
		FAIL("the V4 package could not be written or loaded as a paged world");
	} else {
		check_atlas_kept(paged, true, false);
		check_atlas_kept(paged, true, true);
	}
	paged.unref();
	DirAccess::remove_absolute(path);
}

// #2048: an object whose splats the atlas lacks costs its own splats alone. It draws in the next frame, the shadows of that frame
// are there, and the atlas is the one that a whole packing gives.
// Mutations: no EXTENDS in hlod_region_reuse() (red: a build); copy no old splats (red: the first object is gone); leave the tables
// of the old atlas as they are (red: old colours); shadows as before, by keep_hlod_instance_region() (red: no shadow).
static void check_object_added(const Ref<GaussianSplatWorld> &p_world, bool p_quantized) {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("SceneDirector SceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	g_quantization_config.per_chunk_quantization = p_quantized;
	ScopedSortDevice manager_device(rd);
	Scene scene(p_world.is_valid(), true, p_world);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("no shared renderer"); return; }
	scene.object->set_position(Vector3(0, -1.5f, -4));
	scene.object->set_cast_shadow(true);
	View view(target);
	const auto &state = renderer->get_resource_state();
	const auto draw = [&]() {
		scene.tree->process(0.0);
		if (!target.clear_to_black()) { return false; }
		renderer->render_scene_instance(&view.render);
		return end_frame(renderer) && state.hlod_frame_active && lit_pixels_in_rows(target, OBJECT_ROWS_BEGIN, OBJECT_ROWS_END) > 0 &&
				(!p_world.is_valid() || lit_pixels_in_rows(target, WORLD_ROWS_BEGIN, WORLD_ROWS_END) > 0);
	};
	const auto settle = [&]() {
		const auto settled = TestGaussianSplatting::gs_pump_until([&]() { return draw() && state.hlod_route_ledger.retiring_bytes() == 0; });
		CHECK_MESSAGE(settled.ready(), "reason ", state.hlod_reason, " ", settled.describe());
	};
	settle();
	CHECK_FALSE(state.hlod_streaming);
	constexpr uint32_t MANY = 3000;
	static const Vector3 COLOURS[] = { Vector3(2, -2, -2), Vector3(-2, 2, -2), Vector3(-2, -2, 2) };
	const auto add = [&](int p_colour) {
		GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
		node->set_splat_asset(object_asset(MANY, COLOURS[p_colour]));
		node->set_position(Vector3(p_colour == 2 ? 1.0f : -1.0f, 1.5f, -4));
		node->set_cast_shadow(true);
		scene.tree->get_root()->add_child(node);
		return node;
	};
	const uint64_t builds = state.hlod_bundle_builds;
	const auto next = [&](const String &p_what, uint32_t p_rows, uint64_t p_records, bool p_same_atlas, int p_colours) {
		const uint64_t extensions = state.hlod_instance_region_extensions;
		const RID atlas = state.hlod_relative.buffers.atlas_gaussian_buffer;
		scene.tree->process(0.0);
		// The shadow passes of a frame come before its view.
		const gs_shadow_caster::Refusal refusal = renderer->refresh_hlod_shadow_rows();
		CHECK_MESSAGE(refusal == gs_shadow_caster::Refusal::NONE, p_what, ": no shadow, ", String(gs_shadow_caster::refusal_reason(refusal)));
		CHECK_MESSAGE(renderer->prepare_hlod_light_view_casters(), p_what);
		CHECK_MESSAGE(state.hlod_shadow_light_view.casters.size() == p_rows, p_what, ": casters ", state.hlod_shadow_light_view.casters.size());
		CHECK_MESSAGE(draw(), p_what, ": a gap, reason ", state.hlod_reason);
		for (int c = 0; c < 3; ++c) { CHECK_MESSAGE((colour_above_wall(target, c) > 0) == bool(p_colours & (1 << c)), p_what, ": colour ", c); }
		CHECK_MESSAGE(state.hlod_instance_region_extensions == extensions + 1, p_what);
		CHECK_MESSAGE(state.hlod_bundle_builds == builds, p_what, ": built for ", state.hlod_last_rebuild_reason);
		CHECK_MESSAGE((state.hlod_relative.buffers.atlas_gaussian_buffer == atlas) == p_same_atlas, p_what, ": atlas");
		CHECK_MESSAGE(state.hlod_instance_region.records == p_records, p_what, ": records ", state.hlod_instance_region.records);
		CHECK_MESSAGE(state.hlod_instance_region.unused_records == 0, p_what, ": unused ", state.hlod_instance_region.unused_records);
		CHECK_MESSAGE(draw(), p_what, ": the frame after it, reason ", state.hlod_reason);
		CHECK_MESSAGE(state.hlod_instance_region_extensions == extensions + 1, p_what, ": again without a change");
	};
	GaussianSplatNode3D *first = add(1);
	next("first", 2, 4 + MANY, false, 2);
	GaussianSplatNode3D *second = add(2);
	next("second", 3, 4 + 2 * MANY, false, 6);
	// One goes, and another comes into its place.
	scene.tree->get_root()->remove_child(first);
	memdelete(first);
	first = add(0);
	next("in its place", 3, 4 + 2 * MANY, true, 5);
	// Edited while it is drawn: the same asset, other splats.
	CHECK(first->get_splat_asset()->copy_from(object_asset(MANY, COLOURS[1])) == OK);
	scene.tree->process(0.0);
	next("edited", 3, 4 + 2 * MANY, true, 6);
	settle();

	// The same picture, memory and shadow data as from a whole packing.
	const auto casters = [&]() {
		HashMap<uint64_t, Vector<uint64_t>> out;
		for (const auto &asset : state.hlod_instance_region.assets) {
			for (uint32_t c = 0; c < asset.chunk_count; ++c) {
				const auto &geometry = state.hlod_relative.shadow_instance_geometry[asset.first_chunk + c];
				if (!p_quantized) { out[asset.asset_id].push_back(geometry.payload); } // A quantized splat names its table.
				out[asset.asset_id].push_back(geometry.splats);
				out[asset.asset_id].push_back(uint64_t(geometry.chunk_key) << 8 | geometry.support_kind);
				out[asset.asset_id].push_back(uint64_t(geometry.support_radius * 1e6));
			}
		}
		return out;
	};
	const Vector<uint8_t> shown = target.read_pixels();
	const auto cast = casters();
	const uint64_t bytes = state.hlod_relative.bytes;
	renderer->release_hlod_resources();
	settle();
	CHECK_MESSAGE(state.hlod_bundle_builds == builds + 1, "premise: packed whole once, builds +", state.hlod_bundle_builds - builds);
	CHECK(state.hlod_relative.bytes == bytes);
	CHECK_MESSAGE(target.read_pixels() == shown, "another picture after a whole packing");
	const auto whole = casters();
	CHECK(whole.size() == cast.size());
	for (const KeyValue<uint64_t, Vector<uint64_t>> &E : whole) { CHECK_MESSAGE((cast.has(E.key) && cast[E.key] == E.value), "asset ", E.key); }
	for (GaussianSplatNode3D *node : { first, second }) {
		scene.tree->get_root()->remove_child(node);
		memdelete(node);
	}
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree][RequiresGPU] present target: a new object without a world packs its own splats alone (#2048)") {
	check_object_added(Ref<GaussianSplatWorld>(), false);
	check_object_added(Ref<GaussianSplatWorld>(), true);
}

TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: a new object beside a whole world packs its own splats alone (#2048)") {
	Ref<GaussianSplatWorld> resident;
	resident.instantiate();
	resident->set_gaussian_data(wall_data());
	check_object_added(resident, false);
	check_object_added(resident, true);
}

// A streamed world is built anew for the object, and the objects that were there come along: none of them is packed again.
// Mutation: no held bundle for the packing of a world (red: no extension); copy none of its splats (red: the first object is gone).
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: a new object beside a streamed world packs its own splats alone (#2048)") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("SceneDirector SceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_present_added_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
	Ref<GaussianSplatWorld> paged = paged_wall_world(path);
	if (paged.is_null()) { FAIL("the V4 package could not be written or loaded as a paged world"); }
	for (int quantized = 0; paged.is_valid() && quantized < 2; ++quantized) {
		DefaultRouteSettings settings;
		g_quantization_config.per_chunk_quantization = quantized != 0;
		ScopedSortDevice manager_device(rd);
		Scene scene(true, false, paged);
		const Ref<GaussianSplatRenderer> renderer = scene.failure.is_empty() ? scene.renderer() : Ref<GaussianSplatRenderer>();
		if (renderer.is_null()) { FAIL("scene: ", scene.failure); break; }
		View view(target);
		const String failure = pump_until_active(scene.tree, renderer, view);
		const auto &state = renderer->get_resource_state();
		if (!failure.is_empty() || !state.hlod_streaming) { FAIL("premise: the paged world does not stream: ", failure); break; }
		int frames = 0, gaps = 0;
		const auto wait_for = [&](int p_colours, int p_drawn) {
			const auto done = TestGaussianSplatting::gs_pump_until([&]() {
				scene.tree->process(0.0);
				if (!target.clear_to_black()) { return false; }
				renderer->render_scene_instance(&view.render);
				end_frame(renderer);
				int lit = 0;
				for (int c = 0; c < 3; ++c) { lit |= int(colour_above_wall(target, c) > 0) << c; }
				++frames;
				gaps += int(lit_pixels_in_rows(target, WORLD_ROWS_BEGIN, WORLD_ROWS_END) == 0 || (lit & p_drawn) != p_drawn);
				return lit == p_colours && state.hlod_frame_active && state.hlod_route_ledger.retiring_bytes() == 0;
			});
			CHECK_MESSAGE(done.ready(), "colours ", p_colours, ", reason ", state.hlod_reason, " ", done.describe());
		};
		GaussianSplatNode3D *nodes[2];
		for (int i = 0; i < 2; ++i) {
			const uint64_t extensions = state.hlod_instance_region_extensions, builds = state.hlod_bundle_builds;
			nodes[i] = memnew(GaussianSplatNode3D);
			nodes[i]->set_splat_asset(object_asset(3000, i ? Vector3(-2, -2, 2) : Vector3(-2, 2, -2)));
			nodes[i]->set_position(Vector3(i ? 1.0f : -1.0f, 1.5f, -4));
			scene.tree->get_root()->add_child(nodes[i]);
			wait_for(i ? 6 : 2, i ? 2 : 0);
			CHECK_MESSAGE(state.hlod_bundle_builds > builds, "premise: the streamed world has no room for an object");
			CHECK_MESSAGE((state.hlod_instance_region_extensions > extensions) == (i == 1), "object ", i, ": extensions ", state.hlod_instance_region_extensions);
		}
		CHECK_MESSAGE(gaps == 0, gaps, " of ", frames, " frames with a gap");
		CHECK(state.hlod_instance_region.records == 6000);
		const Vector<uint8_t> shown = target.read_pixels();
		renderer->release_hlod_resources();
		wait_for(6, 0);
		CHECK_MESSAGE(target.read_pixels() == shown, "another picture after a whole packing, quantized ", quantized);
		for (GaussianSplatNode3D *node : nodes) {
			scene.tree->get_root()->remove_child(node);
			memdelete(node);
		}
	}
	paged.unref();
	DirAccess::remove_absolute(path);
}

// #2048: hidden objects must not hold memory for good. Over their share they go at once; when a view is refused memory, they go
// with the next frame. Mutations: no limit (red: the large one stays); no call in note_hlod_view_refusal (red: the small one stays).
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree][RequiresGPU] present target: hidden objects give their memory back (#2048)") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	ProjectSettings *ps = ProjectSettings::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ps) { FAIL("SceneDirector SceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	struct RouteBudget {
		ProjectSettings *ps = ProjectSettings::get_singleton();
		const char *key = "rendering/gaussian_splatting/hlod/route_vram_budget_mb";
		bool had = ps->has_setting(key);
		Variant previous = had ? ps->get_setting(key) : Variant();
		~RouteBudget() {
			if (had) { ps->set_setting(key, previous); } else { ps->clear(key); }
		}
	} route_budget;
	ps->set_setting(route_budget.key, 200); // An eighth holds about 149,000 records of 176 bytes.
	Scene scene(false, true);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("the node did not obtain its shared renderer"); return; }
	GaussianSplatNode3D *other = memnew(GaussianSplatNode3D);
	scene.tree->get_root()->add_child(other);
	View view(target);
	const auto &state = renderer->get_resource_state();
	const auto frame = [&]() {
		scene.tree->process(0.0);
		renderer->render_scene_instance(&view.render);
		return end_frame(renderer) && state.hlod_frame_active && state.hlod_route_ledger.retiring_bytes() == 0;
	};
	for (int splats : { 100000, 200000 }) {
		other->set_splat_asset(object_asset(splats));
		other->set_visible(true);
		const auto both = TestGaussianSplatting::gs_pump_until([&]() { return frame() && state.hlod_instance_region.records == uint32_t(splats) + 4; });
		if (!both.ready()) { FAIL(splats, ": reason ", state.hlod_reason, " ", both.describe()); break; }
		const uint64_t bytes = state.hlod_relative.bytes;
		other->set_visible(false);
		if (splats == 100000) {
			frame();
			CHECK(state.hlod_frame_active);
			CHECK(state.hlod_instance_region.unused_records == 100000);
			// The old row tables still retire. A refused view waits for them before anything is packed again.
			CHECK(state.hlod_route_ledger.retiring_bytes() > 0);
			renderer->note_hlod_view_refusal("hlod_view_size_memory_limit");
			CHECK_FALSE(state.hlod_unused_assets_yield_asked);
			const auto settled = TestGaussianSplatting::gs_pump_until([&]() { return frame(); });
			CHECK_MESSAGE(settled.ready(), settled.describe());
			CHECK(state.hlod_instance_region.unused_records == 100000);
			renderer->note_hlod_view_refusal("hlod_view_size_memory_limit");
			CHECK(state.hlod_unused_assets_yield_asked);
		}
		const auto alone = TestGaussianSplatting::gs_pump_until([&]() { return frame() && state.hlod_instance_region.records == 4; });
		CHECK_MESSAGE(alone.ready(), splats, ": records ", state.hlod_instance_region.records, " ", alone.describe());
		CHECK(state.hlod_instance_region.unused_assets == 0);
		CHECK(state.hlod_relative.bytes + uint64_t(splats) * 100 < bytes);
		CHECK_FALSE(state.hlod_unused_assets_yield_asked);
	}
	scene.tree->get_root()->remove_child(other);
	memdelete(other);
}

// #1719: a GaussianSplatWorld3D hidden in the tree (its own `visible`, or a hidden Node3D parent) draws and casts no splat while
// visible node instances share its renderer, and shows again without a rebuild of its bundle. Hiding only the world's render
// instance did not hide it: the shared renderer is still called for the visible object (here called directly, as Godot does
// for any visible instance of its base), and the HLOD route drew the world's cut from the snapshot alone. The oracle is the
// presented image: the world's and the object's rows are disjoint bands (lit_pixels_in_rows), so the world's band must stay
// dark while the object's stays lit. The route's own counts (world draw records, the shadow caster list the shadow passes
// draw, render stat hlod_world_hidden_frames) must agree with it.
// Red before the fix (mutation: the node never passes its visibility to the director, i.e. master): the world's band is lit.
// p_streamed (review of #1775): a paged world that streams. While it is hidden its views must register no known view with the
// streamer: the view's HLOD identity is acquired only for a world that draws, and a registration with the default identity
// was a phantom owner slot (a constant key) that charged admission, edit feasibility and the view limit.
static void check_hidden_world_case(const Ref<GaussianSplatWorld> &p_world, bool p_streamed) {
	if (p_world.is_null()) { FAIL("forcing premise: no world to submit"); return; }
	RenderingDevice *rd = RenderingDevice::get_singleton();
	SceneTree *tree = SceneTree::get_singleton();
	if (!rd || !tree || !tree->get_root() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	GaussianSplatSceneDirector *owned_director = GaussianSplatSceneDirector::get_singleton() ? nullptr : memnew(GaussianSplatSceneDirector);
	// The world sits under a Node3D "level", so hiding the level is a hidden parent.
	Node3D *level = memnew(Node3D);
	tree->get_root()->add_child(level);
	GaussianSplatWorld3D *world_node = memnew(GaussianSplatWorld3D);
	world_node->set_auto_apply_on_ready(false);
	world_node->set_world(p_world);
	world_node->set_cast_shadow(true); // Off by default: the world must cast while visible for the caster checks to mean anything.
	level->add_child(world_node);
	GaussianSplatNode3D *object = memnew(GaussianSplatNode3D);
	object->set_splat_asset(object_asset());
	object->set_position(Vector3(0.0f, -1.5f, -4.0f));
	tree->get_root()->add_child(object);
	tree->process(0.0);
	world_node->apply_world();
	struct Teardown {
		SceneTree *tree;
		Node3D *level;
		GaussianSplatNode3D *object;
		GaussianSplatSceneDirector *owned_director;
		~Teardown() {
			tree->get_root()->remove_child(object);
			memdelete(object);
			tree->get_root()->remove_child(level);
			memdelete(level); // Frees the world node with it.
			tree->process(0.0);
			if (owned_director) { memdelete(owned_director); }
		}
	} teardown{ tree, level, object, owned_director };
	const Ref<GaussianSplatRenderer> renderer = world_node->get_renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	if (object->get_renderer() != renderer) { FAIL("forcing premise: the object does not share the world's renderer"); return; }
	View view(target);
	const String failure = pump_until_active(tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const auto &state = renderer->get_resource_state();
	if (state.hlod_streaming != p_streamed) { FAIL("forcing premise: the world streams: ", state.hlod_streaming, ", expected ", p_streamed); return; }
	// The key a registration with the default (never acquired) identity is filed under.
	const uint64_t phantom_key = RenderFrameContextManager::hlod_view_key(HlodViewIdentity());
	auto phantom_registered = [&]() {
		if (!state.hlod_streamer.is_valid()) { return false; }
		for (uint32_t i = 0; i < state.hlod_streamer->registered_view_count(); ++i) {
			if (state.hlod_streamer->registered_view_key(i) == phantom_key) { return true; }
		}
		return false;
	};
	struct Light {
		int64_t world = -1;
		int64_t object = -1;
	};
	auto render = [&]() {
		tree->process(0.0);
		Light light;
		if (!target.clear_to_black()) { return light; }
		renderer->render_scene_instance(&view.render);
		light.world = lit_pixels_in_rows(target, WORLD_ROWS_BEGIN, WORLD_ROWS_END);
		light.object = lit_pixels_in_rows(target, OBJECT_ROWS_BEGIN, OBJECT_ROWS_END);
		end_frame(renderer);
		return light;
	};
	// Control: the world and the object both draw, and the world is in the shadow caster list.
	const auto both = TestGaussianSplatting::gs_pump_until([&]() {
		const Light light = render();
		return light.world > 0 && light.object > 0 && state.hlod_world_draw_records > 0;
	});
	if (!both.ready()) {
		FAIL("control: the world and the object never drew together (reason ", state.hlod_reason, ", lit rows ", lit_row_list(target), ") ",
				both.describe());
		return;
	}
	CHECK_FALSE(state.hlod_world_hidden);
	const bool visible_world_listed = state.hlod_shadow_caster_record.valid && state.hlod_shadow_caster_record.world_records > 0;
	CHECK_MESSAGE(visible_world_listed, "control: the shadow caster list holds no world record while the world is visible");
	const bool visible_world_casts = !state.hlod_shadow_caster_record.row_casts.is_empty() && state.hlod_shadow_caster_record.row_casts[0] == 1u;
	CHECK_MESSAGE(visible_world_casts,
			"control: row 0 (the world) does not cast while the world is visible");
	const uint64_t builds = state.hlod_bundle_builds;
	const uint64_t absent_before = state.hlod_world_absent_frames;
	if (p_streamed) {
		// Control: the visible streamed world's view is a known view of the streamer, under its real key.
		const bool real_view_known = state.hlod_streamer.is_valid() && state.hlod_streamer->registered_view_count() > 0;
		CHECK_MESSAGE(real_view_known, "control: the visible streamed world registered no known view");
		CHECK_FALSE_MESSAGE(phantom_registered(), "control: a known view with the default identity while the world is visible");
	}
	// Hidden for 12 frames, then shown; the frames and wall time until the world's band is lit again are reported.
	auto check_hidden_then_shown = [&](const String &p_how, Node3D *p_hidden) {
		const uint64_t hidden_before = state.hlod_world_hidden_frames;
		p_hidden->set_visible(false);
		CHECK_MESSAGE(!world_node->is_visible_in_tree(), p_how, ": forcing premise: the world is still visible in the tree");
		int frames = 0, world_lit = 0, object_dark = 0, world_records = 0, world_casts = 0, phantom_frames = 0;
		const auto hidden = TestGaussianSplatting::gs_pump_until([&]() {
			const Light light = render();
			phantom_frames += phantom_registered() ? 1 : 0;
			world_lit += light.world != 0 ? 1 : 0;
			object_dark += light.object <= 0 ? 1 : 0;
			world_records += state.hlod_world_draw_records != 0 ? 1 : 0;
			const gs_shadow_caster::FrameRecord &casters = state.hlod_shadow_caster_record;
			world_casts += (casters.world_records != 0 || casters.world_splats != 0 ||
								   (!casters.row_casts.is_empty() && casters.row_casts[0] != 0u)) ? 1 : 0;
			return ++frames >= 12;
		}, TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, 11);
		CHECK_MESSAGE(hidden.ready(), p_how, ": ", hidden.describe());
		CHECK_MESSAGE(world_lit == 0, p_how, ": the hidden world drew in ", world_lit, " of ", frames, " frames (lit rows ", lit_row_list(target), ")");
		CHECK_MESSAGE(object_dark == 0, p_how, ": the visible object did not draw in ", object_dark, " of ", frames, " frames (reason ", state.hlod_reason, ")");
		CHECK_MESSAGE(world_records == 0, p_how, ": world draw records in ", world_records, " of ", frames, " frames");
		CHECK_MESSAGE(world_casts == 0, p_how, ": the shadow caster list held the world in ", world_casts, " of ", frames, " frames");
		CHECK_MESSAGE(phantom_frames == 0, p_how, ": the streamer held a known view with the default identity in ", phantom_frames, " of ",
				frames, " hidden frames");
		CHECK_MESSAGE(state.hlod_world_hidden, p_how);
		CHECK_MESSAGE(state.hlod_world_hidden_frames - hidden_before == uint64_t(frames), p_how, ": hlod_world_hidden_frames rose by ",
				state.hlod_world_hidden_frames - hidden_before, " in ", frames, " hidden frames");
		CHECK_MESSAGE(state.hlod_reason == String("active"), p_how, ": a hidden world's view is refused (", state.hlod_reason, ")");
		p_hidden->set_visible(true);
		const uint64_t shown_at = OS::get_singleton()->get_ticks_usec();
		int back_frames = 0;
		const auto shown = TestGaussianSplatting::gs_pump_until([&]() {
			const Light light = render();
			++back_frames;
			return light.world > 0 && light.object > 0 && state.hlod_world_draw_records > 0;
		});
		const uint64_t back_usec = OS::get_singleton()->get_ticks_usec() - shown_at;
		CHECK_MESSAGE(shown.ready(), p_how, ": the world never drew again after it was shown (reason ", state.hlod_reason, ") ", shown.describe());
		MESSAGE(p_how, ": the world drew again ", back_frames, " frame(s), ", back_usec, " us after it was shown");
		CHECK_FALSE(state.hlod_world_hidden);
		CHECK_MESSAGE(state.hlod_shadow_caster_record.world_records > 0, p_how, ": the shown world is not in the shadow caster list");
		const bool shown_world_casts = !state.hlod_shadow_caster_record.row_casts.is_empty() && state.hlod_shadow_caster_record.row_casts[0] == 1u;
		CHECK_MESSAGE(shown_world_casts, p_how, ": row 0 (the shown world) does not cast again");
		CHECK_MESSAGE(state.hlod_bundle_builds == builds, p_how, ": hiding and showing the world rebuilt the bundle (",
				state.hlod_bundle_builds - builds, " builds)");
	};
	check_hidden_then_shown("own visible", world_node);
	check_hidden_then_shown("hidden parent", level);
	// A hidden world is hidden, not absent: hlod_world_absent_frames counts worlds that failed to draw.
	CHECK_MESSAGE(state.hlod_world_absent_frames == absent_before, "hlod_world_absent_frames rose by ", state.hlod_world_absent_frames - absent_before);
	// Without a visible node: the world and the object hidden, the route draws nothing at all.
	world_node->set_visible(false);
	object->set_visible(false);
	int dark_frames = 0, lit_frames = 0;
	const auto nothing = TestGaussianSplatting::gs_pump_until([&]() {
		const Light light = render();
		lit_frames += (light.world != 0 || light.object != 0) ? 1 : 0;
		return ++dark_frames >= 4;
	}, TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, 3);
	CHECK_MESSAGE(nothing.ready(), nothing.describe());
	CHECK_MESSAGE(lit_frames == 0, "with the world and the object hidden, ", lit_frames, " of ", dark_frames, " frames drew (lit rows ",
			lit_row_list(target), ")");
}

TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: a hidden world draws and casts no splat next to visible objects and shows again without a rebuild (#1719)") {
	Ref<GaussianSplatWorld> world;
	world.instantiate();
	world->set_gaussian_data(wall_data());
	check_hidden_world_case(world, false);
}

// Review of #1775: the same for a streamed (paged V4) world, which also must register no phantom known view while hidden.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: a hidden streamed world draws and casts no splat, registers no known view, and shows again without a rebuild (#1719)") {
	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_hidden_streamed_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
	{
		Ref<GaussianSplatWorld> paged = paged_wall_world(path);
		if (paged.is_null()) {
			FAIL("the V4 package could not be written or loaded as a paged world");
		} else {
			check_hidden_world_case(paged, true);
		}
	}
	DirAccess::remove_absolute(path);
}

// N-c1-2 (PR-11a-3c1, plan section 2.1; ADR section 13.1): an object whose region, sort growth and frame scratch do not fit next
// to the live bundle is refused at registration with hlod_instance_over_route_budget, and the old bundle stays current: no
// emergency brake, no rebuild, the world draws in every frame and the object in none. The admission's limit is lowered with
// test_set_hlod_object_admission_limit_override (the frame's own views keep the route's real limit). Before c1 the object grew
// the sort and the region without a check, and an over-budget object braked the frame.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: an object over the route budget is refused at registration and the world keeps drawing its old bundle") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	// A whole page of tail for the 1-page world, so the spawn takes the in-place region refresh (INSTANCE_REGION_ONLY).
	static const char *TAIL_KEY = "rendering/gaussian_splatting/hlod/object_tail_reservation_percent";
	ProjectSettings *ps = ProjectSettings::get_singleton();
	const bool had_tail = ps->has_setting(TAIL_KEY);
	const Variant prev_tail = had_tail ? ps->get_setting(TAIL_KEY) : Variant();
	ps->set_setting(TAIL_KEY, 100);
	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_present_refuse_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
	Ref<GaussianSplatWorld> paged = paged_wall_world(path);
	if (paged.is_null()) {
		FAIL("the V4 package could not be written or loaded as a paged world");
	} else {
		Scene scene(true, false, paged);
		const Ref<GaussianSplatRenderer> renderer = scene.failure.is_empty() ? scene.renderer() : Ref<GaussianSplatRenderer>();
		if (!scene.failure.is_empty() || renderer.is_null()) {
			FAIL("scene: ", scene.failure.is_empty() ? String("World3D did not obtain its shared renderer") : scene.failure);
		} else {
			View view(target);
			const String failure = pump_until_active(scene.tree, renderer, view);
			const auto &state = renderer->get_resource_state();
			if (!failure.is_empty()) {
				FAIL(failure);
			} else if (!state.hlod_streaming || state.hlod_instance_region.reserved_records == 0) {
				FAIL("forcing premise: the paged world does not stream with an object tail (reserved records ",
						uint64_t(state.hlod_instance_region.reserved_records), ")");
			} else {
				const uint64_t builds = state.hlod_bundle_builds;
				const uint64_t brakes = state.hlod_emergency_brake_frames;
				const uint64_t refusals = state.hlod_object_admission_refusals;
				const uint64_t absent_before = state.hlod_world_absent_frames;
				renderer->test_set_hlod_object_admission_limit_override(1);
				GaussianSplatNode3D *object = memnew(GaussianSplatNode3D);
				object->set_splat_asset(object_asset());
				object->set_position(Vector3(0.0f, -1.5f, -4.0f));
				scene.tree->get_root()->add_child(object);
				int frames = 0, worldless = 0, object_lit_frames = 0;
				int refused_frames = 0, dropped_frames = 0;
				const auto pump_frame = [&]() {
					scene.tree->process(0.0);
					if (!target.clear_to_black()) { return false; }
					renderer->render_scene_instance(&view.render);
					end_frame(renderer);
					if (lit_pixels_in_rows(target, WORLD_ROWS_BEGIN, WORLD_ROWS_END) <= 0 || state.hlod_world_draw_records == 0) { ++worldless; }
					if (lit_pixels_in_rows(target, OBJECT_ROWS_BEGIN, OBJECT_ROWS_END) != 0) { ++object_lit_frames; }
					++frames;
					if (state.hlod_object_admission_refusals > refusals) {
						++refused_frames;
						if (int64_t(renderer->get_render_stats().get("dropped_sources", -1)) == 1) { ++dropped_frames; }
					}
					return true;
				};
				const auto refused = TestGaussianSplatting::gs_pump_until([&]() {
					return pump_frame() && state.hlod_object_admission_refusals > refusals;
				});
				if (!refused.ready()) {
					FAIL("the over-budget object was never refused at registration (reason ", state.hlod_reason, ") ", refused.describe());
				} else {
					// Sixty frames: the refusal is retried with a backoff (review M2) and, still over the limit, refused again each
					// time; the old bundle stays the frame's.
					const auto settled = TestGaussianSplatting::gs_pump_until([&]() { return pump_frame() && frames >= 60; }, TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, 59);
					CHECK_MESSAGE(settled.ready(), "the frames after the refusal did not complete ", settled.describe());
					CHECK_MESSAGE(state.hlod_object_admission_refusals >= refusals + 3, "the refusal was retried and refused ",
							state.hlod_object_admission_refusals - refusals, " times in ", frames, " frames (expected at least 3)");
					CHECK_MESSAGE(state.hlod_last_object_admission_refusal == String("hlod_instance_over_route_budget"),
							"refusal key ", state.hlod_last_object_admission_refusal);
					CHECK_MESSAGE(state.hlod_emergency_brake_frames == brakes, "the refusal braked ", state.hlod_emergency_brake_frames - brakes, " frames");
					CHECK_MESSAGE(state.hlod_bundle_builds == builds, "the refusal rebuilt the bundle ", state.hlod_bundle_builds - builds, " times");
					CHECK_MESSAGE(state.hlod_frame_active, "the old bundle is not the frame's (reason ", state.hlod_reason, ")");
					CHECK_MESSAGE(worldless == 0, worldless, " of ", frames, " frames drew no world after the spawn");
					CHECK_MESSAGE(object_lit_frames == 0, "the refused object drew in ", object_lit_frames, " of ", frames, " frames");
					CHECK_MESSAGE(state.hlod_world_absent_frames == absent_before, "hlod_world_absent_frames rose by ",
							state.hlod_world_absent_frames - absent_before);
					// #1313: the refused object has no row, so only the scene's own list shows it: one dropped source in every
					// frame it is in view (never two), none once it left the frustum.
					CHECK_MESSAGE(dropped_frames == refused_frames, "one dropped source in ", dropped_frames, " of ", refused_frames,
							" frames, last ", renderer->get_render_stats().get("dropped_sources", -1));
					object->set_position(Vector3(0.0f, -1.5f, 40.0f)); // Behind the camera, still refused.
					CHECK(pump_frame());
					CHECK_MESSAGE(int64_t(renderer->get_render_stats().get("dropped_sources", -1)) == 0, "an object outside the view counts: ",
							renderer->get_render_stats().get("dropped_sources", -1));
					CHECK_MESSAGE(renderer->get_hlod_instance_refusal(uint64_t(object->get_instance_id())) == String("hlod_instance_over_route_budget"),
							"premise: the object behind the camera is no longer refused");
				}
				renderer->test_set_hlod_object_admission_limit_override(0);
				scene.tree->get_root()->remove_child(object);
				memdelete(object);
				scene.tree->process(0.0);
			}
		}
	}
	paged.unref();
	DirAccess::remove_absolute(path);
	if (had_tail) { ps->set_setting(TAIL_KEY, prev_tail); } else { ps->clear(TAIL_KEY); }
}

// A hot reload keeps the asset ID. If admission refuses B and compares the remaining IDs alone, A stays red.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: a same-ID reload draws new pixels in the frame that refuses a new object") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	ProjectSettings *ps = ProjectSettings::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ps) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	static const char *TAIL_KEY = "rendering/gaussian_splatting/hlod/object_tail_reservation_percent";
	const bool had_tail = ps->has_setting(TAIL_KEY);
	const Variant prev_tail = had_tail ? ps->get_setting(TAIL_KEY) : Variant();
	ps->set_setting(TAIL_KEY, 100);
	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_present_reload_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
	Ref<GaussianSplatWorld> paged = paged_wall_world(path);
	const auto run = [&]() {
		if (paged.is_null()) { FAIL("could not load the paged wall"); return; }
		Scene scene(true, false, paged);
		const Ref<GaussianSplatRenderer> renderer = scene.failure.is_empty() ? scene.renderer() : Ref<GaussianSplatRenderer>();
		if (renderer.is_null()) { FAIL("shared renderer required: ", scene.failure); return; }
		const Ref<GaussianSplatAsset> asset = object_asset(4, Vector3(2, -2, -2));
		scene.object = memnew(GaussianSplatNode3D);
		scene.object->set_splat_asset(asset);
		scene.object->set_position(Vector3(0, -1.5f, -4));
		scene.tree->get_root()->add_child(scene.object);
		View view(target);
		const auto &state = renderer->get_resource_state();
		const auto draw = [&]() {
			if (!target.clear_to_black()) { FAIL("could not clear the present target"); return false; }
			renderer->render_scene_instance(&view.render);
			return end_frame(renderer) && state.hlod_frame_active && state.hlod_world_draw_records > 0;
		};
		const auto ready = TestGaussianSplatting::gs_pump_until([&]() {
			scene.tree->process(0.0);
			return draw() && state.hlod_instance_region.records == 4 && state.hlod_route_ledger.retiring_bytes() == 0 &&
					lit_pixels_in_rows(target, OBJECT_ROWS_BEGIN, OBJECT_ROWS_END) > 0;
		});
		if (!ready.ready() || !state.hlod_streaming || state.hlod_instance_region.reserved_records < 8 || state.hlod_relative.quantized) {
			FAIL("expected a streamed wall with A and room in its raw tail for A+B: ", state.hlod_reason, " ", ready.describe());
			return;
		}
		// Three disjoint bands: A below the wall, the wall itself, B above it.
		const auto check_image = [&](bool p_green) {
			const Vector<uint8_t> pixels = target.read_pixels();
			if (pixels.is_empty()) { FAIL("present target readback failed"); return; }
			int red = 0, green = 0;
			for (int i = OBJECT_ROWS_BEGIN * VIEW_SIZE.x * 4; i < OBJECT_ROWS_END * VIEW_SIZE.x * 4; i += 4) {
				if (pixels[i] > 2 * pixels[i + 1]) { ++red; }
				if (pixels[i + 1] > 2 * pixels[i]) { ++green; }
			}
			CHECK_MESSAGE((p_green ? green > 0 && red == 0 : red > 0 && green == 0), "A: red ", red, ", green ", green);
			CHECK(lit_pixels_in_rows(target, WORLD_ROWS_BEGIN, WORLD_ROWS_END) > 0);
			CHECK(lit_pixels_in_rows(target, WORLD_ROWS_END, VIEW_SIZE.y) == 0);
		};
		check_image(false);
		const uint64_t builds = state.hlod_bundle_builds;
		const uint64_t refusals = state.hlod_object_admission_refusals;
		const uint64_t atlas = uint64_t(state.hlod_relative.buffers.atlas_gaussian_count) * sizeof(PackedGaussian);
		if (asset->copy_from(object_asset(4, Vector3(-2, 2, -2))) != OK) { FAIL("hot reload failed"); return; }
		GaussianSplatNode3D *added = memnew(GaussianSplatNode3D);
		added->set_splat_asset(object_asset());
		added->set_position(Vector3(0, 1.75f, -4));
		scene.tree->get_root()->add_child(added);
		scene.tree->process(0.0);
		uint64_t live = 0;
		if (!renderer->get_hlod_owned_byte_upper_bound(live) || state.hlod_relative.bytes <= atlas) {
			FAIL("could not price the retained atlas and replacement tables");
		} else {
			// A alone needs exactly its old tables beside the live bundle. B needs another row and scratch.
			renderer->test_set_hlod_object_admission_limit_override(int64_t(live + state.hlod_relative.bytes - atlas));
			CHECK(draw());
			CHECK(state.hlod_object_admission_refusals == refusals + 1);
			CHECK(renderer->get_hlod_instance_refusal(uint64_t(added->get_instance_id())) == String("hlod_instance_over_route_budget"));
			CHECK(renderer->get_hlod_instance_refusal(uint64_t(scene.object->get_instance_id())).is_empty());
			CHECK(state.hlod_bundle_builds == builds);
			check_image(true);
			renderer->test_set_hlod_object_admission_limit_override(0);
			// Positive control: the same B in the same view lights its band once the retry can afford it.
			const auto admitted = TestGaussianSplatting::gs_pump_until([&]() {
				scene.tree->process(0.0);
				return draw() && renderer->get_hlod_instance_refusal(uint64_t(added->get_instance_id())).is_empty() &&
						lit_pixels_in_rows(target, WORLD_ROWS_END, VIEW_SIZE.y) > 0;
			});
			CHECK_MESSAGE(admitted.ready(), "B never drew after lifting the limit: ", state.hlod_reason, " ", admitted.describe());
		}
		scene.tree->get_root()->remove_child(added);
		memdelete(added);
	};
	run();
	paged.unref();
	DirAccess::remove_absolute(path);
	if (had_tail) { ps->set_setting(TAIL_KEY, prev_tail); } else { ps->clear(TAIL_KEY); }
}

// N-c3-5, the in-place region refresh (review K-M4): the fourth pricing caller. The streamed world is re-installed under a G
// below L (test_set_hlod_route_limit_override, then apply_world, so the admission is priced at it), and an object spawned into
// its tail takes the in-place region refresh, whose object admission prices with G (hlod_test_priced_limit). Mutation: the
// refresh priced with L records L. A behavioural refusal at G is not reachable with this world: F reserves the screen-sized
// view, so a G that admits the world leaves tens of MiB beside the route's live bytes, far above one object (see the PR).
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: the in-place region refresh prices an object's admission with G") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	static const char *TAIL_KEY = "rendering/gaussian_splatting/hlod/object_tail_reservation_percent";
	ProjectSettings *ps = ProjectSettings::get_singleton();
	const bool had_tail = ps->has_setting(TAIL_KEY);
	const Variant prev_tail = had_tail ? ps->get_setting(TAIL_KEY) : Variant();
	ps->set_setting(TAIL_KEY, 100);
	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_present_refuse_g_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
	Ref<GaussianSplatWorld> paged = paged_wall_world(path);
	if (paged.is_null()) {
		FAIL("the V4 package could not be written or loaded as a paged world");
	} else {
		Scene scene(true, false, paged);
		const Ref<GaussianSplatRenderer> renderer = scene.failure.is_empty() ? scene.renderer() : Ref<GaussianSplatRenderer>();
		if (!scene.failure.is_empty() || renderer.is_null()) {
			FAIL("scene: ", scene.failure.is_empty() ? String("World3D did not obtain its shared renderer") : scene.failure);
		} else {
			View view(target);
			const String failure = pump_until_active(scene.tree, renderer, view);
			const auto &state = renderer->get_resource_state();
			if (!failure.is_empty()) {
				FAIL(failure);
			} else if (!state.hlod_streaming || state.hlod_instance_region.reserved_records == 0) {
				FAIL("forcing premise: the paged world does not stream with an object tail (reserved records ",
						uint64_t(state.hlod_instance_region.reserved_records), ")");
			} else {
				// G below L and not a MiB multiple (only the override yields it), taken over by a re-install so the admission's
				// classes are priced at it (a G change re-admits; the override alone does not).
				const uint64_t l = DeviceVramLedger::gs_limit_for_device(rd->get_device_memory_budget(), GaussianSplatHlodRuntimeData::UNKNOWN_HEAP_GS_BYTE_LIMIT);
				const uint64_t g = l - 256 * 1024 * 1024 - 4096;
				renderer->test_set_hlod_route_limit_override(int64_t(g));
				scene.world_node->apply_world();
				const String readmitted = pump_until_active(scene.tree, renderer, view);
				CHECK_MESSAGE(readmitted.is_empty(), readmitted);
				CHECK_MESSAGE(state.hlod_budget_classes.g == g, "the admission's G ", state.hlod_budget_classes.g, ", G ", g);
				const uint64_t refresh_builds = state.hlod_bundle_builds;
				GaussianSplatNode3D *object = memnew(GaussianSplatNode3D);
				object->set_splat_asset(object_asset());
				object->set_position(Vector3(0.0f, -1.5f, -4.0f));
				scene.tree->get_root()->add_child(object);
				using RS = GaussianRenderFacadeState::ResourceState;
				const auto priced = TestGaussianSplatting::gs_pump_until([&]() {
					scene.tree->process(0.0);
					renderer->render_scene_instance(&view.render);
					end_frame(renderer);
					return state.hlod_test_priced_limit[RS::HLOD_PRICING_REGION_REFRESH] != 0 && state.hlod_instance_rows >= 2;
				});
				CHECK_MESSAGE(priced.ready(), "the spawn never reached the in-place region refresh (reason ", state.hlod_reason, ") ", priced.describe());
				CHECK_MESSAGE(state.hlod_bundle_builds == refresh_builds, "the spawn rebuilt the bundle instead of refreshing its region");
				CHECK_MESSAGE(state.hlod_test_priced_limit[RS::HLOD_PRICING_REGION_REFRESH] == g, "the region refresh priced with ",
						state.hlod_test_priced_limit[RS::HLOD_PRICING_REGION_REFRESH], ", G ", g, ", L ", l);
				renderer->test_set_hlod_route_limit_override(0);
				scene.tree->get_root()->remove_child(object);
				memdelete(object);
				scene.tree->process(0.0);
			}
		}
	}
	paged.unref();
	DirAccess::remove_absolute(path);
	if (had_tail) { ps->set_setting(TAIL_KEY, prev_tail); } else { ps->clear(TAIL_KEY); }
}

// N-c1-3 (PR-11a-3c1, plan section 2.1; ADR section 13.1; review M2): the bundle a FULL_REBUILD keeps next to its candidate is
// what lets a candidate that fails for the objects it adds end in a refusal instead of a brake. The spawn into a world without
// a tail rebuilds the whole bundle; the candidate's memory check refuses once (seam 3, candidate memory). The added object is
// refused at registration with hlod_instance_over_route_budget and the kept bundle draws: no emergency brake. The refusal is
// transient: after the device's frame delay it is retried, the candidate fits, and the object appears (lit pixels in its
// rows), the world drawing in every frame throughout. Released first (before c1), the same refusal braked and drew the
// object alone, without the world; held for the whole generation (review M2), the object never appeared.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: a rebuild candidate refused once for its new object keeps the old bundle drawing and admits the object on retry") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_present_keep_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
	Ref<GaussianSplatWorld> paged = paged_wall_world(path);
	if (paged.is_null()) {
		FAIL("the V4 package could not be written or loaded as a paged world");
	} else {
		Scene scene(true, false, paged);
		const Ref<GaussianSplatRenderer> renderer = scene.failure.is_empty() ? scene.renderer() : Ref<GaussianSplatRenderer>();
		if (!scene.failure.is_empty() || renderer.is_null()) {
			FAIL("scene: ", scene.failure.is_empty() ? String("World3D did not obtain its shared renderer") : scene.failure);
		} else {
			View view(target);
			const String failure = pump_until_active(scene.tree, renderer, view);
			const auto &state = renderer->get_resource_state();
			if (!failure.is_empty()) {
				FAIL(failure);
			} else if (!state.hlod_streaming) {
				FAIL("forcing premise: the paged world does not stream");
			} else {
				struct ClearFailure {
					const Ref<GaussianSplatRenderer> &renderer;
					~ClearFailure() { renderer->test_set_hlod_publication_failure(0); }
				} clear_failure{ renderer };
				const uint64_t builds = state.hlod_bundle_builds;
				const uint64_t brakes = state.hlod_emergency_brake_frames;
				const uint64_t refusals = state.hlod_object_admission_refusals;
				const uint64_t absent_before = state.hlod_world_absent_frames;
				renderer->test_set_hlod_publication_failure(3, true);
				GaussianSplatNode3D *object = memnew(GaussianSplatNode3D);
				object->set_splat_asset(object_asset());
				object->set_position(Vector3(0.0f, -1.5f, -4.0f));
				scene.tree->get_root()->add_child(object);
				int frames = 0, worldless = 0, object_lit_frames = 0;
				String first_worldless;
				const auto pump_frame = [&]() {
					scene.tree->process(0.0);
					if (!target.clear_to_black()) { return false; }
					renderer->render_scene_instance(&view.render);
					end_frame(renderer);
					if (lit_pixels_in_rows(target, WORLD_ROWS_BEGIN, WORLD_ROWS_END) <= 0 || state.hlod_world_draw_records == 0) {
						if (worldless == 0) {
							first_worldless = vformat("frame %d: reason %s, world records %d, builds +%d, pending %d, last rebuild %s", frames,
									state.hlod_reason, int64_t(state.hlod_world_draw_records), int64_t(state.hlod_bundle_builds - builds),
									int64_t(state.hlod_pending_candidate.active), state.hlod_last_rebuild_reason);
						}
						++worldless;
					}
					if (lit_pixels_in_rows(target, OBJECT_ROWS_BEGIN, OBJECT_ROWS_END) != 0) { ++object_lit_frames; }
					++frames;
					return true;
				};
				const auto refused = TestGaussianSplatting::gs_pump_until([&]() {
					return pump_frame() && state.hlod_object_admission_refusals > refusals;
				});
				const int lit_while_refused = object_lit_frames;
				const auto admitted = refused.ready() ? TestGaussianSplatting::gs_pump_until([&]() {
					return pump_frame() && state.hlod_bundle_builds > builds && state.hlod_frame_active &&
							lit_pixels_in_rows(target, OBJECT_ROWS_BEGIN, OBJECT_ROWS_END) > 0;
				}) : refused;
				if (!refused.ready()) {
					FAIL("the seam-3 refusal never refused the object (reason ", state.hlod_reason, ") ", refused.describe());
				} else if (!admitted.ready()) {
					FAIL("the refused object never appeared after its retry (reason ", state.hlod_reason, ", refusals +",
							state.hlod_object_admission_refusals - refusals, ", builds +", state.hlod_bundle_builds - builds, ") ", admitted.describe());
				} else {
					CHECK_MESSAGE(state.hlod_object_admission_refusals == refusals + 1, "admission refusals +",
							state.hlod_object_admission_refusals - refusals, " (last ", state.hlod_last_object_admission_refusal, ")");
					CHECK_MESSAGE(state.hlod_last_object_admission_refusal == String("hlod_instance_over_route_budget"),
							"refusal key ", state.hlod_last_object_admission_refusal);
					CHECK_MESSAGE(lit_while_refused == 0, "the refused object drew in ", lit_while_refused, " frames while refused");
					CHECK_MESSAGE(state.hlod_admission_refused_assets.is_empty(), "the refusal outlived the object's admission");
					CHECK_MESSAGE(state.hlod_emergency_brake_frames == brakes, "the refused candidate braked ",
							state.hlod_emergency_brake_frames - brakes, " frames (", state.hlod_emergency_brake_reason, ")");
					CHECK_MESSAGE(worldless == 0, worldless, " of ", frames, " frames drew no world after the spawn; first ", first_worldless);
					CHECK_MESSAGE(state.hlod_world_absent_frames == absent_before, "hlod_world_absent_frames rose by ",
							state.hlod_world_absent_frames - absent_before);
				}
				scene.tree->get_root()->remove_child(object);
				memdelete(object);
				scene.tree->process(0.0);
			}
		}
	}
	paged.unref();
	DirAccess::remove_absolute(path);
}

// N-c1-4 (PR-11a-3c1, review B1): the candidate of a spawn into a streamed world is prepared next to the kept bundle over
// several frames and never waited for. Its streamer's workers are held (hlod_test_hold_candidate_workers), so its root stays
// absent: the kept bundle draws the world in every one of those frames, the candidate is pending and not committed (no
// build), and the render thread never waits on the candidate's jobs (hlod_candidate_blocking_waits does not rise; the wall
// time is reported, not asserted: it measures the build and the machine). Released, the root loads, the candidate is
// committed and the object draws.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: a rebuild candidate whose root loads over several frames waits next to the old bundle without blocking a frame") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_present_pending_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
	Ref<GaussianSplatWorld> paged = paged_wall_world(path);
	if (paged.is_null()) {
		FAIL("the V4 package could not be written or loaded as a paged world");
	} else {
		Scene scene(true, false, paged);
		const Ref<GaussianSplatRenderer> renderer = scene.failure.is_empty() ? scene.renderer() : Ref<GaussianSplatRenderer>();
		if (!scene.failure.is_empty() || renderer.is_null()) {
			FAIL("scene: ", scene.failure.is_empty() ? String("World3D did not obtain its shared renderer") : scene.failure);
		} else {
			View view(target);
			const String failure = pump_until_active(scene.tree, renderer, view);
			const auto &state = renderer->get_resource_state();
			if (!failure.is_empty()) {
				FAIL(failure);
			} else if (!state.hlod_streaming) {
				FAIL("forcing premise: the paged world does not stream");
			} else {
				struct ReleaseHold {
					const Ref<GaussianSplatRenderer> &renderer;
					~ReleaseHold() { renderer->get_resource_state().hlod_test_hold_candidate_workers.store(false); }
				} release_hold{ renderer };
				static const int HELD_FRAMES = 12;
				const uint64_t builds = state.hlod_bundle_builds;
				const uint64_t absent_before = state.hlod_world_absent_frames;
				const uint64_t primes = state.hlod_candidate_root_primes;
				const uint64_t blocking_before = state.hlod_candidate_blocking_waits;
				renderer->get_resource_state().hlod_test_hold_candidate_workers.store(true);
				GaussianSplatNode3D *object = memnew(GaussianSplatNode3D);
				object->set_splat_asset(object_asset());
				object->set_position(Vector3(0.0f, -1.5f, -4.0f));
				scene.tree->get_root()->add_child(object);
				int frames = 0, worldless = 0, object_lit_frames = 0, pending_frames = 0;
				String first_worldless;
				// Wall time is reported, never asserted: it measures the machine and the build (-O0 on the GPU runner); the frame
				// budget belongs to GS-GAME-1 on an optimized build. The oracle is structural: no render-thread wait on a job.
				uint64_t frame_usec_max = 0;
				String slowest_frame, frame_usecs;
				const auto pump_frame = [&]() {
					OS *os = OS::get_singleton();
					const uint64_t start = os->get_ticks_usec();
					scene.tree->process(0.0);
					const uint64_t processed = os->get_ticks_usec();
					if (!target.clear_to_black()) { return false; }
					const uint64_t cleared = os->get_ticks_usec();
					renderer->render_scene_instance(&view.render);
					const uint64_t rendered = os->get_ticks_usec();
					end_frame(renderer); // After the timestamp: the frame time measured here is the route's, not the swap's.
					frame_usecs += vformat("%d ", int64_t(rendered - start));
					if (rendered - start > frame_usec_max) {
						frame_usec_max = rendered - start;
						slowest_frame = vformat("frame %d: %d us = process %d + clear %d + render %d (of it: candidate build %d, candidate poll %d, view prepare %d)",
								frames, int64_t(rendered - start), int64_t(processed - start), int64_t(cleared - processed), int64_t(rendered - cleared),
								int64_t(state.hlod_candidate_build_usec_last), int64_t(state.hlod_pending_candidate.active ? state.hlod_candidate_poll_usec_last : 0),
								int64_t(state.hlod_cpu_prepare_usec));
					}
					if (lit_pixels_in_rows(target, WORLD_ROWS_BEGIN, WORLD_ROWS_END) <= 0 || state.hlod_world_draw_records == 0) {
						if (worldless == 0) {
							first_worldless = vformat("frame %d: reason %s, world records %d, builds +%d, pending %d", frames, state.hlod_reason,
									int64_t(state.hlod_world_draw_records), int64_t(state.hlod_bundle_builds - builds), int64_t(state.hlod_pending_candidate.active));
						}
						++worldless;
					}
					if (lit_pixels_in_rows(target, OBJECT_ROWS_BEGIN, OBJECT_ROWS_END) != 0) { ++object_lit_frames; }
					if (state.hlod_pending_candidate.active) { ++pending_frames; }
					++frames;
					return true;
				};
				const auto held = TestGaussianSplatting::gs_pump_until([&]() { return pump_frame() && frames >= HELD_FRAMES; },
						TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, HELD_FRAMES);
				const int held_frames = frames, held_worldless = worldless, held_object_lit = object_lit_frames, held_pending = pending_frames;
				const uint64_t held_builds = state.hlod_bundle_builds - builds;
				const uint64_t held_blocking_waits = state.hlod_candidate_blocking_waits - blocking_before;
				MESSAGE("N-c1-4 held frames: slowest ", slowest_frame, "; longest candidate poll ", state.hlod_candidate_poll_usec_max,
						" us; every held frame (us): ", frame_usecs);
				renderer->get_resource_state().hlod_test_hold_candidate_workers.store(false);
				const auto committed = held.ready() ? TestGaussianSplatting::gs_pump_until([&]() {
					return pump_frame() && state.hlod_bundle_builds > builds && state.hlod_frame_active &&
							lit_pixels_in_rows(target, OBJECT_ROWS_BEGIN, OBJECT_ROWS_END) > 0;
				}) : held;
				if (!held.ready()) {
					FAIL("the held frames did not complete ", held.describe());
				} else {
					CHECK_MESSAGE(held_pending == held_frames, "the candidate was pending in ", held_pending, " of ", held_frames, " held frames");
					CHECK_MESSAGE(held_builds == 0, "the candidate was committed ", held_builds, " times before its root was resident");
					CHECK_MESSAGE(held_worldless == 0, held_worldless, " of ", held_frames, " held frames drew no world");
					CHECK_MESSAGE(held_object_lit == 0, "the pending object drew in ", held_object_lit, " held frames");
					CHECK_MESSAGE(held_blocking_waits == 0, "the render thread waited ", held_blocking_waits,
							" times on the held candidate's jobs (slowest held ", slowest_frame, ")");
					if (!committed.ready()) {
						FAIL("the released candidate was never committed with its object (reason ", state.hlod_reason, ", pending ",
								state.hlod_pending_candidate.active, ") ", committed.describe());
					} else {
						CHECK_MESSAGE(worldless == 0, worldless, " of ", frames, " frames drew no world after the spawn; first ", first_worldless);
						CHECK_MESSAGE(state.hlod_world_absent_frames == absent_before, "hlod_world_absent_frames rose by ",
								state.hlod_world_absent_frames - absent_before);
						CHECK_MESSAGE(state.hlod_candidate_root_primes == primes + 1, "committed primes +", state.hlod_candidate_root_primes - primes);
						CHECK_MESSAGE(state.hlod_candidate_root_prime_frames_last >= uint32_t(HELD_FRAMES), "the candidate waited ",
								state.hlod_candidate_root_prime_frames_last, " frames");
					}
				}
				scene.tree->get_root()->remove_child(object);
				memdelete(object);
				scene.tree->process(0.0);
			}
		}
	}
	paged.unref();
	DirAccess::remove_absolute(path);
}

// ---- PR-11a-3c2 (plan sections 2.2 and 5.2): max_splats on the HLOD route. ----

// A resident world of BIG_WALL_SPLATS splats in a 55 x 20 grid at the wall's height, 4 m in front of the camera (the world's
// rows), without a tree (its automatic in-core tree is baked at submission, C2b). More leaves than the world node's smallest
// max_splat_count (gs::GS_MIN_MAX_SPLAT_COUNT, 1000), so a world node at that floor caps the world below its leaves.
static const uint32_t BIG_WALL_SPLATS = 1100;
static Ref<GaussianSplatWorld> big_wall_world() {
	Ref<GaussianData> data;
	data.instantiate();
	LocalVector<Gaussian> splats;
	splats.resize(BIG_WALL_SPLATS);
	for (uint32_t i = 0; i < splats.size(); ++i) {
		splats[i].position = Vector3(-0.5f + float(i % 55u) * (1.0f / 55.0f), 0.05f + float(i / 55u) * 0.0075f, -4.0f);
		splats[i].scale = Vector3(0.03f, 0.03f, 0.03f);
		splats[i].rotation = Quaternion();
		splats[i].opacity = 0.75f;
	}
	LocalVector<Vector3> sh;
	data->set_gaussian_payload(splats, sh, 0u, 0u, false, false);
	Ref<GaussianSplatWorld> world;
	world.instantiate();
	world->set_gaussian_data(data);
	return world;
}

// Sixty-four splats in four rows at the wall's height, baked with two splats per leaf (test_bake_hlod_small_leaf_fixture): a
// multi-level tree of 64 leaves whose root holds far fewer.
static const uint32_t SMALL_LEAF_WALL_SPLATS = 64;
static const int RESERVE_ADMITTED = 8; // The max_splats the small-leaf world is admitted with (decision 10 case).
static Ref<GaussianSplatWorld> small_leaf_wall_world(float p_sigma = 0.0625f) {
	Ref<GaussianData> data;
	data.instantiate();
	LocalVector<Gaussian> splats;
	splats.resize(SMALL_LEAF_WALL_SPLATS);
	for (uint32_t i = 0; i < splats.size(); ++i) {
		splats[i].position = Vector3(-0.5f + float(i % 16u) * 0.0625f, 0.08f + float(i / 16u) * 0.03f, -4.0f);
		splats[i].scale = Vector3(p_sigma, p_sigma, p_sigma);
		splats[i].rotation = Quaternion();
		splats[i].opacity = 0.75f;
	}
	LocalVector<Vector3> sh;
	data->set_gaussian_payload(splats, sh, 0u, 0u, false, false);
	Ref<GaussianSplatRenderer> baker;
	baker.instantiate();
	return Ref<GaussianSplatWorld>(Object::cast_to<GaussianSplatWorld>(baker->test_bake_hlod_small_leaf_fixture(data).ptr()));
}

// The installed world's coarsest complete cut, read from the tree itself (independent of the validation): the root's own
// payload. 0 when there is no root.
static uint32_t root_splats(const Ref<GaussianSplatRenderer> &p_renderer) {
	const Ref<GaussianSplatHlodRuntimeData> snapshot = p_renderer->get_resource_state().hlod_snapshot;
	if (snapshot.is_null() || snapshot->nodes.is_empty() || snapshot->nodes[0].topology.parent != gs_hlod::kNoParent) { return 0; }
	return snapshot->nodes[0].topology.payload_count;
}

// The route's sort, as the frame binds it: its buffers' RIDs and the sorter (re)creations (GPUSortingPipeline counter, each
// of which re-creates the depth shader and pipeline), and (review LOW-2) every sort buffer allocation and depth shader
// creation, whichever path made it.
struct SortIdentity {
	RID keys, indices;
	uint64_t rebuilds = 0;
	uint64_t allocations = 0;
	uint64_t depth_shaders = 0;
	static SortIdentity of(const Ref<GaussianSplatRenderer> &p_renderer) {
		const Ref<GPUSortingPipeline> &sorting = p_renderer->get_subsystem_state().sorting_pipeline;
		SortIdentity out;
		if (sorting.is_null()) { return out; }
		const SortBufferHandles handles = sorting->get_buffer_handles();
		out.keys = handles.keys_buffer;
		out.indices = handles.indices_buffer;
		out.rebuilds = sorting->get_sorter_rebuild_count();
		out.allocations = sorting->get_sort_buffer_allocation_count();
		out.depth_shaders = sorting->get_depth_shader_creation_count();
		return out;
	}
	bool same(const SortIdentity &p_other) const {
		return keys == p_other.keys && indices == p_other.indices && rebuilds == p_other.rebuilds && allocations == p_other.allocations &&
				depth_shaders == p_other.depth_shaders;
	}
};

// One main-view frame on the cleared target; returns the lit pixels of the world's rows (-1: unreadable).
static int64_t draw_world_rows(Scene &p_scene, const Ref<GaussianSplatRenderer> &p_renderer, View &p_view,
		TestGaussianSplatting::GsTestPresentTarget &p_target) {
	p_scene.tree->process(0.0);
	if (!p_target.clear_to_black()) { return -1; }
	p_renderer->render_scene_instance(&p_view.render);
	end_frame(p_renderer);
	return lit_pixels_in_rows(p_target, WORLD_ROWS_BEGIN, WORLD_ROWS_END);
}

static int64_t selected_splats(const Ref<GaussianSplatRenderer> &p_renderer) {
	return int64_t(p_renderer->get_render_stats().get("hlod_selected_splats", -1));
}

// The wall of wall_data() as many small splats: its records alone exceed 1 MiB.
static Ref<GaussianData> wall_data_over_one_mib() {
	Ref<GaussianData> data;
	data.instantiate();
	LocalVector<Gaussian> splats;
	splats.resize((uint32_t(1) << 20) / uint32_t(sizeof(PackedGaussian)) + 1024u);
	for (uint32_t i = 0; i < splats.size(); ++i) {
		splats[i].position = Vector3(-0.5f + float(i % 128u) / 128.0f, float((i / 128u) % 32u) / 128.0f, -4.0f - float(i / 4096u) * 0.01f);
		splats[i].scale = Vector3(0.01f, 0.01f, 0.01f);
		splats[i].rotation = Quaternion();
		splats[i].opacity = 0.75f;
	}
	LocalVector<Vector3> sh;
	data->set_gaussian_payload(splats, sh, 0u, 0u, false, false);
	return data;
}

// PR 1.1 (one-route plan v2, renderer/hlod_route_clock.h): every wait of the route is measured in publication attempts, which
// go on while nothing is drawn, not in the renderer's frame_counter, which stands still then. One scene for both cases: a world,
// an object that moves in every frame and a directional light whose cascade is committed before the views, as the engine does.
struct RouteClockStage {
	static constexpr uint64_t VIEWPORT = 0x7711, LIGHT = 0x77;
	Scene scene;
	TestGaussianSplatting::GsTestPresentTarget &target;
	View view;
	View blank; // The same camera without render buffers: the route is asked to draw and cannot.
	Ref<GaussianSplatRenderer> renderer;
	gs_light_view_cut::FrameCascades sun;
	GaussianSplatNode3D *spawned = nullptr;
	int views = 1; // Main views per engine frame.
	int step = 0;
	int64_t world_lit_min = INT64_MAX; // Over the views of the last drawn frame.
	bool light_ready = false; // The cascade was committed in the last frame.
	int64_t spawned_lit = 0;

	RouteClockStage(TestGaussianSplatting::GsTestPresentTarget &p_target, int p_views, const Ref<GaussianSplatWorld> &p_world = Ref<GaussianSplatWorld>()) :
			scene(true, true, p_world), target(p_target), view(p_target), blank(p_target), views(p_views) {
		blank.render.render_buffers = Ref<RenderSceneBuffers>();
		renderer = scene.failure.is_empty() ? scene.renderer() : Ref<GaussianSplatRenderer>();
		sun.viewport_id = VIEWPORT;
		gs_light_view_cut::Cascade cascade;
		cascade.light_id = LIGHT;
		cascade.cascade_count = 1;
		cascade.projection.set_orthogonal(-4.0f, 4.0f, -4.0f, 4.0f, 0.1f, 20.0f);
		cascade.texel_world_size = 8.0 / 1024.0;
		sun.cascades.push_back(cascade);
	}
	~RouteClockStage() {
		if (renderer.is_valid()) {
			renderer->test_set_hlod_publication_failure(0);
			renderer->get_resource_state().hlod_test_hold_candidate_workers.store(false);
		}
		if (spawned) {
			scene.tree->get_root()->remove_child(spawned);
			memdelete(spawned);
			scene.tree->process(0.0);
		}
	}
	void spawn() {
		spawned = memnew(GaussianSplatNode3D);
		spawned->set_splat_asset(object_asset());
		spawned->set_position(Vector3(0.0f, -1.5f, -4.0f));
		scene.tree->get_root()->add_child(spawned);
	}
	// One engine frame: the object moves, the light's cascade is committed, then every main view.
	bool frame(bool p_drawable) {
		scene.object->set_position(Vector3(0.25f + (++step % 2 ? 0.01f : 0.0f), 0.0f, -4.0f));
		scene.tree->process(0.0);
		renderer->prepare_hlod_light_views(sun);
		light_ready = renderer->get_resource_state().hlod_light_view_stats.ready == 1;
		world_lit_min = INT64_MAX;
		for (int i = 0; i < views; ++i) {
			if (!p_drawable) {
				renderer->render_scene_instance(&blank.render);
				continue;
			}
			if (!target.clear_to_black()) { return false; }
			renderer->render_scene_instance(&view.render);
			world_lit_min = MIN(world_lit_min, renderer->get_resource_state().hlod_world_draw_records == 0 ? int64_t(0)
					: lit_pixels_in_rows(target, WORLD_ROWS_BEGIN, WORLD_ROWS_END));
			spawned_lit = lit_pixels_in_rows(target, OBJECT_ROWS_BEGIN, OBJECT_ROWS_END);
		}
		return end_frame(renderer);
	}
	// World, object and light drawn and ready together.
	String warm_up() {
		if (renderer.is_null()) { return "no shared renderer " + scene.failure; }
		const auto &state = renderer->get_resource_state();
		const auto warm = TestGaussianSplatting::gs_pump_until([&]() {
			return frame(true) && state.hlod_frame_active && state.hlod_instance_rows >= 2 && world_lit_min > 0 && state.hlod_light_view_stats.ready == 1;
		});
		return warm.ready() ? String() : vformat("the world, its object and the light view never drew together (reason %s, light %s, ready %d) ",
				state.hlod_reason, state.hlod_light_view_stats.last_refusal, int64_t(state.hlod_light_view_stats.ready)) + warm.describe();
	}
};

// The admission retry. Every candidate of the spawned object is refused (seam 3), so the backoff grows. The light view latches
// the shadow rows first in every frame, and still the world draws in every one of these frames and every retry runs, at most one
// frame after it is due. Then the window has no render target until the retry is due and two frames longer. The retry runs in
// the first drawable frames, not a whole wait later, and not in a frame that cannot draw: there it would release the kept bundle
// for a candidate it never builds. With one and with two views per frame the wait is the same number of attempts.
// Mutations, all red: the retry measured in frame_counter; the retry taken without a render target; the retry taken although
// the rows are latched (dark frames); the light view latching over a deferred retry (it never runs).
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: a refused object's retry ages through frames that draw nothing, with one and with two views") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	for (const int views : { 1, 2 }) {
		RouteClockStage stage(target, views);
		const String failure = stage.warm_up();
		if (!failure.is_empty()) { FAIL(views, " views: ", failure); return; }
		const auto &state = stage.renderer->get_resource_state();
		const auto &clock = state.hlod_route_clock;
		stage.renderer->test_set_hlod_publication_failure(3);
		stage.spawn();
		static constexpr uint32_t LONG_WAIT = 32;
		uint64_t refusals = state.hlod_object_admission_refusals;
		int worldless = 0, shadowless = 0, drawn = 0, retries = 0;
		const auto refused = TestGaussianSplatting::gs_pump_until([&]() {
			const gs_hlod_route_clock::RouteAttempt due = state.hlod_admission_retry_at;
			const bool waiting = state.hlod_admission_refusal_holding;
			if (!stage.frame(true)) { return false; }
			++drawn;
			worldless += stage.world_lit_min <= 0 ? 1 : 0;
			shadowless += stage.light_ready ? 0 : 1;
			if (state.hlod_object_admission_refusals != refusals) {
				// The attempt of this refusal, and the one its wait allowed. Two views: the same attempts, half the frames.
				const uint64_t attempt = state.hlod_admission_retry_at.value() - state.hlod_admission_backoff_frames;
				CHECK_MESSAGE((!waiting || attempt >= due.value()), views, " views: retried at attempt ", attempt, ", due at ", due.value());
				CHECK_MESSAGE((!waiting || attempt <= due.value() + uint64_t(views)), views, " views: retried at attempt ", attempt, ", more than one frame after it was due at ", due.value());
				retries += waiting ? 1 : 0;
				refusals = state.hlod_object_admission_refusals;
			}
			return state.hlod_admission_backoff_frames >= LONG_WAIT && state.hlod_admission_refusal_holding;
		});
		if (!refused.ready()) { FAIL(views, " views: the backoff never grew to ", LONG_WAIT, " (now ", state.hlod_admission_backoff_frames, ") ", refused.describe()); return; }
		MESSAGE("route clock, ", views, " views: ", retries, " refused retries in ", drawn, " drawn frames, ", worldless, " without the world, ", shadowless,
				" without the light's world cut; site ", state.hlod_shadow_rows_contract_refusal_site);
		CHECK_MESSAGE(retries > 0, views, " views: no retry ran while the light view came first in every frame");
		CHECK_MESSAGE(worldless == 0, views, " views: ", worldless, " frames without the world while the object was refused");
		const gs_hlod_route_clock::RouteAttempt due = state.hlod_admission_retry_at;
		const uint64_t renderer_frame = stage.renderer->get_frame_state().frame_counter;
		const uint64_t builds = state.hlod_bundle_builds;
		refusals = state.hlod_object_admission_refusals;
		const uint64_t blank_start = clock.attempts();
		int blank_frames = 0;
		while (clock.now() < due && blank_frames < int(LONG_WAIT) * 4) {
			stage.frame(false);
			++blank_frames;
		}
		// Due, the retry could run at the next attempt whose shadow rows are not latched: the light view of the frame after the due
		// attempt leaves them unlatched. Two more frames therefore hold an attempt that would take it.
		static constexpr int FRAMES_PAST_DUE = 2;
		for (int i = 0; i < FRAMES_PAST_DUE; ++i, ++blank_frames) { stage.frame(false); }
		CHECK_MESSAGE(clock.now() >= due, views, " views: ", blank_frames, " frames without a render target aged the wait by ", clock.attempts() - blank_start, " attempts");
		CHECK_MESSAGE(clock.attempts() - blank_start == uint64_t(blank_frames) * uint64_t(views), "one attempt per view and frame");
		REQUIRE_MESSAGE(stage.renderer->get_frame_state().frame_counter == renderer_frame, "premise: the frames without a render target advanced the renderer frame");
		CHECK_MESSAGE(state.hlod_object_admission_refusals == refusals, "the retry ran in a frame that cannot draw");
		CHECK_MESSAGE((state.has_hlod_prepared_bundle() && state.hlod_admission_refusal_holding), views, " views: a frame that cannot draw took the retry and released the kept bundle");
		// The retry is refused once more; the kept bundle must draw the world through it.
		const auto retried = TestGaussianSplatting::gs_pump_until([&]() {
			return stage.frame(true) && state.hlod_object_admission_refusals > refusals;
		}, TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, 2);
		const uint64_t drawn_until_retry = stage.renderer->get_frame_state().frame_counter - renderer_frame;
		CHECK_MESSAGE(retried.ready(), views, " views: the retry was not taken after its wait ", retried.describe());
		CHECK_MESSAGE(drawn_until_retry < uint64_t(LONG_WAIT) / 2u, views, " views: the retry waited ", drawn_until_retry, " more drawn renderer frames");
		CHECK_MESSAGE(state.hlod_bundle_builds == builds, views, " views: the kept bundle was rebuilt");
		CHECK_MESSAGE(stage.world_lit_min > 0, views, " views: the world did not draw in the frame of the refused retry (reason ", state.hlod_reason, ")");
		// Room again: the next wait also passes without a render target, and everything draws together.
		stage.renderer->test_set_hlod_publication_failure(0);
		const gs_hlod_route_clock::RouteAttempt next_due = state.hlod_admission_retry_at;
		for (int i = 0; i < int(LONG_WAIT) * 8 && clock.now() < next_due; ++i) { stage.frame(false); }
		const uint64_t second_start = stage.renderer->get_frame_state().frame_counter;
		const auto admitted = TestGaussianSplatting::gs_pump_until([&]() {
			return stage.frame(true) && stage.spawned_lit > 0 && stage.world_lit_min > 0 && state.hlod_light_view_stats.ready == 1;
		});
		CHECK_MESSAGE(admitted.ready(), views, " views: world, objects and light never drew together after the retry (reason ", state.hlod_reason, ") ", admitted.describe());
		CHECK_MESSAGE(stage.renderer->get_frame_state().frame_counter - second_start < uint64_t(LONG_WAIT) / 2u, views, " views: the object waited ",
				stage.renderer->get_frame_state().frame_counter - second_start, " more drawn renderer frames");
		CHECK_MESSAGE(state.hlod_admission_refused_assets.is_empty(), "the refusal outlived the object's admission");
	}
}

// The pending candidate of a streamed world whose payload is in memory (the whole tree is over its budget). Without a render
// target its publication polls the candidate and then ends as NO_RENDER_TARGET, so the renderer skips the frame and frame_counter
// stands still. (A paged world has no such exit: it publishes its kept bundle and the counter goes on.) The candidate is polled in
// every such frame, its root loads and it is committed there. Its limit stays 600 polls.
// Mutation: the poll keyed by frame_counter. Red: no poll and no commit while nothing draws.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: a pending candidate is polled and committed through frames that draw nothing, with one and with two views") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	// A real setting: the smallest whole-tree budget, 1 MiB, under a world of more than that.
	static const char *BUDGET_KEY = "rendering/gaussian_splatting/lod/hlod_whole_tree_vram_budget_mb";
	struct WholeTreeBudget {
		ProjectSettings *ps = ProjectSettings::get_singleton();
		bool had = ps->has_setting(BUDGET_KEY);
		Variant previous = had ? ps->get_setting(BUDGET_KEY) : Variant();
		WholeTreeBudget() { ps->set_setting(BUDGET_KEY, 1); }
		~WholeTreeBudget() {
			if (had) { ps->set_setting(BUDGET_KEY, previous); } else { ps->clear(BUDGET_KEY); }
		}
	} whole_tree_budget;
	for (const int views : { 1, 2 }) {
		Ref<GaussianSplatWorld> streamed;
		streamed.instantiate();
		streamed->set_gaussian_data(wall_data_over_one_mib());
		RouteClockStage stage(target, views, streamed);
		const String failure = stage.warm_up();
		if (!failure.is_empty()) { FAIL(views, " views: ", failure); return; }
		auto &state = stage.renderer->get_resource_state();
		if (!state.hlod_streaming || state.hlod_snapshot.is_null() || state.hlod_snapshot->is_paged()) { FAIL(views, " views: premise: the world does not stream from memory"); return; }
		state.hlod_test_hold_candidate_workers.store(true);
		stage.spawn();
		const auto pending = TestGaussianSplatting::gs_pump_until([&]() { return stage.frame(true) && state.hlod_pending_candidate.active; });
		if (!pending.ready()) { FAIL(views, " views: no candidate became pending (reason ", state.hlod_reason, ") ", pending.describe()); return; }
		const uint64_t renderer_frame = stage.renderer->get_frame_state().frame_counter;
		const uint64_t builds = state.hlod_bundle_builds;
		uint64_t attempts = state.hlod_route_clock.attempts();
		uint32_t polls = state.hlod_pending_candidate.frames;
		static constexpr int HELD = 12;
		for (int i = 0; i < HELD; ++i) { stage.frame(false); }
		MESSAGE("pending candidate, ", views, " views: ", HELD, " frames without a render target, attempts +", state.hlod_route_clock.attempts() - attempts,
				", polls +", state.hlod_pending_candidate.frames - polls, ", renderer frames +", stage.renderer->get_frame_state().frame_counter - renderer_frame,
				", reason ", state.hlod_reason);
		CHECK_MESSAGE(state.hlod_pending_candidate.active, "the candidate was dropped while nothing was drawn");
		// The second view of a frame may end at the shadow rows the light latched, before the candidate: one poll per frame at least.
		CHECK_MESSAGE((state.hlod_pending_candidate.frames - polls >= uint32_t(HELD) && state.hlod_pending_candidate.frames - polls <= uint32_t(HELD * views)), views, " views: ", state.hlod_pending_candidate.frames - polls,
				" polls in ", HELD, " frames that draw nothing");
		REQUIRE_MESSAGE(stage.renderer->get_frame_state().frame_counter == renderer_frame, "premise: the frames without a render target advanced the renderer frame");
		// Its workers released: the root loads and the candidate is committed while still nothing is drawn.
		state.hlod_test_hold_candidate_workers.store(false);
		const auto committed = TestGaussianSplatting::gs_pump_until([&]() { return stage.frame(false) && state.hlod_bundle_builds > builds; });
		CHECK_MESSAGE(committed.ready(), views, " views: the candidate was not committed while nothing was drawn ", committed.describe());
		CHECK_MESSAGE(stage.renderer->get_frame_state().frame_counter == renderer_frame, "the commit needed a drawn frame");
		const auto together = TestGaussianSplatting::gs_pump_until([&]() {
			return stage.frame(true) && stage.spawned_lit > 0 && stage.world_lit_min > 0 && state.hlod_light_view_stats.ready == 1;
		});
		CHECK_MESSAGE(together.ready(), views, " views: world, objects and light never drew together after the commit (reason ", state.hlod_reason, ") ", together.describe());
	}
}

// #1450: a patch of the flat ground the beyond-VRAM worlds are made of (gs_world_generator.cpp: sigma 87..175 / 4096 m, a
// quarter of that in height, about 43 splats per square metre), seen as the centre of the probe's C5 pose sees it: 150 m
// above the ground, pitched down by 45 degrees, 703.9 px focal length. A splat is then 0.42 to 0.85 px wide.
static const uint32_t FAR_GROUND_SIDE = 40;
static const uint32_t FAR_GROUND_SPLATS = FAR_GROUND_SIDE * FAR_GROUND_SIDE;
static Ref<GaussianSplatWorld> far_ground_world() {
	Ref<GaussianData> data;
	data.instantiate();
	LocalVector<Gaussian> splats;
	splats.resize(FAR_GROUND_SPLATS);
	for (uint32_t i = 0; i < splats.size(); ++i) {
		const float sigma = float(87u + (i * 37u) % 89u) / 4096.0f;
		splats[i].position = Vector3((float(i % FAR_GROUND_SIDE) - 19.5f) * 0.15f, 0.0f, -150.0f + (float(i / FAR_GROUND_SIDE) - 19.5f) * 0.15f);
		splats[i].scale = Vector3(sigma, sigma * 0.25f, sigma);
		splats[i].rotation = Quaternion();
		splats[i].opacity = 0.8f;
	}
	LocalVector<Vector3> sh;
	data->set_gaussian_payload(splats, sh, 0u, 0u, false, false);
	Ref<GaussianSplatWorld> world;
	world.instantiate();
	world->set_gaussian_data(data);
	return world;
}

// The depth pass's own count of accepted splats, as the clamp pass after it stored it (IndirectDispatchLayout::unclamped_total).
static int64_t depth_pass_accepted(const Ref<GaussianSplatRenderer> &p_renderer) {
	RenderingDevice *rd = p_renderer->get_device_state().rd;
	const RID count = p_renderer->get_instance_pipeline_buffers().instance_count_buffer;
	GaussianSplatting::IndirectDispatchLayout layout = {};
	if (!rd || !count.is_valid()) { return -1; }
	const Vector<uint8_t> bytes = rd->buffer_get_data(count, 0, sizeof(layout));
	if (bytes.size() != int(sizeof(layout))) { return -1; }
	memcpy(&layout, bytes.ptr(), sizeof(layout));
	return int64_t(layout.unclamped_total);
}

TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: the depth pass keeps every splat of a selected world cut, however small it projects, and still drops those of a placed object (#1450)") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(true, true, far_ground_world());
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	// The object: four splats on the ground at the view's centre, sigma 1 mm.
	static const int64_t OBJECT_SPLATS = 4;
	scene.object->set_scale(Vector3(0.02f, 0.02f, 0.02f));
	scene.object->set_position(Vector3(0.0f, 0.0f, -150.0f));
	View view(target);
	view.scene.cam_transform = Transform3D(Basis::from_euler(Vector3(-Math::PI / 4.0, 0.0, 0.0)), Vector3(0.0f, 150.0f, 0.0f));
	view.scene.cam_projection.set_perspective(Math::rad_to_deg(2.0 * Math::atan(0.5 * VIEW_SIZE.y / 703.9)), 1.0f, 0.05f, 400.0f);
	const auto active = TestGaussianSplatting::gs_pump_until([&]() {
		scene.tree->process(0.0);
		renderer->render_scene_instance(&view.render);
		end_frame(renderer);
		const auto &state = renderer->get_resource_state();
		return state.hlod_frame_active && state.hlod_reason == String("active") && selected_splats(renderer) == int64_t(FAR_GROUND_SPLATS) &&
				int64_t(renderer->get_render_stats().get("hlod_instance_visible_objects", 0)) == 1;
	});
	if (!active.ready()) { FAIL("the route never selected the ground and the object: ", renderer->get_resource_state().hlod_reason, " ", active.describe()); return; }
	// Premise: the registered size threshold is on, and above every splat of this patch.
	CHECK(renderer->get_lod_min_screen_size() == doctest::Approx(1.0f));
	auto accepted = [&](const String &p_what) -> int64_t {
		scene.tree->process(0.0);
		if (!target.clear_to_black()) { return -1; }
		renderer->render_scene_instance(&view.render);
		const int64_t count = depth_pass_accepted(renderer);
		end_frame(renderer);
		CHECK_MESSAGE(selected_splats(renderer) == int64_t(FAR_GROUND_SPLATS), p_what, ": the cut changed");
		MESSAGE(p_what, ": selected ", selected_splats(renderer), ", accepted by the depth pass ", count);
		return count;
	};
	const int64_t drawn = accepted("registered thresholds");
	CHECK_MESSAGE(drawn == int64_t(FAR_GROUND_SPLATS), "the cut selected ", int64_t(FAR_GROUND_SPLATS), " splats, the depth pass kept ", drawn);
	// Control: with the size tests off the same view also keeps the object's splats, so it was the size tests that dropped
	// them above, and nothing else in the pass rejects anything here. Each of the two tests drops the object alone.
	const float tiny = renderer->get_tiny_splat_screen_radius();
	renderer->set_lod_min_screen_size(0.0f);
	CHECK(accepted("minimum size off") == int64_t(FAR_GROUND_SPLATS));
	renderer->set_tiny_splat_screen_radius(0.0f);
	CHECK(accepted("minimum size and tiny radius off") == int64_t(FAR_GROUND_SPLATS) + OBJECT_SPLATS);
	renderer->set_lod_min_screen_size(1.5f);
	CHECK(renderer->get_lod_min_screen_size() == doctest::Approx(1.5f));
	CHECK(accepted("tiny radius off") == int64_t(FAR_GROUND_SPLATS));
	renderer->set_tiny_splat_screen_radius(tiny);
	// Without frustum culling the cut still selects the ground when the camera faces away from it. Those splats have no size
	// on the screen, and the depth pass still drops them.
	const bool culled = renderer->get_frustum_culling();
	renderer->set_frustum_culling(false);
	CHECK(accepted("no frustum culling") == int64_t(FAR_GROUND_SPLATS));
	view.scene.cam_transform.basis = Basis::from_euler(Vector3(Math::PI * 0.75, 0.0, 0.0));
	CHECK(accepted("no frustum culling, ground behind the camera") == 0);
	renderer->set_frustum_culling(culled);
}

// #1450, the wiring: a main view selects with the resolution limit, LOD off without it. The same 64-splat wall in the same
// view, once with splats the view resolves (14 px wide) and once with splats below one pixel.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: a main view does not refine into splats it cannot resolve, and LOD off still draws every leaf (#1450)") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	for (const bool resolved : { true, false }) {
		const String what = resolved ? "splats of 14 px" : "splats below one pixel";
		DefaultRouteSettings settings;
		ScopedSortDevice manager_device(rd);
		Scene scene(true, false, small_leaf_wall_world(resolved ? 0.0625f : 0.003f));
		if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
		const Ref<GaussianSplatRenderer> renderer = scene.renderer();
		if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
		scene.world_node->set_hlod_tau_px(0.01f); // The geometric error alone would take the leaves in both worlds.
		View view(target);
		view.scene.cam_projection.set_perspective(Math::rad_to_deg(2.0 * Math::atan(0.5 * VIEW_SIZE.y / 150.0)), 1.0f, 0.1f, 100.0f);
		int64_t last = -1;
		int steady = 0;
		auto settle = [&]() { // The same cut in 24 frames in a row: longer than a fade.
			steady = 0;
			return TestGaussianSplatting::gs_pump_until([&]() {
				scene.tree->process(0.0);
				renderer->render_scene_instance(&view.render);
				end_frame(renderer);
				const int64_t now = selected_splats(renderer);
				steady = renderer->get_resource_state().hlod_frame_active && now > 0 && now == last ? steady + 1 : 0;
				last = now;
				return steady >= 24;
			});
		};
		const auto on = settle();
		if (!on.ready()) { FAIL(what, ": no steady cut: ", renderer->get_resource_state().hlod_reason, " ", on.describe()); return; }
		MESSAGE(what, ": LOD on selects ", last, " of ", int64_t(SMALL_LEAF_WALL_SPLATS), " leaf splats");
		if (resolved) { CHECK(last == int64_t(SMALL_LEAF_WALL_SPLATS)); } else { CHECK(last < int64_t(SMALL_LEAF_WALL_SPLATS)); }
		renderer->set_lod_enabled(false);
		last = -1;
		const auto off = settle();
		if (!off.ready()) { FAIL(what, ": no steady cut with LOD off: ", renderer->get_resource_state().hlod_reason, " ", off.describe()); return; }
		CHECK_MESSAGE(last == int64_t(SMALL_LEAF_WALL_SPLATS), what, ": LOD off selected ", last);
		CHECK_MESSAGE(depth_pass_accepted(renderer) == int64_t(SMALL_LEAF_WALL_SPLATS), what, ": LOD off drew ", depth_pass_accepted(renderer));
	}
}

// N-c2-0, N-c2-1 (#1631), N-c2-2 and N-c2-3. The validation agrees with the tree (the root's payload is the smallest valid
// budget, one splat less is refused), and the frame's selector draws the world at exactly that budget. A max_splats change
// inside the route's splat reserve rebuilds nothing: the sort's buffers and the sorter stay (RIDs, gpu_sorter_rebuilds), and
// so does the bundle. A value below the coarsest cut is refused with its key: the old value stays, the world keeps drawing,
// and repeating it costs nothing (one refusal counted). Before c2 every max_splats change rebuilt the sorter and its depth
// pipeline, and a value below the coarsest cut was set and drew a broken world (#1631).
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: max_splats inside the route's splat reserve rebuilds nothing, and a value below the coarsest cut is refused") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(true, false); // wall_data(): five splats, whose automatic tree's root holds them all.
	const Ref<GaussianSplatRenderer> renderer = scene.failure.is_empty() ? scene.renderer() : Ref<GaussianSplatRenderer>();
	if (renderer.is_null()) { FAIL("scene: ", scene.failure.is_empty() ? String("World3D did not obtain its shared renderer") : scene.failure); return; }
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const auto &state = renderer->get_resource_state();
	const uint32_t root = root_splats(renderer);
	const uint32_t leaves = state.hlod_snapshot.is_valid() ? state.hlod_snapshot->leaf_count : 0u;
	if (root < 2 || root > 8 || root > leaves) {
		FAIL("forcing premise: a tree whose root holds 2..8 splats, at most its leaves (root ", root, ", leaves ", leaves, ")");
		return;
	}
	if (renderer->hlod_route_splat_reserve() == 0) { FAIL("forcing premise: the route fixed no splat reserve"); return; }

	// N-c2-0: the validation's verdict at the boundary is the tree's.
	String reason;
	uint64_t selected = 0;
	CHECK_MESSAGE(renderer->test_hlod_validate_splat_budget(root, reason, &selected), "the root's own budget is refused (", reason, ")");
	CHECK_MESSAGE(selected == root, "the validation's cut at the root's budget holds ", selected, " splats, the root ", root);
	CHECK_FALSE_MESSAGE(renderer->test_hlod_validate_splat_budget(root - 1, reason), "one splat below the root is accepted");
	CHECK_MESSAGE(reason == String("max_splats_below_coarsest_cut"), "key ", reason);
	CHECK_MESSAGE(renderer->test_hlod_validate_splat_budget(leaves, reason), "the leaves' budget is refused (", reason, ")");

	const SortIdentity sort_before = SortIdentity::of(renderer);
	const uint64_t builds = state.hlod_bundle_builds;
	if (!sort_before.keys.is_valid()) { FAIL("forcing premise: the route's sort buffers are not allocated"); return; }
	// N-c2-0 (frame side), N-c2-1 and N-c2-2: the frame's selector draws at the root's budget, at 8, and at 250000 and 250001.
	for (const int budget : { int(root), 8, 250000, 250001 }) {
		const String what = vformat("max_splats %d", budget);
		renderer->set_max_splats(budget);
		CHECK_MESSAGE(renderer->get_max_splats() == budget, what, ": not taken (", state.max_splats_last_refusal, ")");
		for (int frame = 0; frame < 3; ++frame) {
			const int64_t lit = draw_world_rows(scene, renderer, view, target);
			CHECK_MESSAGE(lit > 0, what, " frame ", frame, ": the world's rows are not lit (", lit, ", reason ", state.hlod_reason, ")");
			CHECK_MESSAGE((state.hlod_frame_active && state.hlod_reason == String("active")), what, " frame ", frame, ": reason ", state.hlod_reason);
			CHECK_MESSAGE(state.hlod_world_draw_records > 0, what, " frame ", frame);
			const int64_t drawn = selected_splats(renderer);
			CHECK_MESSAGE((drawn > 0 && drawn <= budget), what, " frame ", frame, ": selected ", drawn);
		}
		const SortIdentity sort_after = SortIdentity::of(renderer);
		CHECK_MESSAGE(sort_after.same(sort_before), what, ": the sort was rebuilt (sorter rebuilds +", sort_after.rebuilds - sort_before.rebuilds,
				", keys ", sort_after.keys == sort_before.keys ? "kept" : "replaced", ")");
		CHECK_MESSAGE(state.hlod_bundle_builds == builds, what, ": the bundle was rebuilt ", state.hlod_bundle_builds - builds, " times (",
				state.hlod_last_rebuild_reason, ")");
	}

	// N-c2-3: below the coarsest cut, refused with its key; the repetition (a node re-applies its value every frame) is free.
	{
		const int before = renderer->get_max_splats();
		const uint64_t refusals = state.max_splats_refusals;
		for (int repeat = 0; repeat < 3; ++repeat) { renderer->set_max_splats(int(root) - 1); }
		CHECK_MESSAGE(renderer->get_max_splats() == before, "the refused value was set: ", renderer->get_max_splats());
		CHECK_MESSAGE(state.max_splats_last_refusal == String("max_splats_below_coarsest_cut"), "key ", state.max_splats_last_refusal);
		CHECK_MESSAGE(state.max_splats_refusals == refusals + 1, "refusals +", state.max_splats_refusals - refusals, " for three identical calls");
		CHECK_MESSAGE(String(renderer->get_render_stats().get("max_splats_last_refusal", "")) == String("max_splats_below_coarsest_cut"), "render stat");
		const int64_t lit = draw_world_rows(scene, renderer, view, target);
		CHECK_MESSAGE(lit > 0, "the world stopped drawing after the refusal (", lit, ", reason ", state.hlod_reason, ")");
		CHECK_MESSAGE(SortIdentity::of(renderer).same(sort_before), "the refusal rebuilt the sort");
	}
}

// N-c2-0, paged: the validation runs the frame's selector on the frame's residency (the streamer's resident mask). The root's
// payload is the smallest valid budget; one splat less is refused (its nodes below the root: refused as below the coarsest
// cut, or as missing residency where they are not streamed in). The frame draws at the root's budget.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: on a paged world the max_splats validation agrees with the root and the frame draws at its budget") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	// A whole page of tail, so an object spawned below takes the in-place region refresh (INSTANCE_REGION_ONLY).
	static const char *TAIL_KEY = "rendering/gaussian_splatting/hlod/object_tail_reservation_percent";
	ProjectSettings *ps = ProjectSettings::get_singleton();
	const bool had_tail = ps->has_setting(TAIL_KEY);
	const Variant prev_tail = had_tail ? ps->get_setting(TAIL_KEY) : Variant();
	ps->set_setting(TAIL_KEY, 100);
	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_present_budget_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
	Ref<GaussianSplatWorld> paged = paged_wall_world(path);
	if (paged.is_null()) {
		FAIL("the V4 package could not be written or loaded as a paged world");
		DirAccess::remove_absolute(path);
		if (had_tail) { ps->set_setting(TAIL_KEY, prev_tail); } else { ps->clear(TAIL_KEY); }
		return;
	}
	{
		Scene scene(true, false, paged);
		const Ref<GaussianSplatRenderer> renderer = scene.failure.is_empty() ? scene.renderer() : Ref<GaussianSplatRenderer>();
		View view(target);
		const String failure = renderer.is_null() ? String("World3D did not obtain its shared renderer") : pump_until_active(scene.tree, renderer, view);
		const uint32_t root = renderer.is_valid() ? root_splats(renderer) : 0u;
		if (!failure.is_empty()) {
			FAIL(failure);
		} else if (!renderer->get_resource_state().hlod_streaming || root < 2) {
			FAIL("forcing premise: a streamed paged world whose root holds at least two splats (root ", root, ")");
		} else {
			const auto &state = renderer->get_resource_state();
			String reason;
			uint64_t selected = 0;
			CHECK_MESSAGE(renderer->test_hlod_validate_splat_budget(root, reason, &selected), "the root's own budget is refused (", reason, ")");
			CHECK_MESSAGE(selected == root, "the validation's cut holds ", selected, " splats, the root ", root);
			CHECK_FALSE_MESSAGE(renderer->test_hlod_validate_splat_budget(root - 1, reason), "one splat below the root is accepted");
			CHECK_MESSAGE(reason.begins_with("max_splats_below_coarsest_cut"), "key ", reason);
			renderer->set_max_splats(int(root));
			CHECK_MESSAGE(renderer->get_max_splats() == int(root), "the root's budget was refused (", state.max_splats_last_refusal, ")");
			for (int frame = 0; frame < 3; ++frame) {
				const int64_t lit = draw_world_rows(scene, renderer, view, target);
				CHECK_MESSAGE(lit > 0, "frame ", frame, ": the world's rows are not lit at the root's budget (", lit, ", reason ", state.hlod_reason, ")");
				const int64_t drawn = selected_splats(renderer);
				CHECK_MESSAGE((drawn > 0 && drawn <= int64_t(root)), "frame ", frame, ": selected ", drawn);
			}
			// M-c2-2 (the region refresh's capacity is the reserve, not max_splats): an object the tail takes is placed in place,
			// below a max_splats lowered under the reserve, and the bundle is not rebuilt (no capacity mismatch afterwards).
			const uint64_t builds = state.hlod_bundle_builds;
			GaussianSplatNode3D *object = memnew(GaussianSplatNode3D);
			object->set_splat_asset(object_asset());
			object->set_position(Vector3(0.0f, -1.5f, -4.0f));
			scene.tree->get_root()->add_child(object);
			// The node applies its own max_splat_count (at least GS_MIN_MAX_SPLAT_COUNT) to the renderer when it enters; the
			// root's budget is set again below the reserve before the frame that places it.
			renderer->set_max_splats(int(root));
			int frames = 0;
			const auto placed = TestGaussianSplatting::gs_pump_until([&]() {
				draw_world_rows(scene, renderer, view, target);
				return ++frames >= 3 && state.hlod_instance_region.row_splats >= 4u && state.hlod_frame_active;
			});
			CHECK_MESSAGE(placed.ready(), "the object never took the tail (row splats ", uint64_t(state.hlod_instance_region.row_splats), ", reason ",
					state.hlod_reason, ") ", placed.describe());
			for (int frame = 0; frame < 5; ++frame) { draw_world_rows(scene, renderer, view, target); }
			CHECK_MESSAGE((renderer->get_max_splats() == int(root) && uint32_t(root) < renderer->hlod_route_splat_reserve()),
					"forcing premise: max_splats ", renderer->get_max_splats(), " below the reserve ", renderer->hlod_route_splat_reserve());
			CHECK_MESSAGE(state.hlod_bundle_builds == builds, "the object in the tail rebuilt the bundle ", state.hlod_bundle_builds - builds,
					" times (", state.hlod_last_rebuild_reason, ")");
			CHECK_MESSAGE(state.hlod_relative_capacity >= renderer->hlod_route_splat_reserve(), "the bundle's capacity ", int64_t(state.hlod_relative_capacity),
					" fell below the reserve ", renderer->hlod_route_splat_reserve());
			scene.tree->get_root()->remove_child(object);
			memdelete(object);
			scene.tree->process(0.0);
		}
	}
	paged.unref();
	DirAccess::remove_absolute(path);
	if (had_tail) { ps->set_setting(TAIL_KEY, prev_tail); } else { ps->clear(TAIL_KEY); }
}

// N-c2-4 and owner decision 10. The world (64 leaves) is admitted with max_splats 8 (set before its first publication), so its
// splat reserve is the view's cap, 8. Raising max_splats above it builds a sort of the new reserve next to the old one when both fit the route's
// limit: the value is taken, the sort is new (RIDs, one sorter rebuild), and the world draws in every frame of the change.
// When the new sort does not fit next to the old one (the route limit lowered by the test hook), the value is refused with
// max_splats_above_route_reserve and the old sort stays. A quality preset is all-or-nothing: refused, none of its fields
// changes (max_splats, LOD, LOD bias, temporal coherence).
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: max_splats above the route's splat reserve builds the sort next to the old one or is refused, and a refused preset changes nothing") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	const Ref<GaussianSplatWorld> world = small_leaf_wall_world();
	if (world.is_null() || !world->has_hlod_tree()) { FAIL("the small-leaf fixture could not be baked"); return; }
	Scene scene(true, false, world);
	const Ref<GaussianSplatRenderer> renderer = scene.failure.is_empty() ? scene.renderer() : Ref<GaussianSplatRenderer>();
	if (renderer.is_null()) { FAIL("scene: ", scene.failure.is_empty() ? String("World3D did not obtain its shared renderer") : scene.failure); return; }
	// Before the world's first publication (no reserve yet: max_splats is set as before c2), so its admission fixes the
	// reserve from 8, the view's cap.
	renderer->set_max_splats(RESERVE_ADMITTED);
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const auto &state = renderer->get_resource_state();
	const uint32_t leaves = state.hlod_snapshot.is_valid() ? state.hlod_snapshot->leaf_count : 0u;
	if (renderer->get_max_splats() != RESERVE_ADMITTED || renderer->hlod_route_splat_reserve() != uint32_t(RESERVE_ADMITTED) ||
			leaves != SMALL_LEAF_WALL_SPLATS || root_splats(renderer) > uint32_t(RESERVE_ADMITTED)) {
		FAIL("forcing premise: max_splats ", RESERVE_ADMITTED, " and a reserve of ", RESERVE_ADMITTED, " for a world of ", SMALL_LEAF_WALL_SPLATS,
				" leaves (max_splats ", renderer->get_max_splats(), ", reserve ", renderer->hlod_route_splat_reserve(), ", leaves ", leaves,
				", root ", root_splats(renderer), ")");
		return;
	}
	// N-c2-0, the selector and not the root: with LOD off the only cut is every leaf, so one splat below the leaves is
	// refused although it holds the root many times; with LOD on the root's budget is the boundary.
	{
		String reason;
		CHECK_FALSE_MESSAGE(renderer->hlod_validate_splat_budget(leaves - 1, false, reason), "LOD off: one splat below the leaves is accepted");
		CHECK_MESSAGE(reason.begins_with("max_splats_below_coarsest_cut"), "LOD off key ", reason);
		CHECK_MESSAGE(renderer->hlod_validate_splat_budget(leaves, false, reason), "LOD off: the leaves' budget is refused (", reason, ")");
		CHECK_MESSAGE(renderer->hlod_validate_splat_budget(root_splats(renderer), true, reason), "LOD on: the root's budget is refused (", reason, ")");
		// The current pair again, so the objects' floor the frame reads is this world's at the current budget.
		CHECK(renderer->hlod_validate_splat_budget(uint64_t(renderer->get_max_splats()), renderer->get_lod_enabled(), reason));
		// c1 review m4: a sort growth is priced against the limit before it is allocated.
		const SortIdentity sort_now = SortIdentity::of(renderer);
		CHECK_MESSAGE(renderer->hlod_sort_growth_fits(SMALL_LEAF_WALL_SPLATS), "a growth to the leaves does not fit the real limit");
		// Review D3: the limit between live and live + the whole new sort. Old + new is priced (the old sort is freed only after
		// the frames in flight), so a growth that fits only as new - old is refused, and exactly live + new fits.
		uint64_t live = 0, new_sort = 0;
		if (!renderer->get_hlod_owned_byte_upper_bound(live) ||
				!renderer->get_subsystem_state().sorting_pipeline->estimate_buffer_bytes(SMALL_LEAF_WALL_SPLATS, new_sort) || new_sort < 2) {
			FAIL("forcing premise: the live bytes and the new sort's bytes are measurable (new sort ", new_sort, ")");
			return;
		}
		renderer->test_set_hlod_route_limit_override(int64_t(live + new_sort - 1));
		CHECK_FALSE_MESSAGE(renderer->hlod_sort_growth_fits(SMALL_LEAF_WALL_SPLATS), "a growth one byte over live + new is priced as fitting");
		renderer->test_set_hlod_route_limit_override(int64_t(live + new_sort));
		CHECK_MESSAGE(renderer->hlod_sort_growth_fits(SMALL_LEAF_WALL_SPLATS), "a growth of exactly live + new is refused");
		renderer->test_set_hlod_route_limit_override(0);
		CHECK_MESSAGE(SortIdentity::of(renderer).same(sort_now), "pricing a growth allocated a sort");
	}
	const SortIdentity sort_before = SortIdentity::of(renderer);

	// N-c2-4: a refused preset changes none of its fields.
	{
		auto &culler = renderer->get_subsystem_state().gpu_culler->get_config();
		culler.temporal_coherence = true;
		const float bias = renderer->get_lod_bias();
		const bool lod = renderer->get_lod_enabled();
		renderer->set_lod_bias(bias == 1.25f ? 1.75f : 1.25f); // Not a preset's bias.
		const float bias_set = renderer->get_lod_bias();
		renderer->test_set_hlod_route_limit_override(1); // No sort fits next to the old one.
		renderer->set_quality_preset("performance"); // 250000 splats, LOD bias 1.5, no temporal coherence.
		renderer->test_set_hlod_route_limit_override(0);
		CHECK_MESSAGE(renderer->get_max_splats() == RESERVE_ADMITTED, "the refused preset set max_splats ", renderer->get_max_splats());
		CHECK_MESSAGE(renderer->get_lod_bias() == bias_set, "the refused preset set the LOD bias ", renderer->get_lod_bias());
		CHECK_MESSAGE(renderer->get_lod_enabled() == lod, "the refused preset changed LOD");
		CHECK_MESSAGE(culler.temporal_coherence, "the refused preset turned temporal coherence off");
		CHECK_MESSAGE(state.max_splats_last_refusal == String("quality_preset:max_splats_above_route_reserve"), "key ", state.max_splats_last_refusal);
		CHECK_MESSAGE(SortIdentity::of(renderer).same(sort_before), "the refused preset rebuilt the sort");
		renderer->set_lod_bias(bias);
	}
	// Decision 10, refused: the new sort and the bundle of the new reserve do not fit next to the old ones (review D1, D3: the
	// limit lies between live and live + what the raise adds, one byte short of it; the whole new sort is part of it, and so
	// are the candidate bundle's tables).
	{
		const uint64_t refusals = state.max_splats_refusals;
		uint32_t new_reserve = 0;
		const uint64_t required = renderer->test_hlod_reserve_growth_required(RESERVE_ADMITTED + 4, new_reserve);
		uint64_t live = 0, new_sort = 0;
		if (!renderer->get_hlod_owned_byte_upper_bound(live) || new_reserve <= uint32_t(RESERVE_ADMITTED) ||
				!renderer->get_subsystem_state().sorting_pipeline->estimate_buffer_bytes(new_reserve, new_sort) || required <= live) {
			FAIL("forcing premise: a raise above the reserve that adds bytes (reserve ", new_reserve, ", live ", live, ", required ", required, ")");
			return;
		}
		CHECK_MESSAGE(required >= live + new_sort, "the whole new sort is not priced (required ", required, ", live ", live, ", new sort ", new_sort, ")");
		// The frame scratch's growth (TileRenderer's reservation, read independently) is priced too; what is left above it is the
		// candidate bundle's tables.
		uint64_t scratch_new = 0, scratch_old = 0, per_record = 0;
		TileRenderer::get_hlod_scratch_reservation(new_reserve, scratch_new, per_record);
		TileRenderer::get_hlod_scratch_reservation(MAX<uint32_t>(state.hlod_relative_capacity, 1u), scratch_old, per_record);
		const uint64_t scratch_growth = scratch_new > scratch_old ? scratch_new - scratch_old : 0u;
		CHECK_MESSAGE(required > live + new_sort + scratch_growth, "the new reserve's bundle is not priced (required ", required,
				", live + new sort + scratch growth ", live + new_sort + scratch_growth, ")");
		renderer->test_set_hlod_route_limit_override(int64_t(required - 1));
		renderer->set_max_splats(RESERVE_ADMITTED + 4);
		renderer->test_set_hlod_route_limit_override(0);
		CHECK_MESSAGE(renderer->get_max_splats() == RESERVE_ADMITTED, "max_splats above the reserve was set although no sort fits: ", renderer->get_max_splats());
		CHECK_MESSAGE(state.max_splats_last_refusal == String("max_splats_above_route_reserve"), "key ", state.max_splats_last_refusal);
		CHECK_MESSAGE(state.max_splats_refusals == refusals + 1, "refusals +", state.max_splats_refusals - refusals);
		CHECK_MESSAGE(renderer->hlod_route_splat_reserve() == uint32_t(RESERVE_ADMITTED), "the reserve moved: ", renderer->hlod_route_splat_reserve());
		CHECK_MESSAGE(SortIdentity::of(renderer).same(sort_before), "the refused value rebuilt the sort");
		const int64_t lit = draw_world_rows(scene, renderer, view, target);
		CHECK_MESSAGE(lit > 0, "the world stopped drawing after the refusal (", lit, ", reason ", state.hlod_reason, ")");
	}
	// Review D3: the lod_off setter path. LOD off is the leaves cut (64 splats); at max_splats 8 the switch is refused with its
	// key, LOD stays on, the world keeps drawing, and the repetition is latched (one refusal for three calls).
	{
		const uint64_t refusals = state.max_splats_refusals;
		for (int repeat = 0; repeat < 3; ++repeat) { renderer->set_lod_enabled(false); }
		CHECK_MESSAGE(renderer->get_lod_enabled(), "LOD was switched off although max_splats cannot hold the leaves");
		CHECK_MESSAGE(state.max_splats_last_refusal.begins_with("lod_off:max_splats_below_coarsest_cut"), "key ", state.max_splats_last_refusal);
		CHECK_MESSAGE(state.max_splats_refusals == refusals + 1, "refusals +", state.max_splats_refusals - refusals, " for three identical calls");
		CHECK_MESSAGE(SortIdentity::of(renderer).same(sort_before), "the refused switch rebuilt the sort");
		const int64_t lit = draw_world_rows(scene, renderer, view, target);
		CHECK_MESSAGE(lit > 0, "the world stopped drawing after the refused switch (", lit, ", reason ", state.hlod_reason, ")");
	}
	// Decision 10, built next to the old sort: taken, a new sort, and the world draws in every frame until the new bundle stands.
	{
		const uint64_t beside = state.hlod_route_splat_reserve_beside_builds;
		const uint64_t builds = state.hlod_bundle_builds;
		renderer->set_max_splats(int(SMALL_LEAF_WALL_SPLATS));
		CHECK_MESSAGE(renderer->get_max_splats() == int(SMALL_LEAF_WALL_SPLATS), "max_splats ", SMALL_LEAF_WALL_SPLATS, " was refused (", state.max_splats_last_refusal, ")");
		CHECK_MESSAGE(renderer->hlod_route_splat_reserve() >= SMALL_LEAF_WALL_SPLATS, "the reserve did not grow: ", renderer->hlod_route_splat_reserve());
		CHECK_MESSAGE(state.hlod_route_splat_reserve_beside_builds == beside + 1, "builds next to the old sort +",
				state.hlod_route_splat_reserve_beside_builds - beside);
		const SortIdentity sort_after = SortIdentity::of(renderer);
		CHECK_MESSAGE((sort_after.keys != sort_before.keys && sort_after.indices != sort_before.indices), "the sort's buffers were not replaced");
		CHECK_MESSAGE(sort_after.rebuilds == sort_before.rebuilds + 1, "sorter rebuilds +", sort_after.rebuilds - sort_before.rebuilds);
		// #980: the published instance contract names the new sort before any frame runs (the old buffers are freed).
		CHECK_MESSAGE((renderer->get_instance_pipeline_buffers().sort_key_buffer == sort_after.keys &&
							  renderer->get_instance_pipeline_buffers().sort_value_buffer == sort_after.indices),
				"the published contract still names the old sort");
		int frames = 0, worldless = 0;
		const auto regrown = TestGaussianSplatting::gs_pump_until([&]() {
			const int64_t lit = draw_world_rows(scene, renderer, view, target);
			if (lit <= 0 || state.hlod_world_draw_records == 0) { ++worldless; }
			++frames;
			return state.hlod_bundle_builds > builds && state.hlod_frame_active && state.hlod_reason == String("active") &&
					state.hlod_relative_capacity >= SMALL_LEAF_WALL_SPLATS;
		});
		CHECK_MESSAGE(regrown.ready(), "the world's bundle never took the grown reserve (reason ", state.hlod_reason, ", builds +",
				state.hlod_bundle_builds - builds, ", capacity ", int64_t(state.hlod_relative_capacity), ") ", regrown.describe());
		CHECK_MESSAGE(worldless == 0, worldless, " of ", frames, " frames drew no world while the reserve grew");
		// Review D2: the raise reaches the bundle through the contract check's capacity branch.
		CHECK_MESSAGE(state.hlod_last_rebuild_reason.ends_with(":capacity"), "the grown bundle was rebuilt for ", state.hlod_last_rebuild_reason);
		// Review D1: the grown bundle was priced with the raise, so it is built once and stays: no rebuild per frame after it.
		const uint64_t builds_grown = state.hlod_bundle_builds;
		for (int frame = 0; frame < 10; ++frame) { draw_world_rows(scene, renderer, view, target); }
		CHECK_MESSAGE(state.hlod_bundle_builds == builds_grown, "the bundle was rebuilt ", state.hlod_bundle_builds - builds_grown,
				" times in 10 frames after the raise (", state.hlod_last_rebuild_reason, ")");
	}
	// Review M1: the lod_off latch armed at max_splats 8 is released by the accepted raise; the leaves fit now, the same switch is
	// taken.
	renderer->set_lod_enabled(false);
	CHECK_MESSAGE(!renderer->get_lod_enabled(), "LOD off was refused after max_splats rose to the leaves (", state.max_splats_last_refusal, ")");
	// Review M1: a LOD change releases a max_splats latch. With LOD off 32 is below the leaves: refused and latched (the repeat is
	// free); with LOD on again the same 32 is taken.
	{
		const uint64_t refusals = state.max_splats_refusals;
		renderer->set_max_splats(32);
		renderer->set_max_splats(32);
		CHECK_MESSAGE(renderer->get_max_splats() == int(SMALL_LEAF_WALL_SPLATS), "LOD off: 32 was set below the leaves");
		CHECK_MESSAGE(state.max_splats_refusals == refusals + 1, "LOD off: refusals +", state.max_splats_refusals - refusals, " for two identical calls");
		renderer->set_lod_enabled(true);
		renderer->set_max_splats(32);
		CHECK_MESSAGE(renderer->get_max_splats() == 32, "LOD on: 32 is still refused by the latch of LOD off (", state.max_splats_last_refusal, ")");
	}
	// N-c2-1/N-c2-2 (review D3), on a world whose leaves exceed the budget: lowering and raising max_splats inside the reserve
	// changes the frame's cut (fewer splats at a smaller budget) and rebuilds nothing.
	{
		const SortIdentity sort_now = SortIdentity::of(renderer);
		const uint64_t builds = state.hlod_bundle_builds;
		int64_t drawn_at[4] = { -1, -1, -1, -1 };
		const int budgets[4] = { 48, 16, 17, 32 };
		for (int i = 0; i < 4; ++i) {
			const String what = vformat("max_splats %d", budgets[i]);
			renderer->set_max_splats(budgets[i]);
			CHECK_MESSAGE(renderer->get_max_splats() == budgets[i], what, ": not taken (", state.max_splats_last_refusal, ")");
			for (int frame = 0; frame < 3; ++frame) {
				const int64_t lit = draw_world_rows(scene, renderer, view, target);
				CHECK_MESSAGE(lit > 0, what, " frame ", frame, ": the world's rows are not lit (", lit, ", reason ", state.hlod_reason, ")");
				drawn_at[i] = selected_splats(renderer);
				CHECK_MESSAGE((drawn_at[i] > 0 && drawn_at[i] <= budgets[i]), what, " frame ", frame, ": selected ", drawn_at[i]);
			}
		}
		CHECK_MESSAGE(drawn_at[1] < drawn_at[0], "the cut did not get coarser from 48 to 16 (", drawn_at[0], " -> ", drawn_at[1], ")");
		CHECK_MESSAGE(drawn_at[1] < int64_t(SMALL_LEAF_WALL_SPLATS), "16 drew every leaf");
		CHECK_MESSAGE(SortIdentity::of(renderer).same(sort_now), "a max_splats change inside the reserve rebuilt the sort");
		CHECK_MESSAGE(state.hlod_bundle_builds == builds, "a max_splats change inside the reserve rebuilt the bundle ",
				state.hlod_bundle_builds - builds, " times (", state.hlod_last_rebuild_reason, ")");
	}
	// Review M1, residency: a latch armed under one residency holds only under it. The whole-tree world's residency key is
	// constant, so the change is simulated on the latch's recorded key; the next frame releases it and the same switch is asked
	// again (counted again).
	{
		const uint64_t refusals = state.max_splats_refusals;
		renderer->set_lod_enabled(false); // 32 cannot hold the 64 leaves.
		renderer->set_lod_enabled(false);
		CHECK_MESSAGE(renderer->get_lod_enabled(), "LOD off was taken below the leaves");
		CHECK_MESSAGE(state.max_splats_refusals == refusals + 1, "refusals +", state.max_splats_refusals - refusals, " for two identical calls");
		using ResourceState = std::remove_const_t<std::remove_reference_t<decltype(state)>>;
		const_cast<ResourceState &>(state).max_splats_latch_residency ^= 1u;
		draw_world_rows(scene, renderer, view, target);
		renderer->set_lod_enabled(false);
		CHECK_MESSAGE(state.max_splats_refusals == refusals + 2, "a latch of another residency still held (refusals +",
				state.max_splats_refusals - refusals, ")");
		draw_world_rows(scene, renderer, view, target);
		renderer->set_lod_enabled(false);
		CHECK_MESSAGE(state.max_splats_refusals == refusals + 2, "the latch of the current residency did not hold (refusals +",
				state.max_splats_refusals - refusals, ")");
		// Final review M-B: an accepted preset raises max_splats past the leaves, so the latched LOD-off refusal no longer
		// holds: the same switch is asked again and taken.
		renderer->set_quality_preset("performance");
		CHECK_MESSAGE(renderer->get_max_splats() == 250000, "the preset was not taken (", state.max_splats_last_refusal, ")");
		renderer->set_lod_enabled(false);
		CHECK_MESSAGE(!renderer->get_lod_enabled(), "LOD off stayed refused after a preset that holds every leaf (refusals +",
				state.max_splats_refusals - refusals, ")");
		CHECK_MESSAGE(state.max_splats_refusals == refusals + 2, "LOD off was refused again after the preset");
		const int64_t lit = draw_world_rows(scene, renderer, view, target);
		CHECK_MESSAGE(lit > 0, "the leaves cut after the preset is not lit (", lit, ", reason ", state.hlod_reason, ")");
	}
}

// Review MED-2, M2 and M3, on the small-leaf world admitted at max_splats 8 (reserve 8) and lowered to its root + the object.
// - MED-2: an object spawned inside the reserve rebuilds no sort (RIDs, sorter rebuilds, buffer allocations, depth shader
//   creations) and the world draws in every frame of the spawn.
// - M2: a refused raise (its validation runs, its sort does not fit) leaves the objects' floor alone: the object draws with
//   the same records and lit pixels after it as before. Before the fix the refused value's validation took the floor's slot,
//   the floor fell back to half the budget and the object (drawn whole or not at all) vanished.
// - M3: a resubmission of the same world whose larger max_splats does not fit next to the old bundle is refused before any
//   setter runs: max_splats, the LOD bias and the view cap stay, the refusal names the contract and its key.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: an object inside the splat reserve rebuilds no sort, and refused raises keep the objects' floor and the contract's fields") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	const Ref<GaussianSplatWorld> world = small_leaf_wall_world();
	if (world.is_null() || !world->has_hlod_tree()) { FAIL("the small-leaf fixture could not be baked"); return; }
	Scene scene(true, false, world);
	const Ref<GaussianSplatRenderer> renderer = scene.failure.is_empty() ? scene.renderer() : Ref<GaussianSplatRenderer>();
	if (renderer.is_null()) { FAIL("scene: ", scene.failure.is_empty() ? String("World3D did not obtain its shared renderer") : scene.failure); return; }
	renderer->set_max_splats(RESERVE_ADMITTED);
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const auto &state = renderer->get_resource_state();
	const uint32_t root = root_splats(renderer);
	const int tight = int(root) + 4; // The root and the object's four splats.
	if (renderer->hlod_route_splat_reserve() != uint32_t(RESERVE_ADMITTED) || root == 0 || tight > RESERVE_ADMITTED) {
		FAIL("forcing premise: a reserve of ", RESERVE_ADMITTED, " and a root of at most ", RESERVE_ADMITTED - 4, " splats (reserve ",
				renderer->hlod_route_splat_reserve(), ", root ", root, ")");
		return;
	}
	renderer->set_max_splats(tight);
	if (renderer->get_max_splats() != tight || renderer->hlod_world_min_splats() != root) {
		FAIL("forcing premise: max_splats ", tight, " with the root as the world's floor (max_splats ", renderer->get_max_splats(),
				", floor ", int64_t(renderer->hlod_world_min_splats()), ")");
		return;
	}
	const SortIdentity sort_before = SortIdentity::of(renderer);
	GaussianSplatNode3D *object = memnew(GaussianSplatNode3D);
	object->set_splat_asset(object_asset());
	object->set_position(Vector3(0.0f, -1.5f, -4.0f));
	scene.tree->get_root()->add_child(object);
	int frames = 0, worldless = 0;
	int64_t object_lit = 0;
	const auto pump_frame = [&]() {
		scene.tree->process(0.0);
		if (!target.clear_to_black()) { return false; }
		renderer->render_scene_instance(&view.render);
		end_frame(renderer);
		if (lit_pixels_in_rows(target, WORLD_ROWS_BEGIN, WORLD_ROWS_END) <= 0 || state.hlod_world_draw_records == 0) { ++worldless; }
		object_lit = lit_pixels_in_rows(target, OBJECT_ROWS_BEGIN, OBJECT_ROWS_END);
		++frames;
		return true;
	};
	const auto spawned = TestGaussianSplatting::gs_pump_until([&]() {
		return pump_frame() && state.hlod_frame_active && state.hlod_instance_draw_records > 0 && object_lit > 0;
	});
	if (!spawned.ready()) {
		FAIL("the object inside the reserve never drew (reason ", state.hlod_reason, ", records ", int64_t(state.hlod_instance_draw_records),
				", lit ", object_lit, ") ", spawned.describe());
	} else {
		const SortIdentity sort_spawned = SortIdentity::of(renderer);
		CHECK_MESSAGE(sort_spawned.same(sort_before), "the spawn inside the reserve rebuilt the sort (rebuilds +", sort_spawned.rebuilds - sort_before.rebuilds,
				", allocations +", sort_spawned.allocations - sort_before.allocations, ", depth shaders +", sort_spawned.depth_shaders - sort_before.depth_shaders, ")");
		CHECK_MESSAGE(worldless == 0, worldless, " of ", frames, " frames drew no world during the spawn");
		CHECK_MESSAGE(renderer->hlod_route_splat_reserve() == uint32_t(RESERVE_ADMITTED), "the spawn moved the reserve");
		for (int frame = 0; frame < 3; ++frame) { pump_frame(); }
		const uint64_t records_before = state.hlod_instance_draw_records;
		const int64_t lit_before = object_lit;
		const uint64_t floor_before = renderer->hlod_world_min_splats();
		// M2: a raise whose validation runs (the root holds it) but whose sort does not fit.
		const uint64_t refusals = state.max_splats_refusals;
		renderer->test_set_hlod_route_limit_override(1);
		renderer->set_max_splats(int(SMALL_LEAF_WALL_SPLATS));
		renderer->test_set_hlod_route_limit_override(0);
		CHECK_MESSAGE(state.max_splats_refusals == refusals + 1, "the raise was not refused (", state.max_splats_last_refusal, ")");
		CHECK_MESSAGE(renderer->get_max_splats() == tight, "the refused raise set max_splats ", renderer->get_max_splats());
		CHECK_MESSAGE(renderer->hlod_world_min_splats() == floor_before, "the refused raise moved the objects' floor ", floor_before, " -> ",
				int64_t(renderer->hlod_world_min_splats()));
		for (int frame = 0; frame < 3; ++frame) {
			pump_frame();
			CHECK_MESSAGE(state.hlod_instance_draw_records == records_before, "frame ", frame, ": object records ", records_before, " -> ",
					int64_t(state.hlod_instance_draw_records), " after the refused raise");
			CHECK_MESSAGE(object_lit == lit_before, "frame ", frame, ": object lit pixels ", lit_before, " -> ", object_lit, " after the refused raise");
		}
		CHECK_MESSAGE(worldless == 0, worldless, " of ", frames, " frames drew no world");
		// M3: the same snapshot resubmitted (the director's runtime-state restore, the same admission as
		// apply_world_submission_contract) with a larger max_splats that does not fit next to the old bundle. A node's own
		// resubmission captures a new snapshot (a new world, its own first admission), so the restore is the same-snapshot path.
		const float bias = renderer->get_lod_bias();
		GaussianSplatRenderer::WorldSubmissionRuntimeStateSnapshot resubmission = renderer->snapshot_world_submission_runtime_state();
		resubmission.max_splats = int(SMALL_LEAF_WALL_SPLATS) * 64;
		renderer->set_lod_bias(bias == 1.25f ? 1.75f : 1.25f); // Not the contract's bias: a setter of the contract would put it back.
		const float bias_set = renderer->get_lod_bias();
		const int view_cap = state.hlod_view_splat_cap;
		const int view_cap_clamped = state.hlod_view_splat_cap_clamped;
		const Ref<GaussianSplatHlodRuntimeData> snapshot = state.hlod_snapshot;
		const uint64_t contract_refusals = state.max_splats_refusals;
		if (resubmission.hlod_snapshot != snapshot || snapshot.is_null()) { FAIL("forcing premise: the restore carries the installed snapshot"); }
		renderer->test_set_hlod_route_limit_override(1);
		const Error restored = renderer->restore_world_submission_runtime_state(resubmission);
		renderer->test_set_hlod_route_limit_override(0);
		CHECK_MESSAGE(restored == ERR_INVALID_PARAMETER, "the refused resubmission returned ", int(restored));
		CHECK_MESSAGE(state.hlod_snapshot == snapshot, "the refused resubmission replaced the snapshot");
		CHECK_MESSAGE(state.max_splats_refusals > contract_refusals, "the resubmission was not refused");
		CHECK_MESSAGE(state.max_splats_last_refusal == String("world_contract:max_splats_above_route_reserve"), "key ", state.max_splats_last_refusal);
		CHECK_MESSAGE(renderer->get_max_splats() == tight, "the refused contract set max_splats ", renderer->get_max_splats());
		CHECK_MESSAGE(renderer->get_lod_bias() == bias_set, "the refused contract set the LOD bias ", renderer->get_lod_bias());
		CHECK_MESSAGE((state.hlod_view_splat_cap == view_cap && state.hlod_view_splat_cap_clamped == view_cap_clamped),
				"the refused contract moved the view cap (", view_cap, "/", view_cap_clamped, " -> ", state.hlod_view_splat_cap, "/",
				state.hlod_view_splat_cap_clamped, ")");
		pump_frame();
		CHECK_MESSAGE(worldless == 0, "the world stopped drawing after the refused contract (reason ", state.hlod_reason, ")");
		CHECK_MESSAGE(SortIdentity::of(renderer).same(sort_before), "a refusal rebuilt the sort");
		renderer->set_lod_bias(bias);
	}
	scene.tree->get_root()->remove_child(object);
	memdelete(object);
	scene.tree->process(0.0);
}

// N-c2-5: a world submission whose max_splats its world's coarsest cut cannot hold is refused BEFORE anything of it is
// installed: the old world keeps drawing (its rows lit, its snapshot installed), max_splats keeps its value, and the refusal
// names the contract and its key.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: a world submission whose max_splats is below its coarsest cut is refused and the old world keeps drawing") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(true, false);
	const Ref<GaussianSplatRenderer> renderer = scene.failure.is_empty() ? scene.renderer() : Ref<GaussianSplatRenderer>();
	if (renderer.is_null()) { FAIL("scene: ", scene.failure.is_empty() ? String("World3D did not obtain its shared renderer") : scene.failure); return; }
	View view(target);
	// The node's smallest cap and LOD off: the five-splat world holds its leaves cut under it.
	scene.world_node->set_lod_enabled(false);
	scene.world_node->set_max_splat_count(1000);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const auto &state = renderer->get_resource_state();
	const Ref<GaussianSplatHlodRuntimeData> old_snapshot = state.hlod_snapshot;
	const int old_max = renderer->get_max_splats();
	const uint64_t refusals = state.max_splats_refusals;
	if (old_snapshot.is_null() || renderer->get_lod_enabled()) { FAIL("forcing premise: the first world draws with LOD off"); return; }
	const uint64_t builds = state.hlod_bundle_builds;
	const SortIdentity sort_before = SortIdentity::of(renderer);
	// The next world has 1100 leaves; with LOD off its cut is every leaf, which the contract's 1000 splats cannot hold.
	scene.world_node->set_world(big_wall_world());
	scene.world_node->apply_world();
	for (int frame = 0; frame < 4; ++frame) {
		const int64_t lit = draw_world_rows(scene, renderer, view, target);
		CHECK_MESSAGE(lit > 0, "frame ", frame, ": the old world stopped drawing (", lit, ", reason ", state.hlod_reason, ")");
		CHECK_MESSAGE(state.hlod_snapshot == old_snapshot, "frame ", frame, ": the refused world's snapshot was installed");
	}
	// Checked before anything was installed: the old bundle and its sort were never released, so nothing was rebuilt.
	CHECK_MESSAGE(state.hlod_bundle_builds == builds, "the refused submission rebuilt the bundle (", builds, " -> ", state.hlod_bundle_builds, ")");
	CHECK_MESSAGE(SortIdentity::of(renderer).same(sort_before), "the refused submission rebuilt the sort");
	CHECK_MESSAGE(renderer->get_max_splats() == old_max, "max_splats moved to ", renderer->get_max_splats());
	CHECK_MESSAGE(state.max_splats_refusals > refusals, "the refused submission was not counted");
	CHECK_MESSAGE(state.max_splats_last_refusal == String("world_contract:max_splats_below_coarsest_cut"), "key ", state.max_splats_last_refusal);
}

// M-c2-4 (objects-only wiring): without a world, the objects-only bundle is sized from its splat reserve, so a max_splats
// change inside it rebuilds neither the bundle nor the sort, and the objects keep drawing.
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree][RequiresGPU] present target: a max_splats change inside the objects-only bundle's splat reserve rebuilds nothing") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("SceneDirectorSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(false, true);
	const Ref<GaussianSplatRenderer> renderer = scene.failure.is_empty() ? scene.renderer() : Ref<GaussianSplatRenderer>();
	if (renderer.is_null()) { FAIL("scene: ", scene.failure.is_empty() ? String("the node did not obtain its renderer") : scene.failure); return; }
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const auto &state = renderer->get_resource_state();
	if (!state.hlod_objects_only || renderer->hlod_route_splat_reserve() == 0) { FAIL("forcing premise: an objects-only bundle with a splat reserve"); return; }
	const SortIdentity sort_before = SortIdentity::of(renderer);
	const uint64_t builds = state.hlod_bundle_builds;
	for (const int budget : { 4, 6, 9 }) { // The object's four splats fit each (an object is drawn whole or not at all).
		const String what = vformat("max_splats %d", budget);
		renderer->set_max_splats(budget);
		CHECK_MESSAGE(renderer->get_max_splats() == budget, what, ": refused (", state.max_splats_last_refusal, ")");
		for (int frame = 0; frame < 2; ++frame) {
			scene.tree->process(0.0);
			if (!target.clear_to_black()) { FAIL("the present target could not be cleared"); return; }
			renderer->render_scene_instance(&view.render);
			end_frame(renderer);
			CHECK_MESSAGE(target.count_lit_pixels() > 0, what, " frame ", frame, ": the objects are not drawn (reason ", state.hlod_reason, ")");
		}
		CHECK_MESSAGE(state.hlod_bundle_builds == builds, what, ": the objects-only bundle was rebuilt ", state.hlod_bundle_builds - builds,
				" times (", state.hlod_last_rebuild_reason, ")");
		CHECK_MESSAGE(SortIdentity::of(renderer).same(sort_before), what, ": the sort was rebuilt");
	}
	// M-c2-4 (the objects-only publication's capacity is the reserve, not max_splats): a second object changes the asset set, so
	// the region is packed anew at max_splats 4, below the reserve: with the capacity of the reserve, once, and it stays current
	// after it. Since #2048 the bundle takes the object in and is not rebuilt.
	const uint32_t reserve = renderer->hlod_route_splat_reserve();
	GaussianSplatNode3D *second = memnew(GaussianSplatNode3D);
	second->set_splat_asset(object_asset());
	second->set_position(Vector3(0.5f, 0.0f, -4.0f));
	scene.tree->get_root()->add_child(second);
	renderer->set_max_splats(4); // The node applied its own max_splat_count when it entered.
	const auto pump = [&]() {
		scene.tree->process(0.0);
		if (!target.clear_to_black()) { return false; }
		renderer->render_scene_instance(&view.render);
		end_frame(renderer);
		return true;
	};
	const uint64_t extensions_second = state.hlod_instance_region_extensions;
	const auto rebuilt = TestGaussianSplatting::gs_pump_until([&]() {
		return pump() && state.hlod_instance_region_extensions > extensions_second && state.hlod_frame_active;
	});
	CHECK_MESSAGE(rebuilt.ready(), "the second object did not extend the objects-only bundle (reason ", state.hlod_reason, ") ", rebuilt.describe());
	const uint64_t builds_after = state.hlod_bundle_builds;
	for (int frame = 0; frame < 5; ++frame) { pump(); }
	CHECK_MESSAGE((renderer->get_max_splats() == 4 && reserve > 4u), "forcing premise: max_splats ", renderer->get_max_splats(), " below the reserve ", reserve);
	CHECK_MESSAGE(state.hlod_bundle_builds == builds_after, "the objects-only bundle was rebuilt ", state.hlod_bundle_builds - builds_after,
			" more times in 5 frames (", state.hlod_last_rebuild_reason, ")");
	CHECK_MESSAGE((builds_after == builds && state.hlod_instance_region_extensions == extensions_second + 1), "builds ", builds_after - builds, ", extensions ",
			state.hlod_instance_region_extensions - extensions_second);
	CHECK_MESSAGE(state.hlod_relative_capacity >= reserve, "the rebuilt bundle's capacity ", int64_t(state.hlod_relative_capacity), " is below the reserve ", reserve);
	scene.tree->get_root()->remove_child(second);
	memdelete(second);
	scene.tree->process(0.0);
}

// Final review M-A: the world's floor counts only for the reserve of its own key, and the latch takes the floor the capacity was
// sized with. The scene: a world joins an objects-only bundle whose object is above half the view cap, and nothing rebuilds after
// the join. Numbers: C = 1200 (nodes allow no less than 1000; not a power of two, so a half-floor reserve pad(5/4 x (64 + 600))
// = 1024 would stay below C), one object of 1000 splats (> C/2, and 64 + 1000 > 1024). The join itself sizes the world without a
// prepared bundle, so the two faults are checked on simulated state at the end (see there).
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: a world joining an objects-only bundle latches the floor its splat reserve was sized with and rebuilds nothing after") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	static const int VIEW_CAP = 1200;
	static const uint32_t OBJECT_SPLATS = 1000;
	Scene scene(false, true);
	const Ref<GaussianSplatRenderer> renderer = scene.failure.is_empty() ? scene.renderer() : Ref<GaussianSplatRenderer>();
	if (renderer.is_null()) { FAIL("scene: ", scene.failure.is_empty() ? String("the node did not obtain its renderer") : scene.failure); return; }
	scene.object->set_splat_asset(object_asset(OBJECT_SPLATS));
	scene.object->set_max_splat_count(VIEW_CAP); // The node's own value is applied to the shared renderer too.
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const auto &state = renderer->get_resource_state();
	if (!state.hlod_objects_only || renderer->hlod_route_splat_reserve() == 0) { FAIL("forcing premise: an objects-only bundle with a splat reserve"); return; }
	const Ref<GaussianSplatWorld> world = small_leaf_wall_world();
	if (world.is_null() || !world->has_hlod_tree()) { FAIL("the small-leaf fixture could not be baked"); return; }
	GaussianSplatWorld3D *world_node = memnew(GaussianSplatWorld3D);
	world_node->set_auto_apply_on_ready(false);
	world_node->set_max_splat_count(VIEW_CAP);
	world_node->set_world(world);
	scene.tree->get_root()->add_child(world_node);
	scene.tree->process(0.0);
	world_node->apply_world();
	const auto remove_world = [&]() {
		scene.tree->get_root()->remove_child(world_node);
		memdelete(world_node);
		scene.tree->process(0.0);
	};
	if (world_node->get_renderer() != renderer) { remove_world(); FAIL("forcing premise: the world and the object share one renderer"); return; }
	const auto pump = [&]() {
		scene.tree->process(0.0);
		if (!target.clear_to_black()) { return false; }
		renderer->render_scene_instance(&view.render);
		end_frame(renderer);
		return true;
	};
	const auto joined = TestGaussianSplatting::gs_pump_until([&]() {
		return pump() && state.hlod_frame_active && !state.hlod_objects_only && state.hlod_world_draw_records > 0 &&
				state.hlod_instance_draw_records > 0;
	});
	if (!joined.ready()) {
		FAIL("the world and its object never drew together (reason ", state.hlod_reason, ", objects-only ", state.hlod_objects_only,
				", world records ", int64_t(state.hlod_world_draw_records), ", object records ", int64_t(state.hlod_instance_draw_records), ") ",
				joined.describe());
		remove_world();
		return;
	}
	const uint32_t view_cap = renderer->get_hlod_view_splat_cap();
	const uint64_t floor = renderer->hlod_world_min_splats();
	if (view_cap != uint32_t(VIEW_CAP) || floor == gs_hlod_bundle::WORLD_MIN_UNKNOWN || floor * 2u >= uint64_t(VIEW_CAP)) {
		FAIL("forcing premise: view cap ", VIEW_CAP, " and a validated floor below half of it (cap ", view_cap, ", floor ", int64_t(floor), ")");
		remove_world();
		return;
	}
	const uint32_t reserve = renderer->hlod_route_splat_reserve();
	const uint32_t need = gs_hlod_bundle::reserve_need(state.hlod_snapshot->leaf_count, renderer->get_max_splats(), view_cap,
			state.hlod_instance_region, true, floor);
	CHECK_MESSAGE(need <= reserve, "the objects' share under the latched floor ", int64_t(floor), " needs ", need, " splats, above the reserve ", reserve);
	CHECK_MESSAGE(state.hlod_route_splat_reserve_world_min == floor, "the latched floor ", int64_t(state.hlod_route_splat_reserve_world_min),
			" is not the floor the frame uses ", int64_t(floor));
	const uint64_t builds = state.hlod_bundle_builds;
	const SortIdentity sort_joined = SortIdentity::of(renderer);
	for (int frame = 0; frame < 10; ++frame) {
		pump();
		CHECK_MESSAGE((state.hlod_frame_active && state.hlod_world_draw_records > 0 && state.hlod_instance_draw_records > 0), "frame ", frame,
				": the world or its object stopped drawing (reason ", state.hlod_reason, ")");
	}
	CHECK_MESSAGE(state.hlod_bundle_builds == builds, "the bundle was rebuilt ", state.hlod_bundle_builds - builds, " times after the world joined (",
			state.hlod_last_rebuild_reason, ")");
	CHECK_MESSAGE(SortIdentity::of(renderer).same(sort_joined), "the sort was rebuilt after the world joined");
	// The join above drops the objects-only bundle before the world is sized (no prepared bundle, so the world is sized with its
	// validated floor and the reserve is C): it does not reach the two faults M-A names. Both are checked here on simulated state,
	// like the latch's residency case: the world keeps its bundle, only the reserve's latched floor is set.
	using ResourceState = std::remove_const_t<std::remove_reference_t<decltype(state)>>;
	ResourceState &mutable_state = const_cast<ResourceState &>(state);
	const bool lod = renderer->get_lod_enabled();
	const uint64_t world_key = renderer->hlod_prepared_reserve_key();
	const uint64_t validated = renderer->hlod_world_min_validated(lod);
	const uint64_t other_key = world_key + 1u == GaussianSplatRenderer::HLOD_OBJECTS_ONLY_RESERVE_KEY ? world_key + 2u : world_key + 1u;
	const uint64_t latched_before = state.hlod_route_splat_reserve_world_min;
	if (world_key == 0 || world_key == GaussianSplatRenderer::HLOD_OBJECTS_ONLY_RESERVE_KEY || state.hlod_route_splat_reserve_key != world_key ||
			validated == gs_hlod_bundle::WORLD_MIN_UNKNOWN) {
		FAIL("forcing premise: the world's own reserve and a validated floor (key ", int64_t(world_key), ", validated ", int64_t(validated), ")");
	} else {
		// (1) The reserve key: a reserve fixed before any validation latched no floor. It holds for its own world; another
		// world (or the objects-only bundle) sized while this bundle is prepared uses its own validated floor.
		mutable_state.hlod_route_splat_reserve_world_min = gs_hlod_bundle::WORLD_MIN_UNKNOWN;
		CHECK_MESSAGE(renderer->hlod_world_min_for(lod, world_key) == gs_hlod_bundle::WORLD_MIN_UNKNOWN, "the reserve's own world lost its latched floor");
		CHECK_MESSAGE(renderer->hlod_world_min_for(lod, other_key) == validated, "another world is sized with this reserve's floor ",
				int64_t(renderer->hlod_world_min_for(lod, other_key)), " instead of its own ", int64_t(validated));
		// (2) The latch takes the floor the capacity was sized with: a reserve whose latched floor is above the validated one
		// (fixed under LOD off: every leaf) is regrown with that floor, so it must stay latched (not the lower validated one, under
		// which the objects' share would outgrow the reserve it sized).
		const uint64_t sized_floor = validated + 7u;
		mutable_state.hlod_route_splat_reserve_world_min = sized_floor;
		CHECK_MESSAGE(renderer->hlod_world_min_for(lod, world_key) == sized_floor, "the higher latched floor is not the sizing floor");
		const uint32_t reserve_before = state.hlod_route_splat_reserve;
		const uint64_t regrowths = state.hlod_route_splat_reserve_regrowths;
		renderer->hlod_latch_splat_reserve(reserve_before + 1u, world_key);
		CHECK_MESSAGE(state.hlod_route_splat_reserve_regrowths == regrowths + 1, "the latch was not a regrowth of the same world");
		CHECK_MESSAGE(state.hlod_route_splat_reserve_world_min == sized_floor, "the regrowth latched the floor ",
				int64_t(state.hlod_route_splat_reserve_world_min), ", not the one it was sized with ", int64_t(sized_floor));
		CHECK_MESSAGE(renderer->hlod_world_min_splats() == sized_floor, "the frame's floor ", int64_t(renderer->hlod_world_min_splats()),
				" is not the sizing floor ", int64_t(sized_floor));
		mutable_state.hlod_route_splat_reserve = reserve_before;
	}
	mutable_state.hlod_route_splat_reserve_world_min = latched_before;
	remove_world();
}

// #1674 (high priority): under the M-c2-1 mutation the route braked for a whole 10 s pump while its objects-only fallback
// rebuilt bundles; the harness device was never submitted, so ~200,000 buffer clears piled into one draw graph and its flush
// at teardown overflowed the Vulkan driver's stack-allocated barrier array (a segfault of the harness, not a GPU write past a
// buffer: the frame path's capacity check refused every frame). The pump now ends a harness frame every
// GS_PUMP_SUBMIT_INTERVAL frames, as the frame loop does on the main device. A pump that records a fresh, cleared and freed
// buffer every frame, never reading back, shows it: a freed buffer is released only once its frame has ended, so without the
// submissions every buffer of the pump is still held at its last frame.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: a pump that never reads back still ends the harness frames, so one draw graph never holds the whole deadline (#1674)") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	if (!gs_device_utils::is_local_device(rd)) { FAIL("the --gs-gpu-test device is expected to be a local device"); return; }
	constexpr uint32_t BUFFER_BYTES = 16u * 1024u;
	constexpr int FRAMES = 16 * TestGaussianSplatting::GS_PUMP_SUBMIT_INTERVAL;
	TestGaussianSplatting::gs_pump_end_harness_frames(); // Start from an ended frame.
	const uint64_t before = rd->get_memory_usage(RenderingDevice::MEMORY_BUFFERS);
	uint64_t held_at_last_frame = 0;
	int frames = 0;
	bool recorded = true;
	const auto pumped = TestGaussianSplatting::gs_pump_until([&]() {
		const RID buffer = rd->storage_buffer_create(BUFFER_BYTES);
		recorded = recorded && buffer.is_valid() && rd->buffer_clear(buffer, 0, BUFFER_BYTES) == OK;
		if (buffer.is_valid()) { rd->free(buffer); }
		if (++frames < FRAMES) { return false; }
		const uint64_t now = rd->get_memory_usage(RenderingDevice::MEMORY_BUFFERS);
		held_at_last_frame = now > before ? now - before : 0;
		return true;
	}, 60ULL * 1000ULL * 1000ULL);
	REQUIRE_MESSAGE(pumped.ready(), "the pump did not reach ", FRAMES, " frames ", pumped.describe());
	CHECK_MESSAGE(recorded, "a frame could not create or clear its buffer");
	// Freed buffers wait for their frame slot to come round again: at most get_frame_delay() + 1 slots of
	// GS_PUMP_SUBMIT_INTERVAL frames each, plus the frames since the last submission. Without the submissions all FRAMES are held.
	const uint64_t bound = uint64_t(rd->get_frame_delay() + 2u) * uint64_t(TestGaussianSplatting::GS_PUMP_SUBMIT_INTERVAL) * BUFFER_BYTES;
	CHECK_MESSAGE(held_at_last_frame <= bound, "freed buffers still held at the pump's last frame: ", held_at_last_frame,
			" bytes (", held_at_last_frame / BUFFER_BYTES, " buffers), bound ", bound, " of ", uint64_t(FRAMES) * BUFFER_BYTES,
			" for the whole pump: the harness frames were not ended");
	TestGaussianSplatting::gs_pump_end_harness_frames();
}

// Lane F (reef diagnosis A1): a world owns its renderer's renderer-wide settings. An object GaussianSplatNode3D with the
// default quality preset Balanced next to a paged V4 world claimed the settings lease, because
// can_apply_renderer_settings() inferred the owner from the renderer's resident GaussianData and a paged world has none.
// The object then wrote max_splats, LOD bias and distance, frustum culling and async upload over the world's contract on
// every frame: the 209 M reef drew 0.47 M splats under its world's 4 M cap. The world here sets every one of those values
// away from the object's, so any write by the object is visible; both spawn orders. The object then changes every value
// while the world is live (still the world's), and after the world leaves the renderer must hold the object's new values,
// which nothing but the object's own write can produce (the director's restore brings back the values from before the world).
struct RendererWideSettings {
	int max_splats = 0;
	float lod_bias = 0.0f;
	float lod_max_distance = 0.0f;
	bool frustum_culling = false;
	bool async_upload = false;
	static RendererWideSettings of(const Ref<GaussianSplatRenderer> &p_renderer) {
		return RendererWideSettings{ p_renderer->get_max_splats(), p_renderer->get_lod_bias(), p_renderer->get_lod_max_distance(),
			p_renderer->get_frustum_culling(), p_renderer->get_async_upload_enabled() };
	}
	String describe() const {
		return vformat("max_splats %d, lod_bias %.3f, lod_max_distance %.1f, frustum_culling %s, async_upload %s", max_splats, lod_bias,
				lod_max_distance, frustum_culling ? "on" : "off", async_upload ? "on" : "off");
	}
	void check_same(const RendererWideSettings &p_world, const String &p_what) const {
		CHECK_MESSAGE(max_splats == p_world.max_splats, p_what, ": max_splats ", max_splats, " instead of the world's ", p_world.max_splats);
		CHECK_MESSAGE(Math::is_equal_approx(lod_bias, p_world.lod_bias), p_what, ": lod_bias ", lod_bias, " instead of the world's ", p_world.lod_bias);
		CHECK_MESSAGE(Math::is_equal_approx(lod_max_distance, p_world.lod_max_distance), p_what, ": lod_max_distance ", lod_max_distance,
				" instead of the world's ", p_world.lod_max_distance);
		CHECK_MESSAGE(frustum_culling == p_world.frustum_culling, p_what, ": frustum_culling was overwritten");
		CHECK_MESSAGE(async_upload == p_world.async_upload, p_what, ": async_upload was overwritten");
	}
};

static constexpr int OWNER_WORLD_MAX_SPLATS = 6000000; // Not the value of a preset.
static constexpr int BALANCED_MAX_SPLATS = 4000000;

// The object's asset with its import metadata's optimize_for_gpu: the node's only route to the renderer's async upload.
static Ref<GaussianSplatAsset> object_asset_optimized_for_gpu(bool p_optimize_for_gpu) {
	Ref<GaussianSplatAsset> asset = object_asset();
	Dictionary metadata;
	metadata[StringName("optimize_for_gpu")] = p_optimize_for_gpu;
	asset->set_import_metadata(metadata);
	return asset;
}

// The renderer the previous scene used: a shared renderer that outlives its scene carries that scene's values into the next.
static ObjectID previous_scene_renderer;

// One scene: p_world (resident wall or loaded paged package) next to one Balanced object, the object first or the world
// first; the world's values are those the renderer holds right after its submission. p_variant makes the object's second
// set of values (written while the world is live) unique to the scene, so no value left on a reused renderer by an earlier
// scene can stand in for them.
static void check_world_keeps_renderer_wide_settings(const TestGaussianSplatting::GsTestPresentTarget &p_target,
		const Ref<GaussianSplatWorld> &p_world, bool p_object_first, int p_expected_world_max_splats, int p_variant, const String &p_label) {
	SceneTree *tree = SceneTree::get_singleton();
	GaussianSplatSceneDirector *owned_director = nullptr;
	if (!GaussianSplatSceneDirector::get_singleton()) { owned_director = memnew(GaussianSplatSceneDirector); }
	GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
	// What the renderer holds right before the world submits: the director restores exactly this
	// (snapshot_world_submission_runtime_state) when the world leaves, so the object's values after the world must differ
	// from it on every field, or a restore would pass for the object taking its settings back.
	RendererWideSettings before_world;
	bool before_world_known = false;

	GaussianSplatNode3D *object = memnew(GaussianSplatNode3D);
	object->set_quality_preset(GaussianSplatNode3D::QUALITY_BALANCED);
	object->set_splat_asset(object_asset());
	object->set_position(Vector3(0.25f, 0.0f, -4.0f));
	GaussianSplatWorld3D *world_node = memnew(GaussianSplatWorld3D);
	world_node->set_auto_apply_on_ready(false);
	world_node->set_max_splat_count(OWNER_WORLD_MAX_SPLATS);
	world_node->set_lod_bias(0.5f);
	world_node->set_max_render_distance(250.0f);
	world_node->set_use_frustum_culling(false);
	world_node->set_async_upload_enabled(false);
	world_node->set_world(p_world);
	bool world_in_tree = false;

	RendererWideSettings world_values;
	auto add_world = [&]() {
		tree->get_root()->add_child(world_node);
		world_in_tree = true;
		tree->process(0.0);
		world_node->apply_world();
		Ref<GaussianSplatRenderer> world_renderer = world_node->get_renderer();
		if (world_renderer.is_valid()) { world_values = RendererWideSettings::of(world_renderer); }
	};

	if (object->get_max_splat_count() != BALANCED_MAX_SPLATS) {
		FAIL(p_label, ": premise: the Balanced object's max_splat_count is ", object->get_max_splat_count(), ", not ", BALANCED_MAX_SPLATS);
	} else if (p_object_first) {
		tree->get_root()->add_child(object);
		tree->process(0.0);
		object->force_update();
		const Ref<GaussianSplatRenderer> alone = object->get_renderer();
		// Positive control: alone on its renderer the object owns the settings, so a write by it is observable.
		if (alone.is_null() || alone->get_max_splats() != BALANCED_MAX_SPLATS) {
			FAIL(p_label, ": premise: the object alone did not set its renderer's max_splats (",
					alone.is_valid() ? alone->get_max_splats() : -1, ")");
		}
		if (alone.is_valid()) {
			before_world = RendererWideSettings::of(alone);
			before_world_known = true;
		}
		add_world();
	} else {
		// The renderer the world will resolve (the nodes resolve it the same way), read before the world submits.
		const Ref<GaussianSplatRenderer> pre = director->get_shared_renderer(tree->get_root()->find_world_3d().ptr());
		if (pre.is_valid()) {
			before_world = RendererWideSettings::of(pre);
			before_world_known = true;
		}
		add_world();
		tree->get_root()->add_child(object);
		tree->process(0.0);
	}

	const Ref<GaussianSplatRenderer> renderer = world_node->get_renderer();
	if (renderer.is_null() || object->get_renderer() != renderer) {
		FAIL(p_label, ": the world and the object must resolve the same shared renderer");
	} else if (!director->has_world_submission_for_renderer(renderer.ptr())) {
		FAIL(p_label, ": premise: no live world submission on the renderer, so the settings lease is the object's by design");
	} else {
		CHECK_MESSAGE(world_values.max_splats == p_expected_world_max_splats, p_label, ": the world's contract set max_splats ",
				world_values.max_splats, ", not ", p_expected_world_max_splats);
		// The reference is the world's, not a copy of whatever the object wrote: every value differs from the object's.
		CHECK_MESSAGE(Math::is_equal_approx(world_values.lod_bias, 0.5f), p_label, ": world lod_bias ", world_values.lod_bias);
		CHECK_MESSAGE(Math::is_equal_approx(world_values.lod_max_distance, 250.0f), p_label, ": world lod_max_distance ", world_values.lod_max_distance);
		CHECK_MESSAGE(!world_values.frustum_culling, p_label, ": world frustum_culling");
		CHECK_MESSAGE(!world_values.async_upload, p_label, ": world async_upload");
		MESSAGE(p_label, ": world values ", world_values.describe());
		View view(p_target);
		const auto active = TestGaussianSplatting::gs_pump_until([&]() {
			tree->process(0.0);
			object->force_update();
			renderer->render_scene_instance(&view.render);
			end_frame(renderer);
			const auto &state = renderer->get_resource_state();
			return state.hlod_frame_active && state.hlod_reason == String("active") && renderer->has_rendered_content();
		});
		if (!active.ready()) {
			FAIL(p_label, ": the HLOD route never became active (reason ", renderer->get_resource_state().hlod_reason, ") ", active.describe());
		}
		for (int frame = 0; frame < 3; ++frame) {
			tree->process(0.0);
			object->force_update();
			renderer->render_scene_instance(&view.render);
			end_frame(renderer);
			const String what = vformat("%s, frame %d", p_label, frame);
			RendererWideSettings::of(renderer).check_same(world_values, what);
			CHECK_MESSAGE(renderer->get_resource_state().hlod_reason == String("active"), what, ": reason ", renderer->get_resource_state().hlod_reason);
		}

		const bool reused = previous_scene_renderer != ObjectID() && previous_scene_renderer == renderer->get_instance_id();
		MESSAGE(p_label, ": shared renderer ", String(reused ? "reused from the previous scene" : "new for this scene"),
				"; before the world: ", before_world_known ? before_world.describe() : String("unknown"));
		previous_scene_renderer = renderer->get_instance_id();
		if (!before_world_known) { FAIL(p_label, ": premise: the renderer's values before the world submitted are unknown"); }

		// The object changes every renderer-wide value while the world is live (the setter route, which applies at once,
		// and the per-frame route). The numbers differ from the world's, from the object's first values and from any earlier
		// scene's; the two booleans are the negation of what the director would restore (a boolean cannot also differ from
		// the world's, so in this window only the three numbers can see a boolean write; the world's leave below sees both).
		RendererWideSettings object_values;
		object_values.max_splats = 300000 + 10000 * p_variant;
		object_values.lod_bias = 0.75f + 0.05f * float(p_variant);
		object_values.lod_max_distance = 600.0f + 25.0f * float(p_variant);
		object_values.frustum_culling = !before_world.frustum_culling;
		object_values.async_upload = !before_world.async_upload;
		object->set_quality_preset(GaussianSplatNode3D::QUALITY_CUSTOM);
		object->set_max_splat_count(object_values.max_splats);
		object->set_lod_bias(object_values.lod_bias);
		object->set_max_render_distance(object_values.lod_max_distance);
		object->set_use_frustum_culling(object_values.frustum_culling);
		object->set_splat_asset(object_asset_optimized_for_gpu(object_values.async_upload));
		if (object->get_max_splat_count() != object_values.max_splats || !Math::is_equal_approx(object->get_lod_bias(), object_values.lod_bias) ||
				!Math::is_equal_approx(object->get_max_render_distance(), object_values.lod_max_distance) ||
				object->is_frustum_culling_enabled() != object_values.frustum_culling) {
			FAIL(p_label, ": premise: the object did not take its second values");
		}
		CHECK_MESSAGE(object_values.max_splats != before_world.max_splats, p_label, ": premise: max_splats equals the restore value");
		CHECK_MESSAGE(!Math::is_equal_approx(object_values.lod_bias, before_world.lod_bias), p_label, ": premise: lod_bias equals the restore value");
		CHECK_MESSAGE(!Math::is_equal_approx(object_values.lod_max_distance, before_world.lod_max_distance), p_label,
				": premise: lod_max_distance equals the restore value");
		for (int frame = 0; frame < 3; ++frame) {
			tree->process(0.0);
			object->force_update();
			renderer->render_scene_instance(&view.render);
			end_frame(renderer);
			RendererWideSettings::of(renderer).check_same(world_values, vformat("%s, object changed its values, frame %d", p_label, frame));
		}

		// The world leaves: its submission is gone, the director restores before_world, and the object, alone again, writes
		// its own values over it. Only the object's write can produce these values.
		tree->get_root()->remove_child(world_node);
		world_in_tree = false;
		tree->process(0.0);
		object->force_update();
		CHECK_MESSAGE(!director->has_world_submission_for_renderer(renderer.ptr()), p_label, ": the world's submission outlived the world");
		const RendererWideSettings after = RendererWideSettings::of(renderer);
		const String after_what = p_label + ", after the world left (the object must own the settings again)";
		CHECK_MESSAGE(after.max_splats == object_values.max_splats, after_what, ": max_splats ", after.max_splats, " instead of ", object_values.max_splats);
		CHECK_MESSAGE(Math::is_equal_approx(after.lod_bias, object_values.lod_bias), after_what, ": lod_bias ", after.lod_bias, " instead of ", object_values.lod_bias);
		CHECK_MESSAGE(Math::is_equal_approx(after.lod_max_distance, object_values.lod_max_distance), after_what, ": lod_max_distance ",
				after.lod_max_distance, " instead of ", object_values.lod_max_distance);
		CHECK_MESSAGE(after.frustum_culling == object_values.frustum_culling, after_what, ": frustum_culling");
		CHECK_MESSAGE(after.async_upload == object_values.async_upload, after_what, ": async_upload");
	}

	if (object->is_inside_tree()) { tree->get_root()->remove_child(object); }
	if (world_in_tree) { tree->get_root()->remove_child(world_node); }
	memdelete(object);
	memdelete(world_node);
	tree->process(0.0);
	if (owned_director) { memdelete(owned_director); }
}

TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: an object node never overwrites the renderer-wide settings of the world it shares a renderer with") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);

	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_world_owns_settings_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
	Ref<GaussianSplatWorld> paged;
	{
		Ref<GaussianSplatWorld> source;
		source.instantiate();
		source->set_gaussian_data(wall_data());
		if (source->bake_hlod() != OK || source->save_hlod_paged(path) != OK) { FAIL("the V4 package could not be written"); return; }
		Error err = ERR_BUG;
		ResourceFormatLoaderGaussianSplatWorld loader;
		paged = loader.load(path, "", &err);
		if (err != OK || paged.is_null() || !paged->has_hlod_paged_source() || paged->has_resident_gaussian_data()) {
			FAIL("the V4 package did not load as a paged world");
			DirAccess::remove_absolute(path);
			return;
		}
	}
	// The defect: a paged world gives the renderer no resident GaussianData. A paged world's cap is its own (no data count clamps it).
	SUBCASE("paged V4 world, object first") { check_world_keeps_renderer_wide_settings(target, paged, true, OWNER_WORLD_MAX_SPLATS, 0, "paged, object first"); }
	SUBCASE("paged V4 world, world first") { check_world_keeps_renderer_wide_settings(target, paged, false, OWNER_WORLD_MAX_SPLATS, 1, "paged, world first"); }
	// Control: a resident world installs its GaussianData, which already kept the object out; its cap is clamped to its five splats.
	SUBCASE("resident world, object first") {
		Ref<GaussianSplatWorld> resident;
		resident.instantiate();
		resident->set_gaussian_data(wall_data());
		check_world_keeps_renderer_wide_settings(target, resident, true, 5, 2, "resident, object first");
	}
	SUBCASE("resident world, world first") {
		Ref<GaussianSplatWorld> resident;
		resident.instantiate();
		resident->set_gaussian_data(wall_data());
		check_world_keeps_renderer_wide_settings(target, resident, false, 5, 3, "resident, world first");
	}
	paged.unref();
	DirAccess::remove_absolute(path);
}

// #1700: a splat node freed while it is still inside the tree (queue_free() or memdelete() without remove_child(), which is
// how a game frees an object) runs NOTIFICATION_PREDELETE before NOTIFICATION_EXIT_TREE (core/object/object.cpp notifies the
// derived class first; scene/main/node.cpp takes the node out of the tree afterwards). Before the fix the PREDELETE prune ran
// while the node's storage slot still held a renderer Ref, EXIT_TREE dropped that Ref afterwards and nobody pruned again:
// the renderer and its SharedWorld outlived the last node, and a new World3D per level leaked one renderer per level.
//
// Every case builds its own level: a SubViewport with its own World3D, so no case shares a scenario with another and a
// leak cannot hide in (or leak into) the root world. The cases need a real renderer: without one the director's prune is
// trivially true (a null renderer is "unshared") and the defect cannot be seen, so a missing renderer is a FAIL, never a
// pass.
namespace Lifetime1700 {

enum class FreeHow {
	QUEUE_FREE, // Node::queue_free(), carried out by the next SceneTree::process (SceneTree::_flush_delete_queue).
	MEMDELETE, // memdelete() of a node inside the tree.
	DETACH_FIRST, // remove_child() and then memdelete(): EXIT_TREE before PREDELETE, the order that already worked.
};

static const char *free_how_name(FreeHow p_how) {
	switch (p_how) {
		case FreeHow::QUEUE_FREE: return "queue_free in tree";
		case FreeHow::MEMDELETE: return "memdelete in tree";
		case FreeHow::DETACH_FIRST: return "remove_child, then memdelete";
	}
	return "?";
}

static void free_node(SceneTree *p_tree, Node *p_node, FreeHow p_how) {
	switch (p_how) {
		case FreeHow::QUEUE_FREE: p_node->queue_free(); break;
		case FreeHow::MEMDELETE: memdelete(p_node); break;
		case FreeHow::DETACH_FIRST:
			p_node->get_parent()->remove_child(p_node);
			memdelete(p_node);
			break;
	}
	p_tree->process(0.0);
}

// A level: a SubViewport with its own World3D under the root.
static SubViewport *add_level(SceneTree *p_tree) {
	SubViewport *level = memnew(SubViewport);
	level->set_use_own_world_3d(true);
	level->set_size(VIEW_SIZE);
	p_tree->get_root()->add_child(level);
	return level;
}

static RID level_scenario(SubViewport *p_level) {
	const Ref<World3D> world = p_level->find_world_3d();
	return world.is_valid() ? world->get_scenario() : RID();
}

static GaussianSplatNode3D *add_object(Node *p_parent, float p_x) {
	GaussianSplatNode3D *object = memnew(GaussianSplatNode3D);
	object->set_splat_asset(object_asset());
	object->set_position(Vector3(p_x, 0.0f, -4.0f));
	p_parent->add_child(object);
	return object;
}

static bool object_alive(ObjectID p_id) { return ObjectDB::get_instance(p_id) != nullptr; }

// Ends real frames until the device's buffer and texture bytes are back at or below the baseline, or the deadline expires.
// The device has one frame slot (gs_test_real_frame.h), so a freed resource leaves the counters at the next swap.
static String pump_until_device_bytes_at(uint64_t p_buffers, uint64_t p_textures, const String &p_what) {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	const auto settled = TestGaussianSplatting::gs_pump_until([&]() {
		SceneTree::get_singleton()->process(0.0);
		TestGaussianSplatting::gs_end_real_frame(rd);
		return rd->get_memory_usage(RenderingDevice::MEMORY_BUFFERS) <= p_buffers &&
				rd->get_memory_usage(RenderingDevice::MEMORY_TEXTURES) <= p_textures;
	});
	if (settled.ready()) { return String(); }
	const int64_t buffers = int64_t(rd->get_memory_usage(RenderingDevice::MEMORY_BUFFERS));
	const int64_t textures = int64_t(rd->get_memory_usage(RenderingDevice::MEMORY_TEXTURES));
	return vformat("%s: the device kept %d buffer bytes and %d texture bytes above the baseline (%d / %d B) %s", p_what,
			buffers - int64_t(p_buffers), textures - int64_t(p_textures), int64_t(p_buffers), int64_t(p_textures), settled.describe());
}

// One level with p_objects nodes, drawn until the route is active. Returns the failure, empty on success; r_renderer_id is
// the shared renderer's object id (no Ref is kept, so it cannot keep the renderer alive).
static String build_and_draw_level(SceneTree *p_tree, const TestGaussianSplatting::GsTestPresentTarget &p_target, int p_objects,
		SubViewport *&r_level, LocalVector<GaussianSplatNode3D *> &r_objects, RID &r_scenario, ObjectID &r_renderer_id) {
	r_level = add_level(p_tree);
	r_objects.clear();
	for (int i = 0; i < p_objects; ++i) { r_objects.push_back(add_object(r_level, -0.25f + 0.5f * float(i))); }
	p_tree->process(0.0);
	r_scenario = level_scenario(r_level);
	if (!r_scenario.is_valid()) { return "the level has no scenario of its own"; }
	if (r_scenario == p_tree->get_root()->find_world_3d()->get_scenario()) { return "the level shares the root's scenario"; }
	Ref<GaussianSplatRenderer> renderer = r_objects[0]->get_renderer();
	if (renderer.is_null()) { return "the node did not obtain its shared renderer (no renderer: the defect cannot be observed)"; }
	for (GaussianSplatNode3D *object : r_objects) {
		if (object->get_renderer() != renderer) { return "the level's nodes do not share one renderer"; }
	}
	GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
	if (!director || !director->has_shared_world_for_scenario(r_scenario)) { return "the director has no SharedWorld for the level"; }
	View view(p_target);
	const String failure = pump_until_active(p_tree, renderer, view);
	if (!failure.is_empty()) { return failure; }
	// As in a running game, every node's storage slot holds the renderer next to the node's own member (the second Ref
	// #1700 was about), plus the director's and this function's. Without the storage fixture the slots hold nothing and
	// only half of the defect can be seen.
	const int expected_refs = 2 + 2 * p_objects;
	if (renderer->get_reference_count() < expected_refs) {
		return vformat("the renderer has %d references, expected at least %d (director, this check, and a member and a storage slot "
					   "per node): the storage slots do not hold it, so the level does not model a running game",
				renderer->get_reference_count(), expected_refs);
	}
	r_renderer_id = renderer->get_instance_id();
	return String();
}

// Every #1700 case: the GPU harness renders through a bare RenderingDevice and has no GaussianSplatStorage, so the
// cases install one (gs_test_storage_fixture.h) before any node exists.
#define LIFETIME_1700_STORAGE()                                                               \
	TestGaussianStorageRenderThreadRouting::StorageRoutingFixture storage_fixture;            \
	{                                                                                         \
		const String storage_error = storage_fixture.install();                               \
		if (!storage_error.is_empty()) {                                                      \
			FAIL("storage fixture: ", storage_error);                                         \
			return;                                                                           \
		}                                                                                     \
	}

} // namespace Lifetime1700

TEST_CASE("[GaussianSplatting][Lifetime][World][SceneTree][RequiresGPU] #1700: the last splat node freed inside the tree takes its renderer and SharedWorld with it") {
	using namespace Lifetime1700;
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	LIFETIME_1700_STORAGE();
	SceneTree *tree = SceneTree::get_singleton();
	GaussianSplatSceneDirector *owned_director = GaussianSplatSceneDirector::get_singleton() ? nullptr : memnew(GaussianSplatSceneDirector);
	GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();

	// DETACH_FIRST is the control: the order the existing prune tests use, which worked before the fix.
	for (FreeHow how : { FreeHow::QUEUE_FREE, FreeHow::MEMDELETE, FreeHow::DETACH_FIRST }) {
		const String what = free_how_name(how);
		SubViewport *level = nullptr;
		LocalVector<GaussianSplatNode3D *> objects;
		RID scenario;
		ObjectID renderer_id;
		const String failure = build_and_draw_level(tree, target, 1, level, objects, scenario, renderer_id);
		if (!failure.is_empty()) {
			FAIL_CHECK(what, ": ", failure);
		} else {
			free_node(tree, objects[0], how);
			CHECK_MESSAGE(!director->has_shared_world_for_scenario(scenario), what,
					": the SharedWorld outlived the level's last splat node (#1700)");
			CHECK_MESSAGE(!object_alive(renderer_id), what, ": the shared renderer outlived the level's last splat node (#1700)");
		}
		if (level) { free_node(tree, level, FreeHow::DETACH_FIRST); }
		// Never let a leaked world reach the next arm or case.
		if (scenario.is_valid()) { director->teardown_world_for_scenario(scenario); }
	}
	if (owned_director) { memdelete(owned_director); }
}

TEST_CASE("[GaussianSplatting][Lifetime][World][SceneTree][RequiresGPU] #1700: a GaussianSplatWorld3D freed inside the tree takes its renderer and SharedWorld with it") {
	using namespace Lifetime1700;
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	LIFETIME_1700_STORAGE();
	SceneTree *tree = SceneTree::get_singleton();
	GaussianSplatSceneDirector *owned_director = GaussianSplatSceneDirector::get_singleton() ? nullptr : memnew(GaussianSplatSceneDirector);
	GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();

	for (FreeHow how : { FreeHow::QUEUE_FREE, FreeHow::MEMDELETE, FreeHow::DETACH_FIRST }) {
		const String what = free_how_name(how);
		SubViewport *level = add_level(tree);
		Ref<GaussianSplatWorld> world;
		world.instantiate();
		world->set_gaussian_data(wall_data());
		GaussianSplatWorld3D *world_node = memnew(GaussianSplatWorld3D);
		world_node->set_auto_apply_on_ready(false);
		world_node->set_world(world);
		level->add_child(world_node);
		tree->process(0.0);
		world_node->apply_world();
		const RID scenario = level_scenario(level);
		ObjectID renderer_id;
		{
			const Ref<GaussianSplatRenderer> renderer = world_node->get_renderer();
			if (renderer.is_null() || !scenario.is_valid() || !director->has_shared_world_for_scenario(scenario)) {
				FAIL_CHECK(what, ": the world node has no shared renderer or SharedWorld in its level (the defect cannot be observed)");
			} else {
				View view(target);
				const String failure = pump_until_active(tree, renderer, view);
				if (!failure.is_empty()) {
					FAIL_CHECK(what, ": ", failure);
				} else if (renderer->get_reference_count() < 4) {
					// Director, this scope, the node's member and its storage slot (the Ref #1700 was about).
					FAIL_CHECK(what, ": the renderer has ", renderer->get_reference_count(),
							" references, expected at least 4: the storage slot does not hold it");
				} else {
					renderer_id = renderer->get_instance_id();
				}
			}
		}
		if (renderer_id.is_valid()) {
			free_node(tree, world_node, how);
			CHECK_MESSAGE(!director->has_shared_world_for_scenario(scenario), what,
					": the SharedWorld outlived the level's GaussianSplatWorld3D (#1700)");
			CHECK_MESSAGE(!object_alive(renderer_id), what, ": the shared renderer outlived the level's GaussianSplatWorld3D (#1700)");
		} else {
			free_node(tree, world_node, FreeHow::DETACH_FIRST);
		}
		world.unref();
		free_node(tree, level, FreeHow::DETACH_FIRST);
		if (scenario.is_valid()) { director->teardown_world_for_scenario(scenario); }
	}
	if (owned_director) { memdelete(owned_director); }
}

TEST_CASE("[GaussianSplatting][Lifetime][World][SceneTree][RequiresGPU] #1700: freeing one of two sibling nodes inside the tree keeps the world for the other, which still draws") {
	using namespace Lifetime1700;
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	LIFETIME_1700_STORAGE();
	SceneTree *tree = SceneTree::get_singleton();
	GaussianSplatSceneDirector *owned_director = GaussianSplatSceneDirector::get_singleton() ? nullptr : memnew(GaussianSplatSceneDirector);
	GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();

	for (FreeHow how : { FreeHow::QUEUE_FREE, FreeHow::MEMDELETE }) {
		const String what = free_how_name(how);
		SubViewport *level = nullptr;
		LocalVector<GaussianSplatNode3D *> objects;
		RID scenario;
		ObjectID renderer_id;
		const String failure = build_and_draw_level(tree, target, 2, level, objects, scenario, renderer_id);
		if (!failure.is_empty()) {
			FAIL_CHECK(what, ": ", failure);
		} else {
			GaussianSplatNode3D *survivor = objects[1];
			free_node(tree, objects[0], how);
			CHECK_MESSAGE(director->has_shared_world_for_scenario(scenario), what, ": freeing one sibling dropped the world of the other");
			{
				// Scoped: a Ref held across the last free would keep the world (see the script-held case below).
				const Ref<GaussianSplatRenderer> renderer = survivor->get_renderer();
				const bool same_renderer = renderer.is_valid() && renderer->get_instance_id() == renderer_id;
				CHECK_MESSAGE(same_renderer, what, ": the surviving sibling lost or changed its shared renderer");
				if (renderer.is_valid()) {
					View view(target);
					for (int frame = 0; frame < 3; ++frame) {
						tree->process(0.0);
						if (!target.clear_to_black()) { FAIL_CHECK("the present target could not be cleared"); break; }
						renderer->render_scene_instance(&view.render);
						end_frame(renderer);
						const String at = vformat("%s, survivor frame %d", what, frame);
						CHECK_MESSAGE(target.count_lit_pixels() > 0, at, ": the surviving sibling no longer draws");
						CHECK_MESSAGE(renderer->get_sorting_state().sorted_splat_count == 4, at, ": sorted ",
								renderer->get_sorting_state().sorted_splat_count, ", expected the survivor's 4 splats");
					}
				}
			}
			// The survivor is now the last node: freeing it the same way must take the world with it.
			free_node(tree, survivor, how);
			CHECK_MESSAGE(!director->has_shared_world_for_scenario(scenario), what, ": the SharedWorld outlived the last sibling (#1700)");
			CHECK_MESSAGE(!object_alive(renderer_id), what, ": the renderer outlived the last sibling (#1700)");
		}
		if (level) { free_node(tree, level, FreeHow::DETACH_FIRST); }
		if (scenario.is_valid()) { director->teardown_world_for_scenario(scenario); }
	}
	if (owned_director) { memdelete(owned_director); }
}

TEST_CASE("[GaussianSplatting][Lifetime][World][SceneTree][RequiresGPU] #1700: a renderer Ref held by a script keeps the renderer and its world after the last node is freed inside the tree") {
	using namespace Lifetime1700;
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	LIFETIME_1700_STORAGE();
	SceneTree *tree = SceneTree::get_singleton();
	GaussianSplatSceneDirector *owned_director = GaussianSplatSceneDirector::get_singleton() ? nullptr : memnew(GaussianSplatSceneDirector);
	GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();

	SubViewport *level = nullptr;
	LocalVector<GaussianSplatNode3D *> objects;
	RID scenario;
	ObjectID renderer_id;
	const String failure = build_and_draw_level(tree, target, 1, level, objects, scenario, renderer_id);
	if (!failure.is_empty()) {
		FAIL_CHECK(failure);
	} else {
		// What a script's `var r = node.get_renderer()` holds.
		Ref<GaussianSplatRenderer> held = objects[0]->get_renderer();
		free_node(tree, objects[0], FreeHow::QUEUE_FREE);
		CHECK_MESSAGE(director->has_shared_world_for_scenario(scenario), "a renderer held by a script lost its SharedWorld");
		CHECK_MESSAGE(director->get_shared_renderer(level->find_world_3d().ptr()) == held,
				"the director no longer hands out the renderer the script holds");
		// Once the holder lets go, the next prune of the scenario reclaims both (nothing in the engine runs that prune on
		// its own when a script drops its Ref; this case only pins that holding keeps them).
		held.unref();
		director->try_prune_world_if_unused(scenario);
		CHECK_FALSE(director->has_shared_world_for_scenario(scenario));
		CHECK_FALSE(object_alive(renderer_id));
	}
	if (level) { free_node(tree, level, FreeHow::DETACH_FIRST); }
	if (scenario.is_valid()) { director->teardown_world_for_scenario(scenario); }
	if (owned_director) { memdelete(owned_director); }
}

// #1700 on the device: three levels, each with its own World3D and two nodes, freed node by node with queue_free(); the
// device's buffer and texture bytes must come back to the baseline after each level, so nothing grows per level. The arm
// that frees the level root instead (its nodes see EXIT_TREE before PREDELETE) must stay at the baseline too. The baseline
// is taken after a warm-up level freed by its root, so first-use allocations outside the renderer are inside it.
TEST_CASE("[GaussianSplatting][Lifetime][World][SceneTree][RequiresGPU] #1700: levels with their own World3D freed node by node return the device to its baseline every cycle") {
	using namespace Lifetime1700;
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	LIFETIME_1700_STORAGE();
	SceneTree *tree = SceneTree::get_singleton();
	GaussianSplatSceneDirector *owned_director = GaussianSplatSceneDirector::get_singleton() ? nullptr : memnew(GaussianSplatSceneDirector);
	GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
	LocalVector<RID> scenarios;

	enum class Arm { ROOT, NODE_BY_NODE };
	struct Cycle {
		Arm arm;
		const char *name;
		bool measured;
	};
	const Cycle cycles[] = {
		{ Arm::ROOT, "warm-up, level root freed", false },
		{ Arm::NODE_BY_NODE, "cycle 1, node by node", true },
		{ Arm::NODE_BY_NODE, "cycle 2, node by node", true },
		{ Arm::NODE_BY_NODE, "cycle 3, node by node", true },
		{ Arm::ROOT, "control, level root freed", true },
	};
	uint64_t baseline_buffers = 0;
	uint64_t baseline_textures = 0;
	for (const Cycle &cycle : cycles) {
		SubViewport *level = nullptr;
		LocalVector<GaussianSplatNode3D *> objects;
		RID scenario;
		ObjectID renderer_id;
		const String failure = build_and_draw_level(tree, target, 2, level, objects, scenario, renderer_id);
		if (scenario.is_valid()) { scenarios.push_back(scenario); }
		if (!failure.is_empty()) {
			FAIL_CHECK(String(cycle.name), ": ", failure);
			if (level) { free_node(tree, level, FreeHow::DETACH_FIRST); }
			break;
		}
		const uint64_t drawn_buffers = rd->get_memory_usage(RenderingDevice::MEMORY_BUFFERS);
		if (cycle.arm == Arm::NODE_BY_NODE) {
			for (GaussianSplatNode3D *object : objects) { free_node(tree, object, FreeHow::QUEUE_FREE); }
			free_node(tree, level, FreeHow::QUEUE_FREE);
		} else {
			free_node(tree, level, FreeHow::QUEUE_FREE);
		}
		CHECK_MESSAGE(!director->has_shared_world_for_scenario(scenario), String(cycle.name), ": the level's SharedWorld outlived the level (#1700)");
		CHECK_MESSAGE(!object_alive(renderer_id), String(cycle.name), ": the level's renderer outlived the level (#1700)");
		if (!cycle.measured) {
			// The warm-up must free its renderer as well (checked above), or the baseline would carry it. A fixed lower bound
			// of real frames carries its frees out; anything still retiring later only lowers the counters below the
			// baseline, which the measured cycles accept.
			for (int frame = 0; frame < 8; ++frame) {
				tree->process(0.0);
				TestGaussianSplatting::gs_end_real_frame(rd);
			}
			baseline_buffers = rd->get_memory_usage(RenderingDevice::MEMORY_BUFFERS);
			baseline_textures = rd->get_memory_usage(RenderingDevice::MEMORY_TEXTURES);
			MESSAGE("#1700 baseline after the warm-up: ", int64_t(baseline_buffers), " buffer B, ", int64_t(baseline_textures),
					" texture B; the warm-up level drew with ", int64_t(drawn_buffers), " buffer B");
			continue;
		}
		CHECK_MESSAGE(drawn_buffers > baseline_buffers, String(cycle.name), ": the level allocated no device buffers, so a leak could not be seen");
		const String settled = pump_until_device_bytes_at(baseline_buffers, baseline_textures, cycle.name);
		CHECK_MESSAGE(settled.is_empty(), settled);
		MESSAGE("#1700 ", String(cycle.name), ": drew with ", int64_t(drawn_buffers), " buffer B, left ",
				int64_t(rd->get_memory_usage(RenderingDevice::MEMORY_BUFFERS)) - int64_t(baseline_buffers), " buffer B and ",
				int64_t(rd->get_memory_usage(RenderingDevice::MEMORY_TEXTURES)) - int64_t(baseline_textures),
				" texture B above the baseline");
	}
	for (const RID &scenario : scenarios) { director->teardown_world_for_scenario(scenario); }
	if (owned_director) { memdelete(owned_director); }
}

} // namespace TestHlodPresentTarget

extern "C" int test_hlod_present_target_gpu_cpp_force_link() { return 0; }

// #1815 review: the cut's distance limit is wired through prepare_hlod_frame. The wall lies 4 m down the view axis as one
// node whose ball ends within about 1 m of that, so a limit of 6 m keeps it and 3 m drops it. No limit (the default), a
// limit on each side, lod_bias 0.5 (which would make 3 m into 6 m if it divided the limit), an orthographic view and the
// limit removed at run time. Each step pumps until the world is drawn or not, with a deadline.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: max_render_distance drops the nodes beyond it at run time, without lod_bias, never in an orthographic view") {
	using namespace TestHlodPresentTarget;
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(true, false);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("the world's renderer required"); return; }
	CHECK(scene.world_node->get_max_render_distance() == 0.0f);
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	// Since #1829 the setters change the installed world in place: the camera stays at rest and the world is never
	// submitted again (the snapshot stays the same), so the cut must follow the value the renderer holds in each frame.
	const Ref<GaussianSplatHlodRuntimeData> installed = renderer->get_resource_state().hlod_snapshot;
	if (installed.is_null()) { FAIL("the world has to be installed on the HLOD route"); return; }
	// The cut itself is what the limit moves: the wall's record must leave the draw list (records == 0), not only its
	// pixels, so a limit applied somewhere else (the per-splat distance cull) cannot stand in for the wiring.
	auto settle = [&](bool p_drawn, const char *p_what) {
		bool has_records = !p_drawn;
		bool lit = !p_drawn;
		const auto done = TestGaussianSplatting::gs_pump_until([&]() {
			scene.tree->process(0.0);
			if (!target.clear_to_black()) { return false; }
			renderer->render_scene_instance(&view.render);
			end_frame(renderer);
			const auto &state = renderer->get_resource_state();
			has_records = state.hlod_world_draw_records > 0;
			lit = target.count_lit_pixels() > 0;
			// Not drawn because of the limit, never because the route refused the view.
			return has_records == p_drawn && lit == p_drawn && state.hlod_frame_active;
		});
		const auto &state = renderer->get_resource_state();
		CHECK_MESSAGE(done.ready(), String(p_what), ": records ", has_records, ", lit ", lit, ", expected both ", p_drawn,
				" (records ", state.hlod_world_draw_records, ", lit pixels ", target.count_lit_pixels(), ", frame active ",
				state.hlod_frame_active, ", reason ", state.hlod_reason, ") ", done.describe());
		CHECK_MESSAGE(state.hlod_snapshot == installed, String(p_what), ": the world was submitted again");
	};
	settle(true, "no limit");
	scene.world_node->set_max_render_distance(6.0f);
	settle(true, "a limit beyond the wall");
	scene.world_node->set_max_render_distance(3.0f);
	settle(false, "a limit before the wall");
	scene.world_node->set_lod_bias(0.5f);
	settle(false, "a limit before the wall at lod_bias 0.5");
	scene.world_node->set_lod_bias(1.0f);
	view.scene.cam_projection.set_orthogonal(4.0f, 1.0f, 0.1f, 100.0f);
	view.scene.cam_orthogonal = true;
	settle(true, "orthographic, limit before the wall");
	view.scene.cam_projection.set_perspective(70.0f, 1.0f, 0.1f, 100.0f);
	view.scene.cam_orthogonal = false;
	settle(false, "perspective again, limit before the wall");
	// One place decides: lod_bias acts through tau here and never divides the limit, so at lod_bias 2 a 6 m limit still
	// draws the wall at 4 m (the per-splat cull, which divided by lod_bias, dropped it at 3 m).
	scene.world_node->set_max_render_distance(6.0f);
	scene.world_node->set_lod_bias(2.0f);
	settle(true, "a limit beyond the wall at lod_bias 2");
	scene.world_node->set_lod_bias(1.0f);
	scene.world_node->set_max_render_distance(0.0f);
	settle(true, "the limit removed at run time");
	// Only the limit changes, the camera at rest: 0 -> 3 m -> 0.
	scene.world_node->set_max_render_distance(3.0f);
	settle(false, "at rest, only the limit set to 3 m");
	scene.world_node->set_max_render_distance(0.0f);
	settle(true, "at rest, only the limit removed again");
}

// #1815, CI run 51626488770: a placed object is drawn in the same relative dispatch as the world (its splats packed into
// the atlas tail), so turning the per-splat distance test off for the whole dispatch also took the object's limit
// away. The depth shader now skips it only for the world's draw entries. Counted in the depth pass itself (its
// unclamped total): the wall's 5 splats and the object's 4, both 4 m down the view axis. Then the default limit, 0: an
// object 1,200 m away is drawn (on master the default of 1,000 m dropped it).
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] present target: max_render_distance keeps the per-splat limit of a placed object beside the world, and draws it at 1,200 m by default") {
	using namespace TestHlodPresentTarget;
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !ProjectSettings::get_singleton()) { FAIL("WorldSceneTree GPU harness required"); return; }
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(true, true);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("the world's renderer required"); return; }
	CHECK(scene.world_node->get_max_render_distance() == 0.0f);
	View view(target);
	view.scene.cam_projection.set_perspective(70.0f, 1.0f, 0.1f, 2000.0f);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	// Only the distance decides here: no size test may drop the object's splats, far away or near.
	renderer->set_tiny_splat_screen_radius(0.0f);
	renderer->set_lod_min_screen_size(0.0f);
	auto accepted = [&]() -> int64_t {
		const RID count = renderer->get_instance_pipeline_buffers().instance_count_buffer;
		GaussianSplatting::IndirectDispatchLayout layout = {};
		if (!count.is_valid()) { return -1; }
		const Vector<uint8_t> bytes = rd->buffer_get_data(count, 0, sizeof(layout));
		if (bytes.size() != int(sizeof(layout))) { return -1; }
		memcpy(&layout, bytes.ptr(), sizeof(layout));
		return int64_t(layout.unclamped_total);
	};
	auto settle = [&](bool p_world_drawn, int64_t p_splats, const char *p_what) {
		bool world = !p_world_drawn;
		int64_t kept = -1;
		const auto done = TestGaussianSplatting::gs_pump_until([&]() {
			scene.tree->process(0.0);
			if (!target.clear_to_black()) { return false; }
			renderer->render_scene_instance(&view.render);
			end_frame(renderer);
			const auto &state = renderer->get_resource_state();
			world = state.hlod_world_draw_records > 0;
			kept = accepted();
			return world == p_world_drawn && kept == p_splats && state.hlod_frame_active;
		});
		const auto &state = renderer->get_resource_state();
		CHECK_MESSAGE(done.ready(), String(p_what), ": world records ", world, " (expected ", p_world_drawn, "), the depth pass kept ",
				kept, " splats, expected ", p_splats, " (frame active ", state.hlod_frame_active, ", reason ", state.hlod_reason, ") ",
				done.describe());
	};
	settle(true, 9, "no limit, world and object at 4 m");
	scene.world_node->set_max_render_distance(3.0f);
	settle(false, 0, "a limit of 3 m: the cut drops the wall, the depth pass the object");
	scene.world_node->set_max_render_distance(6.0f);
	settle(true, 9, "a limit of 6 m keeps both");
	scene.world_node->set_max_render_distance(0.0f);
	// Large enough at 1,200 m to pass any screen-size test as well (splats of 5 m in a 1,200 m view).
	scene.object->set_scale(Vector3(100.0f, 100.0f, 100.0f));
	scene.object->set_position(Vector3(0.0f, 0.0f, -1200.0f));
	settle(true, 9, "the default limit 0: an object at 1,200 m is drawn");
}
