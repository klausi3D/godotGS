// PR-11a-3c3 (plan PR11A3C section 2.3; one-route ADR section 13.2): the HLOD route's memory budget G on a real present target.
//   N-c3-2: a world that does not fit G is refused at load, keyed, loud, and draws its objects only; a replacement that does
//           not fit is refused and the installed world keeps drawing.
//   N-c3-3: the route-owned ledger retires freed bytes for exactly as long as the device does (RD MEMORY_BUFFERS).
//   N-c3-4: the route-owned bytes cover the device bytes the route allocated (no source missing).
//   N-c3-5: G reaches every caller (the ledger, the admission, the stats), from the setting and capped at L.
//   N-c3-6: device bytes the route does not own never refuse the route; the device guard only stops optional growth.
//   #1674:  a draw list naming more splats than the bundle's capacity holds is refused, never drawn.
// PR-11a-3c4 (section 2.4): N-c4-1 resize drag, N-c4-2 G at run time, N-c4-3/4 FRAME_OVER_BUDGET held or not, N-c4-5 backoff.
#include "test_macros.h"
#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_asset.h"
#include "../core/gaussian_splat_hlod_runtime_data.h"
#include "../core/gaussian_splat_manager.h"
#include "../core/gaussian_splat_scene_director.h"
#include "../core/gaussian_splat_world.h"
#include "../interfaces/gpu_sorting_pipeline.h"
#include "../io/gaussian_splat_world_io.h"
#include "../lod/hlod_world_preparation.h"
#include "../lod/lod_config.h"
#include "../nodes/gaussian_splat_node_3d.h"
#include "../nodes/gaussian_splat_world_3d.h"
#include "../renderer/device_vram_ledger.h"
#include "../renderer/gpu_sorting_config.h"
#include "../renderer/gs_shadow_caster.h"
#include "../renderer/gaussian_splat_renderer.h"
#include "../renderer/hlod_budget_classes.h"
#include "../renderer/hlod_world_instances.h"
#include "../renderer/quantization_config.h"
#include "../renderer/sorting_contract.h"
#include "../renderer/render_debug_state_orchestrator.h"
#include "../renderer/tile_renderer.h"
#include "gs_test_present_target.h"
#include "gs_test_pump.h"
#include "gs_test_real_frame.h"
#include "gs_test_streamed_world.h"
#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/error/error_macros.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/os/os.h"
#include "core/os/thread.h"
#include "scene/main/scene_tree.h"
#include "servers/display_server.h"
#include "scene/main/viewport.h"
#include "scene/main/window.h"
#include "servers/rendering/renderer_rd/storage_rd/render_data_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/render_scene_data_rd.h"
#include "servers/rendering/rendering_server_globals.h"

#include <atomic>
#include <memory>

namespace TestHlodRouteBudget {

static const char *BUDGET_KEY = gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING;
static const Size2i VIEW_SIZE(64, 64);
// The target's rows run bottom-up; the wall at y = 0.125 lights rows 28..37, an object at y = -1.5 rows 12..17
// (test_hlod_present_target_gpu.cpp, measured on an RTX 3090).
static const int WORLD_ROWS_BEGIN = 22, WORLD_ROWS_END = 48;
static const int OBJECT_ROWS_BEGIN = 0, OBJECT_ROWS_END = 22;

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

// One project setting, restored afterwards (cleared when it was not set).
struct ScopedSetting {
	ProjectSettings *ps = ProjectSettings::get_singleton();
	String key;
	bool had = false;
	Variant previous;
	ScopedSetting(const String &p_key, const Variant &p_value) :
			key(p_key) {
		had = ps->has_setting(key);
		previous = had ? ps->get_setting(key) : Variant();
		ps->set_setting(key, p_value);
	}
	void set(const Variant &p_value) { ps->set_setting(key, p_value); }
	~ScopedSetting() {
		if (had) { ps->set_setting(key, previous); } else { ps->clear(key); }
	}
};

// The route a project gets: G at its default (0 = L), per-chunk quantization off.
struct DefaultRouteSettings {
	ProjectSettings *ps = ProjectSettings::get_singleton();
	ScopedSetting budget{ BUDGET_KEY, 0 };
	bool quantized_before = g_quantization_config.per_chunk_quantization;
	DefaultRouteSettings() { g_quantization_config.per_chunk_quantization = false; }
	~DefaultRouteSettings() { g_quantization_config.per_chunk_quantization = quantized_before; }
};

// Five splats in a row, 4 m in front of the default camera (the world's rows).
static Ref<GaussianSplatWorld> wall_world() {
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
	Ref<GaussianSplatWorld> world;
	world.instantiate();
	world->set_gaussian_data(data);
	world->set_path_cache("res://gs_route_budget_wall.gsplatworld"); // The node warns about a world without a file; cases count its warnings.
	return world;
}

static Ref<GaussianSplatAsset> object_asset() {
	Ref<GaussianSplatAsset> asset;
	asset.instantiate();
	asset->set_splat_count(4);
	PackedFloat32Array positions, scales, rotations, dc, opacity;
	for (uint32_t i = 0; i < 4; ++i) {
		positions.push_back(0.1f * float(i));
		positions.push_back(0.0f);
		positions.push_back(0.0f);
		for (int a = 0; a < 3; ++a) {
			scales.push_back(0.05f);
			dc.push_back(1.0f);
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

// A SceneTree scene with the director, an optional object (in the object's rows) and an optional world node.
struct Scene {
	SceneTree *tree = SceneTree::get_singleton();
	GaussianSplatSceneDirector *owned_director = nullptr;
	GaussianSplatWorld3D *world_node = nullptr;
	GaussianSplatNode3D *object = nullptr;
	// Review K-M2: a scene in a World3D of its own (a SubViewport with own_world_3d) gets a renderer of its own, fresh: the
	// director shares one renderer per scenario, and the root's has drawn in earlier cases.
	SubViewport *own_world = nullptr;
	Node *parent = nullptr;

	explicit Scene(bool p_object, bool p_own_world = false) {
		if (!GaussianSplatSceneDirector::get_singleton()) { owned_director = memnew(GaussianSplatSceneDirector); }
		parent = tree->get_root();
		if (p_own_world) {
			own_world = memnew(SubViewport);
			own_world->set_use_own_world_3d(true);
			tree->get_root()->add_child(own_world);
			parent = own_world;
		}
		if (p_object) { add_object(); }
		tree->process(0.0);
	}
	void add_object() {
		object = memnew(GaussianSplatNode3D);
		object->set_splat_asset(object_asset());
		object->set_position(Vector3(-0.15f, -1.5f, -4.0f));
		parent->add_child(object);
	}
	void add_world(const Ref<GaussianSplatWorld> &p_world) {
		world_node = memnew(GaussianSplatWorld3D);
		world_node->set_auto_apply_on_ready(false);
		world_node->set_world(p_world);
		parent->add_child(world_node);
		tree->process(0.0);
		world_node->apply_world();
	}
	// A world node without data: it obtains its renderer and creates no GPU resources.
	void add_empty_world_node() {
		world_node = memnew(GaussianSplatWorld3D);
		world_node->set_auto_apply_on_ready(false);
		parent->add_child(world_node);
		tree->process(0.0);
	}
	void remove_world() {
		if (!world_node) { return; }
		parent->remove_child(world_node);
		memdelete(world_node);
		world_node = nullptr;
		tree->process(0.0);
	}
	~Scene() {
		remove_world();
		if (object) {
			parent->remove_child(object);
			memdelete(object);
		}
		tree->process(0.0);
		if (own_world) {
			tree->get_root()->remove_child(own_world);
			memdelete(own_world);
			tree->process(0.0);
		}
		if (owned_director) { memdelete(owned_director); }
	}
	Ref<GaussianSplatRenderer> renderer() const {
		if (world_node) { return world_node->get_renderer(); }
		return object ? object->get_renderer() : Ref<GaussianSplatRenderer>();
	}
};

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

// Ends the device frame as the engine does (Main::iteration: the swap, then the drawn-frame count), so frees the device
// defers are carried out and the route's retiring bytes expire, as in a running game. Then begins the next server frame as
// RenderingServerDefault::_draw does (RendererCompositor::begin_frame advances the compositor's frame number, the frame
// identity of the route's multi-view count), so views rendered before the next advance share one frame, as in a game.
// The shared fixture (gs_test_real_frame.h) does both and fails the case when one of the three clocks did not advance.
static void advance_device_frame() {
	TestGaussianSplatting::gs_end_real_frame(RenderingDevice::get_singleton());
}

// Renders one main view on a cleared target; returns the lit pixels of the world's and the object's rows.
struct FrameLight {
	int64_t world = -1;
	int64_t object = -1;
};
static FrameLight render_frame(SceneTree *p_tree, const Ref<GaussianSplatRenderer> &p_renderer, TestGaussianSplatting::GsTestPresentTarget &p_target,
		View &p_view) {
	p_tree->process(0.0);
	FrameLight out;
	if (!p_target.clear_to_black()) { return out; }
	p_renderer->render_scene_instance(&p_view.render);
	out.world = lit_pixels_in_rows(p_target, WORLD_ROWS_BEGIN, WORLD_ROWS_END);
	out.object = lit_pixels_in_rows(p_target, OBJECT_ROWS_BEGIN, OBJECT_ROWS_END);
	advance_device_frame();
	return out;
}

static String pump_until_active(SceneTree *p_tree, const Ref<GaussianSplatRenderer> &p_renderer, View &p_view, bool p_advance = true) {
	const auto active = TestGaussianSplatting::gs_pump_until([&]() {
		p_tree->process(0.0);
		p_renderer->render_scene_instance(&p_view.render);
		if (p_advance) { advance_device_frame(); }
		const auto &state = p_renderer->get_resource_state();
		return state.hlod_frame_active && state.hlod_reason == String("active") && p_renderer->has_rendered_content();
	});
	if (active.ready()) { return String(); }
	const auto &state = p_renderer->get_resource_state();
	return vformat("the HLOD route never became active (reason %s, admission %s) %s", state.hlod_reason,
			gs_hlod_budget::world_admission_name(state.hlod_world_admission), active.describe());
}

// Counts the warnings that contain one text.
struct ScopedWarnings : public ErrorHandlerList {
	String text;
	int count = 0;
	static void capture(void *p_userdata, const char *, const char *, int, const char *p_error, const char *p_message, bool,
			ErrorHandlerType p_type) {
		if (p_type != ERR_HANDLER_WARNING) { return; }
		ScopedWarnings *self = static_cast<ScopedWarnings *>(p_userdata);
		const String message = String::utf8(p_error ? p_error : "") + String::utf8(p_message ? p_message : "");
		if (message.contains(self->text)) { ++self->count; }
	}
	explicit ScopedWarnings(const String &p_text) :
			text(p_text) {
		errfunc = capture;
		userdata = this;
		add_error_handler(this);
	}
	~ScopedWarnings() { remove_error_handler(this); }
};

// A rejected submission follows the renderer warning with this exact director error.
// ERR_PRINT_OFF silences the expected log only around the attempted submission.
// Count other errors in that window too, so no unrelated failure goes unnoticed.
struct ScopedExchangeErrors : public ErrorHandlerList {
	int expected = 0;
	int unexpected = 0;
	static void capture(void *p_userdata, const char *, const char *, int, const char *p_error, const char *p_message, bool,
			ErrorHandlerType p_type) {
		if (p_type != ERR_HANDLER_ERROR) { return; }
		auto *self = static_cast<ScopedExchangeErrors *>(p_userdata);
		const String message = String::utf8(p_error ? p_error : "") + String::utf8(p_message ? p_message : "");
		if (message.contains(vformat("[GaussianSplatSceneDirector] Failed to apply world submission contract (err=%d).", int(ERR_UNAVAILABLE)))) {
			++self->expected;
		} else {
			++self->unexpected;
		}
	}
	ScopedExchangeErrors() {
		errfunc = capture;
		userdata = this;
		add_error_handler(this);
	}
	~ScopedExchangeErrors() { remove_error_handler(this); }
};

// A wall world with its tree baked, so the snapshot the node submits and the one a probe admits are the same tree.
static Ref<GaussianSplatWorld> baked_wall_world() {
	Ref<GaussianSplatWorld> world = wall_world();
	return world->bake_hlod() == OK ? world : Ref<GaussianSplatWorld>();
}

// A wall of p_count splats in the world's rows (a grid across x, y in 0.05..0.2, z = -4): with thousands of splats its
// tree has many nodes, so a streamed bundle holds a pool of several pages.
static Ref<GaussianSplatWorld> dense_wall_world(uint32_t p_count, float p_scale = 0.01f) {
	Ref<GaussianData> data;
	data.instantiate();
	LocalVector<Gaussian> splats;
	splats.resize(p_count);
	const uint32_t columns = 128;
	const uint32_t rows = MAX<uint32_t>(1u, (p_count + columns - 1u) / columns);
	for (uint32_t i = 0; i < p_count; ++i) {
		const float u = (float(i % columns) + 0.5f) / float(columns);
		const float v = (float(i / columns) + 0.5f) / float(rows);
		splats[i].position = Vector3(-0.6f + 1.2f * u, 0.05f + 0.15f * v, -4.0f);
		splats[i].scale = Vector3(p_scale, p_scale, p_scale);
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

// The wall as a V4 paged world (written to p_path and loaded back): it can only stream, so its bundle has a page pool.
static Ref<GaussianSplatWorld> paged_wall_world(const String &p_path, uint32_t p_count = 0) {
	Ref<GaussianSplatWorld> source = p_count > 0 ? dense_wall_world(p_count) : wall_world();
	if (source->bake_hlod() != OK || source->save_hlod_paged(p_path) != OK) { return Ref<GaussianSplatWorld>(); }
	Error err = ERR_BUG;
	ResourceFormatLoaderGaussianSplatWorld loader;
	Ref<GaussianSplatWorld> paged = loader.load(p_path, "", &err);
	if (err != OK || paged.is_null() || !paged->has_hlod_paged_source()) { return Ref<GaussianSplatWorld>(); }
	return paged;
}

// The classes the renderer's admission computes for `p_world` in the scene as it is now (the same function the install runs).
static bool probe_classes(const Ref<GaussianSplatRenderer> &p_renderer, const Ref<GaussianSplatWorld> &p_world, gs_hlod_budget::Classes &r_classes) {
	Ref<GaussianSplatHlodRuntimeData> snapshot;
	String reason;
	if (p_world.is_null() || p_world->capture_hlod_runtime_snapshot(snapshot, reason) != OK || snapshot.is_null()) { return false; }
	const gs_hlod_budget::WorldDecision probe = p_renderer->admit_hlod_world(snapshot, p_renderer->get_max_splats());
	r_classes = probe.classes;
	return probe.kind == gs_hlod_budget::WorldAdmission::WHOLE;
}

// G such that the objects' and the frame's classes fit and the world class W is (almost) empty: no world fits, objects draw.
static int64_t g_without_world_class(const gs_hlod_budget::Classes &p_classes) {
	return int64_t((p_classes.o + p_classes.f) * 100u / (100u - gs_hlod_budget::MARGIN_PERCENT) + 64u);
}

#define GS_ROUTE_BUDGET_PREAMBLE()                                                                                      \
	RenderingDevice *rd = RenderingDevice::get_singleton();                                                             \
	if (!rd || !SceneTree::get_singleton() || !SceneTree::get_singleton()->get_root() || !ProjectSettings::get_singleton()) { \
		FAIL("WorldSceneTree GPU harness required");                                                                    \
		return;                                                                                                         \
	}                                                                                                                   \
	TestGaussianSplatting::GsTestPresentTarget target(VIEW_SIZE);                                                       \
	if (!target.is_valid()) {                                                                                           \
		FAIL("present target: ", target.get_failure());                                                                 \
		return;                                                                                                         \
	}                                                                                                                   \
	DefaultRouteSettings settings;                                                                                      \
	ScopedSortDevice manager_device(rd)

// N-c3-2 (first load): a world whose class W cannot hold even a minimal streamer is refused before install with
// hlod_world_over_budget_class:coarsest_cut_exceeds_world_class, warned once, shown as a configuration warning, and its
// world route is closed: the objects draw (objects-only), the world's rows stay dark in every frame. A new submission under
// a G that fits admits it and the world draws. Before c3 there was no admission: the world was installed and the frame
// braked or drew under the device-wide limit.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a world over its class is refused at load, keyed and loud, and only its objects draw") {
	GS_ROUTE_BUDGET_PREAMBLE();
	Scene scene(true);
	// Admitted once at the real G, for the classes this scene has (O, F at the size the route renders).
	scene.add_world(wall_world());
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const auto &state = renderer->get_resource_state();
	REQUIRE_MESSAGE(state.hlod_world_admission == gs_hlod_budget::WorldAdmission::WHOLE, "control: the wall is admitted ",
			gs_hlod_budget::world_admission_name(state.hlod_world_admission), " at the real G");
	CHECK(state.hlod_budget_classes.g == state.hlod_budget_g_bytes);
	CHECK(state.hlod_budget_classes.w > 0);
	scene.remove_world();
	// The objects-only route draws again before the world comes back.
	const auto objects_only = TestGaussianSplatting::gs_pump_until([&]() { return render_frame(scene.tree, renderer, target, view).object > 0; });
	REQUIRE_MESSAGE(objects_only.ready(), "the objects did not draw alone (reason ", state.hlod_reason, ") ", objects_only.describe());
	const Ref<GaussianSplatWorld> world = baked_wall_world();
	gs_hlod_budget::Classes probe;
	REQUIRE_MESSAGE(probe_classes(renderer, world, probe), "control: the probe does not admit the wall at the real G");
	renderer->test_set_hlod_route_limit_override(g_without_world_class(probe));
	struct ClearOverride {
		Ref<GaussianSplatRenderer> renderer;
		~ClearOverride() { renderer->test_set_hlod_route_limit_override(0); }
	} clear_override{ renderer };
	const uint64_t refusals = state.hlod_world_admission_refusals;
	ScopedWarnings warned("does not fit the route budget");
	scene.add_world(world);
	CHECK_MESSAGE(state.hlod_world_admission == gs_hlod_budget::WorldAdmission::REFUSED, "admission ",
			gs_hlod_budget::world_admission_name(state.hlod_world_admission), " (classes o ", state.hlod_budget_classes.o, " f ",
			state.hlod_budget_classes.f, " w ", state.hlod_budget_classes.w, " g ", state.hlod_budget_classes.g, ")");
	CHECK_MESSAGE(state.hlod_world_admission_reason == String("hlod_world_over_budget_class:coarsest_cut_exceeds_world_class"),
			"reason ", state.hlod_world_admission_reason);
	CHECK(state.hlod_world_admission_refusals == refusals + 1);
	CHECK_MESSAGE(warned.count == 1, "the refusal warned ", warned.count, " times at load");
	const PackedStringArray warnings = scene.world_node->get_configuration_warnings();
	const bool warning_names_class = warnings.size() == 1 && warnings[0].contains("coarsest_cut_exceeds_world_class");
	CHECK_MESSAGE(warning_names_class, "configuration warnings ", warnings.size());
	// The install replaced the objects' bundle; the objects-only bundle is rebuilt (counted below from its first frame).
	const auto rebuilt = TestGaussianSplatting::gs_pump_until([&]() { return render_frame(scene.tree, renderer, target, view).object > 0; });
	CHECK_MESSAGE(rebuilt.ready(), "the objects never drew next to the refused world (reason ", state.hlod_reason, ") ", rebuilt.describe());
	int frames = 0, world_lit = 0, object_dark = 0;
	const auto refused = TestGaussianSplatting::gs_pump_until([&]() {
		const FrameLight light = render_frame(scene.tree, renderer, target, view);
		world_lit += light.world != 0 ? 1 : 0;
		object_dark += light.object <= 0 ? 1 : 0;
		return ++frames >= 30;
	}, TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, 29);
	CHECK_MESSAGE(refused.ready(), refused.describe());
	CHECK_MESSAGE(world_lit == 0, "the refused world drew in ", world_lit, " of ", frames, " frames");
	CHECK_MESSAGE(object_dark == 0, "the objects did not draw in ", object_dark, " of ", frames, " frames (reason ", state.hlod_reason, ")");
	CHECK_MESSAGE(state.hlod_world_draw_records == 0, "world draw records ", state.hlod_world_draw_records);
	CHECK_MESSAGE(warned.count == 1, "the refusal warned ", warned.count, " times (once per world)");
	// G that fits: a new submission admits the world and it draws.
	renderer->test_set_hlod_route_limit_override(0);
	scene.world_node->apply_world();
	CHECK_MESSAGE(state.hlod_world_admission == gs_hlod_budget::WorldAdmission::WHOLE, "re-admission ",
			gs_hlod_budget::world_admission_name(state.hlod_world_admission));
	const auto drawn = TestGaussianSplatting::gs_pump_until([&]() {
		const FrameLight light = render_frame(scene.tree, renderer, target, view);
		return light.world > 0 && light.object > 0 && state.hlod_world_draw_records > 0;
	});
	CHECK_MESSAGE(drawn.ready(), "the re-admitted world never drew (reason ", state.hlod_reason, ") ", drawn.describe());
	CHECK(scene.world_node->get_configuration_warnings().is_empty());
}

// Review M3 (PR #1677 round 1): a world refused at load under G comes back when only the G setting changes (no new submission).
// Without objects, so the refused frames never reach the publication (the re-admission is looked at once per main view).
// Mutation: a refused world excluded from the re-admission: the world never draws, red.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a world refused at load is admitted when only the G setting is raised") {
	GS_ROUTE_BUDGET_PREAMBLE();
	Scene scene(false);
	settings.budget.set(1); // 1 MiB: not even the frame class fits.
	scene.add_world(wall_world());
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const auto &state = renderer->get_resource_state();
	for (int i = 0; i < 4; ++i) { render_frame(scene.tree, renderer, target, view); }
	REQUIRE_MESSAGE(state.hlod_world_admission == gs_hlod_budget::WorldAdmission::REFUSED, "forcing premise: admission ",
			gs_hlod_budget::world_admission_name(state.hlod_world_admission), " under G = 1 MiB");
	const uint64_t readmissions = state.hlod_budget_readmissions;
	settings.budget.set(0);
	const auto drawn = TestGaussianSplatting::gs_pump_until([&]() {
		const FrameLight light = render_frame(scene.tree, renderer, target, view);
		return light.world > 0 && state.hlod_world_draw_records > 0;
	});
	CHECK_MESSAGE(drawn.ready(), "the refused world never came back after G was raised (admission ",
			gs_hlod_budget::world_admission_name(state.hlod_world_admission), ", reason ", state.hlod_reason, ") ", drawn.describe());
	CHECK(state.hlod_world_admission == gs_hlod_budget::WorldAdmission::WHOLE);
	CHECK_MESSAGE(state.hlod_budget_readmissions == readmissions + 1, "re-admissions +", (state.hlod_budget_readmissions - readmissions));
	CHECK(scene.world_node->get_configuration_warnings().is_empty());
	CHECK_MESSAGE(state.hlod_route_ledger.peak_bytes() <= state.hlod_budget_g_bytes, "route peak ", state.hlod_route_ledger.peak_bytes(), " over G ",
			state.hlod_budget_g_bytes);
}

// N-c3-2 (replacement): with an admitted world installed, a submission whose world does not fit G is refused before anything
// of it is installed (K5, C-B2): keyed (hlod_budget_admission_last_refusal), counted, and the installed world keeps drawing in
// every frame. Before c3 the old bundle was released for a new one that then braked.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a replacement world over its class is refused and the installed world keeps drawing") {
	GS_ROUTE_BUDGET_PREAMBLE();
	Scene scene(false);
	scene.add_world(wall_world());
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const auto &state = renderer->get_resource_state();
	REQUIRE(state.hlod_world_admission == gs_hlod_budget::WorldAdmission::WHOLE);
	const Ref<GaussianSplatHlodRuntimeData> installed = state.hlod_snapshot;
	const Ref<GaussianSplatWorld> replacement = baked_wall_world();
	gs_hlod_budget::Classes probe;
	REQUIRE_MESSAGE(probe_classes(renderer, replacement, probe), "control: the probe does not admit the replacement at the real G");
	REQUIRE(state.hlod_world_admission == gs_hlod_budget::WorldAdmission::WHOLE); // The probe changed nothing.
	renderer->test_set_hlod_route_limit_override(g_without_world_class(probe));
	struct ClearOverride {
		Ref<GaussianSplatRenderer> renderer;
		~ClearOverride() { renderer->test_set_hlod_route_limit_override(0); }
	} clear_override{ renderer };
	const uint64_t refusals = state.hlod_world_admission_refusals;
	scene.world_node->set_world(replacement); // In the tree, set_world() submits the new world (apply_world()).
	CHECK_MESSAGE(state.hlod_world_admission_refusals == refusals + 1, "refusals +", state.hlod_world_admission_refusals - refusals);
	scene.world_node->apply_world(); // Submitted again: refused again, counted again.
	CHECK_MESSAGE(state.hlod_world_admission_refusals == refusals + 2, "refusals +", state.hlod_world_admission_refusals - refusals);
	CHECK_MESSAGE(state.hlod_world_admission_last_refusal == String("hlod_world_over_budget_class:coarsest_cut_exceeds_world_class"),
			"last refusal ", state.hlod_world_admission_last_refusal);
	CHECK_MESSAGE(state.hlod_snapshot == installed, "the refused world replaced the installed one");
	CHECK(state.hlod_world_admission == gs_hlod_budget::WorldAdmission::WHOLE);
	int frames = 0, worldless = 0;
	const auto kept = TestGaussianSplatting::gs_pump_until([&]() {
		const FrameLight light = render_frame(scene.tree, renderer, target, view);
		worldless += (light.world <= 0 || state.hlod_world_draw_records == 0) ? 1 : 0;
		return ++frames >= 30;
	}, TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, 29);
	CHECK_MESSAGE(kept.ready(), kept.describe());
	CHECK_MESSAGE(worldless == 0, worldless, " of ", frames, " frames drew no world after the refused replacement (reason ", state.hlod_reason, ")");
}

// #1933: a node that draws a world gets another one. A worker packs it and the renderer uploads it in portions beside the drawn
// one, which stays until then. What the GPU gets is byte for byte what the direct way (apply_world()) writes, and at no
// measurement are both worlds together over G.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a world prepared beside the drawn one is the same on the GPU as one that is applied at once (#1933)") {
	GS_ROUTE_BUDGET_PREAMBLE();
	const Ref<GaussianSplatWorld> first = baked_wall_world();
	const Ref<GaussianSplatWorld> second = dense_wall_world(70000u);
	REQUIRE(first.is_valid());
	REQUIRE(second->bake_hlod() == OK);
	for (const bool quantized : { false, true }) {
		CAPTURE(quantized);
		g_quantization_config.per_chunk_quantization = quantized;
		Scene scene(true);
		scene.add_world(first);
		Ref<GaussianSplatRenderer> renderer = scene.renderer();
		if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
		View view(target);
		const String failure = pump_until_active(scene.tree, renderer, view);
		if (!failure.is_empty()) { FAIL(failure); return; }
		const auto &state = renderer->get_resource_state();
		const auto frame = [&]() {
			RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
			return render_frame(scene.tree, renderer, target, view);
		};
		const auto draws = [&](const Ref<GaussianSplatWorld> &p_world) {
			return state.hlod_frame_active && state.hlod_prepared_snapshot.is_valid() && state.hlod_prepared_snapshot->source_world == p_world;
		};
		const auto buffers = [&]() {
			const auto &b = state.hlod_relative.buffers;
			Vector<Vector<uint8_t>> out;
			for (RID rid : { b.atlas_gaussian_buffer, b.chunk_meta_buffer, b.asset_chunk_index_buffer, b.asset_meta_buffer }) { out.push_back(rd->buffer_get_data(rid)); }
			if (quantized) { out.push_back(rd->buffer_get_data(b.quantization_buffer)); }
			return out;
		};
		scene.world_node->set_world(second);
		scene.world_node->apply_world(); // At once.
		const auto direct_shown = TestGaussianSplatting::gs_pump_until([&]() { frame(); return draws(second); }, TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, 4);
		if (!direct_shown.ready()) { FAIL("premise: the applied world is not drawn (", state.hlod_reason, ") ", direct_shown.describe()); return; }
		const Vector<Vector<uint8_t>> direct = buffers();
		scene.world_node->set_world(first);
		scene.world_node->apply_world();
		const auto first_back = TestGaussianSplatting::gs_pump_until([&]() { frame(); return draws(first); }, TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, 4);
		if (!first_back.ready()) { FAIL("premise: the first world is not drawn again (", state.hlod_reason, ") ", first_back.describe()); return; }

		renderer->test_reset_hlod_route_peak();
		scene.world_node->set_world(second);
		CHECK(scene.world_node->get_world() == second);
		RID loaded;
		int portions = 0, dark = 0;
		const auto shown = TestGaussianSplatting::gs_pump_until([&]() {
			const FrameLight light = frame();
			dark += light.world <= 0 || light.object <= 0 ? 1 : 0;
			if (state.hlod_incoming.atlas.owned_count != 0) {
				loaded = state.hlod_incoming.atlas.owned[0];
				++portions;
				CHECK(draws(first));
			}
			return draws(second);
		});
		CHECK_MESSAGE(shown.ready(), "the prepared world was not shown (", state.hlod_reason, ") ", shown.describe());
		CHECK_MESSAGE(dark == 0, dark, " frames without the world or the object");
		CHECK_MESSAGE(portions >= (quantized ? 1 : 2), "uploaded in ", portions, " portions");
		CHECK_MESSAGE((loaded.is_valid() && state.hlod_relative.buffers.atlas_gaussian_buffer == loaded), "the bundle did not take the uploaded atlas over");
		CHECK_FALSE(bool(state.hlod_incoming.packed));
		CHECK_MESSAGE(state.hlod_route_ledger.live_bytes(RouteOwnedLedger::BUNDLE) == state.hlod_relative.bytes, "the ledger holds ",
				state.hlod_route_ledger.live_bytes(RouteOwnedLedger::BUNDLE), " bytes, the bundle ", state.hlod_relative.bytes);
		CHECK_MESSAGE(state.hlod_route_ledger.peak_bytes() <= state.hlod_budget_g_bytes, "route peak ", state.hlod_route_ledger.peak_bytes(), " over G ", state.hlod_budget_g_bytes);
		const Vector<Vector<uint8_t>> prepared = buffers();
		const struct { String name; int64_t record; } layout[] = {
			{ "atlas", int64_t(quantized ? sizeof(PackedGaussianQuantized) : sizeof(PackedGaussian)) }, { "chunk_meta", int64_t(sizeof(ChunkMetaGPU)) },
			{ "asset_chunk_index", int64_t(sizeof(AssetChunkIndexGPU)) }, { "asset_meta", int64_t(sizeof(AssetMetaGPU)) }, { "quantization", int64_t(sizeof(ChunkQuantizationGPU)) }
		};
		for (int i = 0; i < direct.size(); ++i) {
			const int64_t size = direct[i].size();
			if (size == 0 || size != prepared[i].size()) { FAIL(layout[i].name, ": ", size, " and ", prepared[i].size(), " bytes"); return; }
			// Every byte, and on a difference the first word of it: which record, and where in the record.
			int64_t at = 0;
			while (at < size && direct[i][at] == prepared[i][at]) { ++at; }
			at -= at % 4;
			uint32_t words[2] = {};
			if (at < size) {
				memcpy(&words[0], direct[i].ptr() + at, sizeof(uint32_t));
				memcpy(&words[1], prepared[i].ptr() + at, sizeof(uint32_t));
			}
			CHECK_MESSAGE(at == size, layout[i].name, " differs first in record ", at / layout[i].record, " at byte ", at % layout[i].record, " of ", layout[i].record,
					": ", words[0], " applied at once, ", words[1], " prepared");
		}
	}
}

// #1933: G takes the new world whole, but not beside the drawn one. Nothing of it is uploaded
// ahead then, G holds at every measurement, and it is shown as a world that nobody prepared.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a world that does not fit beside the drawn one is not loaded beside it (#1933)") {
	GS_ROUTE_BUDGET_PREAMBLE();
	const Ref<GaussianSplatWorld> first = dense_wall_world(70000u);
	const Ref<GaussianSplatWorld> second = dense_wall_world(70000u);
	REQUIRE(first->bake_hlod() == OK);
	REQUIRE(second->bake_hlod() == OK);
	Scene scene(false);
	scene.add_world(first);
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const auto &state = renderer->get_resource_state();
	struct ClearOverride {
		Ref<GaussianSplatRenderer> renderer;
		~ClearOverride() { renderer->test_set_hlod_route_limit_override(0); }
	} clear_override{ renderer };
	const auto settled = TestGaussianSplatting::gs_pump_until([&]() {
		render_frame(scene.tree, renderer, target, view);
		return state.hlod_frame_active && state.hlod_route_ledger.retiring_bytes() == 0;
	}, TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, 8);
	if (!settled.ready()) { FAIL("premise: something still retires, ", state.hlod_route_ledger.retiring_bytes(), " bytes, ", settled.describe()); return; }
	// Room for what is there and three quarters of another atlas.
	const uint64_t atlas = uint64_t(state.hlod_prepared_snapshot->leaf_count + state.hlod_prepared_snapshot->parent_count) * sizeof(PackedGaussian);
	const int64_t tight = int64_t(state.hlod_route_ledger.total() + atlas / 4u * 3u);
	renderer->test_set_hlod_route_limit_override(tight);
	gs_hlod_budget::Classes probe;
	REQUIRE_MESSAGE(probe_classes(renderer, second, probe), "premise: the world alone does not fit whole under G = ", tight);
	renderer->test_reset_hlod_route_peak();
	scene.world_node->set_world(second);
	REQUIRE_MESSAGE(scene.world_node->get_edit_status() == GaussianSplatWorld3D::EDIT_STATUS_UPDATING, "premise: the world was not prepared");
	bool uploaded = false, refused = false;
	const auto shown = TestGaussianSplatting::gs_pump_until([&]() {
		RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
		uploaded = uploaded || state.hlod_incoming.atlas.owned_count != 0;
		refused = refused || renderer->get_incoming_world_state() == GaussianSplatRenderer::IncomingWorldState::REFUSED;
		render_frame(scene.tree, renderer, target, view);
		return state.hlod_frame_active && state.hlod_prepared_snapshot.is_valid() && state.hlod_prepared_snapshot->source_world == second;
	});
	CHECK_MESSAGE(shown.ready(), "the world was not shown under G = ", tight, " (", state.hlod_reason, ") ", shown.describe());
	CHECK_MESSAGE(refused, "premise: both worlds fit under G = ", tight);
	CHECK_FALSE(uploaded);
	CHECK_MESSAGE(state.hlod_route_ledger.peak_bytes() <= uint64_t(tight), "route peak ", state.hlod_route_ledger.peak_bytes(), " over G ", tight);
}

// Exercise the real frame_pre_draw path with either a tight budget (the
// worlds share outputs) or distinct capacities with room for both pairs.
enum class PagedExchange {
	COMPLETE, DONOR_CLEARED, TARGET_CHANGED, TARGET_CHANGED_AFTER_REFUSAL, BROKEN_ROOT,
	LOWER_NOW, LOWER_FIRST, LOWER_REFUSED, DONOR_FAILED, LOWER_ROOM, LOWER_AFTER_READY,
	LOWER_AFTER_RECLAIM, LOWER_AFTER_LOADING_RECLAIM, OTHER_CAPACITY, RETRY_REFUSED, LAST_TRY_REFUSED
};
// The smallest limit, in steps, under which the renderer that drew `p_first` draws `p_second` once nothing else is loaded. It is
// measured, because it depends on the grid, the scratch and the allocation sizes of the device. Only a limit that the route refuses counts
// as too small. A load that is not finished in time says nothing about its limit and ends the search. 0: none was found, r_failure says why.
static uint64_t smallest_limit_after(const Ref<GaussianSplatWorld> &p_first, const Ref<GaussianSplatWorld> &p_second, uint64_t p_from, uint64_t p_step,
		TestGaussianSplatting::GsTestPresentTarget &p_target, String &r_failure) {
	Scene scene(false, true);
	scene.add_empty_world_node();
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { r_failure = "the world node did not obtain its renderer"; return 0; }
	View view(p_target);
	const auto &state = renderer->get_resource_state();
	enum class Outcome { DRAWN, REFUSED, UNFINISHED };
	r_failure = "every limit tried was refused";
	uint64_t limit = 0;
	for (uint64_t steps = 0; steps <= 40 && limit == 0; ++steps) {
		const auto draws = [&](const Ref<GaussianSplatWorld> &p_world, uint64_t p_limit) {
			// Refused is final once nothing retires any more and the route has said so in 60 frames running.
			static constexpr int REFUSED_FRAMES = 60;
			renderer->test_set_hlod_route_limit_override(int64_t(p_limit));
			scene.world_node->set_world(p_world);
			scene.world_node->apply_world();
			bool drawn = false;
			int refused = 0;
			const auto decided = TestGaussianSplatting::gs_pump_until([&]() {
				RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
				const FrameLight light = render_frame(scene.tree, renderer, p_target, view);
				const bool settled = state.hlod_route_ledger.retiring_bytes() == 0;
				drawn = settled && light.world > 0 && state.hlod_frame_active && state.hlod_world_draw_records > 0;
				const bool refuses = state.hlod_world_admission == gs_hlod_budget::WorldAdmission::REFUSED ||
						state.hlod_reason == String("hlod_candidate_memory_limit");
				refused = settled && refuses ? refused + 1 : 0;
				return drawn || refused >= REFUSED_FRAMES;
			});
			if (decided.ready()) { return drawn ? Outcome::DRAWN : Outcome::REFUSED; }
			r_failure = vformat("under a limit of %d bytes the world was neither drawn nor refused (%s) %s", int64_t(p_limit), state.hlod_reason, decided.describe());
			return Outcome::UNFINISHED;
		};
		const uint64_t tried = p_from + steps * p_step;
		const Outcome before = draws(p_first, 0);
		if (before != Outcome::DRAWN) {
			if (before == Outcome::REFUSED) { r_failure = "the first world was refused without a limit"; }
			break;
		}
		scene.world_node->set_world(Ref<GaussianSplatWorld>());
		scene.tree->process(0.0);
		const Outcome alone = draws(p_second, tried);
		if (alone == Outcome::UNFINISHED) { break; }
		if (alone == Outcome::DRAWN) { limit = tried; }
		scene.world_node->set_world(Ref<GaussianSplatWorld>());
		scene.tree->process(0.0);
	}
	renderer->test_set_hlod_route_limit_override(0);
	return limit;
}
static void check_paged_exchange(PagedExchange p_exchange) {
	GS_ROUTE_BUDGET_PREAMBLE();
	const String stem = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_paged_exchange_%d", int64_t(OS::get_singleton()->get_ticks_usec())));
	struct Packages {
		String first, second;
		~Packages() {
			DirAccess::remove_absolute(first);
			DirAccess::remove_absolute(second);
		}
	} files{ stem + "_a.gsplatworld", stem + "_b.gsplatworld" };
	const bool reclaim_loading = p_exchange == PagedExchange::LOWER_AFTER_LOADING_RECLAIM;
	const bool late = p_exchange == PagedExchange::LOWER_AFTER_READY || p_exchange == PagedExchange::LOWER_AFTER_RECLAIM || reclaim_loading;
	const bool separate = p_exchange == PagedExchange::LOWER_ROOM || late;
	if (separate) { settings.budget.set(256); }
	const Ref<GaussianSplatWorld> first = paged_wall_world(files.first, p_exchange == PagedExchange::OTHER_CAPACITY ? 20000 : 90000);
	const Ref<GaussianSplatWorld> second = paged_wall_world(files.second, separate ? 20000 : 90000);
	if (first.is_null() || second.is_null()) { FAIL("could not load both paged walls"); return; }
	Scene scene(false, true);
	scene.add_world(first);
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("missing World3D renderer"); return; }
	View view(target);
	auto &state = renderer->get_resource_state();
	const auto settled = TestGaussianSplatting::gs_pump_until([&]() {
		const FrameLight light = render_frame(scene.tree, renderer, target, view);
		return light.world > 0 && state.hlod_streaming && state.hlod_frame_active && state.hlod_route_ledger.retiring_bytes() == 0;
	}, TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, 8);
	if (!settled.ready()) { FAIL("first wall did not settle: ", state.hlod_reason, " ", settled.describe()); return; }
	auto &draw = state.hlod_relative.buffers;
	const RID refs = draw.splat_ref_buffer, entries = draw.hlod_draw_entry_buffer;
	const uint64_t outputs = uint64_t(draw.max_visible_splats) * (sizeof(SplatRefGPU) + sizeof(uint32_t));
	if (!outputs || !rd->buffer_is_valid(refs) || !rd->buffer_is_valid(entries)) { FAIL("no draw outputs"); return; }
	// The wanted world is drawn before the deadline, without another call of the game, and the
	// old one until then. p_gap: only the submission without the exchange may leave frames without a world. That gap lasts
	// until the first attempt the brake's backoff allows after the retire window of the old bundle (frame delay + 1), and then
	// the load of the first pages, which depends on the disk: at most the 60 frames after which the route no longer waits for a page.
	const auto arrives = [&](const Ref<GaussianSplatHlodRuntimeData> &p_donor, bool p_gap) {
		int frames = 0, dark = 0, loading = 0;
		const auto shown = TestGaussianSplatting::gs_pump_until([&]() {
			RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
			const FrameLight light = render_frame(scene.tree, renderer, target, view);
			++frames;
			dark += light.world <= 0 ? 1 : 0;
			loading += light.world <= 0 && state.hlod_reason == String("hlod_stream_loading") ? 1 : 0;
			if (state.hlod_snapshot == p_donor) { CHECK(light.world > 0); }
			return light.world > 0 && state.hlod_world_draw_records > 0 && state.hlod_prepared_snapshot.is_valid() &&
					state.hlod_prepared_snapshot->source_world == second;
		});
		MESSAGE("paged exchange after a refusal: ", frames, " frames, ", dark, " without a world, ", loading, " of them loading");
		CHECK_MESSAGE(shown.ready(), "the refused world never arrived: ", state.hlod_reason, " ", shown.describe());
		CHECK(scene.world_node->get_world() == second);
		if (!p_gap) { CHECK(dark == 0); }
		int due = 0;
		for (uint32_t streak = 1; due < int(rd->get_frame_delay()) + 1; ++streak) { due += int(gs_hlod_route_policy::BRAKE_BACKOFF.wait(streak)); }
		CHECK_MESSAGE(dark - loading <= due, (dark - loading), " frames without a world before the load, at most ", due, " at frame delay ", rd->get_frame_delay());
		CHECK_MESSAGE(loading <= 60, loading, " frames without a world during the load");
	};
	if (separate) {
		const auto before = state.hlod_snapshot;
		const uint64_t old_g = 256 * gs_hlod_budget::MIB;
		REQUIRE(state.hlod_budget_g_bytes == old_g);
		if (!late) { settings.budget.set(240); }
		scene.world_node->set_world(second);
		if (reclaim_loading) {
			// The first pre-draw allocates the independent pair. Do not
			// poll the root or wait for READY before reclaiming it.
			RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
			REQUIRE(renderer->get_incoming_world_state() == GaussianSplatRenderer::IncomingWorldState::LOADING);
			REQUIRE_FALSE(state.hlod_incoming.stream_complete);
			uint64_t owned = 0;
			REQUIRE(renderer->get_hlod_owned_byte_upper_bound(owned));
			REQUIRE(owned > 80 * gs_hlod_budget::MIB);
		} else {
			const auto ready = TestGaussianSplatting::gs_pump_until([&]() {
				RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
				CHECK(render_frame(scene.tree, renderer, target, view).world > 0);
				CHECK(state.hlod_snapshot == before);
				CHECK(state.hlod_budget_g_bytes == old_g);
				CHECK(state.hlod_route_ledger.peak_bytes() <= old_g);
				CHECK_FALSE(state.hlod_pending_candidate.donor_root);
				return renderer->get_incoming_world_state() == GaussianSplatRenderer::IncomingWorldState::READY;
			});
			REQUIRE_MESSAGE(ready.ready(), ready.describe());
		}
		auto &next = state.hlod_incoming.stream;
		REQUIRE(next.active);
		REQUIRE_FALSE(next.borrows_outputs);
		REQUIRE(next.relative_capacity != draw.max_visible_splats);
		const RID next_refs = next.relative.buffers.splat_ref_buffer, next_entries = next.relative.buffers.hlod_draw_entry_buffer;
		REQUIRE(next_refs != refs);
		REQUIRE(next_entries != entries);
		REQUIRE(rd->buffer_is_valid(next_refs));
		REQUIRE(rd->buffer_is_valid(next_entries));
		if (late) {
			// A smaller limit cannot make the allocated bundles fit, even
			// if the view reclaimed the pool before submission.
			REQUIRE(state.hlod_route_ledger.total() > 80 * gs_hlod_budget::MIB);
			if (p_exchange == PagedExchange::LOWER_AFTER_RECLAIM || reclaim_loading) {
				const uint64_t reclaimed = next.relative.bytes;
				REQUIRE(reclaimed > 0);
				renderer->_refuse_incoming_world();
				REQUIRE(renderer->get_incoming_world_state() == GaussianSplatRenderer::IncomingWorldState::REFUSED);
				REQUIRE_FALSE(state.hlod_incoming.stream.active);
				REQUIRE_FALSE(bool(state.hlod_incoming.packed));
				uint64_t owned = 0;
				REQUIRE(renderer->get_hlod_owned_byte_upper_bound(owned));
				REQUIRE(state.hlod_route_ledger.retiring_bytes() >= reclaimed);
				REQUIRE(owned > 80 * gs_hlod_budget::MIB);
			}
			settings.budget.set(80);
			ScopedWarnings rejected("Paged world draw handoff unavailable");
			ScopedExchangeErrors errors;
			ERR_PRINT_OFF;
			RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
			ERR_PRINT_ON;
#ifdef GS_SILENCE_LOGS
			CHECK(errors.expected == 0);
#else
			CHECK(errors.expected == 1);
#endif
			CHECK(errors.unexpected == 0);
			CHECK(rejected.count == 1);
			CHECK(state.hlod_snapshot == before);
			CHECK(state.hlod_prepared_snapshot == before);
			CHECK(state.hlod_budget_g_bytes == old_g);
			CHECK(draw.splat_ref_buffer == refs);
			CHECK(draw.hlod_draw_entry_buffer == entries);
			CHECK(render_frame(scene.tree, renderer, target, view).world > 0);
			CHECK(state.hlod_route_ledger.total() <= state.hlod_budget_g_bytes);
			arrives(before, true);
			CHECK(state.hlod_budget_g_bytes == 80 * gs_hlod_budget::MIB);
			return;
		}
		auto replacement = renderer->snapshot_world_submission_runtime_state();
		replacement.hlod_snapshot = next.snapshot;
		next.relative.buffers.splat_ref_buffer = RID();
		const Error invalid = renderer->restore_world_submission_runtime_state(replacement);
		next.relative.buffers.splat_ref_buffer = next_refs;
		REQUIRE(invalid == ERR_UNAVAILABLE);
		REQUIRE(state.hlod_snapshot == before);
		RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
		for (int frame = 0; frame < 8; ++frame) {
			CHECK(render_frame(scene.tree, renderer, target, view).world > 0);
			if (state.hlod_prepared_snapshot.is_null()) { FAIL("missing prepared world after handoff"); return; }
			CHECK(state.hlod_prepared_snapshot->source_world == second);
			CHECK(state.hlod_budget_g_bytes == 240 * gs_hlod_budget::MIB);
			CHECK(state.hlod_route_ledger.peak_samples() > 0);
			CHECK(state.hlod_route_ledger.peak_bytes() <= state.hlod_budget_g_bytes);
			CHECK(draw.splat_ref_buffer == next_refs);
			CHECK(draw.hlod_draw_entry_buffer == next_entries);
			RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
		}
		return;
	}
	if (p_exchange == PagedExchange::LOWER_NOW || p_exchange == PagedExchange::LOWER_FIRST ||
			p_exchange == PagedExchange::LOWER_REFUSED || p_exchange == PagedExchange::DONOR_FAILED) {
		const bool refused = p_exchange == PagedExchange::LOWER_REFUSED;
		const bool first_lower = p_exchange == PagedExchange::LOWER_FIRST;
		const uint64_t old_g = state.hlod_budget_g_bytes;
		const auto &ledger = state.hlod_route_ledger;
		const uint64_t held = ledger.total();
		const auto tile = renderer->get_tile_renderer();
		if (tile.is_null()) { FAIL("missing tile renderer for budget reduction"); return; }
		const uint64_t projection = tile->get_hlod_projection_live_bytes();
		REQUIRE(projection > 0);
		if (refused) {
			// A larger previous cut left its projection behind. The current pool
			// alone cannot make enough room, even if it gives up every page.
			TileRenderer::RenderParams previous;
			previous.viewport_size = tile->get_provisioned_viewport();
			previous.total_gaussians = draw.atlas_gaussian_count;
			previous.max_visible_splats = 4u * draw.max_visible_splats;
			REQUIRE(tile->prepare_hlod_scratch(previous, old_g - ledger.total()));
			const auto grown = TestGaussianSplatting::gs_pump_until([&]() {
				CHECK(render_frame(scene.tree, renderer, target, view).world > 0);
				return ledger.retiring_bytes() == 0;
			}, TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, 8);
			REQUIRE(grown.ready());
			REQUIRE(tile->get_hlod_projection_live_bytes() > projection);
			REQUIRE_FALSE(tile->shrink_hlod_projection(draw.max_visible_splats, 0));
			REQUIRE(tile->get_hlod_projection_live_bytes() > projection);
		}
		const uint64_t frame = ledger.total() - state.hlod_relative.bytes;
		const int64_t mb = int64_t((frame + (refused ? 0u : state.hlod_relative.bytes / 2u)) >> 20);
		const uint64_t requested = uint64_t(mb) << 20;
		REQUIRE(requested < ledger.total());
		REQUIRE(ledger.total() < old_g);
		const auto before = state.hlod_snapshot;
		REQUIRE(before.is_valid());
		REQUIRE(renderer->admit_hlod_world(before, renderer->get_max_splats(), mb).kind == gs_hlod_budget::WorldAdmission::STREAM);
		const uint64_t refusals = state.hlod_budget_change_refusals;
		const uint64_t waits = state.hlod_candidate_blocking_waits;
		const uint64_t assets = state.hlod_instance_asset_generation;
		// On its own a lowered G applies at once (ADR 13.5), and the pool gives way within the margin of it. Only a waiting next
		// world keeps G_old until the room is there.
		const uint64_t allowed = held + requested / 100u * gs_hlod_budget::MARGIN_PERCENT;
		int dark = 0, over_target = 0, green = 0, waited = 0;
		bool staged = false, donor = false, assigned = false, accepted = false;
		uint32_t root = 0;
		settings.budget.set(mb);
		if (p_exchange == PagedExchange::DONOR_FAILED) {
			// B is assigned in the step that lowers the budget. A's new root is
			// still loading for it, and that root fails the actual read.
			using Incoming = GaussianSplatRenderer::IncomingWorldState;
			struct ReleaseWorkers {
				std::atomic<bool> &hold;
				~ReleaseWorkers() { hold.store(false); }
			} workers{ state.hlod_test_hold_candidate_workers };
			workers.hold.store(true);
			const auto draw_old = [&]() {
				CHECK(render_frame(scene.tree, renderer, target, view).world > 0);
				CHECK(state.hlod_snapshot == before);
				CHECK(state.hlod_prepared_snapshot == before);
				CHECK(state.hlod_budget_g_bytes == old_g);
				CHECK(ledger.total() > requested);
				CHECK(ledger.peak_bytes() <= old_g);
				CHECK(draw.splat_ref_buffer == refs);
				CHECK(draw.hlod_draw_entry_buffer == entries);
			};
			scene.world_node->set_world(second);
			RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
			const auto pending = TestGaussianSplatting::gs_pump_until([&]() {
				draw_old();
				return state.hlod_pending_candidate.donor_root && state.hlod_pending_candidate.test_held;
			});
			REQUIRE_MESSAGE(pending.ready(), pending.describe());
			const auto loading = state.hlod_pending_candidate.streamer;
			if (loading.is_null()) { FAIL("the replacement pool of the drawn world has no streamer"); return; }
			REQUIRE(renderer->get_incoming_world_state() == Incoming::LOADING);
			REQUIRE_FALSE(state.hlod_incoming.stream.active);
			HlodNodeStreamer::TestControl broken;
			broken.fail_validation = true;
			REQUIRE(loading->_test_set_control(broken) == OK);
			const auto failed = TestGaussianSplatting::gs_pump_until([&]() {
				draw_old();
				return loading->base_failed();
			});
			REQUIRE_MESSAGE(failed.ready(), failed.describe());
			RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
			REQUIRE(renderer->get_incoming_world_state() == Incoming::REFUSED);
			REQUIRE_FALSE(state.hlod_pending_candidate.active);
			ScopedWarnings rejected("Paged world draw handoff unavailable");
			ScopedExchangeErrors errors;
			ERR_PRINT_OFF;
			RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
			ERR_PRINT_ON;
#ifdef GS_SILENCE_LOGS
			CHECK(errors.expected == 0);
#else
			CHECK(errors.expected == 1);
#endif
			CHECK(errors.unexpected == 0);
			CHECK(rejected.count == 1);
			CHECK(scene.world_node->get_world() == second);
			CHECK(before->keep_until_replaced.load());
			draw_old();
			CHECK(state.hlod_candidate_blocking_waits == waits);
			workers.hold.store(false);
			arrives(before, true);
			CHECK(state.hlod_budget_g_bytes == requested);
			return;
		}
		const auto shown = TestGaussianSplatting::gs_pump_until([&]() {
			// Each peak belongs to a single draw. A legal peak under G_old must
			// never hide a violation under the accepted smaller limit.
			renderer->test_reset_hlod_route_peak();
			if (!assigned && (p_exchange == PagedExchange::LOWER_NOW || (first_lower && accepted) || (refused && state.hlod_budget_change_refusals > refusals))) {
				scene.world_node->set_world(second);
				assigned = true;
			}
			RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
			donor = donor || state.hlod_pending_candidate.donor_root;
			staged = staged || state.hlod_incoming.stream.active;
			const FrameLight light = render_frame(scene.tree, renderer, target, view);
			dark += light.world <= 0 || !state.hlod_frame_active || !state.hlod_world_draw_records ? 1 : 0;
			donor = donor || state.hlod_pending_candidate.donor_root;
			CHECK(ledger.peak_samples() > 0);
			CHECK(ledger.peak_bytes() >= ledger.total());
			const uint64_t most = first_lower ? allowed : state.hlod_budget_g_bytes;
			CHECK_MESSAGE(ledger.peak_bytes() <= most, "peak ", ledger.peak_bytes(), " over ", most, ", G ", state.hlod_budget_g_bytes);
			waited += state.hlod_budget_g_bytes != requested ? 1 : 0;
			if (ledger.total() > requested) {
				++over_target;
				CHECK(state.hlod_snapshot == before);
				if (!first_lower) { CHECK(state.hlod_budget_g_bytes == old_g); }
			}
			accepted = accepted || state.hlod_budget_g_bytes == requested;
			if (accepted) { CHECK(state.hlod_budget_g_bytes == requested); }
			CHECK(state.hlod_instance_asset_generation == assets);
			if (state.hlod_prepared_snapshot.is_valid() && state.hlod_prepared_snapshot->source_world == second) {
				CHECK(state.hlod_budget_g_bytes == requested);
				if (++green == 1) {
					root = state.hlod_stream_atlas_records;
					// When G changed before the request, the next world
					// can afford a separate pair of outputs.
					if (!first_lower) {
						CHECK(draw.splat_ref_buffer == refs);
						CHECK(draw.hlod_draw_entry_buffer == entries);
					}
				}
			} else {
				CHECK(green == 0);
			}
			return green >= 8 && ledger.retiring_bytes() == 0 && state.hlod_stream_atlas_records > root;
		});
		MESSAGE("paged exchange: requested ", requested, ", prior G ", old_g, ", over target while pending ", over_target,
				", dark ", dark, ", first pool ", root, ", final pool ", state.hlod_stream_atlas_records, ", last build ", state.hlod_last_rebuild_reason);
		CHECK_MESSAGE(shown.ready(), "new wall or its larger pool did not arrive: ", state.hlod_reason, " ", shown.describe());
		CHECK(assigned);
		CHECK(accepted);
		if (first_lower) { CHECK_MESSAGE(waited <= 1, "the budget waited ", waited, " frames"); }
		CHECK(donor == !first_lower);
		CHECK_MESSAGE(ledger.total() <= requested, "the route holds ", ledger.total(), " bytes in the end");
		CHECK(staged);
		CHECK(over_target > 0);
		CHECK(dark == 0);
		CHECK(state.hlod_candidate_blocking_waits == waits);
		CHECK(state.hlod_budget_change_refusals == refusals + uint64_t(refused));
		CHECK(tile->get_hlod_projection_live_bytes() == projection);
		return;
	}
	const uint64_t tight = state.hlod_route_ledger.total() + outputs - 1;
	struct ClearOverride {
		Ref<GaussianSplatRenderer> renderer;
		~ClearOverride() { renderer->test_set_hlod_route_limit_override(0); }
	} clear_override{ renderer };
	renderer->test_set_hlod_route_limit_override(int64_t(tight));
	renderer->test_reset_hlod_route_peak();

	using Incoming = GaussianSplatRenderer::IncomingWorldState;
	const auto donor = state.hlod_snapshot;
	if (donor.is_null()) { FAIL("missing world to lend the draw outputs"); return; }
	if (p_exchange == PagedExchange::OTHER_CAPACITY) {
		// The outputs of the drawn world are too small for the next one, and a second pair does not fit beside them. Without the
		// drawn bundle the next world fits: one step above the smallest limit it draws under.
		const uint64_t step = state.hlod_relative.bytes / 10u;
		String failure;
		const uint64_t alone = smallest_limit_after(first, second, state.hlod_route_ledger.total(), step, target, failure);
		if (alone == 0) { FAIL("premise: found no limit under which the next world draws alone: ", failure); return; }
		MESSAGE("other capacity: the next world draws alone at the drawn one's bytes + ", alone - state.hlod_route_ledger.total(), ", step ", step);
		renderer->test_set_hlod_route_limit_override(int64_t(alone + step));
		ScopedWarnings refused("Paged world draw handoff unavailable");
		ERR_PRINT_OFF;
		scene.world_node->set_world(second);
		arrives(donor, true);
		ERR_PRINT_ON;
		CHECK(uint64_t(draw.max_visible_splats) * (sizeof(SplatRefGPU) + sizeof(uint32_t)) > outputs);
		CHECK_MESSAGE(refused.count >= 1, "premise: the exchange was never refused");
		CHECK_MESSAGE(refused.count <= 4, "refused ", refused.count, " times: the first try and at most three more");
		return;
	}
	const bool change_target = p_exchange == PagedExchange::TARGET_CHANGED || p_exchange == PagedExchange::TARGET_CHANGED_AFTER_REFUSAL;
	const bool hold_ends = p_exchange == PagedExchange::RETRY_REFUSED || p_exchange == PagedExchange::LAST_TRY_REFUSED;
	if (p_exchange == PagedExchange::DONOR_CLEARED || change_target || hold_ends) {
		ScopedWarnings refused("Paged world draw handoff unavailable");
		scene.world_node->set_world(second);
		REQUIRE(donor->keep_until_replaced.load());
		const auto ready = TestGaussianSplatting::gs_pump_until([&]() {
			RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
			if (state.hlod_incoming.stream.borrows_outputs && first->has_hlod_paged_source()) {
				first->clear(); // Allowed during preparation, before the node assigns the new world.
			}
			CHECK(render_frame(scene.tree, renderer, target, view).world > 0);
			return renderer->get_incoming_world_state() == Incoming::READY;
		});
		if (!ready.ready()) { FAIL("replacement never staged: ", ready.describe()); return; }
		REQUIRE_FALSE(first->has_hlod_paged_source());
		REQUIRE(state.hlod_incoming.stream.borrows_outputs);
		if (change_target) {
			// A new epoch makes the node capture a different snapshot for submission.
			const auto prepared = state.hlod_incoming.stream.snapshot;
			if (prepared.is_null()) { FAIL("incoming world has no prepared snapshot"); return; }
			REQUIRE(prepared->is_current());
			if (p_exchange == PagedExchange::TARGET_CHANGED_AFTER_REFUSAL) {
				renderer->_refuse_incoming_world(); // The current view needed the space after READY.
				REQUIRE(renderer->get_incoming_world_state() == Incoming::REFUSED);
				REQUIRE_FALSE(state.hlod_incoming.stream.active);
			}
			Dictionary metadata = second->get_metadata().duplicate(true);
			metadata["changed_after_ready"] = true;
			second->set_metadata(metadata);
			REQUIRE_FALSE(prepared->is_current());
		} else {
			++state.hlod_incoming.stream.grading_generation; // Invalidate READY just before submission through the director.
		}
		{
			ScopedExchangeErrors errors;
			ERR_PRINT_OFF;
			RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
			ERR_PRINT_ON;
#ifdef GS_SILENCE_LOGS
			CHECK(errors.expected == 0);
#else
			CHECK(errors.expected == 1);
#endif
			CHECK(errors.unexpected == 0);
		}
		REQUIRE(refused.count == 1);
		CHECK(scene.world_node->get_world() == second);
		CHECK(donor->keep_until_replaced.load());
		CHECK(render_frame(scene.tree, renderer, target, view).world > 0);
		CHECK(state.hlod_prepared_snapshot == donor);
		CHECK(state.hlod_snapshot == donor);
		CHECK(donor->is_current());
		CHECK(state.hlod_world_draw_records > 0);
		if (hold_ends) {
			// The hold is for the retries of the exchange. A submission refused for another reason ends it, be it of the first retry
			// or the plain one after the last: nothing tries that one again, and the cleared world must not stay on the screen.
			const int handoffs = p_exchange == PagedExchange::LAST_TRY_REFUSED ? 4 : 1; // The first try and three more.
			while (refused.count < handoffs) {
				const int before = refused.count;
				const auto again = TestGaussianSplatting::gs_pump_until([&]() {
					RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
					CHECK(render_frame(scene.tree, renderer, target, view).world > 0);
					return renderer->get_incoming_world_state() == Incoming::READY;
				});
				if (!again.ready()) { FAIL("retry ", before, " never staged: ", again.describe()); return; }
				// Not the budget the submission is admitted under. It refuses the handoff also when the retry has outputs of its own.
				state.hlod_incoming.lower_g = 1;
				ERR_PRINT_OFF;
				RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
				ERR_PRINT_ON;
				if (refused.count != before + 1) { FAIL("premise: retry ", before, " was not refused"); return; }
				CHECK(donor->keep_until_replaced.load());
			}
			GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
			director->test_fail_next_world_submission(ERR_INVALID_PARAMETER);
			const auto asked = TestGaussianSplatting::gs_pump_until([&]() {
				CHECK(donor->is_current());
				CHECK(render_frame(scene.tree, renderer, target, view).world > 0);
				ERR_PRINT_OFF;
				RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
				ERR_PRINT_ON;
				return director->test_next_submission_error == OK;
			});
			if (!asked.ready()) {
				director->test_fail_next_world_submission(OK);
				FAIL("the refused world was not submitted again: ", asked.describe());
				return;
			}
			CHECK(refused.count == handoffs);
			CHECK(scene.world_node->get_world() == second);
			CHECK(state.hlod_snapshot == donor);
			CHECK_FALSE(donor->keep_until_replaced.load());
			CHECK_FALSE(donor->is_current());
			scene.world_node->apply_world(); // The game asks again.
			arrives(donor, true);
			CHECK(state.hlod_route_ledger.peak_bytes() <= tight);
			return;
		}
		arrives(donor, false);
		CHECK(state.hlod_route_ledger.peak_bytes() <= tight);
		return;
	}
	if (p_exchange == PagedExchange::BROKEN_ROOT) {
		// Damage the root envelope after opening the catalog. Only a real page read sees it.
		const auto source = second->get_hlod_paged_source();
		if (source.is_null() || source->get_nodes().is_empty()) { FAIL("missing root page for the corruption test"); return; }
		const uint64_t offset = source->get_nodes()[0].offset;
		{
			Ref<FileAccess> package = FileAccess::open(files.second, FileAccess::READ_WRITE);
			if (package.is_null() || offset >= package->get_length()) { FAIL("cannot access the root page in the test package"); return; }
			package->seek(offset);
			const uint8_t magic = package->get_8();
			package->seek(offset);
			REQUIRE(package->store_8(magic ^ 1u));
			package->flush();
			REQUIRE(package->get_error() == OK);
		}
		scene.world_node->set_world(second);
		bool failed_beside = false;
		const auto reported = TestGaussianSplatting::gs_pump_until([&]() {
			RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
			const auto &stream = state.hlod_incoming.stream;
			if (stream.borrows_outputs && stream.streamer.is_valid() && stream.streamer->root_failed()) {
				failed_beside = true;
				CHECK(state.hlod_snapshot == donor);
			}
			const FrameLight light = render_frame(scene.tree, renderer, target, view);
			CHECK(state.hlod_route_ledger.peak_bytes() <= tight);
			return state.hlod_snapshot.is_valid() && state.hlod_snapshot->source_world == second &&
					state.hlod_reason == "hlod_stream_root_load_failed" && state.hlod_world_draw_records == 0 && light.world == 0;
		});
		CHECK_MESSAGE(reported.ready(), "broken root did not take the normal error path: ", state.hlod_reason, " ", reported.describe());
		CHECK(failed_beside);
		return;
	}

	// A changed capacity or missing output must not earn credit. Alter only the description
	// during the synchronous admission probe, restoring it before drawing another frame.
	auto header = std::make_shared<gs_hlod_pack::PackedWorld>();
	String reason;
	if (second->capture_hlod_runtime_snapshot(header->data, reason) != OK) { FAIL(reason); return; }
	auto replacement = renderer->snapshot_world_submission_runtime_state();
	replacement.hlod_snapshot = header->data;
	for (bool mismatch : { true, false }) {
		const uint32_t capacity = draw.max_visible_splats;
		if (mismatch) { draw.max_visible_splats = capacity - 1; }
		else { draw.splat_ref_buffer = RID(); }
		renderer->set_incoming_world(header);
		draw.max_visible_splats = capacity;
		draw.splat_ref_buffer = refs;
		REQUIRE(renderer->get_incoming_world_state() == Incoming::REFUSED);
		REQUIRE(renderer->restore_world_submission_runtime_state(replacement) == ERR_UNAVAILABLE);
		CHECK(state.hlod_snapshot == donor);
		CHECK(state.hlod_prepared_snapshot == donor);
		CHECK(state.hlod_streamer.is_valid());
		renderer->set_incoming_world(nullptr);
	}
	scene.world_node->set_world(second);
	bool staged = false, restarted = false, restaged = false, transferred = false;
	int dark = 0;
	const auto shown = TestGaussianSplatting::gs_pump_until([&]() {
		// After the forced rebuild, wait with the old world drawing until the discarded
		// atlas retires, so the retry has exactly the original budget.
		if (!restarted || state.hlod_route_ledger.retiring_bytes() == 0) {
			RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
		}
		auto &incoming = state.hlod_incoming.stream;
		if (incoming.active && incoming.borrows_outputs && (!staged || (restarted && !restaged))) {
			staged = true;
			restaged = restarted;
			CHECK_FALSE(incoming.relative.buffers.splat_ref_buffer.is_valid());
			CHECK_FALSE(incoming.relative.buffers.hlod_draw_entry_buffer.is_valid());
			CHECK(draw.splat_ref_buffer == refs);
			CHECK(draw.hlod_draw_entry_buffer == entries);
		}
		if (state.hlod_snapshot != donor && !transferred) {
			transferred = true;
			CHECK(incoming.active);
			CHECK_FALSE(incoming.borrows_outputs);
			CHECK(incoming.relative.buffers.splat_ref_buffer == refs);
			CHECK(incoming.relative.buffers.hlod_draw_entry_buffer == entries);
		}
		if (!restarted && incoming.borrows_outputs && renderer->get_incoming_world_state() == Incoming::READY) {
			restarted = true;
			GaussianSplatRenderer::WorldSubmissionContract contract;
			contract.hlod_snapshot = incoming.snapshot;
			contract.hlod_owner_key = state.hlod_owner_key;
			contract.max_splats = renderer->get_max_splats();
			const auto rejected = [&]() {
				CHECK(renderer->apply_world_submission_contract(contract) == ERR_UNAVAILABLE);
				CHECK(state.hlod_snapshot == donor);
				CHECK(state.hlod_prepared_snapshot == donor);
				CHECK(state.hlod_streamer.is_valid());
				CHECK(draw.splat_ref_buffer == refs);
				CHECK(draw.hlod_draw_entry_buffer == entries);
			};
			// A stale region, changed packing and a missing output must each veto the
			// transfer, even if READY was observed just before the change.
			++incoming.instance_asset_generation;
			rejected();
			--incoming.instance_asset_generation;
			++incoming.grading_generation;
			rejected();
			--incoming.grading_generation;
			incoming.quantized = !incoming.quantized;
			rejected();
			incoming.quantized = !incoming.quantized;
			--draw.max_visible_splats;
			rejected();
			++draw.max_visible_splats;
			draw.hlod_draw_entry_buffer = RID();
			CHECK(renderer->apply_world_submission_contract(contract) == ERR_UNAVAILABLE);
			draw.hlod_draw_entry_buffer = entries;
			CHECK(incoming.borrows_outputs);
			renderer->_restart_incoming_stream();
			CHECK_FALSE(state.hlod_incoming.is_complete());
			CHECK(renderer->get_incoming_world_state() == Incoming::LOADING);
			rejected(); // A submission already queued when the rebuild began.
		}
		const FrameLight light = render_frame(scene.tree, renderer, target, view);
		dark += light.world <= 0 || !state.hlod_frame_active || !state.hlod_world_draw_records ? 1 : 0;
		CHECK(state.hlod_budget_g_bytes == tight);
		CHECK(state.hlod_route_ledger.peak_bytes() <= tight);
		return state.hlod_frame_active && state.hlod_prepared_snapshot.is_valid() && state.hlod_prepared_snapshot->source_world == second;
	});
	MESSAGE("paged exchange: storage shrinks ", state.hlod_record_shrink.count, ", bundle builds ", state.hlod_bundle_builds,
			", last build ", state.hlod_last_rebuild_reason, ", dark ", dark);
	CHECK_MESSAGE(shown.ready(), "second wall did not draw: ", state.hlod_reason, " ", shown.describe());
	CHECK(staged);
	CHECK(restarted);
	CHECK_MESSAGE(restaged, "draw outputs not staged again, storage shrinks ", state.hlod_record_shrink.count);
	CHECK(transferred);
	CHECK_MESSAGE(dark == 0, dark, " frames without a world");
	CHECK_MESSAGE(draw.splat_ref_buffer == refs, "last build ", state.hlod_last_rebuild_reason, ", builds ", state.hlod_bundle_builds);
	CHECK(draw.hlod_draw_entry_buffer == entries);
	for (RID rid : { refs, entries }) {
		uint32_t owners = 0;
		for (uint32_t i = 0; i < state.hlod_relative.owned_count; ++i) { owners += state.hlod_relative.owned[i] == rid; }
		CHECK(owners == 1);
		CHECK(rd->buffer_is_valid(rid));
	}
}

TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: paged world exchange reuses draw outputs without a dark frame") {
	check_paged_exchange(PagedExchange::COMPLETE);
}

TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: paged world exchange lowers G at submission and grows beyond the root") {
	check_paged_exchange(PagedExchange::LOWER_NOW);
}

TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: paged world exchange after lowering G applies the new limit at once and stays within the margin") {
	check_paged_exchange(PagedExchange::LOWER_FIRST);
}

TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: paged world exchange after a refused reduction replaces oversized projection beside the donor") {
	check_paged_exchange(PagedExchange::LOWER_REFUSED);
}

TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: paged world exchange with different capacities keeps separate outputs when lowering from 256 to 240 MiB") {
	check_paged_exchange(PagedExchange::LOWER_ROOM);
}

TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: paged world exchange with separate outputs refuses a cut from 256 to 80 MiB after READY") {
	check_paged_exchange(PagedExchange::LOWER_AFTER_READY);
}

TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: paged world exchange refuses a cut from 256 to 80 MiB after a view reclaimed the separate READY pool") {
	check_paged_exchange(PagedExchange::LOWER_AFTER_RECLAIM);
}

TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: paged world exchange refuses a cut from 256 to 80 MiB after a view reclaimed the separate LOADING pool") {
	check_paged_exchange(PagedExchange::LOWER_AFTER_LOADING_RECLAIM);
}

TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: paged world exchange submitted during a failed budget reduction keeps the drawing world") {
	check_paged_exchange(PagedExchange::DONOR_FAILED);
}

TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: paged world exchange keeps a cleared donor after a refused handoff") {
	check_paged_exchange(PagedExchange::DONOR_CLEARED);
	check_paged_exchange(PagedExchange::RETRY_REFUSED);
	check_paged_exchange(PagedExchange::LAST_TRY_REFUSED);
}

TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: paged world exchange keeps the cleared donor when target metadata changes after READY") {
	check_paged_exchange(PagedExchange::TARGET_CHANGED);
}

TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: paged world exchange keeps the cleared donor when target metadata changes after refusal") {
	check_paged_exchange(PagedExchange::TARGET_CHANGED_AFTER_REFUSAL);
}

TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: paged world exchange with different capacities and no room for both draws the new world after the refusals") {
	check_paged_exchange(PagedExchange::OTHER_CAPACITY);
}

TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: paged world exchange reports a broken root instead of keeping the donor") {
	check_paged_exchange(PagedExchange::BROKEN_ROOT);
}

// #1933: a splat object comes after the last upload and before the exchange. The atlas has no room for it, so the bundle
// allocates one of its own, and until its release has passed the uploaded one counts like everything else on the card.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: an uploaded world that a new object no longer fits stays counted (#1933)") {
	GS_ROUTE_BUDGET_PREAMBLE();
	const Ref<GaussianSplatWorld> first = dense_wall_world(70000u);
	const Ref<GaussianSplatWorld> second = dense_wall_world(70000u);
	REQUIRE(first->bake_hlod() == OK);
	REQUIRE(second->bake_hlod() == OK);
	Scene scene(false);
	scene.add_world(first);
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const auto &state = renderer->get_resource_state();
	struct ClearOverride {
		Ref<GaussianSplatRenderer> renderer;
		~ClearOverride() { renderer->test_set_hlod_route_limit_override(0); }
	} clear_override{ renderer };
	const auto settled = TestGaussianSplatting::gs_pump_until([&]() {
		render_frame(scene.tree, renderer, target, view);
		return state.hlod_frame_active && state.hlod_route_ledger.retiring_bytes() == 0;
	}, TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, 8);
	if (!settled.ready()) { FAIL("premise: something still retires, ", state.hlod_route_ledger.retiring_bytes(), " bytes, ", settled.describe()); return; }
	// Room for the drawn bundle, one more like it and half an atlas: not for a third atlas.
	const uint64_t atlas = uint64_t(state.hlod_prepared_snapshot->leaf_count + state.hlod_prepared_snapshot->parent_count) * sizeof(PackedGaussian);
	const int64_t tight = int64_t(state.hlod_route_ledger.total() + state.hlod_relative.bytes + atlas / 2u);
	renderer->test_set_hlod_route_limit_override(tight);
	renderer->test_reset_hlod_route_peak();
	scene.world_node->set_world(second);
	const auto loaded = TestGaussianSplatting::gs_pump_until([&]() {
		RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
		render_frame(scene.tree, renderer, target, view);
		return state.hlod_incoming.is_complete();
	});
	if (!loaded.ready()) { FAIL("premise: the world was not uploaded beside the drawn one under G = ", tight, " ", loaded.describe()); return; }
	if (state.hlod_prepared_snapshot.is_null() || state.hlod_prepared_snapshot->source_world != first) { FAIL("premise: the exchange came before the object"); return; }
	const RID uploaded = state.hlod_incoming.atlas.owned[0];
	scene.add_object();
	scene.tree->process(0.0);
	int dark = 0;
	const auto shown = TestGaussianSplatting::gs_pump_until([&]() {
		RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
		const FrameLight light = render_frame(scene.tree, renderer, target, view);
		dark += light.world <= 0 ? 1 : 0;
		return light.world > 0 && light.object > 0 && state.hlod_frame_active && state.hlod_prepared_snapshot.is_valid() &&
				state.hlod_prepared_snapshot->source_world == second;
	});
	CHECK_MESSAGE(shown.ready(), "the world and the new object were not shown under G = ", tight, " (", state.hlod_reason, ") ", shown.describe());
	CHECK_MESSAGE(state.hlod_relative.buffers.atlas_gaussian_buffer != uploaded, "premise: the uploaded atlas had room for the object");
	CHECK_MESSAGE(state.hlod_route_ledger.peak_bytes() <= uint64_t(tight), "route peak ", state.hlod_route_ledger.peak_bytes(), " over G ", tight);
	MESSAGE("streamed ", state.hlod_streaming, ", frames without the world: ", dark);
}

// #1933: a world whose splats are edited while the worker is about to copy them no longer fits its tree. The node then does and says
// what it does for such a world that is applied at once, and the old one does not stay as if nothing had happened.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a world that fails while it is prepared ends as one that is applied at once (#1933)") {
	GS_ROUTE_BUDGET_PREAMBLE();
	const Ref<GaussianSplatWorld> first = baked_wall_world();
	struct Outcome {
		bool old_world = false, drawn = false;
		String reason;
		PackedStringArray warnings;
		int said = 0;
	} outcomes[2];
	for (int direct = 0; direct < 2; ++direct) {
		Scene scene(false);
		scene.add_world(first);
		Ref<GaussianSplatRenderer> renderer = scene.renderer();
		if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
		View view(target);
		const String failure = pump_until_active(scene.tree, renderer, view);
		if (!failure.is_empty()) { FAIL(failure); return; }
		const auto &state = renderer->get_resource_state();
		const Ref<GaussianSplatWorld> broken = dense_wall_world(20000u);
		REQUIRE(broken->bake_hlod() == OK);
		PackedFloat32Array opacities;
		opacities.resize(20000);
		opacities.fill(0.5f);
		ScopedWarnings said("GaussianSplat");
		static std::atomic<int> gate; // 1: the worker waits; 2: it is there; 0: it goes on.
		gate = 1;
		struct Hook {
			Hook() {
				gs_hlod_world_preparation::set_worker_hook_for_test([](void *) {
					int waits = 1;
					gate.compare_exchange_strong(waits, 2);
					for (int i = 0; i < 5000 && gate.load() != 0; ++i) { OS::get_singleton()->delay_usec(1000); }
				}, nullptr);
			}
			~Hook() {
				gate = 0;
				gs_hlod_world_preparation::set_worker_hook_for_test(nullptr, nullptr);
			}
		} hook;
		scene.world_node->set_world(broken);
		if (direct) {
			broken->get_gaussian_data()->set_opacities(opacities);
			scene.world_node->apply_world();
		} else {
			REQUIRE_MESSAGE(scene.world_node->get_edit_status() == GaussianSplatWorld3D::EDIT_STATUS_UPDATING, "premise: the world was not prepared");
			RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
			const auto began = TestGaussianSplatting::gs_pump_until([&]() { // No frame drives the worker.
				OS::get_singleton()->delay_usec(1000);
				return gate.load() == 2;
			});
			if (!began.ready()) { FAIL("premise: the worker did not begin ", began.describe()); return; }
			broken->get_gaussian_data()->set_opacities(opacities);
		}
		gate = 0;
		int frames = 0;
		const auto over = TestGaussianSplatting::gs_pump_until([&]() {
			RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
			render_frame(scene.tree, renderer, target, view);
			frames = scene.world_node->get_edit_status() == GaussianSplatWorld3D::EDIT_STATUS_UPDATING ? 0 : frames + 1;
			return frames >= 5;
		});
		CHECK_MESSAGE(over.ready(), "still being prepared: ", over.describe());
		Outcome &out = outcomes[direct];
		out.old_world = state.hlod_snapshot.is_valid() && state.hlod_snapshot->source_world == first;
		CHECK_FALSE(out.old_world);
		out.drawn = state.hlod_frame_active && state.hlod_world_draw_records > 0;
		out.reason = state.hlod_reason;
		out.warnings = scene.world_node->get_configuration_warnings();
		out.said = said.count;
	}
	MESSAGE("route ", outcomes[1].reason, ", old world kept ", outcomes[1].old_world, ", warnings ", outcomes[1].said);
	CHECK(outcomes[0].old_world == outcomes[1].old_world);
	CHECK(outcomes[0].drawn == outcomes[1].drawn);
	CHECK(outcomes[0].reason == outcomes[1].reason);
	CHECK(outcomes[0].warnings == outcomes[1].warnings);
	CHECK(outcomes[0].said == outcomes[1].said);
}

// #1960: the node is cleared right after the exchange. The packed records of the shown world wait for their worker by then and are
// the last to know it. A script may know the world and its splats, so both have to end on the main thread all the same.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a world cleared right after its exchange is freed on the main thread (#1960)") {
	GS_ROUTE_BUDGET_PREAMBLE();
	struct End {
		std::atomic<int> on_main{ 0 }, elsewhere{ 0 };
		int count() const { return on_main.load() + elsewhere.load(); }
	};
	const std::shared_ptr<End> world_end = std::make_shared<End>(), data_end = std::make_shared<End>();
	struct Watch : public RefCounted { // Goes with the object that holds it as metadata.
		std::shared_ptr<End> end;
		~Watch() { ++(Thread::is_main_thread() ? end->on_main : end->elsewhere); }
	};
	const auto watch = [](Object *p_object, const std::shared_ptr<End> &p_end) {
		Watch *watching = memnew(Watch);
		watching->end = p_end;
		p_object->set_meta(SNAME("watch"), Ref<RefCounted>(watching));
	};
	const Ref<GaussianSplatWorld> first = baked_wall_world();
	Ref<GaussianSplatWorld> second = dense_wall_world(20000u);
	REQUIRE(second->bake_hlod() == OK);
	watch(second.ptr(), world_end);
	watch(second->get_gaussian_data().ptr(), data_end);
	Scene scene(false);
	scene.add_world(first);
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	scene.world_node->set_world(second);
	REQUIRE_MESSAGE(scene.world_node->get_edit_status() == GaussianSplatWorld3D::EDIT_STATUS_UPDATING, "premise: the world was not prepared");
	// Cleared in the very frame of the exchange, before it is drawn: the renderer lets go as early as it can.
	const auto exchanged = TestGaussianSplatting::gs_pump_until([&]() {
		RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
		if (scene.world_node->get_edit_status() != GaussianSplatWorld3D::EDIT_STATUS_UPDATING) { return true; }
		render_frame(scene.tree, renderer, target, view);
		return false;
	});
	if (!exchanged.ready()) { FAIL("premise: the world was not exchanged ", exchanged.describe()); return; }
	second.unref();
	scene.world_node->set_world(Ref<GaussianSplatWorld>());
	CHECK_MESSAGE(world_end->count() == 0, "premise: nothing held the world after the node was cleared");
	const auto freed = TestGaussianSplatting::gs_pump_until([&]() {
		RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
		render_frame(scene.tree, renderer, target, view);
		return world_end->count() > 0 && data_end->count() > 0;
	});
	CHECK_MESSAGE(freed.ready(), "the world or its splats were not freed ", freed.describe());
	CHECK_MESSAGE(world_end->elsewhere.load() == 0, "the world ended on a worker");
	CHECK_MESSAGE(data_end->elsewhere.load() == 0, "the splats of the world ended on a worker");
}

// N-c3-3 (plan B11): bytes the route frees stay counted until the device frees them. The device frees a resource when the
// frame slot it was freed in comes round again (RenderingDevice::_free_pending_resources, get_frame_delay() frames later);
// the route-owned ledger stamps the freed bytes with the frame index (get_captured_timestamps_frame()) and retires them
// after get_frame_delay(). Oracle: the step at which the device's MEMORY_BUFFERS + MEMORY_TEXTURES first drop by the freed
// bytes equals the step at which the ledger's retiring bytes reach zero; one frame early would under-count, late over-count.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: freed route bytes retire one frame after the device frees them, never before") {
	GS_ROUTE_BUDGET_PREAMBLE();
	Scene scene(false);
	scene.add_world(wall_world());
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const auto &state = renderer->get_resource_state();
	const RouteOwnedLedger &ledger = state.hlod_route_ledger;
	const auto device_bytes = [&]() {
		return rd->get_memory_usage(RenderingDevice::MEMORY_BUFFERS) + rd->get_memory_usage(RenderingDevice::MEMORY_TEXTURES);
	};
	const auto measure = [&]() {
		uint64_t bytes = 0;
		return renderer->get_hlod_owned_byte_upper_bound(bytes);
	};
	const auto advance = [&]() { advance_device_frame(); };
	const uint32_t delay = rd->get_frame_delay();
	// Settle: everything freed so far is gone from the device and the ledger.
	for (uint32_t i = 0; i <= delay + 1; ++i) {
		advance();
		REQUIRE(measure());
	}
	REQUIRE_MESSAGE(ledger.peak_samples() > 0, "premise: the ledger was never sampled (not on the render thread?)");
	CHECK_MESSAGE(ledger.retiring_bytes() == 0, "premise: ", ledger.retiring_bytes(), " bytes still retiring after ", delay + 2, " frames");
	const uint64_t before = device_bytes();
	renderer->release_hlod_resources();
	REQUIRE(measure());
	const uint64_t freed = ledger.retiring_bytes();
	REQUIRE_MESSAGE(freed > 0, "premise: the release freed no route-owned bytes (live ", ledger.live_bytes(), ")");
	CHECK_MESSAGE(device_bytes() + freed > before, "the device freed the route's bytes at once (before ", before, ", now ", device_bytes(), ")");
	int device_step = -1, ledger_step = -1;
	uint64_t retiring_at_device_step = 0;
	String steps;
	for (uint32_t step = 1; step <= delay + 3; ++step) {
		advance();
		REQUIRE(measure());
		const uint64_t now = device_bytes();
		steps += vformat("%d: device -%d, retiring %d; ", step, int64_t(before > now ? before - now : 0), int64_t(ledger.retiring_bytes()));
		if (device_step < 0 && now + freed <= before) { device_step = int(step); }
		if (ledger_step < 0 && ledger.retiring_bytes() == 0) { ledger_step = int(step); }
		if (device_step == int(step)) { retiring_at_device_step = ledger.retiring_bytes(); }
	}
	CHECK_MESSAGE(device_step > 0, "the device never freed the route's ", freed, " bytes: ", steps);
	// Review L3 (PR #1677 round 1): one frame after the device, never before it (the frame index can advance by two between two
	// device frames when the renderer runs on its own thread; the ledger keeps one frame of margin).
	CHECK_MESSAGE(ledger_step == device_step + 1, "the ledger retired at step ", ledger_step, ", the device freed at step ", device_step,
			" (frame delay ", delay, ", the ledger keeps one frame of margin): ", steps);
	// The margin over-counts, never under-counts: in the frame the device has freed the bytes, the ledger still charges all of
	// them as retiring (G sees more than the device holds, for one frame), and none before the device frees them.
	CHECK_MESSAGE(retiring_at_device_step == freed, "in the frame the device freed ", freed, " B the ledger charged ", retiring_at_device_step,
			" B as retiring (one frame of over-counting expected): ", steps);
}

// N-c3-4: the route-owned bytes are complete. With the objects' route active and settled, a control phase without change
// shows device and route unchanged; then a world is added (sort, bundle, scratch, grid) and then the view grows (grid,
// compositor scratch). Each step compares the change of the device's MEMORY_BUFFERS + MEMORY_TEXTURES with the change of the
// ledger's total (live and retiring). The tolerance is absolute and below the smallest source's change in these steps (the
// sort's ~10 KiB), so a source the ledger misses shows (review K-M3). The shadow caster is not exercised (no light casts
// splat shadows in this scene): ADR 13.4 "Remaining".
static const int64_t ROUTE_COVERAGE_TOLERANCE_BYTES = 4096;
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: the route-owned bytes cover what the route allocated on the device") {
	GS_ROUTE_BUDGET_PREAMBLE();
	Scene scene(true);
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("the object did not obtain its shared renderer"); return; }
	View view(target);
	String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const auto device_bytes = [&]() {
		return rd->get_memory_usage(RenderingDevice::MEMORY_BUFFERS) + rd->get_memory_usage(RenderingDevice::MEMORY_TEXTURES);
	};
	const auto &state = renderer->get_resource_state();
	const RouteOwnedLedger &ledger = state.hlod_route_ledger;
	uint64_t owned = 0;
	const auto settle = [&]() {
		for (uint32_t i = 0; i <= rd->get_frame_delay(); ++i) {
			advance_device_frame();
			if (!renderer->get_hlod_owned_byte_upper_bound(owned)) { return false; }
		}
		return ledger.retiring_bytes() == 0;
	};
	const auto sources = [&]() {
		String out;
		for (uint32_t i = 0; i < RouteOwnedLedger::SOURCE_COUNT; ++i) {
			out += vformat("%s %d; ", RouteOwnedLedger::source_name(RouteOwnedLedger::Source(i)), int64_t(ledger.live_bytes(RouteOwnedLedger::Source(i))));
		}
		return out;
	};
	// #1697: the route sorts in buffers it allocated itself. Until then the sorter could adopt another owner's pair, which
	// moved bytes into the route's count without a device allocation, and this comparison had to net that transfer out.
	const auto compare = [&](const char *p_step, uint64_t p_device_before, uint64_t p_route_before, int64_t p_min_change) {
		const int64_t device_delta = int64_t(device_bytes()) - int64_t(p_device_before);
		const int64_t route_delta = int64_t(ledger.total()) - int64_t(p_route_before);
		CHECK_MESSAGE(renderer->test_get_hlod_external_sort_bytes() == 0, String(p_step), ": the route sorts in ", renderer->test_get_hlod_external_sort_bytes(),
				" B it did not allocate (#1697)");
		const int64_t gap = device_delta > route_delta ? device_delta - route_delta : route_delta - device_delta;
		MESSAGE("N-c3-4 ", String(p_step), ": device ", device_delta, " B, route ", route_delta, " B (live ", ledger.live_bytes(), ", retiring ",
				ledger.retiring_bytes(), "); ", sources());
		const int64_t scale = device_delta < 0 ? -device_delta : device_delta;
		CHECK_MESSAGE(scale >= p_min_change, "premise (", String(p_step), "): the device changed by only ", device_delta, " B");
		CHECK_MESSAGE(gap <= ROUTE_COVERAGE_TOLERANCE_BYTES, String(p_step), ": the route's change ", route_delta, " B differs from the device's ",
				device_delta, " B by ", gap, " B");
	};
	REQUIRE(settle());
	// Control: frames without a change move neither.
	uint64_t device_before = device_bytes();
	uint64_t route_before = ledger.total();
	for (int i = 0; i < 3; ++i) { render_frame(scene.tree, renderer, target, view); }
	REQUIRE(settle());
	compare("control", device_before, route_before, 0);
	// A world comes in.
	device_before = device_bytes();
	route_before = ledger.total();
	scene.add_world(wall_world());
	failure = pump_until_active(scene.tree, renderer, view, false);
	if (!failure.is_empty()) { FAIL(failure); return; }
	REQUIRE(state.hlod_world_draw_records > 0);
	REQUIRE(settle());
	compare("world", device_before, route_before, 64 * 1024);
	// The view grows: the grid and the compositor scratch are rebuilt (the old ones retire).
	TestGaussianSplatting::GsTestPresentTarget larger(Size2i(VIEW_SIZE.x * 2, VIEW_SIZE.y * 2)); // The test's, before the baseline.
	REQUIRE_MESSAGE(larger.is_valid(), "present target: ", larger.get_failure());
	View larger_view(larger);
	REQUIRE(settle());
	device_before = device_bytes();
	route_before = ledger.total();
	failure = pump_until_active(scene.tree, renderer, larger_view, false);
	if (!failure.is_empty()) { FAIL(failure); return; }
	REQUIRE(settle());
	compare("resize", device_before, route_before, 16 * 1024);
}

// #1697: a renderer holds one sort pair, its sorting pipeline's, on every route. Until then GPUBufferManager allocated two
// more sets (24 B per max_splats) for every renderer at its first frame; the pipeline read at most one of them, the other
// was never read, and what the pipeline did not read was in no ledger. The case walks one renderer (in a World3D of its
// own) through objects only -> HLOD world -> a refused file-backed world -> HLOD world -> objects only and checks on each route:
//   - the pair exists, is the pipeline's own, and SORT in the route ledger is the pair's size on the device (a whole-buffer
//     readback returns the size the buffer was created with, not the capacity the pipeline recorded) plus the sorter's own
//     buffers and the depth parameters;
//   - the admission prices that sort at the same device bytes, scaled to the padded capacity: neither without the pair nor
//     with it twice;
//   - on the one route, the device bytes the ledger does not account for stay below ONE set of max_splats: a second pair
//     shows, and so would a buffer in no ledger (the culler's former 64 MiB readback staging, #1707);
//   - the route draws, and coming back to a route gives the bytes of its first visit, from the first frame it is active.
static uint64_t device_buffer_size(RenderingDevice *p_rd, const RID &p_buffer) {
	return p_buffer.is_valid() && p_rd->buffer_is_valid(p_buffer) ? uint64_t(p_rd->buffer_get_data(p_buffer).size()) : 0u;
}

TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: one sort pair on every route, in the ledger at its device size, across route changes (#1697)") {
	GS_ROUTE_BUDGET_PREAMBLE();
	// Splats of about a pixel at this view size (0.01 is far below one and draws nothing).
	const Ref<GaussianSplatWorld> tree_world = dense_wall_world(4096, 0.06f);
	GsTestStreamedWorld streamed(dense_wall_world(4096, 0.06f)); // Before the scene: it outlives the node that reads it.
	if (!streamed.failure.is_empty()) { FAIL(streamed.failure); return; }
	const auto device_bytes = [&]() {
		return rd->get_memory_usage(RenderingDevice::MEMORY_BUFFERS) + rd->get_memory_usage(RenderingDevice::MEMORY_TEXTURES);
	};
	// The device before this renderer exists, with what earlier cases freed gone.
	for (uint32_t i = 0; i <= rd->get_frame_delay() + 1u; ++i) { advance_device_frame(); }
	const uint64_t device_before = device_bytes();
	Scene scene(true, true);
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("the object did not obtain a renderer"); return; }
	const Ref<GPUSortingPipeline> sorter = renderer->get_subsystem_state().sorting_pipeline;
	if (sorter.is_null()) { FAIL("the renderer has no sorting pipeline"); return; }
	View view(target);
	const auto &state = renderer->get_resource_state();
	const RouteOwnedLedger &ledger = state.hlod_route_ledger;
	const uint64_t one_set = uint64_t(renderer->get_max_splats()) * 12u; // 8 B key and 4 B index per splat.

	const auto check_pair = [&](const char *p_route) {
		uint64_t owned = 0;
		for (uint32_t i = 0; i <= rd->get_frame_delay() + 1u; ++i) { advance_device_frame(); }
		if (!renderer->get_hlod_owned_byte_upper_bound(owned)) { FAIL_CHECK(String(p_route), ": the route-owned bytes are not available"); return; }
		const SortBufferHandles handles = sorter->get_buffer_handles();
		const uint64_t pair = device_buffer_size(rd, handles.keys_buffer) + device_buffer_size(rd, handles.indices_buffer);
		uint64_t internals = 0;
		const bool known = sorter->get_sorter().is_valid() && sorter->get_sorter()->get_allocated_buffer_bytes(internals);
		const int64_t rest = int64_t(ledger.live_bytes(RouteOwnedLedger::SORT)) - int64_t(internals) - int64_t(pair);
		const int64_t unnamed = int64_t(device_bytes()) - int64_t(device_before) - int64_t(owned);
		MESSAGE("#1697 ", String(p_route), ": pair ", pair, " B on the device (capacity ", handles.capacity, "), sorter ", internals, " B, SORT ",
				ledger.live_bytes(RouteOwnedLedger::SORT), " B, route ", owned, " B, in no ledger ", unnamed, " B, one set of max_splats ", one_set, " B");
		CHECK_MESSAGE(known, String(p_route), ": the sorter does not know its bytes");
		CHECK_MESSAGE(handles.valid, String(p_route), ": the route has no sort pair");
		CHECK_MESSAGE(pair >= 4096u, String(p_route), ": premise: a pair of ", pair, " B is too small to see a wrong size");
		CHECK_MESSAGE(!sorter->are_buffers_external(), String(p_route), ": the sorter uses a pair it did not allocate");
		CHECK_MESSAGE(rest == int64_t(sizeof(InstanceDepthParamsGPU)), String(p_route), ": SORT differs from the device bytes of the pair and the sorter by ", rest,
				" B, expected the ", sizeof(InstanceDepthParamsGPU), " B of the depth parameters");
		// The admission's price for the capacity the route has: what the device holds for the sort, for the padded capacity.
		uint64_t priced = 0;
		const uint64_t held = internals + pair + sizeof(InstanceDepthParamsGPU);
		const uint64_t capacity = MAX<uint64_t>(sorter->get_max_elements(), handles.capacity);
		const uint64_t padded = GaussianSplatting::get_sort_padding(uint32_t(capacity)).padded_elements;
		CHECK_MESSAGE(sorter->estimate_buffer_bytes(uint32_t(capacity), priced), String(p_route), ": the sort has no price");
		const uint64_t expected_price = capacity > 0 ? (held * padded + capacity - 1u) / capacity : 0u;
		CHECK_MESSAGE(priced == expected_price, String(p_route), ": the admission prices the sort at ", priced, " B; the device holds ", held, " B for ",
				capacity, " elements, ", expected_price, " B for the padded ", padded);
		CHECK_MESSAGE(unnamed >= 0, String(p_route), ": ", unnamed, " B: the device holds less than the route's own bytes");
		CHECK_MESSAGE(unnamed < int64_t(one_set), String(p_route), ": ", unnamed, " B of this renderer are in no ledger, at least one sort set of max_splats (",
				one_set, " B)");
	};
	// Renders until the one route is active; with a reference, every frame the route is active must be that image.
	const auto drive_route = [&](const char *p_route, const Vector<uint8_t> &p_reference, Vector<uint8_t> &r_image) {
		int active = 0, wrong = 0;
		const auto drawn = TestGaussianSplatting::gs_pump_until([&]() {
			render_frame(scene.tree, renderer, target, view);
			if (!state.hlod_frame_active || state.hlod_reason != String("active") || !renderer->has_rendered_content()) { return false; }
			r_image = target.read_pixels();
			wrong += !p_reference.is_empty() && r_image != p_reference ? 1 : 0;
			return ++active >= 5;
		}, TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, 5);
		CHECK_MESSAGE(drawn.ready(), String(p_route), ": the route is not active (reason ", state.hlod_reason, ") ", drawn.describe());
		CHECK_MESSAGE(wrong == 0, String(p_route), ": ", wrong, " of ", active, " active frames differ from the route's first visit");
		return drawn.ready();
	};

	Vector<uint8_t> objects_image, both_image, world_image, image;
	if (!drive_route("objects only", Vector<uint8_t>(), objects_image)) { return; }
	CHECK_MESSAGE(state.hlod_objects_only, "premise: the objects-only bundle");
	CHECK_MESSAGE(lit_pixels_in_rows(target, OBJECT_ROWS_BEGIN, OBJECT_ROWS_END) > 0, "objects only: the object is dark");
	check_pair("objects only");

	scene.add_world(tree_world);
	if (scene.renderer() != renderer) { FAIL("premise: the world does not share the object's renderer"); return; }
	if (!drive_route("HLOD world and object", Vector<uint8_t>(), both_image)) { return; }
	CHECK_MESSAGE(!state.hlod_objects_only, "premise: the world's bundle");
	CHECK_MESSAGE(lit_pixels_in_rows(target, WORLD_ROWS_BEGIN, WORLD_ROWS_END) > 0, "HLOD world: the world is dark");
	check_pair("HLOD world and object");

	// The world alone.
	scene.parent->remove_child(scene.object);
	memdelete(scene.object);
	scene.object = nullptr;
	if (!drive_route("HLOD world", Vector<uint8_t>(), image)) { return; }
	// The bundle without the object is in place once the object's rows are dark.
	const auto alone = TestGaussianSplatting::gs_pump_until([&]() {
		const FrameLight light = render_frame(scene.tree, renderer, target, view);
		world_image = target.read_pixels();
		return light.object == 0 && light.world > 0 && state.hlod_frame_active;
	});
	CHECK_MESSAGE(alone.ready(), "HLOD world: the removed object is still drawn ", alone.describe());
	check_pair("HLOD world");

	scene.world_node->set_world(streamed.world);
	scene.world_node->apply_world();
	// Refused by name and dark; the bytes of the bundle it replaces may still be retiring, so the pair is checked on the way back.
	FrameLight refused_light;
	const auto refused = TestGaussianSplatting::gs_pump_until([&]() {
		refused_light = render_frame(scene.tree, renderer, target, view);
		return state.hlod_reason == String("hlod_file_backed_world_needs_paged_package") && refused_light.world == 0;
	});
	CHECK_MESSAGE(refused.ready(), "file-backed world: not refused and dark (reason ", state.hlod_reason, ", lit ", refused_light.world, ") ", refused.describe());

	scene.world_node->set_world(tree_world);
	scene.world_node->apply_world();
	if (!drive_route("back to the HLOD world", world_image, image)) { return; }
	check_pair("back to the HLOD world");

	scene.add_object();
	scene.remove_world();
	// The world's bundle may serve the frame of the change; the objects-only bundle must then give its first image.
	const auto objects_again = TestGaussianSplatting::gs_pump_until([&]() {
		render_frame(scene.tree, renderer, target, view);
		return state.hlod_objects_only && state.hlod_frame_active;
	});
	CHECK_MESSAGE(objects_again.ready(), "back to objects only: ", objects_again.describe());
	if (!drive_route("back to objects only", objects_image, image)) { return; }
	check_pair("back to objects only");
}

// N-c3-5: G reaches every caller. The setting below L is G (source "setting") in the ledger the publication and the object
// admission price against, in the admission's classes and in the stats; above L, G is L (source "device_limit").
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: G from the setting reaches the ledger, the admission and the stats, capped at L") {
	GS_ROUTE_BUDGET_PREAMBLE();
	Scene scene(true);
	scene.add_world(wall_world());
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const auto &state = renderer->get_resource_state();
	const uint64_t l = state.hlod_budget_g_bytes;
	REQUIRE(state.hlod_budget_g_source == gs_hlod_budget::BudgetSource::DEVICE_LIMIT);
	REQUIRE(l > 512 * gs_hlod_budget::MIB);
	const int64_t g_mb = 512;
	settings.budget.set(g_mb);
	scene.world_node->apply_world(); // c3: a changed G applies from the next install.
	failure = pump_until_active(scene.tree, renderer, view);
	CHECK_MESSAGE(failure.is_empty(), failure);
	const uint64_t g = uint64_t(g_mb) * gs_hlod_budget::MIB;
	CHECK_MESSAGE(state.hlod_budget_g_bytes == g, "G ", state.hlod_budget_g_bytes);
	CHECK(state.hlod_budget_g_source == gs_hlod_budget::BudgetSource::SETTING);
	CHECK_MESSAGE(state.device_vram_ledger.limit() == g, "the route's ledger limit ", state.device_vram_ledger.limit());
	CHECK_MESSAGE(state.hlod_budget_classes.g == g, "the admission's G ", state.hlod_budget_classes.g);
	const Dictionary stats = renderer->get_render_stats();
	CHECK(int64_t(stats.get("hlod_budget_g_bytes", -1)) == int64_t(g));
	CHECK(String(stats.get("hlod_budget_g_source", "")) == String("setting"));
	CHECK(String(stats.get("hlod_budget_admission", "")) == String("whole"));
	// Above L: G is L.
	settings.budget.set(int64_t(l / gs_hlod_budget::MIB) + 1024);
	scene.world_node->apply_world();
	failure = pump_until_active(scene.tree, renderer, view);
	CHECK_MESSAGE(failure.is_empty(), failure);
	CHECK(state.hlod_budget_g_bytes == l);
	CHECK(state.hlod_budget_g_source == gs_hlod_budget::BudgetSource::DEVICE_LIMIT);
}

// N-c3-6: the device-wide measurement is a guard, not the route's budget. Foreign device bytes (another renderer, the
// game) above L neither refuse nor brake the route: it keeps drawing with its own bytes under G; the guard counts the frames
// (hlod_device_guard_frames) and holds optional growth. The foreign bytes are reported next to the route's peak.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: foreign device bytes above L trip the guard but never refuse the route") {
	GS_ROUTE_BUDGET_PREAMBLE();
	Scene scene(true);
	scene.add_world(wall_world());
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const auto &state = renderer->get_resource_state();
	struct ClearForeign {
		Ref<GaussianSplatRenderer> renderer;
		~ClearForeign() { renderer->test_set_hlod_foreign_device_bytes(0); }
	} clear_foreign{ renderer };
	const uint64_t guard_before = state.hlod_device_guard_frames;
	const uint64_t brakes = state.hlod_emergency_brake_frames;
	renderer->test_reset_hlod_route_peak();
	renderer->test_set_hlod_foreign_device_bytes(int64_t(state.hlod_budget_g_bytes) + int64_t(gs_hlod_budget::MIB));
	int frames = 0, dark = 0;
	const auto held = TestGaussianSplatting::gs_pump_until([&]() {
		const FrameLight light = render_frame(scene.tree, renderer, target, view);
		dark += (light.world <= 0 || light.object <= 0 || !state.hlod_frame_active) ? 1 : 0;
		return ++frames >= 20;
	}, TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, 19);
	CHECK_MESSAGE(held.ready(), held.describe());
	CHECK_MESSAGE(dark == 0, "the route did not draw world and objects in ", dark, " of ", frames, " frames under foreign bytes (reason ", state.hlod_reason, ")");
	CHECK_MESSAGE(state.hlod_device_guard_frames >= guard_before + uint64_t(frames), "guard frames +", state.hlod_device_guard_frames - guard_before);
	CHECK_MESSAGE(state.hlod_emergency_brake_frames == brakes, "the foreign bytes braked ", state.hlod_emergency_brake_frames - brakes, " frames");
	CHECK(state.hlod_world_admission == gs_hlod_budget::WorldAdmission::WHOLE);
	const RouteOwnedLedger &ledger = state.hlod_route_ledger;
	CHECK(ledger.peak_samples() > 0);
	CHECK_MESSAGE(ledger.peak_bytes() <= state.hlod_budget_g_bytes, "route peak ", ledger.peak_bytes(), " over G ", state.hlod_budget_g_bytes);
	// The test's bytes are reported as foreign, never as the route's: foreign = device + test - route >= test - route peak
	// (the route's count may run ahead of the device by bytes it retires a frame late, never by the test's bytes).
	const uint64_t injected = state.hlod_budget_g_bytes + gs_hlod_budget::MIB;
	MESSAGE("N-c3-6: route peak ", ledger.peak_bytes(), " B, foreign at the peak ", ledger.peak_foreign_bytes(), " B, injected ", injected,
			" B, live ", ledger.live_bytes(), " B, retiring ", ledger.retiring_bytes(), " B");
	CHECK_MESSAGE(ledger.peak_foreign_bytes() + ledger.peak_bytes() >= injected, "peak foreign ", ledger.peak_foreign_bytes(), " + route peak ",
			ledger.peak_bytes(), " below the injected ", injected);
}

// #1674 (high priority): a draw list that names more splats than the bundle's splat refs or the sort buffers hold (a
// capacity that disagrees with the contract the frame drew from) is refused before the GPU writes past them: the frame is
// keyed hlod_capacity_contract_mismatch and counted, nothing is drawn from it, and the next frame without the mismatch draws.
// Forced with test_set_hlod_capacity_skew (the splats the check sees on top of the list's own). Before the fix the frame
// dispatched and the emit pass wrote past the refs buffer.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a draw list over the bundle's capacity is refused, not drawn (#1674)") {
	GS_ROUTE_BUDGET_PREAMBLE();
	Scene scene(true);
	scene.add_world(wall_world());
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const auto &state = renderer->get_resource_state();
	struct ClearSkew {
		Ref<GaussianSplatRenderer> renderer;
		~ClearSkew() { renderer->test_set_hlod_capacity_skew(0); }
	} clear_skew{ renderer };
	const uint64_t mismatches = state.hlod_capacity_mismatch_frames;
	// The list's own splats plus the skew are more than the refs hold (the capacity plus one alone already is).
	renderer->test_set_hlod_capacity_skew(int64_t(state.hlod_relative.buffers.max_visible_splats) + 1);
	const FrameLight refused = render_frame(scene.tree, renderer, target, view);
	CHECK_MESSAGE(state.hlod_capacity_mismatch_frames == mismatches + 1, "mismatch frames +", state.hlod_capacity_mismatch_frames - mismatches);
	CHECK_MESSAGE(state.hlod_reason == String("hlod_capacity_contract_mismatch"), "reason ", state.hlod_reason);
	const bool refused_dark = refused.world == 0 && refused.object == 0;
	CHECK_MESSAGE(refused_dark, "the refused frame drew (world rows ", refused.world, ", object rows ", refused.object, ")");
	renderer->test_set_hlod_capacity_skew(0);
	const auto recovered = TestGaussianSplatting::gs_pump_until([&]() {
		const FrameLight light = render_frame(scene.tree, renderer, target, view);
		return light.world > 0 && light.object > 0 && state.hlod_frame_active;
	});
	CHECK_MESSAGE(recovered.ready(), "the route never drew again after the mismatch (reason ", state.hlod_reason, ") ", recovered.describe());
	CHECK(state.hlod_capacity_mismatch_frames == mismatches + 1);
}

// ---- PR-11a-3c3 review round 1 ----

// K-M1: the admission is pure. The setting is lowered so far that no world fits, and a replacement is submitted before any
// frame: it is refused, and the refused admission left G, the setting and the ledger limit as they were; the installed
// world keeps drawing in every frame (the run-time re-admission of c4 refuses the lowered setting too and keeps G_old).
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a refused admission changes neither G nor the ledger") {
	GS_ROUTE_BUDGET_PREAMBLE();
	// The setting moves in whole MiB, so the forcing needs O + F of several MiB: F is priced for the view the route renders
	// (owner decision 12, revised 2026-12-11), and the 64 x 64 view's F is below 1 MiB, which no setting can go under. A
	// 512 x 512 view prices about 10 MiB.
	TestGaussianSplatting::GsTestPresentTarget large(Size2i(512, 512));
	if (!large.is_valid()) { FAIL("present target: ", large.get_failure()); return; }
	Scene scene(false);
	scene.add_world(wall_world());
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(large);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const auto &state = renderer->get_resource_state();
	REQUIRE(state.hlod_world_admission == gs_hlod_budget::WorldAdmission::WHOLE);
	const uint64_t g_old = state.hlod_budget_g_bytes;
	const int64_t setting_old = state.hlod_budget_g_setting_mb;
	const uint64_t limit_old = state.device_vram_ledger.limit();
	const Ref<GaussianSplatHlodRuntimeData> installed = state.hlod_snapshot;
	const Ref<GaussianSplatWorld> replacement = baked_wall_world();
	gs_hlod_budget::Classes probe;
	REQUIRE(probe_classes(renderer, replacement, probe));
	const int64_t tight_mb = g_without_world_class(probe) / int64_t(gs_hlod_budget::MIB);
	REQUIRE_MESSAGE(tight_mb >= 2, "forcing premise: O + F ", probe.o + probe.f, " B leave no whole MiB to go under");
	settings.budget.set(tight_mb);
	const uint64_t refusals = state.hlod_world_admission_refusals;
	scene.world_node->set_world(replacement);
	CHECK_MESSAGE(state.hlod_world_admission_refusals > refusals, "the replacement was not refused under ", tight_mb, " MiB");
	CHECK(state.hlod_snapshot == installed);
	CHECK_MESSAGE(state.hlod_budget_g_bytes == g_old, "G ", state.hlod_budget_g_bytes, " (before ", g_old, ")");
	CHECK_MESSAGE(state.hlod_budget_g_setting_mb == setting_old, "setting ", state.hlod_budget_g_setting_mb, " (before ", setting_old, ")");
	CHECK_MESSAGE(state.device_vram_ledger.limit() == limit_old, "ledger limit ", state.device_vram_ledger.limit(), " (before ", limit_old, ")");
	int frames = 0, worldless = 0;
	const auto kept = TestGaussianSplatting::gs_pump_until([&]() {
		const FrameLight light = render_frame(scene.tree, renderer, large, view);
		(void)light; // The world rows of the 64 x 64 layout do not apply to this view: the world's draw records say it drew.
		worldless += state.hlod_world_draw_records == 0 ? 1 : 0;
		return ++frames >= 20;
	}, TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, 19);
	CHECK_MESSAGE(kept.ready(), kept.describe());
	CHECK_MESSAGE(worldless == 0, worldless, " of ", frames, " frames drew no world (reason ", state.hlod_reason, ")");
	CHECK_MESSAGE(state.hlod_budget_g_bytes == g_old, "G after the frames ", state.hlod_budget_g_bytes, " (before ", g_old, ")");
}

// K-M2: a first load on a renderer that has drawn nothing yet (no tile renderer) is admitted at install, not deferred: a
// world refused there is keyed with its class (not no_device), shown as a configuration warning at once, and the objects
// draw in the very first frame. Neither load has drawn a view, so F is priced at the main window's (or the project window's)
// size in both cases (owner decision 12 as revised 2026-12-11: the size the route renders, the window standing in before a
// grid exists); without a grid with the per-pixel estimate. Each renderer here is fresh (a World3D of its own); a renderer that has drawn
// would hide a mutation that needs the tile renderer at the admission.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a first load refused on a fresh renderer draws its objects in the first frame") {
	GS_ROUTE_BUDGET_PREAMBLE();
	const Ref<GaussianSplatWorld> world = baked_wall_world();
	REQUIRE(world.is_valid());
	// The classes a fresh renderer's first load prices, read from a first load at the real G on another fresh renderer (a
	// probe through admit_hlod_world would price the renderer's own max_splats, not the contract's).
	gs_hlod_budget::Classes first_load;
	{
		Scene probe(false, true);
		probe.add_empty_world_node();
		Ref<GaussianSplatRenderer> renderer = probe.renderer();
		if (renderer.is_null()) { FAIL("the probe's world node did not obtain its renderer"); return; }
		REQUIRE_MESSAGE(renderer->get_tile_renderer().is_null(), "premise: the probe's renderer has a tile renderer before its first load");
		probe.world_node->set_world(world);
		probe.world_node->apply_world();
		probe.tree->process(0.0);
		const auto &probe_state = renderer->get_resource_state();
		REQUIRE_MESSAGE(probe_state.hlod_world_admission == gs_hlod_budget::WorldAdmission::WHOLE, "control: the first load at the real G ",
				gs_hlod_budget::world_admission_name(probe_state.hlod_world_admission));
		first_load = probe_state.hlod_budget_classes;
	}
	REQUIRE(first_load.f > 0);
	Scene scene(false, true);
	scene.add_empty_world_node();
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("the world node did not obtain its renderer"); return; }
	REQUIRE_MESSAGE(renderer->get_tile_renderer().is_null(), "premise: the renderer has a tile renderer before its first load");
	const auto &state = renderer->get_resource_state();
	renderer->test_set_hlod_route_limit_override(g_without_world_class(first_load));
	struct ClearOverride {
		Ref<GaussianSplatRenderer> renderer;
		~ClearOverride() { renderer->test_set_hlod_route_limit_override(0); }
	} clear_override{ renderer };
	{
		// The admission without a tile renderer (a renderer whose GPU initialization is still pending when its first contract
		// arrives): a decision, never deferred as no_device while a device exists. In this harness the director initializes
		// the renderer (and its tile renderer) before it applies the contract, so the install below prices with the grid;
		// this call is the tile-less first load, priced at the main window's (or project window's) size with the estimate.
		Ref<GaussianSplatHlodRuntimeData> snapshot;
		String capture_reason;
		REQUIRE(world->capture_hlod_runtime_snapshot(snapshot, capture_reason) == OK);
		REQUIRE(snapshot.is_valid());
		const gs_hlod_budget::WorldDecision tileless = renderer->admit_hlod_world(snapshot, renderer->get_max_splats());
		REQUIRE_MESSAGE(renderer->get_tile_renderer().is_null(), "premise: the admission created a tile renderer");
		CHECK_MESSAGE(tileless.refusal != gs_hlod_budget::WorldRefusal::NO_DEVICE, "the tile-less admission was deferred as no_device");
		CHECK_MESSAGE(tileless.kind == gs_hlod_budget::WorldAdmission::REFUSED, "the tile-less admission ",
				gs_hlod_budget::world_admission_name(tileless.kind));
		const char *key = gs_hlod_budget::world_refusal_reason(tileless.refusal);
		CHECK_MESSAGE(String(key ? key : "").begins_with("hlod_world_over_budget_class:"), "tile-less refusal ", String(key ? key : "(none)"));
		// Review K-M2 (owner decision 12, revised): without a grid F is priced at the same window size with the per-pixel
		// estimate, which bounds the measured grid (test "the view bytes per pixel F prices ..."): never below the F the first
		// load (with a tile renderer but no grid of a drawn view yet) prices.
		CHECK_MESSAGE(tileless.classes.f >= first_load.f, "F tile-less ", tileless.classes.f, " B below F with the grid ", first_load.f, " B");
		MESSAGE("K-M2: F tile-less ", tileless.classes.f, " B, F at a first load with the grid ", first_load.f, " B, refusal ",
				String(key ? key : "(none)"));
	}
	scene.world_node->set_world(world);
	scene.world_node->apply_world();
	scene.tree->process(0.0);
	// #2012: the first grid is the first view's. One made for no view takes memory and is priced as if a view had drawn it.
	if (renderer->get_tile_renderer().is_null()) { FAIL("premise: the install created no tile renderer"); return; }
	CHECK_MESSAGE(renderer->get_tile_renderer()->get_provisioned_viewport() == Vector2i(), "a tile grid of ",
			String(renderer->get_tile_renderer()->get_provisioned_viewport()), " before the first view");
	CHECK_MESSAGE(state.hlod_world_admission == gs_hlod_budget::WorldAdmission::REFUSED, "admission at install ",
			gs_hlod_budget::world_admission_name(state.hlod_world_admission));
	CHECK_MESSAGE(state.hlod_world_admission_reason == String("hlod_world_over_budget_class:coarsest_cut_exceeds_world_class"),
			"reason ", state.hlod_world_admission_reason);
	CHECK_MESSAGE(state.hlod_budget_classes.f == first_load.f, "F at this install ", state.hlod_budget_classes.f, " B, at the first load ",
			first_load.f, " B");
	const PackedStringArray warnings = scene.world_node->get_configuration_warnings();
	CHECK_MESSAGE(warnings.size() == 1, "configuration warnings at install ", warnings.size());
	// The objects come after the install: an object's registration creates the renderer's GPU resources.
	scene.add_object();
	scene.tree->process(0.0);
	REQUIRE_MESSAGE(scene.object->get_renderer() == renderer, "premise: the object draws on another renderer than the world");
	View view(target);
	const FrameLight first = render_frame(scene.tree, renderer, target, view);
	CHECK_MESSAGE(first.object > 0, "the objects did not draw in the first frame (reason ", state.hlod_reason, ")");
	CHECK(first.world == 0);
}

// K-m1: under the device guard (foreign bytes over L), a view that grows still draws: the grid is the frame's mandatory
// storage and grows within G; it is never held at the old size (which would leave the view empty).
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a view growing under the device guard still draws its world") {
	GS_ROUTE_BUDGET_PREAMBLE();
	Scene scene(true);
	scene.add_world(wall_world());
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const auto &state = renderer->get_resource_state();
	struct ClearForeign {
		Ref<GaussianSplatRenderer> renderer;
		~ClearForeign() { renderer->test_set_hlod_foreign_device_bytes(0); }
	} clear_foreign{ renderer };
	renderer->test_set_hlod_foreign_device_bytes(int64_t(state.device_vram_ledger.limit()));
	const uint64_t guarded = state.hlod_device_guard_frames;
	render_frame(scene.tree, renderer, target, view);
	REQUIRE_MESSAGE(state.hlod_device_guard_frames > guarded, "premise: the guard did not trip");
	TestGaussianSplatting::GsTestPresentTarget larger(Size2i(VIEW_SIZE.x + 64, VIEW_SIZE.y + 32));
	REQUIRE_MESSAGE(larger.is_valid(), "present target: ", larger.get_failure());
	View larger_view(larger);
	int frames = 0, worldless = 0;
	String first_worldless;
	for (int i = 0; i < 5; ++i) {
		const FrameLight light = render_frame(scene.tree, renderer, larger, larger_view);
		if (light.world <= 0 || light.object <= 0) {
			if (worldless == 0) { first_worldless = vformat("frame %d: reason %s, world %d, object %d", i, state.hlod_reason, light.world, light.object); }
			++worldless;
		}
		++frames;
	}
	CHECK_MESSAGE(worldless == 0, worldless, " of ", frames, " grown frames under the guard drew no world or no objects; first ", first_worldless);
	CHECK(state.hlod_device_guard_grid_resizes > 0);
}

// ---- PR-11a-3c4 (plan section 2.4) ----

// N-c4-1: a resize drag (the present target grows in steps) keeps the world drawn in every frame and the route's peak under G.
// The grid follows the view exactly (the tile renderer draws a view into a grid of its own size; ADR 13.5 records why the
// 128 px quantization is not part of c4).
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a resize drag draws the world in every frame under G") {
	GS_ROUTE_BUDGET_PREAMBLE();
	Scene scene(true);
	scene.add_world(wall_world());
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const auto &state = renderer->get_resource_state();
	renderer->test_reset_hlod_route_peak();
	int frames = 0, worldless = 0;
	String first_worldless;
	for (int step = 0; step < 6; ++step) {
		const Size2i size(VIEW_SIZE.x + 24 * step, VIEW_SIZE.y + 16 * step);
		TestGaussianSplatting::GsTestPresentTarget dragged(size);
		if (!dragged.is_valid()) { FAIL("present target ", size, ": ", dragged.get_failure()); return; }
		View drag_view(dragged);
		for (int i = 0; i < 3; ++i) {
			scene.tree->process(0.0);
			if (!dragged.clear_to_black()) { FAIL("the target could not be cleared"); return; }
			renderer->render_scene_instance(&drag_view.render);
			const int64_t lit = lit_pixels_in_rows(dragged, 0, size.y);
			if (lit <= 0 || state.hlod_world_draw_records == 0) {
				if (worldless == 0) { first_worldless = vformat("step %d frame %d: reason %s, lit %d", step, i, state.hlod_reason, lit); }
				++worldless;
			}
			advance_device_frame();
			++frames;
		}
	}
	const RouteOwnedLedger &ledger = state.hlod_route_ledger;
	CHECK_MESSAGE(worldless == 0, worldless, " of ", frames, " drag frames drew no world; first ", first_worldless);
	CHECK(ledger.peak_samples() > 0);
	CHECK_MESSAGE(ledger.peak_bytes() <= state.hlod_budget_g_bytes, "route peak ", ledger.peak_bytes(), " over G ", state.hlod_budget_g_bytes);
	CHECK(state.hlod_frame_over_budget_frames == 0);
}

// N-c4-2: G changed at run time. A G the installed world does not fit is refused (hlod_budget_change_refused:<class>): G_old
// stays and the world draws in every frame. A G it fits is applied at once (re-admission): G is the new value and the
// route's bytes stay under it.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: G changed at run time is re-admitted, or refused keeping G_old") {
	GS_ROUTE_BUDGET_PREAMBLE();
	Scene scene(true);
	// A world whose own bytes are over 1 MiB (the small wall's are not, #1697).
	scene.add_world(dense_wall_world(4096, 0.06f));
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const auto &state = renderer->get_resource_state();
	const uint64_t g_old = state.hlod_budget_g_bytes;
	const uint64_t refusals = state.hlod_budget_change_refusals;
	if (state.hlod_route_ledger.total() <= gs_hlod_budget::MIB) { FAIL("premise: the route owns ", state.hlod_route_ledger.total(), " B, not over 1 MiB"); return; }
	settings.budget.set(1); // 1 MiB: not even the frame class fits.
	int frames = 0, worldless = 0;
	const auto pump = [&](int p_frames) {
		return TestGaussianSplatting::gs_pump_until([&]() {
			const FrameLight light = render_frame(scene.tree, renderer, target, view);
			worldless += (light.world <= 0 || state.hlod_world_draw_records == 0) ? 1 : 0;
			return ++frames >= p_frames;
		}, TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, p_frames - 1);
	};
	CHECK(pump(10).ready());
	CHECK_MESSAGE(state.hlod_budget_change_refusals == refusals + 1, "change refusals +", state.hlod_budget_change_refusals - refusals);
	CHECK_MESSAGE(state.hlod_budget_change_last_refusal.begins_with("hlod_budget_change_refused:"), "key ", state.hlod_budget_change_last_refusal);
	CHECK_MESSAGE(state.hlod_budget_g_bytes == g_old, "G ", state.hlod_budget_g_bytes, " (G_old ", g_old, ")");
	CHECK_MESSAGE(worldless == 0, worldless, " of ", frames, " frames drew no world after the refused change (reason ", state.hlod_reason, ")");
	// A G that fits: applied at once.
	const int64_t g_new_mb = int64_t(g_old / gs_hlod_budget::MIB / 2);
	const uint64_t readmissions = state.hlod_budget_readmissions;
	settings.budget.set(g_new_mb);
	frames = worldless = 0;
	CHECK(pump(10).ready());
	CHECK_MESSAGE(state.hlod_budget_readmissions == readmissions + 1, "re-admissions +", state.hlod_budget_readmissions - readmissions);
	CHECK_MESSAGE(state.hlod_budget_g_bytes == uint64_t(g_new_mb) * gs_hlod_budget::MIB, "G ", state.hlod_budget_g_bytes);
	CHECK(state.hlod_budget_classes.g == uint64_t(g_new_mb) * gs_hlod_budget::MIB);
	CHECK_MESSAGE(state.hlod_route_ledger.total() <= state.hlod_budget_g_bytes, "route ", state.hlod_route_ledger.total(), " over G_new");
	CHECK_MESSAGE(worldless == 0, worldless, " of ", frames, " frames drew no world after the accepted change (reason ", state.hlod_reason, ")");
}

// #2063: grow the real sorter at the same safe point as the held-stream test. A camera
// move would also change the grid and make this depend on timing and on the device.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a whole world cannot lose its atlas to retained overlap storage (#2063)") {
	GS_ROUTE_BUDGET_PREAMBLE();
	using namespace gs_hlod_budget;
	for (const bool object : { false, true }) {
		settings.budget.set(0);
		Scene scene(object, true);
		scene.add_world(wall_world());
		const Ref<GaussianSplatRenderer> renderer = scene.renderer();
		if (renderer.is_null()) { FAIL("missing scene renderer"); return; }
		View view(target);
		const String failure = pump_until_active(scene.tree, renderer, view);
		if (!failure.is_empty()) { FAIL(failure); return; }
		auto &state = renderer->get_resource_state();
		const auto snapshot = state.hlod_snapshot;
		const Ref<TileRenderer> tile = renderer->get_tile_renderer();
		if (snapshot.is_null() || snapshot->is_paged() || tile.is_null()) { FAIL("need an in-memory world and tile renderer"); return; }
		const auto &ledger = state.hlod_route_ledger;
		const auto lit = [&](FrameLight p_light) {
			return p_light.world > 0 && state.hlod_world_draw_records > 0 && state.hlod_frame_active &&
					(!object || (p_light.object > 0 && state.hlod_instance_draw_records > 0));
		};
		const auto whole = [&]() {
			return state.hlod_world_admission == WorldAdmission::WHOLE && !state.hlod_streaming && !state.hlod_objects_only &&
					state.hlod_prepared_snapshot == snapshot && state.hlod_snapshot == snapshot && !state.hlod_pending_candidate.active;
		};
		const auto settle = [&]() {
			const auto ready = TestGaussianSplatting::gs_pump_until([&]() {
				const FrameLight light = render_frame(scene.tree, renderer, target, view);
				return whole() && lit(light) && ledger.retiring_bytes() == 0 && ledger.peak_samples() > 0;
			});
			if (!ready.ready()) { FAIL_CHECK("whole world did not settle: ", state.hlod_reason, " ", ready.describe()); return false; }
			return true;
		};
		if (!settle()) { return; }
		const uint64_t old_g = state.hlod_budget_g_bytes;
		const auto probe = [&](int64_t p_mb) { return renderer->admit_hlod_world(snapshot, renderer->get_max_splats(), p_mb); };
		const auto first_whole = [&]() -> int64_t {
			for (int64_t mb = 1; mb <= 256 && uint64_t(mb) * MIB < old_g; ++mb) {
				const auto d = probe(mb);
				if (d.kind == WorldAdmission::WHOLE && !d.drops_transparent_order && d.classes.g == uint64_t(mb) * MIB) { return mb; }
			}
			return 0;
		};
		const int64_t first = first_whole();
		if (!first) { FAIL("no lower whole admission for the small wall"); return; }
		// Leave room for the second probe to price a larger peak beside the object.
		const uint64_t goal = MAX<uint64_t>(2 * (uint64_t(first) + 2) * MIB, tile->get_hlod_overlap_live_storage_bytes() + MIB);
		uint32_t want = 65536;
		while (want < (1u << 24) && tile->get_hlod_overlap_storage_bytes(want) < goal) { want *= 2; }
		want = tile->clamp_hlod_overlap_records(want);
		const uint64_t cost = tile->get_hlod_overlap_storage_bytes(want);
		if (cost < goal || cost > 128 * MIB || cost > old_g / 4 || ledger.total() > old_g - cost ||
				tile->ensure_hlod_overlap_capacity(want, want, state.device_vram_ledger.headroom()) != TileRenderer::HlodOverlapGrowth::GREW) {
			FAIL("could not grow the sorter under G_old: ", cost, " B, G_old ", old_g);
			return;
		}
		if (!settle()) { return; }
		const int64_t mb = first_whole();
		const auto price = probe(mb);
		const uint64_t g = uint64_t(mb) * MIB, storage = tile->get_hlod_overlap_live_storage_bytes();
		if (!mb || !whole() || price.kind != WorldAdmission::WHOLE || price.classes.g != g || price.drops_transparent_order ||
				(price.classes.inputs.object_records > 0) != object || state.hlod_instance_region.unused_assets ||
				ledger.live_bytes(RouteOwnedLedger::TILE_BUFFERS) < storage || storage <= g || ledger.total() > old_g ||
				ledger.retiring_bytes() || state.hlod_transparent_order.live_bytes || state.hlod_view_extent.allocated != state.hlod_view_extent.drawn) {
			FAIL("missing price/physical gap: object ", object, ", G ", g, ", storage ", storage, ", live ", ledger.live_bytes());
			return;
		}
		const uint64_t refusals = state.hlod_budget_change_refusals, accepted = state.hlod_budget_readmissions;
		const uint64_t builds = state.hlod_bundle_builds, freed = ledger.freed_bytes(RouteOwnedLedger::BUNDLE);
		const auto source = state.hlod_budget_g_source;
		const auto old_setting = state.hlod_budget_g_setting_mb;
		renderer->test_reset_hlod_route_peak();
		settings.budget.set(mb);
		int frames = 0, dark = 0, first_dark = -1, last_dark = -1;
		String reason, brake;
		const int window = int(rd->get_frame_delay()) + 2 + 2 * int(gs_hlod_route_policy::BRAKE_BACKOFF.max_wait);
		const auto watched = TestGaussianSplatting::gs_pump_until([&]() {
			const FrameLight light = render_frame(scene.tree, renderer, target, view);
			if (!lit(light)) {
				if (dark == 0) { first_dark = frames; reason = state.hlod_reason; brake = state.hlod_emergency_brake_reason; }
				++dark;
				last_dark = frames;
			}
			++frames;
			return true;
		}, TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, window);
		if (!watched.ready()) { FAIL("observation: ", watched.describe()); return; }
		MESSAGE("#2063 object ", object, ", G ", old_g, " -> ", g, ", overlap ", storage, ", first/last dark ", first_dark, "/", last_dark,
				", first reason ", reason, ", brake ", brake, ", final reason ", state.hlod_reason, ", retiring ", ledger.retiring_bytes());
		CHECK_MESSAGE(dark == 0, dark, " of ", frames, " frames lost the world or its object");
		CHECK(whole());
		CHECK(state.hlod_bundle_builds == builds);
		CHECK(ledger.freed_bytes(RouteOwnedLedger::BUNDLE) == freed);
		CHECK(state.hlod_budget_change_refusals == refusals + 1);
		CHECK(state.hlod_budget_change_last_refusal == String("hlod_budget_change_refused:coarsest_cut_exceeds_world_class"));
		CHECK(state.hlod_budget_g_refused_setting_mb == mb);
		CHECK(state.hlod_budget_readmissions == accepted);
		CHECK(state.hlod_budget_g_setting_mb == old_setting);
		CHECK(state.hlod_budget_g_source == source);
		CHECK(state.hlod_budget_g_bytes == old_g);
		CHECK(state.hlod_budget_classes.g == old_g);
		CHECK(state.device_vram_ledger.limit() == old_g);
		CHECK(ledger.peak_bytes() > 0);
		CHECK(ledger.peak_bytes() <= old_g);
		if (!whole() || dark || state.hlod_budget_g_bytes != old_g) { continue; }

		// Different, feasible reduction. Only retirement puts the route one byte over it.
		// The hold must draw and expire, not latch a second refusal or free the bundle.
		const int64_t fit_mb = int64_t(ledger.live_bytes() / MIB) + 2;
		const uint64_t fit = uint64_t(fit_mb) * MIB;
		const auto feasible = probe(fit_mb);
		if (fit >= old_g || feasible.kind != WorldAdmission::WHOLE || feasible.classes.g != fit || feasible.drops_transparent_order ||
				ledger.retiring_bytes() || ledger.live_bytes() > fit) { FAIL("missing retirement-only control"); return; }
		const uint64_t held = state.hlod_frame_over_budget_held_frames;
		state.hlod_route_ledger.retire_bytes(fit + 1 - ledger.live_bytes(), gs_hlod_route_clock::DeviceFrame(rd->get_captured_timestamps_frame()));
		settings.budget.set(fit_mb);
		renderer->test_reset_hlod_route_peak();
		int gaps = 0;
		const auto resumed = TestGaussianSplatting::gs_pump_until([&]() {
			if (!lit(render_frame(scene.tree, renderer, target, view))) { ++gaps; }
			return ledger.retiring_bytes() == 0 && state.hlod_budget_g_bytes == fit && !state.hlod_frame_over_budget_held;
		});
		CHECK_MESSAGE(resumed.ready(), resumed.describe(), " ", state.hlod_reason);
		CHECK(gaps == 0);
		CHECK(state.hlod_frame_over_budget_held_frames > held);
		CHECK(state.hlod_budget_change_refusals == refusals + 1);
		CHECK(state.hlod_budget_readmissions == accepted + 1);
		CHECK(state.hlod_budget_g_refused_setting_mb == -1);
		CHECK(state.hlod_budget_classes.g == fit);
		CHECK(state.device_vram_ledger.limit() == fit);
		CHECK(ledger.total() <= fit);
		CHECK(ledger.peak_bytes() == fit + 1);
		CHECK(ledger.freed_bytes(RouteOwnedLedger::BUNDLE) == freed);
		CHECK(whole());
	}
}

// N-c4-3: route-owned bytes over G that the device has not yet freed (retiring) brake with FRAME_OVER_BUDGET and are held:
// the current bundle is held (plan 5.2: held, p_allow_hold true, counted), and once the bytes retire the route is active again. The retiring bytes are
// injected into the route's ledger (the same entry a release makes).
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a frame over G by bytes the device still frees is held") {
	GS_ROUTE_BUDGET_PREAMBLE();
	Scene scene(true);
	scene.add_world(wall_world());
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	auto &state = renderer->get_resource_state();
	const uint64_t over = state.hlod_frame_over_budget_frames;
	const uint64_t held = state.hlod_frame_over_budget_held_frames;
	state.hlod_route_ledger.retire_bytes(state.hlod_budget_g_bytes, gs_hlod_route_clock::DeviceFrame(rd->get_captured_timestamps_frame()));
	const FrameLight light = render_frame(scene.tree, renderer, target, view);
	CHECK_MESSAGE(state.hlod_frame_over_budget_frames == over + 1, "over-budget frames +", state.hlod_frame_over_budget_frames - over);
	CHECK_MESSAGE(state.hlod_frame_over_budget_held_frames == held + 1, "held +", state.hlod_frame_over_budget_held_frames - held,
			" (action ", state.hlod_emergency_brake_action, ")");
	CHECK(state.hlod_emergency_brake_reason == String("hlod_emergency_brake:frame_over_budget"));
	CHECK_MESSAGE(state.hlod_emergency_brake_action == String("held"), "action ", state.hlod_emergency_brake_action);
	CHECK_MESSAGE(light.world > 0, "the held frame drew no world (reason ", state.hlod_reason, ")");
	CHECK_MESSAGE(light.object > 0, "the held frame drew no objects (reason ", state.hlod_reason, ")");
	const auto active = TestGaussianSplatting::gs_pump_until([&]() {
		const FrameLight next = render_frame(scene.tree, renderer, target, view);
		return state.hlod_frame_active && next.world > 0;
	});
	CHECK_MESSAGE(active.ready(), "the route did not return after the bytes retired (reason ", state.hlod_reason, ") ", active.describe());
}

// A small paged world has no speculative view window. Retain the sorter the real view grew for
// the world and object, then price the same scene without its earlier peak. Only R_F is short this time.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a retained sorter still needs admission for the visible object") {
	GS_ROUTE_BUDGET_PREAMBLE();
	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_route_joint_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
	struct RemovePackage {
		String path;
		~RemovePackage() { DirAccess::remove_absolute(path); }
	} remove_package{ path };
	Ref<GaussianSplatWorld> paged = paged_wall_world(path);
	if (paged.is_null()) { FAIL("the paged wall could not be loaded"); return; }
	Scene scene(true, true);
	scene.add_world(paged);
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	auto &state = renderer->get_resource_state();
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const Ref<TileRenderer> tile = renderer->get_tile_renderer();
	const Ref<GaussianSplatHlodRuntimeData> snapshot = state.hlod_snapshot;
	if (tile.is_null() || snapshot.is_null()) { FAIL("missing tile renderer or snapshot"); return; }
	// Isolate the admission change from the physical capacity. Price the installed world
	// at its seed with today's view, object and device costs. Keep the actual demand history.
	const uint64_t peak = state.hlod_overlap_demand_peak_records;
	state.hlod_overlap_demand_peak_records = 0;
	const auto initial = renderer->admit_hlod_world(snapshot, renderer->get_max_splats());
	state.hlod_overlap_demand_peak_records = peak;
	REQUIRE(initial.kind == gs_hlod_budget::WorldAdmission::STREAM);
	REQUIRE(initial.classes.g == state.hlod_budget_classes.g);
	const uint32_t held = tile->get_allocated_overlap_capacity();
	const uint64_t world = state.hlod_overlap_world_need.world_records;
	const uint32_t wanted = gs_hlod_bundle::world_plus_objects_overlap_records(world, state.hlod_instance_reserve_records);
	REQUIRE(state.hlod_streaming);
	REQUIRE(state.hlod_instance_admitted_objects == 1u);
	REQUIRE(state.hlod_overlap_world_need.storage_records == held);
	REQUIRE(world <= initial.classes.overlap_records);
	REQUIRE(initial.classes.overlap_records < wanted);
	REQUIRE(wanted <= held);
	REQUIRE(state.hlod_world_overlap_demand_records == 0u);
	REQUIRE(state.hlod_overlap_readmit_snapshot == uint64_t(snapshot->get_instance_id()));
	REQUIRE(state.hlod_overlap_readmit_peak_records >= wanted);
	REQUIRE_FALSE(state.hlod_overlap_readmit_refused);

	renderer->apply_hlod_world_admission(snapshot, initial);
	const uint64_t admissions = state.hlod_overlap_readmissions;
	const uint64_t bounded = state.hlod_overlap_rf_bound_frames;
	const uint64_t growths = state.hlod_instance_overlap_growths;
	// Exercise the suppression window of an already refused peak. Physical slack cannot override it.
	state.hlod_overlap_readmit_refused = true;
	const FrameLight bounded_frame = render_frame(scene.tree, renderer, target, view);
	CHECK(bounded_frame.object > 0);
	CHECK(state.hlod_overlap_rf_bound_frames == bounded + 1);
	CHECK(state.hlod_overlap_readmissions == admissions);
	CHECK(state.hlod_budget_classes.overlap_records == initial.classes.overlap_records);
	CHECK(state.hlod_world_overlap_budget_records == double(initial.classes.overlap_records) - state.hlod_instance_reserve_records);
	CHECK(tile->get_allocated_overlap_capacity() == held);
	REQUIRE(state.hlod_world_overlap_demand_records == 0u); // No pending world request may do the object's work.

	state.hlod_overlap_readmit_refused = false;
	const FrameLight first = render_frame(scene.tree, renderer, target, view);
	CHECK(first.world > 0);
	CHECK(first.object > 0);
	CHECK(state.hlod_overlap_readmissions == admissions + 1);
	CHECK(state.hlod_budget_classes.g == initial.classes.g);
	CHECK(state.hlod_budget_classes.overlap_records >= wanted);
	CHECK(state.hlod_world_overlap_budget_records >= double(world));
	CHECK(state.hlod_instance_overlap_growths == growths);
	CHECK(tile->get_allocated_overlap_capacity() == held);
	CHECK(state.hlod_route_ledger.total() <= initial.classes.g);
	render_frame(scene.tree, renderer, target, view);
	CHECK(state.hlod_overlap_readmissions == admissions + 1);
}

// Two real paged worlds use the same sorter. The smaller one's demand must include its object
// immediately, without pricing the first world's record share a second time.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a retained sorter does not carry the previous world's overlap demand") {
	GS_ROUTE_BUDGET_PREAMBLE();
	const String prefix = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_route_switch_%d", int64_t(OS::get_singleton()->get_ticks_usec())));
	struct RemovePackages {
		String first, second;
		~RemovePackages() {
			DirAccess::remove_absolute(first);
			DirAccess::remove_absolute(second);
		}
	} files{ prefix + "_a.gsplatworld", prefix + "_b.gsplatworld" };
	const Ref<GaussianSplatWorld> first = paged_wall_world(files.first, 128);
	const Ref<GaussianSplatWorld> second = paged_wall_world(files.second);
	if (first.is_null() || second.is_null()) { FAIL("the paged walls could not be loaded"); return; }
	Scene scene(true, true);
	scene.add_world(first);
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const auto &state = renderer->get_resource_state();
	const Ref<TileRenderer> tile = renderer->get_tile_renderer();
	if (tile.is_null()) { FAIL("missing tile renderer"); return; }
	const uint32_t held = tile->get_allocated_overlap_capacity();
	const uint64_t previous = state.hlod_overlap_world_need.world_records;
	const uint64_t previous_world = state.hlod_committed_world;
	REQUIRE(state.hlod_streaming);
	REQUIRE(previous_world != 0u);
	REQUIRE(state.hlod_overlap_world_need.source_world == uint64_t(first->get_instance_id()));
	REQUIRE(state.hlod_instance_admitted_objects == 1u);
	REQUIRE(state.hlod_overlap_world_need.storage_records == held);

	scene.world_node->set_world(second);
	scene.world_node->apply_world();
	const uint64_t seed = state.hlod_budget_classes.overlap_records;
	REQUIRE(seed == gs_hlod_bundle::world_overlap_seed_records(5u, 5));
	REQUIRE(seed < previous);
	FrameLight light;
	const auto drawn = TestGaussianSplatting::gs_pump_until([&]() {
		light = render_frame(scene.tree, renderer, target, view);
		return state.hlod_frame_active && state.hlod_prepared_snapshot.is_valid() && state.hlod_prepared_snapshot->source_world == second;
	});
	if (!drawn.ready()) { FAIL("replacement did not draw: ", state.hlod_reason, " ", drawn.describe()); return; }
	REQUIRE(state.hlod_streaming);
	REQUIRE(state.hlod_committed_world != previous_world);
	REQUIRE(state.hlod_overlap_world_need.source_world == uint64_t(second->get_instance_id()));
	REQUIRE(renderer->get_tile_renderer() == tile);
	REQUIRE(state.hlod_instance_admitted_objects == 1u);
	const uint32_t wanted = gs_hlod_bundle::world_plus_objects_overlap_records(seed, state.hlod_instance_reserve_records);
	REQUIRE(wanted > seed);
	REQUIRE(wanted + wanted / 10u < previous);
	CHECK(light.world > 0);
	CHECK(light.object > 0);
	CHECK(tile->get_allocated_overlap_capacity() == held);
	CHECK(state.hlod_overlap_world_need.world_records == seed);
	CHECK(state.hlod_overlap_demand_peak_records == wanted);
	CHECK(state.hlod_budget_classes.overlap_records >= wanted);
	CHECK(state.hlod_budget_classes.overlap_records <= wanted + wanted / 10u);
	CHECK(state.hlod_route_ledger.total() <= state.hlod_budget_classes.g);
}

// A retiring allocation can put the ledger over G without changing the streamed world's admission.
// Retain a real sorter larger than R_F and compare the same view before and during the hold.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a held streamed frame keeps its admitted overlap limit") {
	GS_ROUTE_BUDGET_PREAMBLE();
	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_route_budget_hold_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
	struct RemovePackage {
		String path;
		~RemovePackage() { DirAccess::remove_absolute(path); }
	} remove_package{ path };
	Ref<GaussianSplatWorld> paged = paged_wall_world(path);
	if (paged.is_null()) { FAIL("the paged wall could not be loaded"); return; }
	Scene scene(false, true);
	scene.add_world(paged);
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	auto &state = renderer->get_resource_state();
	const Ref<TileRenderer> tile = renderer->get_tile_renderer();
	if (tile.is_null()) { FAIL("the renderer has no tile renderer"); return; }
	const uint64_t admitted = state.hlod_budget_classes.overlap_records;
	const uint64_t g = state.hlod_budget_classes.g;
	REQUIRE(state.hlod_streaming);
	REQUIRE(state.hlod_world_admission == gs_hlod_budget::WorldAdmission::STREAM);
	REQUIRE(g == state.hlod_budget_g_bytes);
	REQUIRE(admitted > 0);
	const uint64_t request = MAX<uint64_t>(admitted, tile->get_allocated_overlap_capacity()) + 4096u;
	if (request > UINT32_MAX) { FAIL("no room for a larger sorter"); return; }
	const uint32_t capacity = tile->clamp_hlod_overlap_records(uint32_t(request));
	REQUIRE(tile->ensure_hlod_overlap_capacity(capacity, capacity, state.device_vram_ledger.headroom()) == TileRenderer::HlodOverlapGrowth::GREW);
	const FrameLight before = render_frame(scene.tree, renderer, target, view);
	REQUIRE(before.world > 0);
	REQUIRE_FALSE(state.hlod_frame_over_budget_held);
	REQUIRE(tile->get_allocated_overlap_capacity() == capacity);
	REQUIRE(capacity > admitted);
	REQUIRE(state.hlod_world_overlap_budget_records == double(admitted));
	const uint64_t held = state.hlod_frame_over_budget_held_frames;
	state.hlod_route_ledger.retire_bytes(g, gs_hlod_route_clock::DeviceFrame(rd->get_captured_timestamps_frame()));
	const FrameLight during = render_frame(scene.tree, renderer, target, view);
	REQUIRE(state.hlod_frame_over_budget_held_frames == held + 1);
	REQUIRE(state.hlod_route_ledger.live_bytes() <= g);
	REQUIRE(state.hlod_route_ledger.total() > g);
	CHECK(during.world > 0);
	CHECK(state.hlod_frame_active);
	CHECK(state.hlod_budget_classes.g == g);
	CHECK(state.hlod_budget_classes.overlap_records == admitted);
	CHECK(tile->get_allocated_overlap_capacity() == capacity);
	CHECK(state.hlod_world_overlap_admitted_records == int64_t(admitted));
	CHECK(state.hlod_world_overlap_target_records == int64_t(admitted));
	CHECK_MESSAGE(state.hlod_world_overlap_budget_records == double(admitted), "held budget ", state.hlod_world_overlap_budget_records,
			" records, admitted ", admitted, ", retained ", capacity);
}

// N-c4-4 (C-B3, plan section 2.4, way (b); review H1 of PR #1677): the route's own live bytes over G (G lowered one byte under
// them by the test override). The publication neither holds nor brakes before the attempt: p_allow_hold is false, the attempt
// releases the bundle and re-prices the streamed pool against G minus ALL the route's bytes, the released bundle still retiring
// included (plan section 1, K2). Over G already, nothing fits beside it: the frames until it has retired draw what fits (the
// route allocates nothing new), then the route is rebuilt within G. p_root_fits: a wall of many nodes, whose pool shrinks
// around its root; the world draws again, from a smaller pool, within G. !p_root_fits: a wall of one node (the root is the
// whole pool G is one byte under): the root never fits, the attempt brakes to objects-only under its own cause
// (candidate_memory_limit), the objects draw and the tile grid is released (#1619 pattern).
// Mutations: "price against G minus the live bytes" (H1): a new pool goes beside the retiring bundle, the peak exceeds the
// bytes before: red. "Hold on the route's own excess too": the route is never rebuilt within G: red.
// Owner decision 16 (Option B): the objects draw in every frame. Their objects-only bundle (within the margin, 5 % of G) goes
// beside the retiring bundle, priced against G minus the live bytes: the peak exceeds the bytes before by at most that bundle
// and G by at most the margin. p_margin_override (the margin in bytes, UINT64_MAX = 5 % of G) below the objects' bytes: priced
// strictly, the objects are dark for the retire window only (at most frame delay + 1 frames), every dark frame counted.
// Mutations: "no margin condition" (objects beside the retiring bytes whatever their size): the strict case draws its objects
// and exceeds G by more than its margin: red. "Strict pricing always": the objects are dark in the re-priced frames: red.
static void run_streamed_reprice(TestGaussianSplatting::GsTestPresentTarget &target, uint32_t p_count, bool p_root_fits,
		uint64_t p_margin_override = UINT64_MAX) {
	const bool strict = p_margin_override != UINT64_MAX;
	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_route_budget_reprice_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
	struct RemovePackage {
		String path;
		~RemovePackage() { DirAccess::remove_absolute(path); }
	} remove_package{ path };
	Ref<GaussianSplatWorld> paged = paged_wall_world(path, p_count);
	if (paged.is_null()) {
		FAIL("the V4 package could not be written or loaded as a paged world");
		return;
	}
	{
		Scene scene(true);
		scene.add_world(paged);
		Ref<GaussianSplatRenderer> renderer = scene.renderer();
		View view(target);
		const String failure = renderer.is_null() ? String("World3D did not obtain its shared renderer") : pump_until_active(scene.tree, renderer, view);
		if (!failure.is_empty()) {
			FAIL(failure);
		} else if (!renderer->get_resource_state().hlod_streaming) {
			FAIL("forcing premise: the paged world does not stream");
		} else if (renderer->get_resource_state().hlod_snapshot.is_null() ||
				(renderer->get_resource_state().hlod_snapshot->nodes.size() > 1) != p_root_fits) {
			FAIL("forcing premise: the wall of ", p_count, " splats has ",
					renderer->get_resource_state().hlod_snapshot.is_valid() ? renderer->get_resource_state().hlod_snapshot->nodes.size() : 0,
					" nodes (", p_root_fits ? "more than one" : "one", " expected)");
		} else {
			auto &mutable_state = renderer->get_resource_state();
			const auto &state = mutable_state;
			struct ClearOverride {
				Ref<GaussianSplatRenderer> renderer;
				~ClearOverride() {
					renderer->test_set_hlod_route_limit_override(0);
					renderer->get_resource_state().hlod_test_objects_only_margin_override = UINT64_MAX;
				}
			} clear_override{ renderer };
			mutable_state.hlod_test_objects_only_margin_override = p_margin_override;
			mutable_state.hlod_objects_only_margin_bytes_max = 0;
			const uint64_t margin_builds = state.hlod_objects_only_margin_builds;
			const uint64_t margin_refusals = state.hlod_objects_only_margin_refusals;
			const uint64_t objects_dark_before = state.hlod_objects_dark_frames;
			const uint64_t pool_before = state.hlod_stream_atlas_records;
			const uint64_t live = state.hlod_route_ledger.live_bytes();
			const uint64_t held = state.hlod_frame_over_budget_held_frames;
			const uint64_t repriced = state.hlod_frame_over_budget_repriced_frames;
			const uint64_t brakes = state.hlod_emergency_brake_frames;
			const uint64_t prime_failures = state.hlod_candidate_root_prime_failures;
			const uint64_t grid_releases = state.hlod_repriced_grid_releases;
			const int64_t g = int64_t(live) - 1;
			// Review H1 (PR #1677 round 1, plan section 1 K2): G bounds the route's bytes including the retire window. The bundle
			// the re-pricing releases stays on the device for the frame delay, so nothing new may go beside it while the route is
			// over G: from the frame G drops on, the route's peak (live + retiring) never exceeds what it held before, and once
			// the released bytes have retired it is within G. Mutation: a pool priced against G minus the LIVE bytes only puts a
			// new pool beside the retiring bundle (peak above the bytes before).
			const uint64_t total_before = state.hlod_route_ledger.total();
			const uint64_t absent_before = state.hlod_world_absent_frames;
			renderer->test_set_hlod_route_limit_override(g);
			renderer->test_reset_hlod_route_peak();
			// Per frame: world lit, objects lit, reason, brake action, retiring bytes (the dark window's evidence).
			String trace;
			const auto note = [&](int p_frame, const FrameLight &p_light) {
				if (p_frame < 8) {
					trace += vformat("%d: w%d o%d %s/%s ret %d; ", p_frame, int64_t(p_light.world > 0), int64_t(p_light.object > 0), state.hlod_reason,
							state.hlod_emergency_brake_action, int64_t(state.hlod_route_ledger.retiring_bytes()));
				}
			};
			// The frame G drops under the route.
			const FrameLight first = render_frame(scene.tree, renderer, target, view);
			note(0, first);
			MESSAGE("N-c4-4 (", p_count, " splats): pool ", pool_before, " -> ", state.hlod_stream_atlas_records, " records, live ", live, " -> ",
					state.hlod_route_ledger.live_bytes(), " (G ", g, "), reason ", state.hlod_reason, ", brake ", state.hlod_emergency_brake_reason,
					" (", state.hlod_emergency_brake_action, "), world lit ", first.world, ", objects lit ", first.object);
			CHECK_MESSAGE(state.hlod_frame_over_budget_repriced_frames >= repriced + 1, "re-priced +", state.hlod_frame_over_budget_repriced_frames - repriced);
			CHECK_MESSAGE(state.hlod_frame_over_budget_held_frames == held, "the route's own excess was held");
			// Decision 16: beside the retiring bundle goes at most the objects-only bundle (objects_only_bytes <= the margin, 5 % of
			// G): peak <= the bytes before + objects_only_bytes (the bytes before are G + 1 here: G dropped one byte under them),
			// and peak <= G + the margin, hard. Strict (objects over the margin): nothing goes beside it, peak <= the bytes before.
			const uint64_t margin = strict ? p_margin_override : uint64_t(g) / 20u;
			const auto check_peak = [&](const char *p_when) {
				const uint64_t objects_only_bytes = state.hlod_objects_only_margin_bytes_max;
				const uint64_t peak = state.hlod_route_ledger.peak_bytes();
				CHECK_MESSAGE(objects_only_bytes <= margin, p_when, ": objects-only bundle of ", objects_only_bytes, " B beside the retiring bytes, over the margin ", margin);
				CHECK_MESSAGE(peak <= total_before + objects_only_bytes, p_when, ": peak ", peak, " over the ", total_before, " bytes before + ", objects_only_bytes,
						" objects-only bytes (G ", g, ")");
				CHECK_MESSAGE(peak <= uint64_t(g) + margin, p_when, ": peak ", peak, " over G ", g, " + margin ", margin);
			};
			check_peak("re-priced frame");
			// The frames after it: the released bundle retires, then the route is rebuilt within G.
			const uint32_t frame_delay = RenderingDevice::get_singleton()->get_frame_delay();
			int frames = 1, world_dark = 0, object_dark = first.object <= 0 ? 1 : 0, last_world_dark = -1;
			const auto after = TestGaussianSplatting::gs_pump_until([&]() {
				const FrameLight light = render_frame(scene.tree, renderer, target, view);
				note(frames, light);
				if (light.world <= 0 || state.hlod_world_draw_records == 0) {
					++world_dark;
					last_world_dark = frames;
				}
				object_dark += light.object <= 0 ? 1 : 0;
				return ++frames >= 48;
			}, TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, 47);
			CHECK_MESSAGE(after.ready(), after.describe());
			MESSAGE("N-c4-4 (", p_count, " splats): world dark in ", world_dark, " of ", frames, " frames (last ", last_world_dark, "), objects dark in ",
					object_dark, ", frame delay ", frame_delay, ", peak ", state.hlod_route_ledger.peak_bytes(), ", total before ", total_before,
					", pool ", state.hlod_stream_atlas_records, ", refines +", state.hlod_repriced_refines, ", reason ", state.hlod_reason);
			MESSAGE("N-c4-4 (", p_count, " splats) trace: ", trace, "absent frames +", state.hlod_world_absent_frames - absent_before);
			check_peak("re-pricing and retire window");
			CHECK_MESSAGE(state.hlod_route_ledger.total() <= uint64_t(g), "route bytes ", state.hlod_route_ledger.total(), " over G ", g, " after the retire window");
			// Decision 16 (and decision 8): the objects draw in every frame when their bundle is within the margin; over it they
			// are dark for the retire window only, every dark frame counted (hlod_objects_dark_frames, one view per frame here).
			MESSAGE("decision 16 (", p_count, " splats", String(strict ? ", strict" : ""), "): objects dark in ", object_dark, " of ", frames, " frames, objects-only beside retiring +",
					state.hlod_objects_only_margin_builds - margin_builds, " (", state.hlod_objects_only_margin_bytes_max, " B, margin ", margin, "), strict refusals +",
					state.hlod_objects_only_margin_refusals - margin_refusals, ", dark counted +", state.hlod_objects_dark_frames - objects_dark_before);
			CHECK_MESSAGE(state.hlod_objects_dark_frames - objects_dark_before == uint64_t(object_dark), "hlod_objects_dark_frames +",
					state.hlod_objects_dark_frames - objects_dark_before, " for ", object_dark, " frames with dark objects");
			if (strict) {
				CHECK_MESSAGE(state.hlod_objects_only_margin_builds == margin_builds, "objects over the margin went beside the retiring bytes");
				CHECK_MESSAGE(state.hlod_objects_only_margin_refusals > margin_refusals, "forcing premise: no objects-only pricing was refused over the margin");
				CHECK_MESSAGE(object_dark >= 1, "forcing premise: the strict objects drew in the retire window (", trace, ")");
				CHECK_MESSAGE(object_dark <= int(frame_delay) + 1, "the strict objects were dark in ", object_dark, " frames (frame delay ", frame_delay, "): ", trace);
			} else {
				CHECK_MESSAGE(state.hlod_objects_only_margin_builds > margin_builds, "forcing premise: no objects-only bundle went beside the retiring bytes");
				CHECK_MESSAGE(object_dark == 0, "the objects were dark in ", object_dark, " of ", frames, " frames after the re-pricing: ", trace);
			}
			// Within G from here on: the peak over the last frames, retiring bytes included.
			renderer->test_reset_hlod_route_peak();
			int tail_world_dark = 0, tail_object_dark = 0;
			for (int i = 0; i < 8; ++i) {
				const FrameLight light = render_frame(scene.tree, renderer, target, view);
				tail_world_dark += (light.world <= 0 || state.hlod_world_draw_records == 0) ? 1 : 0;
				tail_object_dark += light.object <= 0 ? 1 : 0;
			}
			CHECK(state.hlod_route_ledger.peak_samples() > 0);
			CHECK_MESSAGE(state.hlod_route_ledger.peak_bytes() <= uint64_t(g), "route peak ", state.hlod_route_ledger.peak_bytes(), " over G ", g);
			CHECK_MESSAGE(tail_object_dark == 0, "the objects were dark in ", tail_object_dark, " of 8 frames under G (reason ", state.hlod_reason, ")");
			if (!p_root_fits) {
				// The root alone is the bundle G is one byte under: objects-only, counted and keyed by the attempt's cause.
				CHECK_MESSAGE(state.hlod_emergency_brake_frames > brakes, "the re-priced route did not brake (reason ", state.hlod_reason, ")");
				CHECK_MESSAGE(state.hlod_emergency_brake_reason == "hlod_emergency_brake:candidate_memory_limit", "brake key ", state.hlod_emergency_brake_reason);
				CHECK_MESSAGE(state.hlod_emergency_brake_action == "objects_only", "brake action ", state.hlod_emergency_brake_action);
				CHECK_MESSAGE((first.world <= 0 && world_dark == frames - 1 && tail_world_dark == 8), "the world drew from a root that does not fit G");
				// Review M2: the view's own grid is kept (only a grid of another size is released).
				CHECK_MESSAGE(state.hlod_repriced_grid_releases == grid_releases, "the failed re-pricing released the view's own tile grid");
				return;
			}
			CHECK_MESSAGE(tail_world_dark == 0, "the world was dark in ", tail_world_dark, " of 8 frames under G (reason ", state.hlod_reason, ")");
			// Coordinator bound (PR #1677 round 1): the world is dark for the retire window only (K2: nothing goes beside the
			// released bundle), at most frame_delay + 1 frames, and every dark frame is counted in hlod_world_absent_frames.
			const int dark_total = (first.world <= 0 ? 1 : 0) + world_dark;
			CHECK_MESSAGE(dark_total <= int(frame_delay) + 1, "the world was dark in ", dark_total, " frames after the re-pricing (frame delay ", frame_delay, "): ", trace);
			CHECK_MESSAGE(state.hlod_world_absent_frames - absent_before == uint64_t(dark_total), "hlod_world_absent_frames +",
					state.hlod_world_absent_frames - absent_before, " for ", dark_total, " dark frames");
			CHECK_MESSAGE(state.hlod_frame_active, "the route is not active under G (reason ", state.hlod_reason, ")");
			CHECK_MESSAGE(state.hlod_candidate_root_prime_failures == prime_failures, "a re-priced root was not made resident in its frame");
			CHECK_MESSAGE(state.hlod_stream_atlas_records < pool_before, "the pool did not shrink: ", pool_before, " -> ", state.hlod_stream_atlas_records);
		}
	}
}

TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a streamed route over G itself is not held: nothing goes beside its retiring bundle, and a smaller pool draws within G") {
	GS_ROUTE_BUDGET_PREAMBLE();
	run_streamed_reprice(target, 65536, true);
}

TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a streamed route over G whose root does not fit G is objects-only, keyed by the attempt") {
	GS_ROUTE_BUDGET_PREAMBLE();
	run_streamed_reprice(target, 16384, false);
}

// Owner decision 16: objects over the margin (forced: a margin of one byte) are priced strictly against G minus all the route's
// bytes; they stay dark for the retire window only, at most frame delay + 1 frames, and every such frame is counted.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: objects over the margin are priced strictly in the retire window, dark at most frame delay + 1 frames, counted") {
	GS_ROUTE_BUDGET_PREAMBLE();
	run_streamed_reprice(target, 65536, true, 1u);
}

// N-c4-4 (the rest) and N-c4-5: a whole-tree route over G itself (one byte). It is not held either; the attempt re-prices it,
// and what still does not fit G brakes to objects-only under the attempt's own cause. The next attempts back off
// (1, 2, 4 ... 64 frames): over 64 frames at most log2(64) + 1 candidate attempts run, the other frames repeat the brake.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a route over G itself is not held, and its retries back off") {
	GS_ROUTE_BUDGET_PREAMBLE();
	Scene scene(true);
	scene.add_world(wall_world());
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const auto &state = renderer->get_resource_state();
	struct ClearOverride {
		Ref<GaussianSplatRenderer> renderer;
		~ClearOverride() { renderer->test_set_hlod_route_limit_override(0); }
	} clear_override{ renderer };
	renderer->get_resource_state().hlod_objects_only_margin_bytes_max = 0;
	const uint64_t margin_builds = state.hlod_objects_only_margin_builds;
	const uint64_t held = state.hlod_frame_over_budget_held_frames;
	const uint64_t over = state.hlod_frame_over_budget_frames;
	const uint64_t attempts = state.hlod_brake_retry_attempts;
	const uint64_t skipped = state.hlod_brake_retry_skipped_frames;
	// Review H1 (PR #1677 round 1, K2): the whole bundle released by the re-pricing retires within the frame delay; nothing new
	// goes beside it (peak <= the bytes before), and after it the route is within G. Settled first: G is one byte under the
	// route's live bytes with nothing retiring.
	for (uint32_t i = 0; i < rd->get_frame_delay() + 2u; ++i) { render_frame(scene.tree, renderer, target, view); }
	REQUIRE_MESSAGE(state.hlod_route_ledger.retiring_bytes() == 0, "premise: ", state.hlod_route_ledger.retiring_bytes(), " bytes still retiring");
	const uint64_t repriced = state.hlod_frame_over_budget_repriced_frames;
	const uint64_t total_before = state.hlod_route_ledger.total();
	const int64_t g = int64_t(state.hlod_route_ledger.live_bytes()) - 1;
	const uint32_t frame_delay = rd->get_frame_delay();
	renderer->test_set_hlod_route_limit_override(g);
	renderer->test_reset_hlod_route_peak();
	int frames = 1, world_lit = 0, object_dark = 0;
	{
		// The frame G drops under the route: re-priced, not held.
		const FrameLight light = render_frame(scene.tree, renderer, target, view);
		world_lit += light.world > 0 ? 1 : 0;
		object_dark += light.object <= 0 ? 1 : 0;
		MESSAGE("N-c4-4 (whole): first frame reason ", state.hlod_reason, ", brake ", state.hlod_emergency_brake_reason, " (", state.hlod_emergency_brake_action,
				"), world lit ", light.world, ", streaming ", state.hlod_streaming);
		CHECK_MESSAGE(state.hlod_frame_over_budget_repriced_frames == repriced + 1, "re-priced +", state.hlod_frame_over_budget_repriced_frames - repriced);
		CHECK_MESSAGE(state.hlod_frame_over_budget_held_frames == held, "the route's own excess was held");
	}
	int held_frames_dark = 0;
	const auto braked = TestGaussianSplatting::gs_pump_until([&]() {
		const uint64_t held_now = state.hlod_frame_over_budget_held_frames;
		const FrameLight light = render_frame(scene.tree, renderer, target, view);
		world_lit += light.world > 0 ? 1 : 0;
		object_dark += light.object <= 0 ? 1 : 0;
		// A frame counted as held draws what it holds; one whose bundle the re-pricing released draws nothing.
		held_frames_dark += (state.hlod_frame_over_budget_held_frames > held_now && light.world <= 0 && light.object <= 0) ? 1 : 0;
		return ++frames >= 64;
	}, TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, 63);
	CHECK_MESSAGE(braked.ready(), braked.describe());
	CHECK_MESSAGE(state.hlod_frame_over_budget_frames >= over + 1, "over-budget frames +", state.hlod_frame_over_budget_frames - over);
	MESSAGE("N-c4-4 (whole): held frames that drew nothing: ", held_frames_dark, " (action ", state.hlod_emergency_brake_action, ")");
	MESSAGE("N-c4-4 (whole): world lit in ", world_lit, " of ", frames, " frames; held +", state.hlod_frame_over_budget_held_frames - held,
			", last reason ", state.hlod_reason, ", brake ", state.hlod_emergency_brake_reason);
	// The whole tree is its own minimal set (one node): G one byte under it leaves no room for it, so the world stays dark and
	// the objects draw (the streamed case with a root that fits is the test above).
	CHECK_MESSAGE(world_lit == 0, "the world drew in ", world_lit, " of ", frames, " frames from a tree that does not fit G");
	// Held only while the released whole bundle retires (the device frees it within its frame delay), never for good.
	CHECK_MESSAGE(state.hlod_frame_over_budget_held_frames - held <= uint64_t(frame_delay) + 2u, "a route over G was held in ",
			(state.hlod_frame_over_budget_held_frames - held), " frames (frame delay ", frame_delay, ")");
	// Owner decision 16 (Option B): the objects-only bundle (within the margin, 5 % of G) goes beside the retiring whole bundle,
	// priced against G minus the live bytes, so the objects draw in every frame (decision 8), the held ones included. The peak
	// exceeds the bytes before (G + 1) by at most that bundle and G by at most the margin.
	const uint64_t objects_only_bytes = state.hlod_objects_only_margin_bytes_max;
	const uint64_t margin = uint64_t(g) / 20u;
	MESSAGE("N-c4-4 (whole): objects dark in ", object_dark, " of ", frames, " frames, frame delay ", frame_delay, ", peak ",
			state.hlod_route_ledger.peak_bytes(), ", total before ", total_before, ", G ", g, ", objects-only beside retiring +",
			state.hlod_objects_only_margin_builds - margin_builds, " (", objects_only_bytes, " B, margin ", margin, ")");
	CHECK_MESSAGE(state.hlod_objects_only_margin_builds > margin_builds, "forcing premise: no objects-only bundle went beside the retiring bytes");
	CHECK_MESSAGE(object_dark == 0, "the objects did not draw in ", object_dark, " of ", frames, " frames (action ",
			state.hlod_emergency_brake_action, ", frame delay ", frame_delay, ")");
	CHECK_MESSAGE(held_frames_dark == 0, "a held frame drew nothing in ", held_frames_dark, " frames");
	CHECK_MESSAGE(objects_only_bytes <= margin, "objects-only bundle of ", objects_only_bytes, " B beside the retiring bytes, over the margin ", margin);
	CHECK_MESSAGE(state.hlod_route_ledger.peak_bytes() <= total_before + objects_only_bytes, "the re-pricing allocated more than the objects-only bundle beside the retiring whole bundle: peak ",
			state.hlod_route_ledger.peak_bytes(), " over the ", total_before, " bytes before + ", objects_only_bytes);
	CHECK_MESSAGE(state.hlod_route_ledger.peak_bytes() <= uint64_t(g) + margin, "peak ", state.hlod_route_ledger.peak_bytes(), " over G ", g, " + margin ", margin);
	CHECK_MESSAGE(state.hlod_route_ledger.total() <= uint64_t(g), "route bytes ", state.hlod_route_ledger.total(), " over G ", g);
	const uint64_t tries = state.hlod_brake_retry_attempts - attempts + 1u; // The first brake is an attempt too.
	MESSAGE("N-c4-5: ", tries, " candidate attempts and ", state.hlod_brake_retry_skipped_frames - skipped, " backed-off frames in ", frames, " frames");
	CHECK_MESSAGE(tries <= 7u, tries, " candidate attempts in ", frames, " frames (backoff 1, 2, 4 ... 64 allows 7)");
	CHECK_MESSAGE(state.hlod_brake_retry_skipped_frames - skipped >= uint64_t(frames) / 2u, "backed-off frames ",
			state.hlod_brake_retry_skipped_frames - skipped);
	// G back: the latch is released (G changed) and the world draws again.
	renderer->test_set_hlod_route_limit_override(0);
	const auto back = TestGaussianSplatting::gs_pump_until([&]() {
		const FrameLight light = render_frame(scene.tree, renderer, target, view);
		return state.hlod_frame_active && light.world > 0;
	});
	CHECK_MESSAGE(back.ready(), "the world did not return with G (reason ", state.hlod_reason, ") ", back.describe());
}

// Review H1 (PR #1677 round 1, plan section 1 K2 and 2.4): a streamed view that grows past what G leaves next to the pool is
// re-priced for its grid growth. The route was within G; the bundle the re-pricing releases retires within the frame delay
// and the new pool is priced against G minus all the route's bytes and the growth, so the route's peak (live + retiring) stays
// within G over the re-pricing, the frame delay and the frames after it. The world comes back on the larger view.
// Mutation: a pool priced against G minus the LIVE bytes goes beside the retiring bundle: peak over G, red.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a streamed view re-priced for its grid growth keeps the route's peak within G") {
	GS_ROUTE_BUDGET_PREAMBLE();
	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_route_budget_growth_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
	struct RemovePackage {
		String path;
		~RemovePackage() { DirAccess::remove_absolute(path); }
	} remove_package{ path };
	Ref<GaussianSplatWorld> paged = paged_wall_world(path, 65536);
	if (paged.is_null()) { FAIL("the V4 package could not be written or loaded as a paged world"); return; }
	Scene scene(true);
	scene.add_world(paged);
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const auto &state = renderer->get_resource_state();
	if (!state.hlod_streaming) { FAIL("forcing premise: the paged world does not stream"); return; }
	struct ClearOverride {
		Ref<GaussianSplatRenderer> renderer;
		~ClearOverride() { renderer->test_set_hlod_route_limit_override(0); }
	} clear_override{ renderer };
	// G leaves half the larger view's texture growth next to the route (textures scale with the pixels).
	const Size2i larger_size(VIEW_SIZE.x * 3, VIEW_SIZE.y * 5 / 2);
	const uint64_t textures = state.hlod_route_ledger.live_bytes(RouteOwnedLedger::TARGET_TEXTURES);
	const uint64_t growth = textures * uint64_t(larger_size.x * larger_size.y - VIEW_SIZE.x * VIEW_SIZE.y) / uint64_t(VIEW_SIZE.x * VIEW_SIZE.y);
	const int64_t g = int64_t(state.hlod_route_ledger.total() + growth / 2u);
	const uint64_t repriced = state.hlod_view_growth_repriced_frames;
	const uint64_t pool_before = state.hlod_stream_atlas_records;
	renderer->test_set_hlod_route_limit_override(g);
	renderer->test_reset_hlod_route_peak();
	TestGaussianSplatting::GsTestPresentTarget larger(larger_size);
	REQUIRE_MESSAGE(larger.is_valid(), "present target: ", larger.get_failure());
	View larger_view(larger);
	int frames = 0, world_dark = 0, last_world_dark = -1;
	uint64_t over_frames = 0;
	String growth_trace;
	const uint64_t growth_absent_before = state.hlod_world_absent_frames;
	const auto grown = TestGaussianSplatting::gs_pump_until([&]() {
		scene.tree->process(0.0);
		if (!larger.clear_to_black()) { return true; }
		renderer->render_scene_instance(&larger_view.render);
		if (lit_pixels_in_rows(larger, 0, larger_size.y) <= 0 || state.hlod_world_draw_records == 0) {
			++world_dark;
			last_world_dark = frames;
		}
		over_frames += state.hlod_route_ledger.total() > uint64_t(g) ? 1u : 0u;
		if (frames < 8) {
			growth_trace += vformat("%d: w%d %s/%s ret %d grown %d; ", frames, int64_t(state.hlod_world_draw_records > 0), state.hlod_reason,
					state.hlod_emergency_brake_action, int64_t(state.hlod_route_ledger.retiring_bytes()),
					int64_t(state.hlod_view_growth_repriced_frames - repriced));
		}
		advance_device_frame();
		return ++frames >= 32;
	}, TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, 31);
	CHECK_MESSAGE(grown.ready(), grown.describe());
	MESSAGE("H1 growth: G ", g, " (growth ~", growth, "), re-priced +", state.hlod_view_growth_repriced_frames - repriced, ", pool ", pool_before, " -> ",
			state.hlod_stream_atlas_records, ", world dark in ", world_dark, " of ", frames, " (last ", last_world_dark, "), peak ",
			state.hlod_route_ledger.peak_bytes(), ", refines ", state.hlod_repriced_refines, ", reason ", state.hlod_reason);
	MESSAGE("H1 growth trace: ", growth_trace, "absent frames +", state.hlod_world_absent_frames - growth_absent_before);
	REQUIRE_MESSAGE(state.hlod_view_growth_repriced_frames > repriced, "forcing premise: the larger view was not re-priced for its grid growth");
	CHECK(state.hlod_route_ledger.peak_samples() > 0);
	CHECK_MESSAGE(state.hlod_route_ledger.peak_bytes() <= uint64_t(g), "route peak ", state.hlod_route_ledger.peak_bytes(), " over G ", g,
			" across the re-pricing and its retire window");
	CHECK_MESSAGE(over_frames == 0, "the route's bytes were over G after ", over_frames, " frames");
	// Coordinator bound (PR #1677 round 1, part 13): a view growing over G darkens the world for at most frame delay + 2 frames
	// (the re-pricing, the retire window, and the larger grid's warm-up frame), every one counted in hlod_world_absent_frames.
	// The streamed re-pricing without growth keeps frame delay + 1 (run_streamed_reprice).
	const uint32_t frame_delay = RenderingDevice::get_singleton()->get_frame_delay();
	CHECK_MESSAGE(world_dark <= int(frame_delay) + 2, "the world was dark in ", world_dark, " frames on the grown view (frame delay ", frame_delay, "): ", growth_trace);
	CHECK_MESSAGE(state.hlod_world_absent_frames - growth_absent_before == uint64_t(world_dark), "hlod_world_absent_frames +",
			state.hlod_world_absent_frames - growth_absent_before, " for ", world_dark, " dark frames");
	CHECK_MESSAGE(last_world_dark < frames - 8, "the world was still dark ", frames - 1 - last_world_dark, " frames before the end (reason ",
			state.hlod_reason, ")");
	CHECK_MESSAGE(state.hlod_frame_active, "the route is not active on the larger view (reason ", state.hlod_reason, ")");
}

// #1724, #1716: a streamed view that grows so far that its page pool must shrink, then shrinks again, three times. The pool was
// priced without the projection buffer the grid resize releases and the frame allocates anew, nor the larger compositor scratch:
// with two views per frame the route then held 81,116 bytes more than G. G is lowered in the growing frame (the case above).
// Mutation, red: the need of the requested view left out of the pool's price.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a growing streamed view stays within the route limit at every measurement, with one and with two views per frame") {
	GS_ROUTE_BUDGET_PREAMBLE();
	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_route_budget_growth_peak_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
	struct RemovePackage {
		String path;
		~RemovePackage() { DirAccess::remove_absolute(path); }
	} remove_package{ path };
	const Ref<GaussianSplatWorld> paged = paged_wall_world(path, 65536);
	if (paged.is_null()) { FAIL("the V4 package could not be written or loaded as a paged world"); return; }
	static constexpr int CYCLES = 3, STEPS = CYCLES * 2, STEP_FRAMES = 40;
	const Size2i larger_size(VIEW_SIZE.x * 3, VIEW_SIZE.y * 5 / 2);
	for (const int views : { 1, 2 }) {
		const String arm = vformat("%d views", views);
		Scene scene(true);
		scene.add_world(paged);
		const Ref<GaussianSplatRenderer> renderer = scene.renderer();
		if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
		const auto &state = renderer->get_resource_state();
		const auto frame = [&](TestGaussianSplatting::GsTestPresentTarget &p_target, View &p_view) {
			scene.tree->process(0.0);
			bool world = true;
			for (int i = 0; i < views; ++i) {
				if (!p_target.clear_to_black()) { return false; }
				renderer->render_scene_instance(&p_view.render);
				world = world && state.hlod_world_draw_records > 0 && lit_pixels_in_rows(p_target, p_target.get_size().y / 3, p_target.get_size().y) > 0;
			}
			advance_device_frame();
			return world;
		};
		View view(target);
		const auto active = TestGaussianSplatting::gs_pump_until([&]() { return frame(target, view); });
		if (!active.ready()) { FAIL(arm, ": the world never drew (reason ", state.hlod_reason, ") ", active.describe()); return; }
		if (!state.hlod_streaming) { FAIL(arm, ": forcing premise: the paged world does not stream"); return; }
		struct ClearOverride {
			Ref<GaussianSplatRenderer> renderer;
			~ClearOverride() { renderer->test_set_hlod_route_limit_override(0); }
		} clear_override{ renderer };
		// G leaves half the larger view's texture growth next to the route (the case above).
		const uint64_t textures = state.hlod_route_ledger.live_bytes(RouteOwnedLedger::TARGET_TEXTURES);
		const uint64_t growth = textures * uint64_t(larger_size.x * larger_size.y - VIEW_SIZE.x * VIEW_SIZE.y) / uint64_t(VIEW_SIZE.x * VIEW_SIZE.y);
		const uint64_t g = state.hlod_route_ledger.total() + growth / 2u;
		const uint64_t pool_before = state.hlod_stream_atlas_records;
		const uint64_t repriced = state.hlod_view_growth_repriced_frames;
		renderer->test_set_hlod_route_limit_override(int64_t(g));
		renderer->test_reset_hlod_route_peak();
		// p_frames frames of one size: the dark ones, and the last dark one.
		const auto run = [&](TestGaussianSplatting::GsTestPresentTarget &p_target, int p_frames, int &r_last) {
			View step_view(p_target);
			int dark = 0;
			r_last = -1;
			for (int i = 0; i < p_frames; ++i) {
				if (!frame(p_target, step_view)) {
					++dark;
					r_last = i;
				}
			}
			return dark;
		};
		String trace;
		for (int step = 0; step < STEPS; ++step) {
			TestGaussianSplatting::GsTestPresentTarget sized(step % 2 == 0 ? larger_size : VIEW_SIZE);
			if (!sized.is_valid()) { FAIL("present target: ", sized.get_failure()); return; }
			int last = -1;
			const int dark = run(sized, STEP_FRAMES, last);
			trace += vformat("%s dark %d (last %d); ", step % 2 == 0 ? "grow" : "shrink", dark, last);
			if (step == 0) {
				CHECK_MESSAGE(state.hlod_view_growth_repriced_frames > repriced, arm, ": forcing premise: the larger view was not re-priced for its growth");
				CHECK_MESSAGE(state.hlod_stream_atlas_records < pool_before, arm, ": the pool did not shrink (", pool_before, " -> ", state.hlod_stream_atlas_records, ")");
			}
			CHECK_MESSAGE(last < STEP_FRAMES - 8, arm, ", step ", step, ": the world did not return (dark ", dark, ", last ", last, ", reason ", state.hlod_reason, ")");
		}
		// A refinement of a re-priced pool builds beside it: without room for a larger one it left the world 3 pages instead of 39.
		CHECK_MESSAGE(state.hlod_stream_atlas_records >= pool_before / 4u, arm, ": the pool was left with ", state.hlod_stream_atlas_records, " of ", pool_before, " records");
		CHECK(state.hlod_route_ledger.peak_samples() > 0);
		CHECK_MESSAGE(state.hlod_route_ledger.peak_bytes() <= g, arm, ": route peak ", state.hlod_route_ledger.peak_bytes(), " over G ", g);
		MESSAGE("grown view, ", arm, ": ", trace, "pool ", pool_before, " -> ", state.hlod_stream_atlas_records, ", route peak ", int64_t(state.hlod_route_ledger.peak_bytes()) - int64_t(g), " against G");
	}
}

// #1716: a resize keeps the projection buffer, which still holds the old view's splats. None of it may reach the image: every
// frame the world draws after the resize, with a still camera, equals a fresh renderer's at that size, byte for byte, the first
// one included. Both directions. Mutations, red: the buffer released at a resize (another buffer); EMIT keeps the old screen y.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a resize keeps the projection buffer and shows nothing of the old view") {
	GS_ROUTE_BUDGET_PREAMBLE();
	const Size2i sizes[2] = { VIEW_SIZE, Size2i(VIEW_SIZE.x * 3, VIEW_SIZE.y * 5 / 2) };
	const Ref<GaussianSplatWorld> world = dense_wall_world(16384, 0.05f); // Splats of several pixels: no sub-pixel hysteresis.
	// One frame: its pixels, empty when the world did not draw.
	const auto draw = [&](Scene &p_scene, TestGaussianSplatting::GsTestPresentTarget &p_target) {
		View step_view(p_target);
		Vector<uint8_t> pixels;
		p_scene.tree->process(0.0);
		if (!p_target.clear_to_black()) { return pixels; }
		p_scene.renderer()->render_scene_instance(&step_view.render);
		if (p_scene.renderer()->get_resource_state().hlod_world_draw_records > 0 && lit_pixels_in_rows(p_target, 0, p_target.get_size().y) > 0) {
			pixels = p_target.read_pixels();
		}
		advance_device_frame();
		return pixels;
	};
	static constexpr int SETTLE_FRAMES = 12;
	// The last of SETTLE_FRAMES drawn frames in a row with the same pixels; empty when that never happens.
	const auto settle = [&](Scene &p_scene, TestGaussianSplatting::GsTestPresentTarget &p_target) {
		Vector<uint8_t> last;
		int same = 0;
		const auto settled = TestGaussianSplatting::gs_pump_until([&]() {
			const Vector<uint8_t> now = draw(p_scene, p_target);
			same = !now.is_empty() && now == last ? same + 1 : 0;
			last = now;
			return same >= SETTLE_FRAMES;
		});
		return settled.ready() ? last : Vector<uint8_t>();
	};
	for (const int to : { 1, 0 }) {
		const String arm = to == 1 ? "grown view" : "shrunk view";
		Vector<uint8_t> fresh;
		{
			TestGaussianSplatting::GsTestPresentTarget sized(sizes[to]);
			if (!sized.is_valid()) { FAIL("present target: ", sized.get_failure()); return; }
			Scene scene(false, true);
			scene.add_world(world);
			if (scene.renderer().is_null()) { FAIL(arm, ": no renderer for the fresh start"); return; }
			fresh = settle(scene, sized);
			if (fresh.is_empty()) { FAIL(arm, ": the fresh start never settled (reason ", scene.renderer()->get_resource_state().hlod_reason, ")"); return; }
		}
		TestGaussianSplatting::GsTestPresentTarget before(sizes[1 - to]), after(sizes[to]);
		if (!before.is_valid() || !after.is_valid()) { FAIL("present target: ", before.get_failure(), after.get_failure()); return; }
		Scene scene(false, true);
		scene.add_world(world);
		const Ref<GaussianSplatRenderer> renderer = scene.renderer();
		if (renderer.is_null()) { FAIL(arm, ": no renderer"); return; }
		if (settle(scene, before).is_empty()) { FAIL(arm, ": the view before the resize never settled (reason ", renderer->get_resource_state().hlod_reason, ")"); return; }
		const Ref<TileRenderer> tile = renderer->get_tile_renderer();
		if (tile.is_null()) { FAIL(arm, ": no tile renderer"); return; }
		const RID held = tile->_test_projection_buffer();
		const uint64_t held_bytes = tile->get_hlod_projection_live_bytes();
		if (!held.is_valid() || held_bytes == 0) { FAIL(arm, ": forcing premise: no projection buffer before the resize"); return; }
		int drawn = 0, first_drawn = -1, different = 0, first_different = -1;
		for (int i = 0; i < SETTLE_FRAMES * 2; ++i) {
			const Vector<uint8_t> now = draw(scene, after);
			if (now.is_empty()) { continue; }
			++drawn;
			first_drawn = first_drawn < 0 ? i : first_drawn;
			if (now != fresh) {
				++different;
				first_different = first_different < 0 ? i : first_different;
			}
		}
		MESSAGE(arm, ": ", drawn, " frames drawn, the first at ", first_drawn, ", ", different, " unlike the fresh start (first ", first_different, "), projection buffer ", held_bytes, " bytes");
		CHECK_MESSAGE(drawn >= SETTLE_FRAMES, arm, ": the world drew only ", drawn, " frames after the resize");
		// A grown view gets a grid of the new size, beside the kept buffer. A shrunk one stays in the grid it finds (#1844).
		CHECK_MESSAGE(tile->get_provisioned_viewport() == Vector2i(to == 1 ? sizes[to] : sizes[1 - to]), arm, ": forcing premise: the grid ", to == 1 ? "did not take the new size" : "was not kept");
		CHECK_MESSAGE(tile->_test_projection_buffer() == held, arm, ": the resize replaced the projection buffer");
		CHECK_MESSAGE(tile->get_hlod_projection_live_bytes() == held_bytes, arm, ": projection bytes ", held_bytes, " -> ", tile->get_hlod_projection_live_bytes());
		CHECK_MESSAGE(different == 0, arm, ": ", different, " frames differ from the fresh start, the first at ", first_different);
	}
}

// #1714: a directional cascade whose light view latches the shadow rows before the publication, as a casting world does.
static gs_light_view_cut::FrameCascades latching_sun() {
	gs_light_view_cut::FrameCascades sun;
	sun.viewport_id = 0x7711;
	gs_light_view_cut::Cascade cascade;
	cascade.light_id = 0x77;
	cascade.cascade_count = 1;
	cascade.projection.set_orthogonal(-4.0f, 4.0f, -4.0f, 4.0f, 0.1f, 20.0f);
	cascade.texel_world_size = 8.0 / 1024.0;
	sun.cascades.push_back(cascade);
	return sun;
}

// #1714 with two views: a small view A and, after it in every frame, a larger view B that opens later. B's grid needs room the
// pool holds: only B's publication re-prices the pool for it, refused over the rows A's light view or B's own latched. A's
// publication, unlatched because A's light view gave way, changed nothing and ended the request, so B's light view latched
// again: B drew nothing and A lost its light view in every frame, for good. Each view alone, and the pair without lights, is the
// measure in the same run. Mutations, red: the request ends with any unlatched publication; it outlives the frame that gave way.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a larger second view whose light latches after a smaller view's publication still gets its room") {
	GS_ROUTE_BUDGET_PREAMBLE();
	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_route_budget_two_lights_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
	struct RemovePackage {
		String path;
		~RemovePackage() { DirAccess::remove_absolute(path); }
	} remove_package{ path };
	const Ref<GaussianSplatWorld> paged = paged_wall_world(path, 65536);
	if (paged.is_null()) { FAIL("the V4 package could not be written or loaded as a paged world"); return; }
	static constexpr int FRAMES = 60, BUDGET_MB = 92;
	enum { A = 1, B = 2, LIGHTS = 4, B_CLOSES = 8 }; // B_CLOSES: B is gone after its first refused frame.
	struct Result {
		int drawn[2] = {}, last_dark[2] = { -1, -1 }, light[2] = {}, longest_shadowless[2] = {};
		uint64_t pool_before = 0, pool = 0, refusals = 0, gave_way = 0, repriced = 0, builds = 0, peak = 0;
		String reason;
	};
	// p_views in every frame, after A alone has settled under the budget.
	const auto run = [&](int p_views, Result &r) -> String {
		Scene scene(false, true);
		scene.add_world(paged);
		const Ref<GaussianSplatRenderer> renderer = scene.renderer();
		if (renderer.is_null()) { return "no renderer"; }
		const auto &state = renderer->get_resource_state();
		TestGaussianSplatting::GsTestPresentTarget targets[2] = { TestGaussianSplatting::GsTestPresentTarget(VIEW_SIZE), TestGaussianSplatting::GsTestPresentTarget(Size2i(640, 640)) };
		if (!targets[0].is_valid() || !targets[1].is_valid()) { return "present target: " + targets[0].get_failure() + targets[1].get_failure(); }
		View views[2] = { View(targets[0]), View(targets[1]) };
		bool world[2] = {}, light[2] = {};
		const auto frame = [&](int p_mask) {
			scene.tree->process(0.0);
			for (int v = 0; v < 2; ++v) {
				world[v] = light[v] = false;
				if (!(p_mask & (1 << v))) { continue; }
				if (p_mask & LIGHTS) {
					gs_light_view_cut::FrameCascades sun = latching_sun();
					sun.viewport_id += uint64_t(v);
					renderer->prepare_hlod_light_views(sun);
					light[v] = state.hlod_light_view_stats.ready == 1;
				}
				if (!targets[v].clear_to_black()) { continue; }
				renderer->render_scene_instance(&views[v].render);
				world[v] = state.hlod_world_draw_records > 0 && lit_pixels_in_rows(targets[v], targets[v].get_size().y / 3, targets[v].get_size().y) > 0;
			}
			advance_device_frame();
		};
		const int lights = p_views & LIGHTS;
		const auto settle = [&]() {
			int settled = 0;
			return TestGaussianSplatting::gs_pump_until([&]() {
				frame(A | lights);
				settled = world[0] && (!lights || light[0]) && state.hlod_route_ledger.retiring_bytes() == 0 ? settled + 1 : 0;
				return settled >= 8;
			}).ready();
		};
		if (!settle()) { return vformat("view A never settled (reason %s)", state.hlod_reason); }
		// The budget of a running game is lowered: the pool then takes what A leaves of it.
		ScopedSetting budget(BUDGET_KEY, BUDGET_MB);
		if (!settle()) { return vformat("view A never settled under the budget (reason %s)", state.hlod_reason); }
		if (!state.hlod_streaming) { return "forcing premise: the paged world does not stream"; }
		renderer->test_reset_hlod_route_peak();
		r.pool_before = state.hlod_stream_atlas_records;
		const uint64_t refusals = state.hlod_shadow_rows_contract_refusals, gave_way = state.hlod_shadow_rows_gave_way_frames,
				repriced = state.hlod_view_growth_repriced_frames, builds = state.hlod_bundle_builds;
		int shadowless[2] = {};
		for (int i = 0; i < FRAMES; ++i) {
			frame((p_views & B_CLOSES) && state.hlod_shadow_rows_contract_refusals > refusals ? A | lights : p_views);
			for (int v = 0; v < 2; ++v) {
				r.drawn[v] += world[v] ? 1 : 0;
				r.last_dark[v] = world[v] ? r.last_dark[v] : i;
				r.light[v] += light[v] ? 1 : 0;
				shadowless[v] = light[v] ? 0 : shadowless[v] + 1;
				r.longest_shadowless[v] = MAX(r.longest_shadowless[v], shadowless[v]);
			}
		}
		r.pool = state.hlod_stream_atlas_records;
		r.refusals = state.hlod_shadow_rows_contract_refusals - refusals;
		r.gave_way = state.hlod_shadow_rows_gave_way_frames - gave_way;
		r.repriced = state.hlod_view_growth_repriced_frames - repriced;
		r.builds = state.hlod_bundle_builds - builds;
		r.peak = state.hlod_route_ledger.peak_bytes();
		r.reason = state.hlod_reason;
		return String();
	};
	Result alone_b, unlit, lit, closed;
	const struct {
		String name;
		int views;
		Result &result;
	} arms[] = { { "B alone with light", B | LIGHTS, alone_b }, { "A and B without light", A | B, unlit }, { "A and B with light", A | B | LIGHTS, lit }, { "B closes, with light", A | B | LIGHTS | B_CLOSES, closed } };
	for (const auto &arm : arms) {
		Result &r = arm.result;
		const String failure = run(arm.views, r);
		if (!failure.is_empty()) { FAIL(arm.name, ": ", failure); return; }
		MESSAGE(arm.name, ", ", FRAMES, " frames: A drawn ", r.drawn[0], " (last dark ", r.last_dark[0], "), B drawn ", r.drawn[1], " (last dark ", r.last_dark[1],
				"), light views A ", r.light[0], " B ", r.light[1], ", longest without A ", r.longest_shadowless[0], " B ", r.longest_shadowless[1], ", pool ", r.pool_before, " -> ", r.pool,
				", refusals ", r.refusals, ", gave way ", r.gave_way, ", re-priced ", r.repriced, ", builds ", r.builds, ", reason ", r.reason);
		CHECK_MESSAGE(r.peak <= uint64_t(BUDGET_MB) << 20, arm.name, ": route peak ", r.peak, " over G");
	}
	// B fits beside the pool it needs, alone and next to A: the two sizes only take turns while the replaced grids retire (#1713).
	REQUIRE_MESSAGE(alone_b.last_dark[1] < FRAMES - 8, "forcing premise: B alone did not return");
	REQUIRE_MESSAGE(unlit.drawn[1] > 0, "forcing premise: without light views B never drew next to A");
	REQUIRE_MESSAGE(unlit.repriced > 0, "forcing premise: B was not re-priced for its growth");
	REQUIRE_MESSAGE(lit.refusals > 0, "forcing premise: no publication was refused over latched rows");
	CHECK_MESSAGE(lit.repriced <= unlit.repriced + 1, "the pool was re-priced ", lit.repriced, " times for one growth, ", unlit.repriced, " without light views");
	CHECK_MESSAGE(lit.drawn[1] + 2 >= unlit.drawn[1], "B drew ", lit.drawn[1], " frames, ", unlit.drawn[1], " without light views");
	CHECK_MESSAGE(lit.drawn[0] + 2 >= unlit.drawn[0], "A drew ", lit.drawn[0], " frames, ", unlit.drawn[0], " without light views");
	CHECK_MESSAGE(lit.gave_way <= lit.refusals, lit.gave_way, " frames gave way for ", lit.refusals, " refusals");
	// The view that asked is gone: its request ends with the one frame that gave way for it.
	REQUIRE_MESSAGE(closed.refusals == 1, "forcing premise: B was refused ", closed.refusals, " times before it closed");
	CHECK_MESSAGE((closed.gave_way == 1 && closed.longest_shadowless[0] <= 2), "after B closed ", closed.gave_way, " frames gave way, A had no light view for ", closed.longest_shadowless[0], " frames in a row");
	CHECK_MESSAGE(closed.light[0] >= FRAMES - 4, "after B closed A had its light view in ", closed.light[0], " of ", FRAMES, " frames");
}

// #1738: a small view A that draws, and a second view B in the same frames whose grid has no room even next to the bare root.
// B's growth re-priced the pool: it was released, no smaller one fits beside B, and from then on A's own pool was priced for B
// too, so A was dark for good and B gained nothing. B alone is refused, by name; the pool A draws from stays. With A drawn first
// the pool is never touched. With B first, its first frame has no second size yet and gives the pool up once: A is back as soon as
// the freed bytes are gone.
// The price of the root's pool follows the objects also when they come and go in place, without a rebuild of the pool: a stale
// one would keep a view refused that fits once an object is gone.
// Mutations, red: the growth re-priced again; the pool of A priced for B again; no view ever fits (the case above this one); the
// price not noted by the refresh in place.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a second view the root does not fit beside is refused alone, and the view that draws keeps its pool") {
	GS_ROUTE_BUDGET_PREAMBLE();
	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_route_budget_hopeless_view_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
	struct RemovePackage {
		String path;
		~RemovePackage() { DirAccess::remove_absolute(path); }
	} remove_package{ path };
	const Ref<GaussianSplatWorld> paged = paged_wall_world(path, 65536);
	if (paged.is_null()) { FAIL("the V4 package could not be written or loaded as a paged world"); return; }
	static constexpr int FRAMES = 60, BUDGET_MB = 92;
	const struct {
		String name;
		bool lights, b_first;
	} arms[] = { { "A first, without light", false, false }, { "A first, with light", true, false }, { "B first, without light", false, true }, { "B first, with light", true, true } };
	for (const auto &arm : arms) {
		Scene scene(false, true);
		scene.add_world(paged);
		const Ref<GaussianSplatRenderer> renderer = scene.renderer();
		if (renderer.is_null()) { FAIL(arm.name, ": no renderer"); return; }
		const auto &state = renderer->get_resource_state();
		TestGaussianSplatting::GsTestPresentTarget targets[2] = { TestGaussianSplatting::GsTestPresentTarget(VIEW_SIZE), TestGaussianSplatting::GsTestPresentTarget(Size2i(1280, 1280)) };
		if (!targets[0].is_valid() || !targets[1].is_valid()) { FAIL(arm.name, ": present target: ", targets[0].get_failure(), targets[1].get_failure()); return; }
		View views[2] = { View(targets[0]), View(targets[1]) };
		bool world[2] = {};
		String reason[2];
		const auto draw = [&](int v) {
			world[v] = false;
			if (arm.lights) {
				gs_light_view_cut::FrameCascades sun = latching_sun();
				sun.viewport_id += uint64_t(v);
				renderer->prepare_hlod_light_views(sun);
			}
			if (!targets[v].clear_to_black()) { return; }
			renderer->render_scene_instance(&views[v].render);
			reason[v] = state.hlod_reason;
			world[v] = state.hlod_world_draw_records > 0 && lit_pixels_in_rows(targets[v], targets[v].get_size().y / 3, targets[v].get_size().y) > 0;
		};
		const auto settle = [&]() {
			int settled = 0;
			return TestGaussianSplatting::gs_pump_until([&]() {
				scene.tree->process(0.0);
				draw(0);
				advance_device_frame();
				settled = world[0] && state.hlod_route_ledger.retiring_bytes() == 0 ? settled + 1 : 0;
				return settled >= 8;
			}).ready();
		};
		if (!settle()) { FAIL(arm.name, ": view A never settled (reason ", state.hlod_reason, ")"); return; }
		ScopedSetting budget(BUDGET_KEY, BUDGET_MB); // The budget of a running game is lowered.
		if (!settle()) { FAIL(arm.name, ": view A never settled under the budget (reason ", state.hlod_reason, ")"); return; }
		if (!state.hlod_streaming) { FAIL(arm.name, ": forcing premise: the paged world does not stream"); return; }
		renderer->test_reset_hlod_route_peak();
		const uint64_t pool = state.hlod_stream_atlas_records, builds = state.hlod_bundle_builds, repriced = state.hlod_view_growth_repriced_frames,
				refused = state.hlod_view_growth_refused_frames;
		int drawn_a = 0, drawn_b = 0, last_dark_a = -1, unnamed = 0;
		for (int i = 0; i < FRAMES; ++i) {
			scene.tree->process(0.0);
			draw(arm.b_first ? 1 : 0);
			draw(arm.b_first ? 0 : 1);
			advance_device_frame();
			drawn_a += world[0] ? 1 : 0;
			last_dark_a = world[0] ? last_dark_a : i;
			drawn_b += world[1] ? 1 : 0;
			unnamed += world[1] || reason[1] == String("hlod_view_size_memory_limit") ? 0 : 1;
		}
		const uint64_t peak = state.hlod_route_ledger.peak_bytes();
		MESSAGE(arm.name, ", ", FRAMES, " frames: A drawn ", drawn_a, " (last dark ", last_dark_a, "), B drawn ", drawn_b, ", pool ", pool, " -> ", state.hlod_stream_atlas_records, ", builds ", state.hlod_bundle_builds - builds,
				", growths re-priced ", state.hlod_view_growth_repriced_frames - repriced, " refused ", state.hlod_view_growth_refused_frames - refused, ", B refused under another name ", unnamed, " (", reason[1], "), peak ", peak);
		CHECK_MESSAGE(peak <= uint64_t(BUDGET_MB) << 20, arm.name, ": route peak ", peak, " over G");
		CHECK_MESSAGE(drawn_b == 0, arm.name, ": forcing premise: B fits, it drew ", drawn_b, " frames");
		CHECK_MESSAGE(state.hlod_view_growth_refused_frames > refused, arm.name, ": forcing premise: no growth of B was refused");
		if (!arm.b_first) {
			CHECK_MESSAGE(drawn_a == FRAMES, arm.name, ": A drew only ", drawn_a, " of ", FRAMES, " frames");
			CHECK_MESSAGE(state.hlod_bundle_builds == builds, arm.name, ": the pool was rebuilt ", state.hlod_bundle_builds - builds, " times");
			CHECK_MESSAGE(state.hlod_stream_atlas_records == pool, arm.name, ": the pool changed from ", pool, " to ", state.hlod_stream_atlas_records, " records");
			CHECK_MESSAGE(unnamed == 0, arm.name, ": B was refused under another name in ", unnamed, " frames");
		} else {
			CHECK_MESSAGE(last_dark_a < FRAMES / 2, arm.name, ": A was still dark in frame ", last_dark_a);
			CHECK_MESSAGE(state.hlod_view_growth_repriced_frames - repriced <= 1u, arm.name, ": the pool was given up ", state.hlod_view_growth_repriced_frames - repriced, " times");
		}
	}
	// Objects in place.
	Scene scene(false, true);
	scene.add_world(paged);
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("objects in place: no renderer"); return; }
	const auto &state = renderer->get_resource_state();
	View view(target);
	ScopedSetting budget(BUDGET_KEY, BUDGET_MB);
	const auto settle = [&](bool p_object) {
		int settled = 0;
		return TestGaussianSplatting::gs_pump_until([&]() {
			scene.tree->process(0.0);
			if (target.clear_to_black()) { renderer->render_scene_instance(&view.render); }
			advance_device_frame();
			const bool now = state.hlod_streaming && state.hlod_world_draw_records > 0 && (state.hlod_instance_region.drawn_records() > 0) == p_object && // Its splats may stay packed (#2048), its price not.
					state.hlod_route_ledger.retiring_bytes() == 0;
			settled = now ? settled + 1 : 0;
			return settled >= 8;
		}).ready();
	};
	if (!settle(false)) { FAIL("objects in place: the world never settled (reason ", state.hlod_reason, ")"); return; }
	const HlodNodeStreamer *streamer = state.hlod_streamer.ptr();
	const uint64_t before = state.hlod_root_pool_bytes;
	scene.add_object();
	if (!settle(true)) { FAIL("objects in place: the object never arrived (reason ", state.hlod_reason, ")"); return; }
	const uint64_t with_object = state.hlod_root_pool_bytes;
	const uint64_t object_bytes = state.hlod_instance_region.records * (state.hlod_relative.quantized ? sizeof(PackedGaussianQuantized) : sizeof(PackedGaussian));
	scene.parent->remove_child(scene.object);
	memdelete(scene.object);
	scene.object = nullptr;
	if (!settle(false)) { FAIL("objects in place: the object never left (reason ", state.hlod_reason, ")"); return; }
	MESSAGE("objects in place: the root's pool ", before, " -> ", with_object, " -> ", state.hlod_root_pool_bytes, " bytes, the object ", object_bytes);
	REQUIRE_MESSAGE((before > 0 && object_bytes > 0), "forcing premise: no root price or no object bytes");
	REQUIRE_MESSAGE(state.hlod_streamer.ptr() == streamer, "forcing premise: the pool was rebuilt, the object did not come and go in place");
	CHECK_MESSAGE(with_object >= before + object_bytes, "the root's pool was not priced with the object");
	CHECK_MESSAGE(state.hlod_root_pool_bytes + object_bytes <= with_object, "the root's pool is still priced with the object that left");
}

// #2012: a small view A and a large view B, and room for the coarsest cut beside A only. The case above lets A settle first. Here both ask for
// a new world from the first frame, or A joins while B is dark. B is refused alone and by name, whichever asks first and with or without an
// object: the world must not be refused for the size of B while A asks for it as well.
// Mutations, red: the world refused for the largest view of two; a refused world admitted again for the largest view only.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a new world that fits one of two views draws there from the start, and the other view is refused alone") {
	GS_ROUTE_BUDGET_PREAMBLE();
	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_route_budget_two_new_views_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
	struct RemovePackage {
		String path;
		~RemovePackage() { DirAccess::remove_absolute(path); }
	} remove_package{ path };
	const Ref<GaussianSplatWorld> paged = paged_wall_world(path, 65536);
	if (paged.is_null()) { FAIL("the V4 package could not be written or loaded as a paged world"); return; }
	static constexpr int FRAMES = 40, ALONE = 120, BUDGET_MB = 96;
	enum { A = 1, B = 2 };
	const struct {
		String name;
		int alone; // The views of the frames before `together`.
		bool together, b_first;
	} arms[] = { { "A alone", A, false, false }, { "B alone", B, false, false }, { "A before B", 0, true, false }, { "B before A", 0, true, true }, { "A joins B", B, true, true } };
	ScopedSetting budget(BUDGET_KEY, BUDGET_MB);
	for (int object = 0; object < 2; ++object) {
		for (const auto &arm : arms) {
			const String name = arm.name + (object ? ", with an object" : ", without an object");
			Scene scene(object != 0, true);
			scene.add_world(paged);
			const Ref<GaussianSplatRenderer> renderer = scene.renderer();
			if (renderer.is_null()) { FAIL(name, ": no renderer"); return; }
			const auto &state = renderer->get_resource_state();
			TestGaussianSplatting::GsTestPresentTarget targets[2] = { TestGaussianSplatting::GsTestPresentTarget(VIEW_SIZE), TestGaussianSplatting::GsTestPresentTarget(Size2i(1280, 1280)) };
			if (!targets[0].is_valid() || !targets[1].is_valid()) { FAIL(name, ": present target: ", targets[0].get_failure(), targets[1].get_failure()); return; }
			View views[2] = { View(targets[0]), View(targets[1]) };
			bool world[2] = {};
			String reason[2];
			const auto frame = [&](int p_views) {
				scene.tree->process(0.0);
				for (int i = 0; i < 2; ++i) {
					const int v = arm.b_first ? 1 - i : i;
					world[v] = false;
					if (!(p_views & (v == 0 ? A : B)) || !targets[v].clear_to_black()) { continue; }
					renderer->render_scene_instance(&views[v].render);
					reason[v] = state.hlod_reason;
					world[v] = state.hlod_world_draw_records > 0 && lit_pixels_in_rows(targets[v], targets[v].get_size().y / 3, targets[v].get_size().y) > 0;
				}
				advance_device_frame();
			};
			int drawn_b = 0;
			if (arm.alone == B) {
				for (int i = 0; i < ALONE; ++i) {
					frame(B);
					drawn_b += world[1] ? 1 : 0;
				}
				REQUIRE_MESSAGE(drawn_b == 0, name, ": forcing premise: the world fits beside B, it drew ", drawn_b, " frames");
				CHECK_MESSAGE((!reason[1].is_empty() && reason[1] != String("active")), name, ": B is dark without a reason");
				if (!arm.together) { continue; }
			}
			const int views_asked = arm.together ? A | B : A;
			int settled = 0;
			const auto returned = TestGaussianSplatting::gs_pump_until([&]() {
				frame(views_asked);
				drawn_b += world[1] ? 1 : 0;
				settled = world[0] ? settled + 1 : 0;
				return settled >= 8;
			});
			const bool draws = returned.ready();
			MESSAGE(name, ": A draws ", draws, " after ", returned.frames, " frames (", reason[0], "), B drew ", drawn_b, " (", reason[1], "), world ",
					String(gs_hlod_budget::world_admission_name(state.hlod_world_admission)), " ", state.hlod_world_admission_reason);
			if (!arm.together) {
				REQUIRE_MESSAGE(draws, name, ": forcing premise: the world does not fit beside A (", state.hlod_reason, ")");
				continue;
			}
			CHECK_MESSAGE(draws, name, ": A stays dark (", reason[0], ")");
			if (!draws) { continue; }
			int dark_a = 0, unnamed = 0;
			for (int i = 0; i < FRAMES; ++i) {
				frame(views_asked);
				dark_a += world[0] ? 0 : 1;
				drawn_b += world[1] ? 1 : 0;
				unnamed += reason[1] == String("hlod_view_size_memory_limit") ? 0 : 1;
			}
			CHECK_MESSAGE(dark_a == 0, name, ": A was dark in ", dark_a, " of ", FRAMES, " frames");
			CHECK_MESSAGE(drawn_b == 0, name, ": forcing premise: B fits beside A, it drew ", drawn_b, " frames");
			CHECK_MESSAGE(unnamed == 0, name, ": B was refused under another name in ", unnamed, " frames (", reason[1], ")");
			CHECK_MESSAGE(state.hlod_world_admission == gs_hlod_budget::WorldAdmission::STREAM, name, ": the world was refused for both");
			CHECK_MESSAGE(state.hlod_route_ledger.peak_bytes() <= uint64_t(BUDGET_MB) << 20, name, ": route peak ", state.hlod_route_ledger.peak_bytes(), " over G");
		}
	}
}

// #1716: the one refinement of a re-priced pool meets a resize. The grid the larger view needs came into the refinement's
// decision in the middle of the frame, or only in the price behind it: the frame released the pool it was about to draw, and
// the refinement was spent on a pool no larger than the one it replaced. The pool is never given up for it: no dark frame, no
// smaller pool, and a refinement whose price gives no larger pool builds nothing, waits and is tried again, not in every
// frame. With a light view too, which must leave its rows unlatched for the rebuild.
// Mutations, red: the refinement part of the contract again; the price not compared; the wait removed; the reserve of a
// postponed attempt kept; no unlatched rows asked for; no refinement.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a refinement that comes due with a resize keeps the drawing pool until a larger one is built") {
	GS_ROUTE_BUDGET_PREAMBLE();
	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_route_budget_refine_resize_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
	struct RemovePackage {
		String path;
		~RemovePackage() { DirAccess::remove_absolute(path); }
	} remove_package{ path };
	const Ref<GaussianSplatWorld> paged = paged_wall_world(path, 65536);
	if (paged.is_null()) { FAIL("the V4 package could not be written or loaded as a paged world"); return; }
	RenderingDevice *device = RenderingDevice::get_singleton();
	static constexpr int FRAMES = 40, WIDE = 384;
	const struct {
		String name;
		int growth;
		bool light;
		int drag; // Frames in which the view changes between wide and high, so that a replaced grid retires all the time: neither fits into the other.
	} arms[] = { { "no resize", 0, false, 0 }, { "resize", 64, false, 0 }, { "resize with light", 64, true, 0 }, { "drag", 64, false, 24 } };
	for (const auto &arm : arms) {
		Scene scene(false);
		scene.add_world(paged);
		const Ref<GaussianSplatRenderer> renderer = scene.renderer();
		if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
		const auto &state = renderer->get_resource_state();
		TestGaussianSplatting::GsTestPresentTarget before(Size2i(WIDE, WIDE)), after(Size2i(WIDE + arm.growth, WIDE + arm.growth));
		if (!before.is_valid() || !after.is_valid()) { FAIL("present target: ", before.get_failure(), after.get_failure()); return; }
		View view_before(before), view_after(after);
		const gs_light_view_cut::FrameCascades sun = latching_sun();
		bool light = false;
		const auto frame = [&](bool p_after) {
			if (arm.light) {
				renderer->prepare_hlod_light_views(sun);
				light = state.hlod_light_view_stats.ready == 1;
			}
			render_frame(scene.tree, renderer, p_after ? after : before, p_after ? view_after : view_before);
			return state.hlod_world_draw_records > 0;
		};
		int settled = 0;
		const auto active = TestGaussianSplatting::gs_pump_until([&]() {
			settled = frame(false) && (!arm.light || light) && state.hlod_route_ledger.retiring_bytes() == 0 ? settled + 1 : 0;
			return settled >= 8;
		});
		if (!active.ready()) { FAIL(arm.name, ": the world never settled (reason ", state.hlod_reason, ") ", active.describe()); return; }
		struct ClearOverride {
			Ref<GaussianSplatRenderer> renderer;
			~ClearOverride() { renderer->test_set_hlod_route_limit_override(0); }
		} clear_override{ renderer };
		// Four pages below what the route holds: its pool is priced anew while the old one's bytes still retire, so it is small.
		const uint64_t g = state.hlod_route_ledger.total() - 4u * 1024u * 196u;
		const uint64_t refines = state.hlod_repriced_refines, postponed = state.hlod_repriced_refines_postponed;
		renderer->test_set_hlod_route_limit_override(int64_t(g));
		// The frame whose publication finds the refinement's wait over.
		const auto due = [&]() {
			return state.hlod_stream_atlas_records > 0 && state.hlod_repriced_refine_frame.is_set() &&
					RouteOwnedLedger::retire_expired(state.hlod_repriced_refine_frame, gs_hlod_route_clock::DeviceFrame(device->get_captured_timestamps_frame() + 1u), device->get_frame_delay() + 1u);
		};
		const auto reached = TestGaussianSplatting::gs_pump_until([&]() {
			if (due()) { return true; }
			frame(false);
			return false;
		});
		if (!reached.ready()) { FAIL(arm.name, ": forcing premise: the re-priced pool never came due for its refinement (reason ", state.hlod_reason, ") ", reached.describe()); return; }
		const uint64_t small_pool = state.hlod_stream_atlas_records, repriced = state.hlod_view_growth_repriced_frames, gave_way_before = state.hlod_shadow_rows_gave_way_frames;
		CHECK_MESSAGE(state.hlod_repriced_refines == refines, arm.name, ": forcing premise: the pool was refined before the resize");
		// #1752: the old pool owns both draw outputs until the new atlas is ready.
		// Record the actual resources, since both the old and new implementations can refine once.
		const auto &bundle = state.hlod_relative;
		const auto owners = [&](RID p_buffer) {
			uint32_t count = 0;
			for (uint32_t j = 0; j < bundle.owned_count; ++j) {
				count += bundle.owned[j] == p_buffer;
			}
			return count;
		};
		const RID refs = bundle.buffers.splat_ref_buffer;
		const RID entries = bundle.buffers.hlod_draw_entry_buffer;
		const RID atlas = bundle.buffers.atlas_gaussian_buffer;
		const uint64_t before_bytes = bundle.bytes;
		const uint64_t before_freed = state.hlod_route_ledger.freed_bytes(RouteOwnedLedger::BUNDLE);
		REQUIRE(refs != entries);
		for (RID rid : { refs, entries, atlas }) {
			REQUIRE(device->buffer_is_valid(rid));
			REQUIRE(owners(rid) == 1u);
		}
		renderer->test_reset_hlod_route_peak();
		uint64_t smallest = small_pool;
		int dark = 0, shadowless = 0, shadowless_run = 0, longest_shadowless = 0;
		int last_dark = -1;
		String trace, dark_reasons;
		uint64_t last_pool = small_pool;
		const Ref<TileRenderer> tile = renderer->get_tile_renderer();
		int replaced = 0, drawn_anew = 0;
		for (int i = 0; i < FRAMES; ++i) {
			const RID grid = tile->get_output_texture();
			const Size2i size = i >= arm.drag ? Size2i(WIDE + arm.growth, WIDE + arm.growth) : i % 2 == 0 ? Size2i(WIDE + arm.growth, WIDE) : Size2i(WIDE, WIDE + arm.growth);
			if (after.get_size() != size && !after.resize(size)) { FAIL(arm.name, ": ", after.get_failure()); return; }
			const bool drawn = frame(true);
			// One frame gets its grid, the next finds no room beside the retiring ones (dark, allowed below while the view drags), and the
			// one after that has the size of the first again. A drawn frame has a grid of its own size: none draws into the other's.
			replaced += i < arm.drag && (!drawn || tile->get_provisioned_viewport() == Vector2i(size)) ? 1 : 0;
			drawn_anew += i < arm.drag && drawn && tile->get_output_texture() != grid ? 1 : 0;
			if (!drawn) {
				++dark;
				last_dark = i;
				if (!dark_reasons.contains(state.hlod_reason)) { dark_reasons += " " + state.hlod_reason; }
			}
			shadowless_run = !arm.light || light ? 0 : shadowless_run + 1;
			shadowless += shadowless_run > 0 ? 1 : 0;
			longest_shadowless = MAX(longest_shadowless, shadowless_run);
			const uint64_t pool = state.hlod_stream_atlas_records;
			smallest = MIN(smallest, pool);
			if (pool != last_pool) { trace += vformat("%d: %d; ", i, int64_t(pool)); }
			last_pool = pool;
		}
		const uint64_t waits = state.hlod_repriced_refines_postponed - postponed, gave_way = state.hlod_shadow_rows_gave_way_frames - gave_way_before;
		MESSAGE(arm.name, ": pool ", small_pool, " -> ", last_pool, " (smallest ", smallest, "; ", trace, "), refines +", state.hlod_repriced_refines - refines, ", postponed ", waits, ", gave way ", gave_way, ", dark ", dark, " (last ", last_dark, dark_reasons, ")",
				", without light view ", shadowless, " (longest ", longest_shadowless, "), route peak ", int64_t(state.hlod_route_ledger.peak_bytes()) - int64_t(g), " against G, reason ", state.hlod_reason);
		CHECK_MESSAGE(drawn_anew * 3 >= arm.drag, arm.name, ": forcing premise: only ", drawn_anew, " of ", arm.drag, " frames drew into a new grid");
		CHECK_MESSAGE(replaced == arm.drag, arm.name, ": forcing premise: a frame was drawn into a grid of another size: ", arm.drag - replaced, " of ", arm.drag, " frames");
		CHECK_MESSAGE(state.hlod_view_growth_repriced_frames == repriced, arm.name, ": forcing premise: the larger view did not fit beside the small pool");
		// While the view drags, the larger grid may find no room beside the retiring ones: dark then, refinement or not.
		CHECK_MESSAGE((dark == 0 || (last_dark < arm.drag && dark_reasons == " hlod_view_size_memory_limit")), arm.name, ": the world was dark in ", dark, " frames, last in ", last_dark, ":", dark_reasons);
		CHECK_MESSAGE(smallest == small_pool, arm.name, ": the pool fell from ", small_pool, " to ", smallest, " records");
		CHECK_MESSAGE(last_pool > small_pool, arm.name, ": the refinement left ", last_pool, " of ", small_pool, " records");
		CHECK_MESSAGE(state.hlod_repriced_refines == refines + 1, arm.name, ": refined ", state.hlod_repriced_refines - refines, " times");
		CHECK_MESSAGE(waits <= (arm.drag ? 4u : 2u), arm.name, ": the refinement was priced ", waits, " times without a larger pool");
		CHECK_MESSAGE((arm.drag == 0 || waits > 1), arm.name, ": forcing premise: the refinement was not postponed again");
		// With light the refinement first asks for unlatched rows; by the frame that gives way the replaced grid can be gone.
		CHECK_MESSAGE((arm.growth == 0 || arm.light || waits > 0), arm.name, ": forcing premise: the resize did not take the refinement's room");
		CHECK_MESSAGE((!arm.light || gave_way > 0), arm.name, ": forcing premise: no frame gave way for the refinement");
		CHECK_MESSAGE(shadowless <= int(waits) + 2, arm.name, ": ", shadowless, " frames without the light view");
		CHECK_MESSAGE(state.hlod_route_ledger.peak_bytes() <= g, arm.name, ": route peak ", state.hlod_route_ledger.peak_bytes(), " over G ", g);
		// Only the atlas and tables retire. A second owner, a fresh pair or a
		// second ledger charge for the transferred outputs must all fail here.
		CHECK_MESSAGE(bundle.buffers.splat_ref_buffer == refs, arm.name, ": the splat refs were replaced");
		CHECK_MESSAGE(bundle.buffers.hlod_draw_entry_buffer == entries, arm.name, ": the draw entries were replaced");
		CHECK(bundle.buffers.atlas_gaussian_buffer != atlas);
		CHECK(owners(atlas) == 0u);
		for (RID rid : { refs, entries, bundle.buffers.atlas_gaussian_buffer }) {
			REQUIRE(device->buffer_is_valid(rid));
			CHECK(owners(rid) == 1u);
		}
		const uint64_t ref_bytes = device_buffer_size(device, refs);
		const uint64_t entry_bytes = device_buffer_size(device, entries);
		REQUIRE(ref_bytes > 0u);
		REQUIRE(entry_bytes > 0u);
		REQUIRE(before_bytes > ref_bytes + entry_bytes);
		CHECK(state.hlod_route_ledger.freed_bytes(RouteOwnedLedger::BUNDLE) - before_freed == before_bytes - ref_bytes - entry_bytes);
		CHECK(state.hlod_route_ledger.live_bytes(RouteOwnedLedger::BUNDLE) == bundle.bytes);
	}
}

// #1714, the bound of giving way: a contract that changes between the latch and the publication of EVERY frame. A frame that draws
// once more from the bundle its shadows were cast from and a frame that gives way take turns: never a dark frame, never two without
// the light view in a row, and hlod_shadow_rows_gave_way_frames counts the second kind, which takes the change. The first kind was
// a refused, dark frame before.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a contract that changes after every latch is taken in every other frame without a dark one, and the stats count them") {
	GS_ROUTE_BUDGET_PREAMBLE();
	Scene scene(false);
	scene.add_world(wall_world());
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	const gs_light_view_cut::FrameCascades sun = latching_sun();
	auto &state = renderer->get_resource_state();
	View view(target);
	const auto active = TestGaussianSplatting::gs_pump_until([&]() {
		renderer->prepare_hlod_light_views(sun);
		return render_frame(scene.tree, renderer, target, view).world > 0 && state.hlod_light_view_stats.ready == 1;
	});
	if (!active.ready()) { FAIL("world and light view never drew together (reason ", state.hlod_reason, ") ", active.describe()); return; }
	static constexpr int FRAMES = 40;
	const uint64_t gave_way = state.hlod_shadow_rows_gave_way_frames;
	const uint64_t refused = state.hlod_shadow_rows_contract_refusals, builds = state.hlod_bundle_builds;
	int dark = 0, shadowless = 0, longest_shadowless = 0, shadowless_run = 0;
	for (int i = 0; i < FRAMES; ++i) {
		renderer->prepare_hlod_light_views(sun);
		const bool light = state.hlod_light_view_stats.ready == 1;
		state.instance_grading_defaults_generation.fetch_add(1, std::memory_order_relaxed); // After the latch, before the publication.
		const bool world = render_frame(scene.tree, renderer, target, view).world > 0;
		shadowless_run = light ? 0 : shadowless_run + 1;
		dark += world ? 0 : 1;
		shadowless += light ? 0 : 1;
		longest_shadowless = MAX(longest_shadowless, shadowless_run);
	}
	const uint64_t counted = state.hlod_shadow_rows_gave_way_frames - gave_way;
	MESSAGE("a contract change after every latch, ", FRAMES, " frames: ", dark, " dark, ", shadowless, " without the light view, gave way +", counted,
			", refusals +", state.hlod_shadow_rows_contract_refusals - refused, ", builds +", state.hlod_bundle_builds - builds);
	REQUIRE_MESSAGE(shadowless > 0, "forcing premise: no change met latched rows");
	CHECK_MESSAGE(dark == 0, dark, " dark frames");
	CHECK_MESSAGE(state.hlod_shadow_rows_contract_refusals == refused, "the route was refused over latched rows");
	CHECK_MESSAGE(state.hlod_bundle_builds - builds >= uint64_t(shadowless), "the frames that gave way took ", state.hlod_bundle_builds - builds, " of ", shadowless, " changes");
	CHECK_MESSAGE(longest_shadowless == 1, longest_shadowless, " frames in a row without the light view");
	CHECK_MESSAGE(counted == uint64_t(shadowless), "counted ", counted, " frames that gave way, ", shadowless, " had no light view");
}

// N-c4-5 (the empty brake): a brake with nothing to hold and no objects draws nothing, and the renderer skips that frame, so
// its frame_counter stands still. The latch must still wait out its backoff in publication attempts: measured in renderer frames
// it never ended, and a world refused once (here its sort allocation, then repaired) stayed dark for good (the Resident HLOD
// Main View recovery in streaming-gpu-ci).
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: an empty brake backs off in publication attempts, and the route returns") {
	GS_ROUTE_BUDGET_PREAMBLE();
	Scene scene(false);
	scene.add_world(wall_world());
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	struct Disarm {
		Ref<GaussianSplatRenderer> renderer;
		~Disarm() { renderer->test_set_hlod_publication_failure(0); }
	} disarm{ renderer };
	const auto &state = renderer->get_resource_state();
	const uint64_t brakes = state.hlod_emergency_brake_frames;
	// Failure 1: the replacement world's candidate fails its sort allocation; there are no objects, nothing current to hold.
	renderer->test_set_hlod_publication_failure(1);
	scene.remove_world();
	scene.add_world(wall_world());
	if (scene.renderer() != renderer) { FAIL("the replacement world obtained another renderer"); return; }
	const auto braked = TestGaussianSplatting::gs_pump_until([&]() {
		scene.tree->process(0.0);
		renderer->render_scene_instance(&view.render);
		advance_device_frame();
		return state.hlod_emergency_brake_frames > brakes && state.hlod_brake_latch_streak > 0;
	});
	if (!braked.ready()) { FAIL("the armed sort failure never braked (reason ", state.hlod_reason, ") ", braked.describe()); return; }
	CHECK_MESSAGE(state.hlod_emergency_brake_action == String("empty"), "action ", state.hlod_emergency_brake_action);
	// The precondition this case exists for: further braked frames are skipped and do not advance the renderer's frame.
	const uint64_t renderer_frame = renderer->get_frame_state().frame_counter;
	for (int i = 0; i < 8; ++i) { render_frame(scene.tree, renderer, target, view); }
	CHECK_MESSAGE(renderer->get_frame_state().frame_counter == renderer_frame, "an empty brake advanced the renderer frame by ",
			renderer->get_frame_state().frame_counter - renderer_frame, ": this case no longer covers a skipped frame");
	const uint64_t skipped = state.hlod_brake_retry_skipped_frames;
	const uint64_t attempts = state.hlod_brake_retry_attempts;
	renderer->test_set_hlod_publication_failure(0);
	const String back = pump_until_active(scene.tree, renderer, view);
	CHECK_MESSAGE(back.is_empty(), "after an empty brake the route never returned: ", back, " (latch streak ", state.hlod_brake_latch_streak,
			", backed-off frames +", state.hlod_brake_retry_skipped_frames - skipped, ", retries +", state.hlod_brake_retry_attempts - attempts, ")");
}

// Review P-M1 (Riff at G = 1 GiB): the page budget of a streamed first load reserves the fixed frame scratch itself, so the F
// still outstanding in its ledger term must not count it again. Counted twice, a world admitted STREAM with a world class W
// smaller than the fixed scratch had no page left and never drew (hlod_existing_atlas_limit in every frame). Here G leaves
// W = 60 % of the fixed scratch: admitted STREAM, the world draws and the route stays within G. Mutation: the fixed scratch
// counted in the outstanding F again makes this red.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a streamed first load with W below the fixed scratch draws: the scratch is reserved once") {
	GS_ROUTE_BUDGET_PREAMBLE();
	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_route_budget_scratch_once_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
	struct RemovePackage {
		String path;
		~RemovePackage() { DirAccess::remove_absolute(path); }
	} remove_package{ path };
	const Ref<GaussianSplatWorld> paged = paged_wall_world(path, 65536);
	if (paged.is_null()) { FAIL("the V4 package could not be written or loaded as a paged world"); return; }
	gs_hlod_budget::Classes first_load;
	{
		Scene probe(false, true);
		probe.add_empty_world_node();
		Ref<GaussianSplatRenderer> probe_renderer = probe.renderer();
		if (probe_renderer.is_null()) { FAIL("the probe's world node did not obtain its renderer"); return; }
		probe.world_node->set_world(paged);
		probe.world_node->apply_world();
		probe.tree->process(0.0);
		REQUIRE_MESSAGE(probe_renderer->get_resource_state().hlod_world_admission == gs_hlod_budget::WorldAdmission::STREAM, "control: the paged wall at the real G ",
				gs_hlod_budget::world_admission_name(probe_renderer->get_resource_state().hlod_world_admission));
		first_load = probe_renderer->get_resource_state().hlod_budget_classes;
	}
	const uint64_t fixed = first_load.inputs.fixed_scratch_bytes;
	REQUIRE(fixed > 0);
	// G for W = 60 % of the fixed scratch. The classes of a fresh renderer's first load can differ slightly from the probe's,
	// so the install is repeated on a fresh renderer with G corrected by the W it got (W moves by 95 % of a change of G).
	int64_t g = int64_t((first_load.o + first_load.f + fixed * 6u / 10u) * 100u / (100u - gs_hlod_budget::MARGIN_PERCENT) + 64u);
	Scene *scene_ptr = nullptr;
	for (int attempt = 0; attempt < 3; ++attempt) {
		if (scene_ptr) { memdelete(scene_ptr); }
		scene_ptr = memnew(Scene(false, true));
		scene_ptr->add_empty_world_node();
		Ref<GaussianSplatRenderer> attempt_renderer = scene_ptr->renderer();
		if (attempt_renderer.is_null()) { break; }
		attempt_renderer->test_set_hlod_route_limit_override(g);
		scene_ptr->world_node->set_world(paged);
		scene_ptr->world_node->apply_world();
		scene_ptr->tree->process(0.0);
		const gs_hlod_budget::Classes &got = attempt_renderer->get_resource_state().hlod_budget_classes;
		if (attempt_renderer->get_resource_state().hlod_world_admission == gs_hlod_budget::WorldAdmission::STREAM && got.w < fixed * 8u / 10u) { break; }
		const int64_t w_target = int64_t(fixed * 6u / 10u);
		g -= (int64_t(got.w) - w_target) * 100 / int64_t(100u - gs_hlod_budget::MARGIN_PERCENT);
		attempt_renderer->test_set_hlod_route_limit_override(0);
	}
	struct DeleteScene {
		Scene *&scene;
		~DeleteScene() {
			if (scene) { memdelete(scene); }
		}
	} delete_scene{ scene_ptr };
	Scene &scene = *scene_ptr;
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("the world node did not obtain its renderer"); return; }
	const auto &state = renderer->get_resource_state();
	struct ClearOverride {
		Ref<GaussianSplatRenderer> renderer;
		~ClearOverride() { renderer->test_set_hlod_route_limit_override(0); }
	} clear_override{ renderer };
	REQUIRE_MESSAGE(state.hlod_world_admission == gs_hlod_budget::WorldAdmission::STREAM, "forcing premise: admission ",
			gs_hlod_budget::world_admission_name(state.hlod_world_admission), " (", state.hlod_world_admission_reason, ") under G ", g);
	REQUIRE_MESSAGE(state.hlod_budget_classes.w < fixed, "forcing premise: W ", state.hlod_budget_classes.w, " B not below the fixed scratch ", fixed, " B");
	MESSAGE("scratch once: G ", g, ", W ", state.hlod_budget_classes.w, ", fixed scratch ", fixed, ", F ", state.hlod_budget_classes.f, " (probe F ", first_load.f, ")");
	View view(target);
	const uint64_t builds_before = state.hlod_bundle_builds;
	const uint64_t attempts_before = state.hlod_route_clock.attempts();
	const String failure = pump_until_active(scene.tree, renderer, view);
	// Review P-H2 (PR #1677 round 1): whatever the outcome, the attempts back off; a latch released by the attempt's own grid
	// release rebuilt the bundle on every attempt (7304 builds in 10 s).
	const uint64_t builds = state.hlod_bundle_builds - builds_before;
	const uint64_t attempts = state.hlod_route_clock.attempts() - attempts_before;
	uint64_t bound = 2;
	for (uint64_t span = 1; span < attempts; span <<= 1u) { ++bound; }
	MESSAGE("scratch once: ", builds, " bundle builds in ", attempts, " publication attempts (bound ", bound, ")");
	CHECK_MESSAGE(builds <= bound, builds, " bundle builds in ", attempts, " publication attempts: the backoff (1, 2, 4 ...) allows ", bound);
	CHECK_MESSAGE(failure.is_empty(), failure, " (W ", state.hlod_budget_classes.w, " B, fixed scratch ", fixed, " B; bundle builds ", state.hlod_bundle_builds,
			", last rebuild ", state.hlod_last_rebuild_reason, ", same-frame rebuilds ", state.hlod_same_frame_rebuilds, ", brake ", state.hlod_emergency_brake_reason,
			", pool records ", state.hlod_stream_atlas_records, ", route live ", state.hlod_route_ledger.live_bytes(), ")");
	CHECK_MESSAGE(state.hlod_world_draw_records > 0, "no world records (reason ", state.hlod_reason, ")");
	CHECK_MESSAGE(state.hlod_route_ledger.peak_bytes() <= uint64_t(g), "route peak ", state.hlod_route_ledger.peak_bytes(), " over G ", g);
}

// Review M2 / P-H2 (PR #1677 round 1) and owner decision 17 (2026-12-12): a route whose root does not fit G (no objects: every
// brake is empty) does not churn. Decision 17 lets the empty brake release the route's own grid (streaming-gpu-ci Streamed HLOD
// Resize Views 4b), after which the series stops early and the backoff streak no longer grows; it replaced the round-1 assertion
// "streak > 1" by the property itself: over N publication attempts at most log2(N) + 1 candidate attempts, at most one bundle
// rebuild, and an attempt series that stops carries a named reason. Phase 1 (a limit under the route's live bytes): the empty
// brake releases the grid, and the view is then refused by name (hlod_view_size_memory_limit): the series stops. Phase 2 (a limit
// under what the route still holds after the release): the brake stands and the series backs off in publication attempts.
// Mutations (measured): the backoff removed (a candidate attempt in every publication attempt): phase 2 red; the bundle rebuilt in
// every attempt: red; the latch key changed in every attempt (review S1): phase 2 red, 63 candidate attempts, streak max 1.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a root over G without objects backs off and is not rebuilt in every attempt") {
	GS_ROUTE_BUDGET_PREAMBLE();
	Scene scene(false);
	scene.add_world(wall_world()); // One node: its root is the whole tree.
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const auto &state = renderer->get_resource_state();
	const auto active = TestGaussianSplatting::gs_pump_until([&]() {
		const FrameLight light = render_frame(scene.tree, renderer, target, view);
		return state.hlod_frame_active && light.world > 0 && state.hlod_world_draw_records > 0;
	});
	if (!active.ready()) { FAIL("the world never drew (reason ", state.hlod_reason, ") ", active.describe()); return; }
	struct ClearOverride {
		Ref<GaussianSplatRenderer> renderer;
		~ClearOverride() { renderer->test_set_hlod_route_limit_override(0); }
	} clear_override{ renderer };
	constexpr int FRAMES = 64;
	const uint64_t builds = state.hlod_bundle_builds;
	struct Series {
		uint64_t publications = 0;
		uint64_t candidates = 0;
		uint64_t builds = 0;
		uint32_t max_streak = 0;
	};
	// A candidate attempt of a brake series is an attempt that braked or a retry after the backoff, counted by the publisher
	// (hlod_brake_candidate_attempts; review S1 of PR #1677: inferred from streak transitions, an unstable latch key, reset
	// to 0 and braked to 1 in every attempt, counted 1 candidate in 64 frames). A frame the latch waits, or a hold, is none.
	const auto run_phase = [&](int64_t p_limit) {
		Series series;
		const uint64_t publications = state.hlod_route_clock.attempts();
		const uint64_t phase_builds = state.hlod_bundle_builds;
		const uint64_t candidates = state.hlod_brake_candidate_attempts;
		renderer->test_set_hlod_route_limit_override(p_limit);
		for (int i = 0; i < FRAMES; ++i) {
			scene.tree->process(0.0);
			renderer->render_scene_instance(&view.render);
			advance_device_frame();
			series.max_streak = MAX(series.max_streak, state.hlod_brake_latch_streak);
		}
		series.candidates = state.hlod_brake_candidate_attempts - candidates;
		series.publications = state.hlod_route_clock.attempts() - publications;
		series.builds = state.hlod_bundle_builds - phase_builds;
		return series;
	};
	const auto log2_bound = [](uint64_t p_n) {
		uint64_t bound = 1;
		while (p_n > 1) {
			p_n >>= 1;
			++bound;
		}
		return bound;
	};
	// Phase 1: the series stops, by name.
	const Series stopped = run_phase(int64_t(state.hlod_route_ledger.live_bytes()) - 1);
	const String stop_reason = state.hlod_reason;
	const uint32_t stop_streak = state.hlod_brake_latch_streak;
	MESSAGE("M2 phase 1: ", stopped.candidates, " candidate attempts, ", stopped.builds, " bundle builds in ", stopped.publications,
			" publication attempts; latch streak max ", stopped.max_streak, ", at the end ", stop_streak, ", reason ", stop_reason);
	REQUIRE_MESSAGE(stopped.publications >= uint64_t(FRAMES), "premise: only ", stopped.publications, " publication attempts in ", FRAMES, " frames");
	CHECK_MESSAGE(stopped.candidates <= log2_bound(stopped.publications), stopped.candidates, " candidate attempts in ", stopped.publications,
			" publication attempts (at most ", log2_bound(stopped.publications), ")");
	CHECK_MESSAGE(stop_streak == 0u, "decision 17: the released grid did not stop the series (streak ", stop_streak, ")");
	CHECK_MESSAGE(stop_reason == "hlod_view_size_memory_limit", "the stopped series carries no named reason: '", stop_reason, "'");
	CHECK_MESSAGE(!state.hlod_frame_active, "the view drew a world over its limit");
	// Phase 2: the brake stands; the series backs off. Premise for the backoff mutation: the series is still running at the end.
	const Series backing_off = run_phase(int64_t(state.hlod_route_ledger.live_bytes()) - 1);
	MESSAGE("M2 phase 2: ", backing_off.candidates, " candidate attempts, ", backing_off.builds, " bundle builds in ", backing_off.publications,
			" publication attempts; latch streak max ", backing_off.max_streak, ", brake ", state.hlod_emergency_brake_reason, " (",
			state.hlod_emergency_brake_action, ")");
	REQUIRE_MESSAGE(backing_off.publications >= uint64_t(FRAMES), "premise: only ", backing_off.publications, " publication attempts in ", FRAMES, " frames");
	CHECK_MESSAGE(state.hlod_brake_latch_streak > 0u, "premise: the brake of phase 2 did not stand (streak 0, reason ", state.hlod_reason, ")");
	// The latch key is stable over the series: the streak grows (an unstable key restarts it at 1 in every attempt).
	CHECK_MESSAGE(backing_off.max_streak > 1u, "the backoff streak never grew past 1 in ", backing_off.publications,
			" publication attempts: the latch key is not stable");
	CHECK_MESSAGE(!state.hlod_emergency_brake_reason.is_empty(), "the standing brake carries no named reason");
	CHECK_MESSAGE(backing_off.candidates <= log2_bound(backing_off.publications), backing_off.candidates, " candidate attempts in ",
			backing_off.publications, " publication attempts (at most ", log2_bound(backing_off.publications), ")");
	CHECK_MESSAGE(state.hlod_bundle_builds - builds <= 1u, (state.hlod_bundle_builds - builds), " bundle builds in ",
			stopped.publications + backing_off.publications, " publication attempts (at most one rebuild)");
}

// #1716: the root fits G and the root next to what the view still allocates does not, without objects: the attempt refuses the
// view by name and is calculation only. Over 64 attempts nothing is allocated, released or built, every attempt is counted
// (hlod_view_need_refusals) and none brakes. The refusal does not stand: after a larger G, and after a smaller view under the
// same G, the world draws again.
// Mutations, red: a refusal that stands once it was made; with objects the same refusal instead of the brake.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a view without room next to the root is refused by calculation alone, and the world returns with a larger limit or a smaller view") {
	GS_ROUTE_BUDGET_PREAMBLE();
	const Size2i large_size(960, 540);
	TestGaussianSplatting::GsTestPresentTarget large(large_size);
	if (!large.is_valid()) { FAIL("present target: ", large.get_failure()); return; }
	enum Recovery { LARGER_LIMIT, SMALLER_VIEW, WITH_OBJECTS };
	for (const Recovery recovery : { LARGER_LIMIT, SMALLER_VIEW, WITH_OBJECTS }) {
		const String arm = recovery == LARGER_LIMIT ? "larger limit" : (recovery == SMALLER_VIEW ? "smaller view" : "with objects");
		Scene scene(recovery == WITH_OBJECTS);
		scene.add_world(wall_world());
		const Ref<GaussianSplatRenderer> renderer = scene.renderer();
		if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
		const auto &state = renderer->get_resource_state();
		struct ClearOverride {
			Ref<GaussianSplatRenderer> renderer;
			~ClearOverride() { renderer->test_set_hlod_route_limit_override(0); }
		} clear_override{ renderer };
		const auto frame = [&](TestGaussianSplatting::GsTestPresentTarget &p_target, View &p_view) {
			scene.tree->process(0.0);
			if (!p_target.clear_to_black()) { return false; }
			renderer->render_scene_instance(&p_view.render);
			advance_device_frame();
			return state.hlod_frame_active && state.hlod_world_draw_records > 0 && lit_pixels_in_rows(p_target, 0, p_target.get_size().y) > 0;
		};
		View large_view(large);
		const auto active = TestGaussianSplatting::gs_pump_until([&]() { return frame(large, large_view); });
		if (!active.ready()) { FAIL(arm, ": the world never drew (reason ", state.hlod_reason, ") ", active.describe()); return; }
		const int64_t fits = int64_t(state.hlod_route_ledger.live_bytes());
		renderer->test_set_hlod_route_limit_override(fits - 1);
		// The re-pricing brakes once and releases the pool and the grid; what they held retires within the frame delay.
		for (int i = 0; i < 16; ++i) { frame(large, large_view); }
		if (recovery == WITH_OBJECTS) {
			for (int i = 0; i < 64; ++i) { frame(large, large_view); }
			CHECK_MESSAGE(state.hlod_view_need_refusals == 0u, arm, ": ", state.hlod_view_need_refusals, " attempts refused the view, the brake draws the objects");
			continue;
		}
		REQUIRE_MESSAGE(state.hlod_view_need_refusals > 0u, arm, ": forcing premise: no attempt refused the view (reason ", state.hlod_reason, ")");
		REQUIRE_MESSAGE(state.hlod_route_ledger.retiring_bytes() == 0u, arm, ": premise: bytes still retire");
		// Calculation only: every counter and every byte stands still, the refusals count each attempt.
		const uint64_t refusals = state.hlod_view_need_refusals, attempts = state.hlod_route_clock.attempts(), builds = state.hlod_bundle_builds;
		const uint64_t brakes = state.hlod_emergency_brake_frames, candidates = state.hlod_brake_candidate_attempts, usec = state.hlod_view_need_refusal_usec_total;
		const uint64_t repriced = state.hlod_frame_over_budget_repriced_frames, grids = state.hlod_repriced_grid_releases, scratch = state.hlod_scratch_sizes_released;
		const uint64_t bytes = state.hlod_route_ledger.total(), device_memory = rd->get_memory_usage(RenderingDevice::MEMORY_BUFFERS) + rd->get_memory_usage(RenderingDevice::MEMORY_TEXTURES);
		int drawn = 0, moved = 0;
		for (int i = 0; i < 64; ++i) {
			drawn += frame(large, large_view) ? 1 : 0;
			moved += state.hlod_route_ledger.total() != bytes || state.hlod_route_ledger.retiring_bytes() != 0u ||
							rd->get_memory_usage(RenderingDevice::MEMORY_BUFFERS) + rd->get_memory_usage(RenderingDevice::MEMORY_TEXTURES) != device_memory
					? 1
					: 0;
		}
		const uint64_t refused = state.hlod_view_need_refusals - refusals;
		MESSAGE("view refusal, ", arm, ": ", refused, " refusals in ", state.hlod_route_clock.attempts() - attempts, " attempts, ", double(state.hlod_view_need_refusal_usec_total - usec) / MAX<uint64_t>(refused, 1u),
				" usec each (max ", state.hlod_view_need_refusal_usec_max, "), route bytes ", bytes, " under ", fits - 1);
		CHECK_MESSAGE(refused == 64u, arm, ": ", refused, " of 64 attempts refused the view by calculation");
		CHECK_MESSAGE(state.hlod_route_clock.attempts() - attempts == 64u, arm, ": ", state.hlod_route_clock.attempts() - attempts, " attempts in 64 frames");
		CHECK_MESSAGE(drawn == 0, arm, ": premise: the refused view drew");
		CHECK_MESSAGE(moved == 0, arm, ": bytes were allocated or released in ", moved, " of 64 attempts");
		CHECK_MESSAGE(state.hlod_bundle_builds == builds, arm, ": ", state.hlod_bundle_builds - builds, " bundle builds");
		CHECK_MESSAGE(state.hlod_emergency_brake_frames == brakes, arm, ": ", state.hlod_emergency_brake_frames - brakes, " brakes");
		CHECK_MESSAGE(state.hlod_brake_candidate_attempts == candidates, arm, ": ", state.hlod_brake_candidate_attempts - candidates, " candidate attempts");
		CHECK_MESSAGE(state.hlod_frame_over_budget_repriced_frames == repriced, arm, ": ", state.hlod_frame_over_budget_repriced_frames - repriced, " re-pricings");
		CHECK_MESSAGE(state.hlod_repriced_grid_releases + state.hlod_scratch_sizes_released == grids + scratch, arm, ": grid or scratch released");
		CHECK_MESSAGE(state.hlod_brake_latch_streak == 0u, arm, ": latch streak ", state.hlod_brake_latch_streak);
		CHECK_MESSAGE(state.hlod_reason == "hlod_view_size_memory_limit", arm, ": reason ", state.hlod_reason);
		// The refusal ends with its cause.
		View small_view(target);
		TestGaussianSplatting::GsTestPresentTarget &next = recovery == SMALLER_VIEW ? target : large;
		View &next_view = recovery == SMALLER_VIEW ? small_view : large_view;
		if (recovery == LARGER_LIMIT) { renderer->test_set_hlod_route_limit_override(fits + fits / 2); }
		const auto back = TestGaussianSplatting::gs_pump_until([&]() { return frame(next, next_view); });
		CHECK_MESSAGE(back.ready(), arm, ": the world did not return (reason ", state.hlod_reason, ") ", back.describe());
		MESSAGE("view refusal, ", arm, ": back, ", back.describe());
	}
}

// #1716: the packed projection layout (off by default) needs at most 65535 atlas records, so a pool that shrinks below them
// changes the layout and allocates the projection buffer anew. The page budget reserves that buffer exactly then: switched on,
// the re-priced pool leaves its room and the world returns. Switched while a small pool is drawing, G still holds: a frame
// without room for the new buffer is refused by name.
// Mutation, red: the buffer never reserved.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a small pool leaves room for the packed projection layout, and switching the layout never exceeds the limit") {
	GS_ROUTE_BUDGET_PREAMBLE();
	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_route_budget_packed_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
	struct RemovePackage {
		String path;
		~RemovePackage() { DirAccess::remove_absolute(path); }
	} remove_package{ path };
	const Ref<GaussianSplatWorld> paged = paged_wall_world(path, 65536);
	if (paged.is_null()) { FAIL("the V4 package could not be written or loaded as a paged world"); return; }
	struct PackedFeature {
		const bool before = g_pipeline_feature_set.enable_packed_stage_data;
		~PackedFeature() { g_pipeline_feature_set.enable_packed_stage_data = before; }
	} packed_feature;
	static constexpr int FRAMES = 40;
	for (const bool switched : { false, true }) {
		const String arm = switched ? "switched while drawing" : "on from the start";
		g_pipeline_feature_set.enable_packed_stage_data = !switched;
		Scene scene(false);
		scene.add_world(paged);
		const Ref<GaussianSplatRenderer> renderer = scene.renderer();
		if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
		View view(target);
		const String failure = pump_until_active(scene.tree, renderer, view);
		if (!failure.is_empty()) { FAIL(failure); return; }
		const auto &state = renderer->get_resource_state();
		if (!state.hlod_streaming || state.hlod_stream_atlas_records <= UINT16_MAX) { FAIL(arm, ": forcing premise: no streamed pool above the packed layout's records"); return; }
		struct ClearOverride {
			Ref<GaussianSplatRenderer> renderer;
			~ClearOverride() { renderer->test_set_hlod_route_limit_override(0); }
		} clear_override{ renderer };
		// G without 25 pages: the pool falls under 64 pages with and without the reserved buffer.
		const uint64_t before = state.hlod_route_ledger.total();
		const uint64_t g = before - 25u * 1024u * 196u;
		const auto run = [&](const String &p_step, int &r_last, String &r_dark_reason) {
			int dark = 0;
			r_last = -1;
			r_dark_reason = String();
			for (int i = 0; i < FRAMES; ++i) {
				const FrameLight light = render_frame(scene.tree, renderer, target, view);
				if (light.world > 0 && state.hlod_world_draw_records > 0) { continue; }
				++dark;
				r_last = i;
				r_dark_reason = state.hlod_reason;
			}
			MESSAGE("packed layout, ", arm, ", ", p_step, ": dark ", dark, " of ", FRAMES, " (last ", r_last, ", ", r_dark_reason, "), packed ",
					renderer->get_performance_state().metrics.raster_feature_packed_stage_data, ", pool ", state.hlod_stream_atlas_records, " records, re-priced +",
					state.hlod_frame_over_budget_repriced_frames, ", route peak ", state.hlod_route_ledger.peak_bytes(), ", G ", g);
			return dark;
		};
		renderer->test_set_hlod_route_limit_override(int64_t(g));
		renderer->test_reset_hlod_route_peak();
		int last = -1;
		String reason;
		run("smaller limit", last, reason);
		CHECK_MESSAGE(last < FRAMES - 8, arm, ": the world did not return after the re-pricing (last dark ", last, ", reason ", reason, ")");
		CHECK_MESSAGE((state.hlod_stream_atlas_records > 0 && state.hlod_stream_atlas_records <= UINT16_MAX), arm, ": forcing premise: the pool of ", state.hlod_stream_atlas_records, " records does not allow the packed layout");
		CHECK_MESSAGE(renderer->get_performance_state().metrics.raster_feature_packed_stage_data == !switched, arm, ": the frame's layout");
		CHECK_MESSAGE(state.hlod_route_ledger.peak_bytes() <= before, arm, ": route peak ", state.hlod_route_ledger.peak_bytes(), " over the ", before, " bytes before");
		CHECK_MESSAGE(state.hlod_route_ledger.total() <= g, arm, ": route bytes ", state.hlod_route_ledger.total(), " over G ", g);
		if (!switched) { continue; }
		renderer->test_reset_hlod_route_peak();
		for (const bool packed : { true, false }) {
			g_pipeline_feature_set.enable_packed_stage_data = packed;
			const int dark = run(packed ? "layout on" : "layout off", last, reason);
			CHECK_MESSAGE(state.hlod_route_ledger.peak_bytes() <= g, arm, ": route peak ", state.hlod_route_ledger.peak_bytes(), " over G ", g);
			CHECK_MESSAGE((dark == 0 || !reason.is_empty()), arm, ": ", dark, " dark frames without a reason");
		}
		CHECK_MESSAGE(last < FRAMES - 8, arm, ": the world did not return after the layout was switched off again (reason ", reason, ")");
	}
	// Switched on all the time, a pool too large for the packed layout draws unpacked. Rebuilt while its bytes still count, the
	// new pool is small enough to pack, and the live unpacked buffer does not serve it: the pool must leave the new one its room.
	// Mutation, red: the buffer never reserved.
	{
		g_pipeline_feature_set.enable_packed_stage_data = true;
		Scene scene(false);
		scene.add_world(paged);
		const Ref<GaussianSplatRenderer> renderer = scene.renderer();
		if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
		View view(target);
		const String failure = pump_until_active(scene.tree, renderer, view);
		if (!failure.is_empty()) { FAIL(failure); return; }
		auto &state = renderer->get_resource_state();
		const uint32_t first_pool = state.hlod_stream_atlas_records;
		const bool first_packed = renderer->get_performance_state().metrics.raster_feature_packed_stage_data;
		const int64_t limit_mb = 90; // Room for a pool of 33 pages beside the first one, with the buffer reserved.
		const uint64_t g = uint64_t(limit_mb) * gs_hlod_budget::MIB;
		ScopedSetting limit(BUDGET_KEY, limit_mb); // Admits the world anew, as in a running game.
		renderer->test_reset_hlod_route_peak();
		state.instance_grading_defaults_generation.fetch_add(1, std::memory_order_relaxed); // Rebuilds the bundle.
		int dark = 0, last = -1, refused = 0;
		String reason;
		for (int i = 0; i < FRAMES; ++i) {
			const FrameLight light = render_frame(scene.tree, renderer, target, view);
			refused += state.hlod_reason == String("tile_capacity_warmup_or_memory_limit") ? 1 : 0;
			if (light.world > 0 && state.hlod_world_draw_records > 0) { continue; }
			++dark;
			last = i;
			reason = state.hlod_reason;
		}
		MESSAGE("packed layout, large pool rebuilt small: pool ", first_pool, " -> ", state.hlod_stream_atlas_records, " records, packed ", first_packed, " -> ", renderer->get_performance_state().metrics.raster_feature_packed_stage_data,
				", dark ", dark, " of ", FRAMES, " (last ", last, ", ", reason, "), scratch refused ", refused, ", route peak ", state.hlod_route_ledger.peak_bytes(), ", G ", g);
		CHECK_MESSAGE((!first_packed && first_pool > UINT16_MAX), "large pool rebuilt small: forcing premise: the first pool does not draw unpacked");
		CHECK_MESSAGE((state.hlod_stream_atlas_records > 0 && state.hlod_stream_atlas_records <= UINT16_MAX), "large pool rebuilt small: forcing premise: the rebuilt pool does not allow the packed layout");
		CHECK_MESSAGE(renderer->get_performance_state().metrics.raster_feature_packed_stage_data, "large pool rebuilt small: the layout did not change");
		CHECK_MESSAGE(refused == 0, "large pool rebuilt small: the pool left no room for the packed buffer in ", refused, " frames");
		CHECK_MESSAGE(last < 8, "large pool rebuilt small: the world did not return (last dark ", last, ", reason ", reason, ")"); // Its root loads first.
		CHECK_MESSAGE(state.hlod_route_ledger.peak_bytes() <= g, "large pool rebuilt small: route peak ", state.hlod_route_ledger.peak_bytes(), " over G ", g);
	}
	// The refinement builds its pool beside the one that draws, with the unpacked buffer live. Switched on in the frame before
	// it (a frame takes the setting for the next publication), the layout changes with the new pool, which must leave the
	// buffer its room: no dark frame. Switched on after it, the pool already took that room: the old buffer is released first,
	// so the world is dark for the frames its bytes retire, never for good.
	// Mutations, red: the buffer never reserved (first arm); the old buffer kept on the refusal (second arm).
	static const Size2i WIDE(384, 384); // Its grid retires enough bytes at the re-pricing for a second, larger pool.
	for (const bool after_refinement : { false, true }) {
		const String arm = after_refinement ? "switched on after the refinement" : "switched on at the refinement";
		g_pipeline_feature_set.enable_packed_stage_data = false;
		Scene scene(false);
		scene.add_world(paged);
		const Ref<GaussianSplatRenderer> renderer = scene.renderer();
		if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
		TestGaussianSplatting::GsTestPresentTarget wide(WIDE);
		if (!wide.is_valid()) { FAIL("present target: ", wide.get_failure()); return; }
		View view(wide);
		const String failure = pump_until_active(scene.tree, renderer, view);
		if (!failure.is_empty()) { FAIL(failure); return; }
		const auto &state = renderer->get_resource_state();
		struct ClearOverride {
			Ref<GaussianSplatRenderer> renderer;
			~ClearOverride() { renderer->test_set_hlod_route_limit_override(0); }
		} clear_override{ renderer };
		const uint64_t g = state.hlod_route_ledger.total() - 8u * 1024u * 196u;
		renderer->test_set_hlod_route_limit_override(int64_t(g));
		const uint64_t refines = state.hlod_repriced_refines;
		int dark = 0, last = -1, after = -1, refined_for = 0;
		String reason;
		for (int i = 0; i < 3 * FRAMES && after < FRAMES; ++i) {
			const bool due = after_refinement ? refined_for == 5
											  : state.hlod_repriced_refine_frame.is_set() && RouteOwnedLedger::retire_expired(state.hlod_repriced_refine_frame, gs_hlod_route_clock::DeviceFrame(rd->get_captured_timestamps_frame() + 1u), rd->get_frame_delay() + 1u);
			if (after < 0 && due) {
				g_pipeline_feature_set.enable_packed_stage_data = true;
				renderer->test_reset_hlod_route_peak();
				after = 0;
			}
			render_frame(scene.tree, renderer, wide, view);
			refined_for += state.hlod_repriced_refines > refines ? 1 : 0;
			if (after < 0) { continue; }
			if (lit_pixels_in_rows(wide, 0, WIDE.y) <= 0 || state.hlod_world_draw_records == 0) {
				++dark;
				last = after;
				reason = state.hlod_reason;
			}
			++after;
		}
		MESSAGE("packed layout, ", arm, ": pool ", state.hlod_stream_atlas_records, " records, refines +", state.hlod_repriced_refines - refines, ", dark ", dark, " of ", after, " (last ", last, ", ", reason,
				"), packed ", renderer->get_performance_state().metrics.raster_feature_packed_stage_data, ", route peak ", state.hlod_route_ledger.peak_bytes(), ", G ", g);
		CHECK_MESSAGE(after == FRAMES, arm, ": forcing premise: the setting was never switched");
		CHECK_MESSAGE(state.hlod_repriced_refines == refines + 1, arm, ": forcing premise: the pool was not refined once");
		CHECK_MESSAGE((state.hlod_stream_atlas_records > 0 && state.hlod_stream_atlas_records <= UINT16_MAX), arm, ": forcing premise: the refined pool does not allow the packed layout");
		CHECK_MESSAGE(renderer->get_performance_state().metrics.raster_feature_packed_stage_data, arm, ": the layout did not change (reason ", reason, ")");
		if (after_refinement) {
			CHECK_MESSAGE(last < 8, arm, ": the world did not return (last dark ", last, ", reason ", reason, ")");
		} else {
			CHECK_MESSAGE(dark == 0, arm, ": no room left for the packed buffer: ", dark, " dark frames (", reason, ")");
		}
		CHECK_MESSAGE(state.hlod_route_ledger.peak_bytes() <= g, arm, ": route peak ", state.hlod_route_ledger.peak_bytes(), " over G ", g);
	}
}

// Review H2 (PR #1677 round 1, scope): F prices one route view. A second route view of another size in the same frame is
// counted and warned by name (hlod_route_multi_view_frames), never silent; one view per frame, of any size, is not counted.
// Mutations: the detection removed leaves the count at 0: red; the frame key replaced by a constant counts the control's
// frames as second views: red (measured).
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a second route view of another size in one frame is counted by name") {
	GS_ROUTE_BUDGET_PREAMBLE();
	Scene scene(false);
	scene.add_world(wall_world());
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const auto &state = renderer->get_resource_state();
	const Size2i other_size(VIEW_SIZE.x * 2, VIEW_SIZE.y * 2);
	TestGaussianSplatting::GsTestPresentTarget other(other_size);
	REQUIRE_MESSAGE(other.is_valid(), "present target: ", other.get_failure());
	View other_view(other);
	// Control: one view per frame, alternating sizes, is not a second view (four frames, three consecutive frame changes).
	const uint64_t before = state.hlod_route_multi_view_frames;
	for (int i = 0; i < 4; ++i) {
		scene.tree->process(0.0);
		renderer->render_scene_instance(&(i % 2 ? view : other_view).render);
		advance_device_frame();
	}
	CHECK_MESSAGE(state.hlod_route_multi_view_frames == before, "one view per frame was counted as a second view");
	// Two views of different sizes in one frame.
	scene.tree->process(0.0);
	renderer->render_scene_instance(&view.render);
	renderer->render_scene_instance(&other_view.render);
	advance_device_frame();
	CHECK_MESSAGE(state.hlod_route_multi_view_frames == before + 1, "the second view of another size was counted ", state.hlod_route_multi_view_frames - before, " times");
	CHECK(int64_t(renderer->get_render_stats().get("hlod_route_multi_view_frames", -1)) == int64_t(state.hlod_route_multi_view_frames));
}

// N-c3-5 (review K-M4, plan section 5.2): G binds every caller that prices the route, not only the frame. G is set below the
// device limit L before anything is drawn; the objects-only publication, the world's publication and the frame then each
// price with G (hlod_test_priced_limit, the limit the caller's ledger was configured with). The in-place region refresh is
// the fourth caller; its refusal at G is shown in test_hlod_present_target_gpu.cpp ("an object over G is refused at
// registration"). Mutation: a caller that prices with L (the clamp only in the frame path) records L here.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: the objects-only publication, the world's publication and the frame all price with G") {
	GS_ROUTE_BUDGET_PREAMBLE();
	Scene scene(true);
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("the object did not obtain its shared renderer"); return; }
	const auto &state = renderer->get_resource_state();
	const uint64_t l = DeviceVramLedger::gs_limit_for_device(rd->get_device_memory_budget(), GaussianSplatHlodRuntimeData::UNKNOWN_HEAP_GS_BYTE_LIMIT);
	REQUIRE(l > 1024 * gs_hlod_budget::MIB);
	const uint64_t g = l - 256 * gs_hlod_budget::MIB - 4096; // Below L, and not a MiB multiple: only the override can produce it.
	renderer->test_set_hlod_route_limit_override(int64_t(g));
	struct ClearOverride {
		Ref<GaussianSplatRenderer> renderer;
		~ClearOverride() { renderer->test_set_hlod_route_limit_override(0); }
	} clear_override{ renderer };
	using RS = GaussianRenderFacadeState::ResourceState;
	View view(target);
	const auto objects = TestGaussianSplatting::gs_pump_until([&]() {
		const FrameLight light = render_frame(scene.tree, renderer, target, view);
		return light.object > 0 && state.hlod_test_priced_limit[RS::HLOD_PRICING_OBJECTS_ONLY] != 0;
	});
	REQUIRE_MESSAGE(objects.ready(), "the objects-only bundle never drew (reason ", state.hlod_reason, ") ", objects.describe());
	CHECK_MESSAGE(state.hlod_test_priced_limit[RS::HLOD_PRICING_OBJECTS_ONLY] == g, "objects-only priced with ",
			state.hlod_test_priced_limit[RS::HLOD_PRICING_OBJECTS_ONLY], ", G ", g, ", L ", l);
	scene.add_world(wall_world());
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	CHECK_MESSAGE(state.hlod_test_priced_limit[RS::HLOD_PRICING_PUBLICATION] == g, "the publication priced with ",
			state.hlod_test_priced_limit[RS::HLOD_PRICING_PUBLICATION], ", G ", g, ", L ", l);
	CHECK_MESSAGE(state.hlod_test_priced_limit[RS::HLOD_PRICING_FRAME] == g, "the frame priced with ",
			state.hlod_test_priced_limit[RS::HLOD_PRICING_FRAME], ", G ", g, ", L ", l);
	CHECK(state.hlod_budget_classes.g == g);
}

// Review K-m3: the view bytes per pixel F prices before a grid of the reserved size exists
// (gs_hlod_budget::VIEW_BYTES_PER_PIXEL_ESTIMATE) bound what the route holds for a view: the tile renderer's HLOD textures and
// the compositor scratch, as the route ledger observes them, per pixel of a 512 x 512 view (large enough that the grid's
// fixed parts do not dominate). The value is printed for the PR.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: the view bytes per pixel F prices bound the grid and the compositor scratch the route holds") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !SceneTree::get_singleton()->get_root() || !ProjectSettings::get_singleton()) {
		FAIL("WorldSceneTree GPU harness required");
		return;
	}
	const Size2i size(512, 512);
	TestGaussianSplatting::GsTestPresentTarget target(size);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(true);
	scene.add_world(wall_world());
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const auto &state = renderer->get_resource_state();
	const Ref<TileRenderer> tile = renderer->get_tile_renderer();
	if (tile.is_null()) { FAIL("the renderer has no tile renderer"); return; }
	REQUIRE(tile->get_provisioned_viewport() == Vector2i(size.x, size.y));
	const uint64_t textures = state.hlod_route_ledger.live_bytes(RouteOwnedLedger::TARGET_TEXTURES);
	const uint64_t compositor = state.hlod_route_ledger.live_bytes(RouteOwnedLedger::COMPOSITOR);
	REQUIRE_MESSAGE(textures > 0, "the route ledger observed no HLOD textures");
	const uint64_t pixels = uint64_t(size.x) * uint64_t(size.y);
	const double per_pixel = double(textures + compositor) / double(pixels);
	MESSAGE("K-m3: HLOD textures ", textures, " B + compositor scratch ", compositor, " B at ", size.x, "x", size.y, " = ", per_pixel,
			" B/px (estimate ", gs_hlod_budget::VIEW_BYTES_PER_PIXEL_ESTIMATE, " B/px)");
	CHECK_MESSAGE(per_pixel <= double(gs_hlod_budget::VIEW_BYTES_PER_PIXEL_ESTIMATE), per_pixel, " B/px measured above the estimate");
}

// Owner decision 12 (revised 2026-12-11): the admission reserves F for the size the route renders, not for the screen, and with
// the measured bytes per pixel (min(estimate, measured)) once a grid was measured. The admission of the installed world,
// priced after a 512 x 512 view was drawn, prices exactly that view's pixels although the screen (or the main window, or the
// project window when no screen is reported) is larger: a screen larger than the view reserves nothing. Every term of F
// bounds what it prices, as the route ledger measured it over frames of that view (peak per source). Mutations: F priced at
// the screen's size again, or the measured bytes per pixel underestimated, make this red.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: the admission prices F for the view the route renders, and each term bounds its measured peak") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !SceneTree::get_singleton()->get_root() || !ProjectSettings::get_singleton()) {
		FAIL("WorldSceneTree GPU harness required");
		return;
	}
	const Size2i size(512, 512);
	TestGaussianSplatting::GsTestPresentTarget target(size);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(true, true);
	scene.add_world(wall_world());
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const auto &state = renderer->get_resource_state();
	const Ref<TileRenderer> tile = renderer->get_tile_renderer();
	if (tile.is_null()) { FAIL("the renderer has no tile renderer"); return; }
	REQUIRE(tile->get_provisioned_viewport() == Vector2i(size.x, size.y));
	// The peaks of frames of this view only.
	renderer->test_reset_hlod_route_peak();
	for (int i = 0; i < 4; ++i) {
		render_frame(scene.tree, renderer, target, view);
		// The world rows of the 64 x 64 layout do not apply to this view: the world's draw records say it drew.
		CHECK_MESSAGE(state.hlod_world_draw_records > 0, "frame ", i, " drew no world (reason ", state.hlod_reason, ")");
	}
	REQUIRE(state.hlod_snapshot.is_valid());
	const gs_hlod_budget::WorldDecision probe = renderer->admit_hlod_world(state.hlod_snapshot, renderer->get_max_splats());
	REQUIRE_MESSAGE(probe.kind == gs_hlod_budget::WorldAdmission::WHOLE, "control: the probe admits the wall ",
			gs_hlod_budget::world_admission_name(probe.kind));
	const gs_hlod_budget::ClassInputs &in = probe.classes.inputs;
	// The premise of "the screen reserves nothing": the screen (or the window standing in for it) is not this view's size.
	Size2i screen;
	if (DisplayServer *ds = DisplayServer::get_singleton()) { screen = ds->screen_get_size(); }
	if (screen.width <= 0 || screen.height <= 0) {
		if (DisplayServer *ds = DisplayServer::get_singleton()) { screen = ds->window_get_size(DisplayServer::MAIN_WINDOW_ID); }
	}
	if (screen.width <= 0 || screen.height <= 0) {
		screen = Size2i(int(GLOBAL_GET("display/window/size/viewport_width")), int(GLOBAL_GET("display/window/size/viewport_height")));
	}
	const uint64_t screen_pixels = uint64_t(gs_hlod_budget::quantize_view_extent(screen.width)) * uint64_t(gs_hlod_budget::quantize_view_extent(screen.height));
	const uint64_t view_pixels = uint64_t(size.x) * uint64_t(size.y);
	REQUIRE_MESSAGE(screen_pixels > view_pixels, "premise: the screen ", screen, " is not larger than the view ", size);
	CHECK_MESSAGE(in.view_pixels == view_pixels, "F priced ", in.view_pixels, " px for a view of ", view_pixels, " px (screen ", screen_pixels, " px)");
	// Each term against the route ledger's peak of what it prices.
	const RouteOwnedLedger &ledger = state.hlod_route_ledger;
	const uint64_t textures = ledger.peak_live_bytes(RouteOwnedLedger::TARGET_TEXTURES);
	const uint64_t compositor = ledger.peak_live_bytes(RouteOwnedLedger::COMPOSITOR);
	const uint64_t tile_buffers = ledger.peak_live_bytes(RouteOwnedLedger::TILE_BUFFERS);
	const uint64_t sort = ledger.peak_live_bytes(RouteOwnedLedger::SORT);
	const uint64_t scratch = ledger.peak_live_bytes(RouteOwnedLedger::HLOD_SCRATCH);
	const uint64_t caster = ledger.peak_live_bytes(RouteOwnedLedger::SHADOW_CASTER);
	const uint64_t records = uint64_t(state.hlod_snapshot->leaf_count) + state.hlod_snapshot->parent_count + in.object_records;
	const uint64_t scratch_priced = in.fixed_scratch_bytes + records * in.scratch_bytes_per_record;
	MESSAGE("F terms at ", size.x, "x", size.y, " (screen ", screen, "): view ", in.view_bytes, " B >= textures ", textures, " + compositor ", compositor,
			"; view + overlap ", in.view_bytes + probe.classes.overlap, " B >= + tile buffers ", tile_buffers, "; sort ", in.sort_bytes, " B >= ", sort,
			"; scratch ", scratch_priced, " B >= ", scratch, "; caster ", in.shadow_caster_bytes, " B >= ", caster);
	CHECK(textures > 0);
	CHECK_MESSAGE(in.view_bytes >= textures + compositor, "view term ", in.view_bytes, " B below the measured ", textures + compositor, " B");
	CHECK_MESSAGE(in.view_bytes + probe.classes.overlap >= textures + compositor + tile_buffers, "view + overlap terms below the measured grid");
	CHECK_MESSAGE(in.sort_bytes >= sort, "sort term ", in.sort_bytes, " B below the measured ", sort, " B");
	CHECK_MESSAGE(scratch_priced >= scratch, "scratch terms ", scratch_priced, " B below the measured ", scratch, " B");
	CHECK_MESSAGE(in.shadow_caster_bytes >= caster, "caster term ", in.shadow_caster_bytes, " B below the measured ", caster, " B");
	// Review P-M2 (PR #1677 round 1): the caster term is its upper bound for this bundle even while the caster holds nothing
	// (no light casts splat shadows here): one flag per row, the deformation uniform and one record per draw-list entry.
	// Mutation: pricing the caster's current bytes (0 at a load) makes this red.
	const uint64_t caster_bound = GsSplatShadowCaster::owned_buffer_bytes_upper_bound(MAX<uint64_t>(state.hlod_instance_rows, 1u),
			gs_hlod_bundle::visible_chunk_capacity(uint64_t(state.hlod_snapshot->nodes.size()), true, state.hlod_instance_region));
	CHECK_MESSAGE(caster == 0, "premise: the caster allocated ", caster, " B without a splat-shadow light");
	CHECK_MESSAGE(in.shadow_caster_bytes >= caster_bound, "caster term ", in.shadow_caster_bytes, " B below the caster's bound ", caster_bound,
			" B for ", state.hlod_instance_rows, " rows and ", state.hlod_snapshot->nodes.size(), " nodes");
	CHECK(caster_bound > 0);
	// The render stats (b5c02ebe35b) report the installed admission's terms and the ledger's peaks per source, as the state holds them.
	const Dictionary stats = renderer->get_render_stats();
	const Dictionary f_terms = stats.get("hlod_budget_f_terms", Dictionary());
	const Dictionary peaks = stats.get("hlod_route_peak_bytes_by_source", Dictionary());
	const gs_hlod_budget::ClassInputs &installed = state.hlod_budget_classes.inputs;
	CHECK(int64_t(f_terms.get("view", -1)) == int64_t(installed.view_bytes));
	CHECK(int64_t(f_terms.get("view_pixels", -1)) == int64_t(installed.view_pixels));
	CHECK(int64_t(f_terms.get("sort", -1)) == int64_t(installed.sort_bytes));
	CHECK(int64_t(f_terms.get("fixed_scratch", -1)) == int64_t(installed.fixed_scratch_bytes));
	CHECK(int64_t(f_terms.get("overlap", -1)) == int64_t(state.hlod_budget_classes.overlap));
	CHECK(int64_t(f_terms.get("splat_reserve", -1)) == int64_t(installed.splat_reserve));
	CHECK(int64_t(peaks.get("target_textures", -1)) == int64_t(textures));
	CHECK(int64_t(peaks.get("sort", -1)) == int64_t(sort));
	CHECK(int64_t(peaks.get("tile_buffers", -1)) == int64_t(tile_buffers));
}

// Review (Riff evidence, PR-11a-3c3): a world refused at its admission draws no world record in any main view, and render stat
// hlod_world_absent_frames counts every such view, also when the frame never reaches the route (no objects: nothing is
// published and the renderer skips the frame, so frame_counter stands still). Before, a refused world that never drew left the
// count at 0. Mutation: the refused-admission count in render_scene_instance removed makes this red.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: hlod_world_absent_frames counts every main view of a refused world without objects") {
	GS_ROUTE_BUDGET_PREAMBLE();
	const Ref<GaussianSplatWorld> world = baked_wall_world();
	REQUIRE(world.is_valid());
	// The classes of a first load at the real G on a fresh renderer (as in the K-M2 case above).
	gs_hlod_budget::Classes first_load;
	{
		Scene probe(false, true);
		probe.add_empty_world_node();
		Ref<GaussianSplatRenderer> probe_renderer = probe.renderer();
		if (probe_renderer.is_null()) { FAIL("the probe's world node did not obtain its renderer"); return; }
		probe.world_node->set_world(world);
		probe.world_node->apply_world();
		probe.tree->process(0.0);
		REQUIRE_MESSAGE(probe_renderer->get_resource_state().hlod_world_admission == gs_hlod_budget::WorldAdmission::WHOLE, "control: the first load at the real G ",
				gs_hlod_budget::world_admission_name(probe_renderer->get_resource_state().hlod_world_admission));
		first_load = probe_renderer->get_resource_state().hlod_budget_classes;
	}
	Scene scene(false, true);
	scene.add_empty_world_node();
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("the world node did not obtain its renderer"); return; }
	const auto &state = renderer->get_resource_state();
	renderer->test_set_hlod_route_limit_override(g_without_world_class(first_load));
	struct ClearOverride {
		Ref<GaussianSplatRenderer> renderer;
		~ClearOverride() { renderer->test_set_hlod_route_limit_override(0); }
	} clear_override{ renderer };
	scene.world_node->set_world(world);
	scene.world_node->apply_world();
	scene.tree->process(0.0);
	REQUIRE_MESSAGE(state.hlod_world_admission == gs_hlod_budget::WorldAdmission::REFUSED, "premise: admission ",
			gs_hlod_budget::world_admission_name(state.hlod_world_admission));
	View view(target);
	const uint64_t absent = state.hlod_world_absent_frames;
	int frames = 0, world_lit = 0;
	const auto pumped = TestGaussianSplatting::gs_pump_until([&]() {
		const FrameLight light = render_frame(scene.tree, renderer, target, view);
		world_lit += light.world > 0 ? 1 : 0;
		return ++frames >= 12;
	}, TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, 11);
	CHECK_MESSAGE(pumped.ready(), pumped.describe());
	MESSAGE("refused world: hlod_world_absent_frames +", state.hlod_world_absent_frames - absent, " in ", frames, " main views (reason ", state.hlod_reason, ")");
	{
		const Dictionary stats = renderer->get_render_stats();
		// Not asserted dark: without objects there is no objects-only bundle, and the resident direct publisher (path (b),
		// resident_direct_entries, owner decision 7: until PR-13) draws the refused world's canonical data outside the route.
		// The route drew no world record in any of these views, which is what the stat counts. A paged world has no such copy.
		MESSAGE("refused whole world without objects: lit in ", world_lit, " of ", frames, " views, route_uid ", stats.get("route_uid", "?"),
				", backend ", stats.get("instance_backend_policy", "?"), ", resident_direct_entries ", stats.get("resident_direct_entries", -1),
				", route world records ", state.hlod_world_draw_records);
		CHECK(state.hlod_world_draw_records == 0);
	}
	CHECK_MESSAGE(state.hlod_world_absent_frames - absent == uint64_t(frames), "hlod_world_absent_frames +", state.hlod_world_absent_frames - absent,
			" in ", frames, " main views of a refused world");
}

// `p_count` large splats in a row 4 m in front of the default camera: a small world seen up close, whose overlap demand per leaf is far
// above the seed's 50 records (gs_hlod_bundle::world_overlap_seed_records).
static Ref<GaussianSplatWorld> close_wall_world(uint32_t p_count) {
	Ref<GaussianData> data;
	data.instantiate();
	LocalVector<Gaussian> splats;
	splats.resize(p_count);
	for (uint32_t i = 0; i < splats.size(); ++i) {
		splats[i].position = Vector3(-1.0f + 2.0f * float(i) / float(MAX(p_count - 1, 1u)), 0.0f, -4.0f);
		splats[i].scale = Vector3(0.75f, 0.75f, 0.75f);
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

// #2063 as it comes up in a game: the record storage grows for a large view that is close to the world, nothing is grown by hand. The
// budget is the lowest one whose price the world fits, and the route holds more than that. The world stays in every frame, and the same
// budget is taken once the view needs less: also when it becomes smaller in the very frame in which the budget is lowered again.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a lower budget does not darken a whole world after a large close view (#2063)") {
	GS_ROUTE_BUDGET_PREAMBLE();
	using namespace gs_hlod_budget;
	settings.budget.set(0);
	Scene scene(false, true);
	scene.add_world(close_wall_world(256));
	const Ref<GaussianSplatRenderer> renderer = scene.renderer();
	TestGaussianSplatting::GsTestPresentTarget large(Size2i(1920, 1080)), small(Size2i(640, 360));
	if (renderer.is_null() || !large.is_valid() || !small.is_valid()) { FAIL("no renderer or no target"); return; }
	View large_view(large), small_view(small);
	large_view.scene.cam_projection.set_perspective(70.0f, 16.0f / 9.0f, 0.1f, 100.0f);
	small_view.scene.cam_projection = large_view.scene.cam_projection;
	View *view = &large_view;
	auto &state = renderer->get_resource_state();
	const auto &ledger = state.hlod_route_ledger;
	const auto draws = [&]() {
		scene.tree->process(0.0);
		renderer->render_scene_instance(&view->render);
		advance_device_frame();
		return state.hlod_frame_active && state.hlod_world_draw_records > 0;
	};
	int64_t mb = 0;
	const auto grown = TestGaussianSplatting::gs_pump_until([&]() {
		if (!draws() || state.hlod_world_admission != WorldAdmission::WHOLE || state.hlod_streaming || ledger.retiring_bytes()) { return false; }
		mb = 0;
		while (++mb < 1024 && renderer->admit_hlod_world(state.hlod_snapshot, renderer->get_max_splats(), mb).kind != WorldAdmission::WHOLE) {}
		return ledger.live_bytes() > uint64_t(mb) * MIB;
	});
	if (!grown.ready()) { FAIL("the route never held more than the lowest budget of the world: ", mb, " MiB, live ", ledger.live_bytes(), ", ", state.hlod_reason, " ", grown.describe()); return; }
	const uint64_t old_g = state.hlod_budget_g_bytes, refusals = state.hlod_budget_change_refusals;
	const int window = int(rd->get_frame_delay()) + 2 + 2 * int(gs_hlod_route_policy::BRAKE_BACKOFF.max_wait);
	const auto dark_frames = [&]() {
		int dark = 0;
		for (int i = 0; i < window; ++i) { dark += draws() ? 0 : 1; }
		return dark;
	};
	MESSAGE("lowest budget ", mb, " MiB, live ", ledger.live_bytes() / MIB, " MiB, G ", old_g / MIB, " MiB");
	settings.budget.set(mb);
	const int dark_large = dark_frames();
	CHECK_MESSAGE(dark_large == 0, "large view: ", dark_large, " of ", window, " frames dark, ", state.hlod_reason);
	CHECK(state.hlod_budget_change_refusals == refusals + 1);
	CHECK(state.hlod_budget_g_bytes == old_g);

	settings.budget.set(0);
	CHECK(draws());
	view = &small_view;
	settings.budget.set(mb);
	const int dark_small = dark_frames();
	CHECK_MESSAGE(dark_small == 0, "smaller view: ", dark_small, " of ", window, " frames dark, ", state.hlod_reason);
	CHECK_MESSAGE(state.hlod_budget_g_bytes == uint64_t(mb) * MIB, "the smaller view did not get the budget: G ", state.hlod_budget_g_bytes / MIB, " MiB, ", state.hlod_budget_change_last_refusal);
	CHECK(ledger.total() <= state.hlod_budget_g_bytes);

	// Two views of one frame that fill the grid of an earlier one in one direction each: it never counts as spare. A budget that does
	// not fit is still refused, once, and not asked for again in every frame.
	struct Pair {
		const char *name;
		Size2i first, second;
	};
	for (const Pair &pair : { Pair{ "two halves", Size2i(320, 360), Size2i(320, 360) }, Pair{ "a wide and a high view", Size2i(640, 180), Size2i(320, 360) } }) {
		settings.budget.set(0);
		for (int i = 0; i < 4; ++i) { CHECK(draws()); }
		TestGaussianSplatting::GsTestPresentTarget first(pair.first), second(pair.second);
		if (!first.is_valid() || !second.is_valid()) { FAIL("no target for ", pair.name); return; }
		View views[] = { View(first), View(second) };
		const auto dark_views = [&]() {
			int dark = 0;
			scene.tree->process(0.0);
			for (View &each : views) {
				renderer->render_scene_instance(&each.render);
				dark += state.hlod_frame_active && state.hlod_world_draw_records > 0 ? 0 : 1;
			}
			advance_device_frame();
			return dark;
		};
		int dark = 0;
		for (int i = 0; i < 8; ++i) { dark += dark_views(); }
		const Vector2i full(small.get_size());
		if (state.hlod_view_extent.allocated != full || state.hlod_view_extent.drawn == full || state.hlod_budget_g_bytes != old_g) {
			FAIL(pair.name, ": premise: grid ", String(state.hlod_view_extent.allocated), ", view ", String(state.hlod_view_extent.drawn), ", G ", state.hlod_budget_g_bytes);
			return;
		}
		const uint64_t refused_before = state.hlod_budget_change_refusals;
		settings.budget.set(1);
		for (int i = 0; i < 4; ++i) { dark += dark_views(); }
		const uint64_t refused_soon = state.hlod_budget_change_refusals - refused_before;
		for (int i = 0; i < 40; ++i) { dark += dark_views(); }
		CHECK_MESSAGE(refused_soon == 1, pair.name, ": ", refused_soon, " refusals in 4 frames");
		CHECK_MESSAGE(state.hlod_budget_change_refusals == refused_before + 1, pair.name, ": ", state.hlod_budget_change_refusals - refused_before, " refusals in 44 frames");
		CHECK_MESSAGE(dark == 0, pair.name, ": ", dark, " dark views, ", state.hlod_reason);
		CHECK(state.hlod_budget_g_bytes == old_g);
	}
}

// Leaves of the two +10 % window cases. The window has to be wider than their search resolution (16 KiB, about 6800 records
// of demand at 24 B each). Five leaves reached that only through the overestimate of a close node before #1734.
static constexpr uint32_t WINDOW_WALL_LEAVES = 40;

// The kind the renderer's admission gives `p_snapshot` under the route limit `p_g` (test override; 0 clears it).
static gs_hlod_budget::WorldAdmission probe_kind(const Ref<GaussianSplatRenderer> &p_renderer, const Ref<GaussianSplatHlodRuntimeData> &p_snapshot, uint64_t p_g) {
	p_renderer->test_set_hlod_route_limit_override(int64_t(p_g));
	return p_renderer->admit_hlod_world(p_snapshot, p_renderer->get_max_splats()).kind;
}

// Review P-m6 (plan section 2.3): R_F = max(the seed, the measured demand). A world whose overlap demand exceeds the seed it
// was admitted with re-admits under the same G with the measured peak: R_F, the storage and the record cap follow, and the
// world draws. Before, R_F held the storage below every frontier of such a world: hlod_bootstrap_infeasible in every frame
// (the RouteSHSceneTree and #1089 shadow cases, 7b67017a932). Under a G with no room for the larger R_F the re-admission is
// refused and counted, and R_F bounds the storage: it never grows to the demand.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: an overlap demand above R_F re-admits the world, or is bounded at R_F") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !SceneTree::get_singleton()->get_root() || !ProjectSettings::get_singleton()) {
		FAIL("WorldSceneTree GPU harness required");
		return;
	}
	const Size2i size(256, 256);
	TestGaussianSplatting::GsTestPresentTarget target(size);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(true); // The object keeps the shared renderer while the world is replaced below.
	scene.add_world(close_wall_world(5));
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	struct ClearOverride {
		Ref<GaussianSplatRenderer> renderer;
		~ClearOverride() { renderer->test_set_hlod_route_limit_override(0); }
	} clear_override{ renderer };
	View view(target);
	const auto &state = renderer->get_resource_state();
	const uint64_t readmissions = state.hlod_overlap_readmissions;
	const uint64_t rf_bound_first = state.hlod_overlap_rf_bound_frames;
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure, " (overlap re-admissions ", state.hlod_overlap_readmissions - readmissions, ", refused ", state.hlod_overlap_readmission_refusals, ")"); return; }
	REQUIRE(state.hlod_world_admission == gs_hlod_budget::WorldAdmission::WHOLE);
	const uint64_t seed_records = uint64_t(5) * gs_hlod_bundle::WORLD_OVERLAP_RECORDS_PER_LEAF;
	const uint64_t peak = state.hlod_overlap_demand_peak_records;
	REQUIRE_MESSAGE(peak > seed_records, "premise: the close-up demand ", peak, " records is not above the seed ", seed_records);
	CHECK_MESSAGE(state.hlod_overlap_readmissions > readmissions, "the demand above R_F did not re-admit the world");
	// Review P-L2 (PR #1677 round 1): a later peak re-admits only above +10 % of the last re-admitted one. No tolerance here:
	// either R_F holds the measured peak, or every frame whose demand was above R_F was bounded at R_F and counted by name
	// (hlod_overlap_rf_bound_frames). Mutation: a demand above R_F that is neither re-admitted nor bounded is red.
	const bool rf_holds_peak = state.hlod_budget_classes.overlap_records >= peak;
	MESSAGE("R_F after re-admission: ", state.hlod_budget_classes.overlap, " B, demand peak ", peak, " records (",
			gs_hlod_budget::overlap_storage_bytes(peak, state.hlod_budget_classes.inputs.overlap_sort), " B), bounded frames +", state.hlod_overlap_rf_bound_frames - rf_bound_first);
	CHECK_MESSAGE((rf_holds_peak || state.hlod_overlap_rf_bound_frames > rf_bound_first), "R_F ", state.hlod_budget_classes.overlap,
			" B below the demand peak ", peak, " records and no frame bounded at R_F");
	const Ref<TileRenderer> tile = renderer->get_tile_renderer();
	if (tile.is_null()) { FAIL("the renderer has no tile renderer"); return; }
	// The +10 % window is skipped by the re-admission, so R_F must hold it: a demand above the re-admitted peak but within
	// +10 % is neither re-admitted nor refused, and an R_F of the bare peak bounded it for good (GS-COMBINED-1 variant B on
	// PR #1677: the world cut held at the record cap, 41994 of 92524 splats, hlod_overlap_rf_bound_frames in every frame
	// with no refusal). Up to the overlap clamp (the configured cap); G here is far above a quarter of this R_F.
	const uint64_t readmitted = state.hlod_overlap_readmit_peak_records;
	REQUIRE_MESSAGE(readmitted > seed_records, "premise: no re-admitted peak above the seed (", readmitted, " records)");
	const uint64_t window = MIN<uint64_t>(gs_hlod_budget::sat_add(readmitted, readmitted / 10u), UINT32_MAX);
	const uint64_t window_records = tile->clamp_hlod_overlap_records(uint32_t(window));
	CHECK_MESSAGE(state.hlod_budget_classes.overlap_records >= window_records, "R_F ",
			state.hlod_budget_classes.overlap_records, " records does not hold the re-admission's +10 % window (",
			readmitted, " -> ", window_records, " records): a demand in it is bounded without a re-admission or a refusal");
	CHECK_MESSAGE(uint64_t(tile->get_allocated_overlap_capacity()) > seed_records, "storage ", tile->get_allocated_overlap_capacity());
	CHECK(lit_pixels_in_rows(target, 0, size.y) > 0);

	// Bounded: a denser close-up world (20 leaves) whose demand is above the storage the first one left (the storage never
	// shrinks), under the smallest G that admits it at its seed (a new snapshot has no measured demand) plus half the bytes
	// the first world's demand added to R_F. Its own, larger demand does not fit that G: the re-admission is refused.
	const uint64_t storage_before = tile->get_allocated_overlap_capacity();
	scene.remove_world();
	const Ref<GaussianSplatWorld> tight_world = close_wall_world(20);
	REQUIRE(tight_world->bake_hlod() == OK);
	Ref<GaussianSplatHlodRuntimeData> snapshot;
	String reason;
	REQUIRE(tight_world->capture_hlod_runtime_snapshot(snapshot, reason) == OK);
	uint64_t lo = 0, hi = state.hlod_budget_g_bytes;
	REQUIRE(probe_kind(renderer, snapshot, hi) != gs_hlod_budget::WorldAdmission::REFUSED);
	while (hi - lo > 4096) {
		const uint64_t mid = lo + (hi - lo) / 2;
		(probe_kind(renderer, snapshot, mid) == gs_hlod_budget::WorldAdmission::REFUSED ? lo : hi) = mid;
	}
	const gs_hlod_budget::OverlapSort &overlap_sort = state.hlod_budget_classes.inputs.overlap_sort;
	const uint64_t extra = gs_hlod_budget::overlap_storage_bytes(peak, overlap_sort) - gs_hlod_budget::overlap_storage_bytes(seed_records, overlap_sort);
	const uint64_t tight_g = hi + extra / 2;
	renderer->test_set_hlod_route_limit_override(int64_t(tight_g));
	const uint64_t refusals = state.hlod_overlap_readmission_refusals;
	const uint64_t bound = state.hlod_overlap_rf_bound_frames;
	scene.add_world(tight_world);
	REQUIRE_MESSAGE(scene.renderer() == renderer, "premise: the replacement world draws on another renderer");
	REQUIRE_MESSAGE(state.hlod_world_admission != gs_hlod_budget::WorldAdmission::REFUSED, "premise: the world is refused at G ", tight_g);
	int frames = 0;
	const auto pumped = TestGaussianSplatting::gs_pump_until([&]() {
		render_frame(scene.tree, renderer, target, view);
		return ++frames >= 30;
	}, TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, 29);
	CHECK_MESSAGE(pumped.ready(), pumped.describe());
	const uint64_t tight_peak = state.hlod_overlap_demand_peak_records;
	MESSAGE("R_F bound: G ", tight_g, " B (admits at ", hi, "), R_F ", state.hlod_budget_classes.overlap, " B, demand ", tight_peak,
			" records (first world ", peak, "), storage ", tile->get_allocated_overlap_capacity(), " records (before ", storage_before,
			"), reason ", state.hlod_reason);
	REQUIRE_MESSAGE(tight_peak > storage_before, "premise: the denser world's demand ", tight_peak, " is not above the storage ", storage_before);
	CHECK_MESSAGE(state.hlod_overlap_readmission_refusals > refusals, "the re-admission was not refused under the tight G");
	CHECK_MESSAGE(state.hlod_overlap_rf_bound_frames > bound, "no frame was bounded at R_F");
	CHECK_MESSAGE(uint64_t(tile->get_allocated_overlap_capacity()) < tight_peak, "the storage grew to the demand ", tight_peak,
			" records above R_F ", state.hlod_budget_classes.overlap_records);
}

// Review S2 (PR #1677, final round; game renderer first): R_F prices the measured overlap peak with the +10 % the re-admission
// skips. Under a G that holds the bare peak but not the window, a fresh admission (a G change, a re-pricing, a reload) must
// not refuse a world that can draw: it is admitted at the bare peak (bounded there, as before the window), counted
// (hlod_overlap_window_fallbacks), and draws. Refused only when even the bare peak does not fit. Mutation: the window
// priced as a requirement (fd6d6e30586) refuses the world at this G: red.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a world whose bare overlap peak fits G but not its +10 % window is admitted at the peak and draws") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !SceneTree::get_singleton()->get_root() || !ProjectSettings::get_singleton()) {
		FAIL("WorldSceneTree GPU harness required");
		return;
	}
	const Size2i size(256, 256);
	TestGaussianSplatting::GsTestPresentTarget target(size);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(true);
	scene.add_world(close_wall_world(WINDOW_WALL_LEAVES));
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	struct ClearOverride {
		Ref<GaussianSplatRenderer> renderer;
		~ClearOverride() { renderer->test_set_hlod_route_limit_override(0); }
	} clear_override{ renderer };
	View view(target);
	const auto &state = renderer->get_resource_state();
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const Ref<TileRenderer> tile = renderer->get_tile_renderer();
	if (tile.is_null()) { FAIL("the renderer has no tile renderer"); return; }
	const Ref<GaussianSplatHlodRuntimeData> snapshot = state.hlod_snapshot;
	REQUIRE(snapshot.is_valid());
	const uint64_t seed_records = uint64_t(WINDOW_WALL_LEAVES) * gs_hlod_bundle::WORLD_OVERLAP_RECORDS_PER_LEAF;
	const uint64_t peak = state.hlod_overlap_demand_peak_records;
	REQUIRE_MESSAGE(peak > seed_records, "premise: the close-up demand ", peak, " records is not above the seed ", seed_records);
	const uint64_t window_records = tile->clamp_hlod_overlap_records(uint32_t(MIN<uint64_t>(gs_hlod_budget::sat_add(peak, peak / 10u), UINT32_MAX)));
	const uint64_t bare_records = tile->clamp_hlod_overlap_records(uint32_t(MIN<uint64_t>(peak, UINT32_MAX)));
	const gs_hlod_budget::OverlapSort &overlap_sort = state.hlod_budget_classes.inputs.overlap_sort;
	const uint64_t window_bytes = gs_hlod_budget::overlap_storage_bytes(window_records, overlap_sort) - gs_hlod_budget::overlap_storage_bytes(bare_records, overlap_sort);
	REQUIRE_MESSAGE(window_bytes > 16384u, "premise: the window ", window_bytes, " B is below the search resolution");
	const auto decide = [&](uint64_t p_g) {
		renderer->test_set_hlod_route_limit_override(int64_t(p_g));
		return renderer->admit_hlod_world(snapshot, renderer->get_max_splats());
	};
	// The smallest G whose admission holds the whole window.
	const auto holds_window = [&](uint64_t p_g) {
		const gs_hlod_budget::WorldDecision d = decide(p_g);
		return d.kind != gs_hlod_budget::WorldAdmission::REFUSED && d.classes.overlap_records >= window_records;
	};
	uint64_t lo = 0, hi = state.hlod_budget_g_bytes;
	REQUIRE_MESSAGE(holds_window(hi), "premise: the installed G does not hold the window");
	while (hi - lo > 4096) {
		const uint64_t mid = lo + (hi - lo) / 2;
		(holds_window(mid) ? hi : lo) = mid;
	}
	// Half the window's bytes below it: the bare peak fits (F is smaller by the window), the window does not.
	const uint64_t tight_g = hi - window_bytes / 2;
	const uint64_t fallbacks = state.hlod_overlap_window_fallbacks;
	const gs_hlod_budget::WorldDecision decision = decide(tight_g);
	MESSAGE("S2: peak ", peak, " records, window ", window_records, " records; the window fits from G ", hi, " B; at G ", tight_g, " B: ",
			String(gs_hlod_budget::world_admission_name(decision.kind)), ", R_F ", decision.classes.overlap_records, " records");
	REQUIRE_MESSAGE(decision.kind != gs_hlod_budget::WorldAdmission::REFUSED, "a world whose bare overlap peak fits G ", tight_g,
			" B was refused for the +10 % window");
	CHECK(decision.classes.overlap_records < window_records);
	CHECK(decision.classes.overlap_records >= bare_records);
	CHECK_MESSAGE(state.hlod_overlap_window_fallbacks > fallbacks, "the fallback to the bare peak was not counted");
	renderer->apply_hlod_world_admission(snapshot, decision);
	int frames = 0;
	FrameLight light;
	const auto drawn = TestGaussianSplatting::gs_pump_until([&]() {
		light = render_frame(scene.tree, renderer, target, view);
		++frames;
		return state.hlod_frame_active && state.hlod_world_draw_records > 0 && lit_pixels_in_rows(target, 0, size.y) > 0;
	}, TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, 59);
	CHECK_MESSAGE(drawn.ready(), "the world admitted at the bare peak did not draw under G ", tight_g, " B (reason ", state.hlod_reason,
			", frames ", frames, ") ", drawn.describe());
}

// ---------------------------------------------------------------------------------------------------------------------------
// Lane G (route correctness after the audit of master 16404c3f0b2).
// ---------------------------------------------------------------------------------------------------------------------------

// The candidate-attempt bound of a backoff series (1, 2, 4 ... publication attempts between candidate attempts).
static uint64_t backoff_log2_bound(uint64_t p_n) {
	uint64_t bound = 1;
	while (p_n > 1) {
		p_n >>= 1;
		++bound;
	}
	return bound;
}

// `p_count` small splats in a grid (an object asset whose region, scratch and splat reserve weigh in O and F).
static Ref<GaussianSplatAsset> object_asset_of(uint32_t p_count) {
	Ref<GaussianSplatAsset> asset;
	asset.instantiate();
	asset->set_splat_count(p_count);
	PackedFloat32Array positions, scales, rotations, dc, opacity;
	positions.resize(p_count * 3);
	scales.resize(p_count * 3);
	rotations.resize(p_count * 4);
	dc.resize(p_count * 3);
	opacity.resize(p_count);
	const uint32_t columns = 256;
	for (uint32_t i = 0; i < p_count; ++i) {
		positions.set(i * 3 + 0, 0.001f * float(i % columns));
		positions.set(i * 3 + 1, 0.001f * float(i / columns));
		positions.set(i * 3 + 2, 0.0f);
		for (int a = 0; a < 3; ++a) {
			scales.set(i * 3 + a, 0.01f);
			dc.set(i * 3 + a, 1.0f);
		}
		rotations.set(i * 4 + 0, 0.0f);
		rotations.set(i * 4 + 1, 0.0f);
		rotations.set(i * 4 + 2, 0.0f);
		rotations.set(i * 4 + 3, 1.0f);
		opacity.set(i, 6.0f);
	}
	asset->set_positions(positions);
	asset->set_scales(scales);
	asset->set_rotations(rotations);
	asset->set_sh_dc_coefficients(dc);
	asset->set_opacity_logits(opacity);
	return asset;
}

// Lane G item 1 (audit A2-3): a FRAME_OVER_BUDGET hold applies to the light views of the held frame as it applies to the main
// view: their world cuts select against the device headroom plus the route's retiring bytes. The publication names the hold
// by its own attempt; the light views compared it with the renderer's frame counter, another clock, so a held frame's light
// views selected without the retiring bytes (shadow casters refused in a frame that draws) and an unheld one could match by
// accident. The retiring bytes are injected into the route's ledger (the entry a release makes), as N-c4-3 does.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: the light views of a held frame select with its retiring bytes, and only of a held frame") {
	GS_ROUTE_BUDGET_PREAMBLE();
	Scene scene(false);
	scene.add_world(wall_world());
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	auto &state = renderer->get_resource_state();
	// The two clocks apart, as in a running game: an empty brake series publishes in frames the renderer skips (its frame
	// counter stands still while the publication attempts count on). A fresh renderer has them equal, and a comparison of
	// the wrong clock passes by accident.
	{
		struct Disarm {
			Ref<GaussianSplatRenderer> renderer;
			~Disarm() { renderer->test_set_hlod_publication_failure(0); }
		} disarm{ renderer };
		renderer->test_set_hlod_publication_failure(1);
		scene.remove_world();
		scene.add_world(wall_world());
		if (scene.renderer() != renderer) { FAIL("the replacement world obtained another renderer"); return; }
		for (int i = 0; i < 8; ++i) { render_frame(scene.tree, renderer, target, view); }
	}
	const String back = pump_until_active(scene.tree, renderer, view);
	if (!back.is_empty()) { FAIL(back); return; }
	REQUIRE_MESSAGE(renderer->get_frame_state().frame_counter != state.hlod_route_clock.attempts(), "premise: the renderer frame ",
			renderer->get_frame_state().frame_counter, " and the publication attempt ", state.hlod_route_clock.attempts(), " did not come apart");
	const uint64_t held = state.hlod_frame_over_budget_held_frames;
	state.hlod_route_ledger.retire_bytes(state.hlod_budget_g_bytes, gs_hlod_route_clock::DeviceFrame(rd->get_captured_timestamps_frame()));
	const uint64_t retiring = state.hlod_route_ledger.retiring_bytes();
	REQUIRE_MESSAGE(retiring > 0, "premise: no retiring bytes were injected");
	// Control: the last publication did not hold; the retiring bytes are held against its light views.
	const uint64_t unheld_budget = renderer->hlod_light_view_physical_budget();
	CHECK_MESSAGE(unheld_budget == state.device_vram_ledger.headroom(), "a frame that was not held gave its light views ", unheld_budget,
			" B, the headroom is ", state.device_vram_ledger.headroom(), " B (retiring ", retiring, " B)");
	// The held frame: published and drawn, its light views asked before the device frame ends (the retiring bytes still stand).
	scene.tree->process(0.0);
	if (!target.clear_to_black()) { FAIL("present target could not be cleared"); return; }
	renderer->render_scene_instance(&view.render);
	REQUIRE_MESSAGE(state.hlod_frame_over_budget_held_frames == held + 1, "premise: the frame was not held (action ", state.hlod_emergency_brake_action,
			", reason ", state.hlod_reason, ")");
	REQUIRE_MESSAGE(state.hlod_route_ledger.retiring_bytes() > 0, "premise: the retiring bytes expired within the held frame");
	const uint64_t expected = gs_hlod_budget::sat_add(state.device_vram_ledger.headroom(), state.hlod_route_ledger.retiring_bytes());
	const uint64_t held_budget = renderer->hlod_light_view_physical_budget();
	MESSAGE("light-view budget: held ", held_budget, " B, expected ", expected, " B (headroom ", state.device_vram_ledger.headroom(), " B, retiring ",
			state.hlod_route_ledger.retiring_bytes(), " B); renderer frame ", renderer->get_frame_state().frame_counter, ", publication attempt ",
			state.hlod_route_clock.attempts());
	CHECK_MESSAGE(held_budget == expected, "the light views of the held frame selected against ", held_budget, " B, the main view against ", expected, " B");
	advance_device_frame();
}

// Lane G item 2 (audit A2-1): the brake latch backs off in publication attempts while the cause stands. Its key held the
// director's row generation, which every transform update and frustum flip moves: an animated object restarted the backoff
// in every attempt, and a standing brake rebuilt its candidate every frame. The object moves in every frame of the measured
// phase; the candidate attempts (counted by the publisher, hlod_brake_candidate_attempts) must stay within the backoff.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a moving object does not restart the brake backoff") {
	GS_ROUTE_BUDGET_PREAMBLE();
	Scene scene(true);
	scene.add_world(wall_world());
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null() || !scene.object) { FAIL("World3D did not obtain its shared renderer"); return; }
	GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
	if (!director) { FAIL("no scene director"); return; }
	View view(target);
	const auto &state = renderer->get_resource_state();
	const auto active = TestGaussianSplatting::gs_pump_until([&]() {
		const FrameLight light = render_frame(scene.tree, renderer, target, view);
		return state.hlod_frame_active && light.world > 0 && light.object > 0;
	});
	if (!active.ready()) { FAIL("the world and the object never drew (reason ", state.hlod_reason, ") ", active.describe()); return; }
	struct ClearOverride {
		Ref<GaussianSplatRenderer> renderer;
		~ClearOverride() { renderer->test_set_hlod_route_limit_override(0); }
	} clear_override{ renderer };
	constexpr int FRAMES = 64;
	// Settle: the route over its limit by one byte, the object still; the first brake series (and any grid release) runs.
	renderer->test_set_hlod_route_limit_override(int64_t(state.hlod_route_ledger.live_bytes()) - 1);
	for (int i = 0; i < FRAMES; ++i) { render_frame(scene.tree, renderer, target, view); }
	// Measured: the same limit, the object moving in every frame.
	renderer->test_set_hlod_route_limit_override(int64_t(state.hlod_route_ledger.live_bytes()) - 1);
	const uint64_t publications = state.hlod_route_clock.attempts();
	const uint64_t candidates = state.hlod_brake_candidate_attempts;
	const uint64_t brakes = state.hlod_emergency_brake_frames;
	const uint64_t generation = director->get_instance_generation_for_renderer(renderer.ptr());
	uint32_t max_streak = 0;
	for (int i = 0; i < FRAMES; ++i) {
		scene.object->set_position(Vector3(-0.15f + (i % 2 ? 0.01f : 0.0f), -1.5f, -4.0f));
		render_frame(scene.tree, renderer, target, view);
		max_streak = MAX(max_streak, state.hlod_brake_latch_streak);
	}
	const uint64_t series_publications = state.hlod_route_clock.attempts() - publications;
	const uint64_t series_candidates = state.hlod_brake_candidate_attempts - candidates;
	MESSAGE("moving object under a standing brake: ", series_candidates, " candidate attempts in ", series_publications, " publication attempts (bound ",
			backoff_log2_bound(series_publications), "), brakes +", state.hlod_emergency_brake_frames - brakes, ", streak max ", max_streak, ", brake ",
			state.hlod_emergency_brake_reason, " (", state.hlod_emergency_brake_action, "), row generation +",
			director->get_instance_generation_for_renderer(renderer.ptr()) - generation);
	REQUIRE_MESSAGE(series_publications >= uint64_t(FRAMES), "premise: only ", series_publications, " publication attempts in ", FRAMES, " frames");
	REQUIRE_MESSAGE(director->get_instance_generation_for_renderer(renderer.ptr()) != generation, "premise: the moving object did not move the row generation");
	REQUIRE_MESSAGE((state.hlod_emergency_brake_frames > brakes && state.hlod_brake_latch_streak > 0), "premise: no brake stood over the series (reason ",
			state.hlod_reason, ")");
	CHECK_MESSAGE(series_candidates <= backoff_log2_bound(series_publications), series_candidates, " candidate attempts in ", series_publications,
			" publication attempts while the object moved (the backoff allows ", backoff_log2_bound(series_publications), ")");
}

// PR 1.1 (renderer/hlod_route_clock.h): the brake latch waits in publication attempts, one per main view. Two views per frame
// wait the same numbers of attempts (1, 2, 4 ...) as one view, so half the frames; that is unchanged by the typed clock. A
// wait may end at its due attempt, never before it.
// Mutation: the due attempt measured in frame_counter (it stands still through the empty brake). Red: no second candidate.
// The third arm only reports: two views of different sizes. The latch key holds the size of the one view the attempt asks for,
// so the count is expected to be higher there; a view set in the fingerprint is PR 1.3, which turns the number into a check.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: the brake backoff waits the same attempts with one and with two views per frame") {
	GS_ROUTE_BUDGET_PREAMBLE();
	const Size2i other_size(VIEW_SIZE.x * 2, VIEW_SIZE.y * 2);
	TestGaussianSplatting::GsTestPresentTarget other(other_size);
	if (!other.is_valid()) { FAIL("present target: ", other.get_failure()); return; }
	struct Arm {
		int views;
		bool two_sizes;
	};
	for (const Arm arm : { Arm{ 1, false }, Arm{ 2, false }, Arm{ 2, true } }) {
		const int views = arm.views;
		Scene scene(false);
		scene.add_world(wall_world());
		Ref<GaussianSplatRenderer> renderer = scene.renderer();
		if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
		View view(target);
		View other_view(other);
		const String failure = pump_until_active(scene.tree, renderer, view);
		if (!failure.is_empty()) { FAIL(views, " views: ", failure); return; }
		const auto &state = renderer->get_resource_state();
		struct Disarm {
			Ref<GaussianSplatRenderer> renderer;
			~Disarm() { renderer->test_set_hlod_publication_failure(0); }
		} disarm{ renderer };
		// The replacement world's candidate fails its sort allocation in every attempt: nothing to hold, every brake is empty.
		renderer->test_set_hlod_publication_failure(1);
		scene.remove_world();
		scene.add_world(wall_world());
		if (scene.renderer() != renderer) { FAIL("the replacement world obtained another renderer"); return; }
		constexpr int FRAMES = 64;
		const uint64_t first_attempt = state.hlod_route_clock.attempts();
		LocalVector<uint64_t> candidates; // The attempts that tried a candidate.
		for (int i = 0; i < FRAMES; ++i) {
			scene.tree->process(0.0);
			for (int v = 0; v < views; ++v) {
				const uint64_t before = state.hlod_brake_candidate_attempts;
				renderer->render_scene_instance(&(arm.two_sizes && v == 1 ? other_view : view).render);
				if (state.hlod_brake_candidate_attempts != before) { candidates.push_back(state.hlod_route_clock.attempts()); }
			}
			advance_device_frame();
		}
		CHECK_MESSAGE(state.hlod_route_clock.attempts() - first_attempt == uint64_t(FRAMES * views), "one attempt per view and frame");
		if (arm.two_sizes) {
			CHECK_MESSAGE(!candidates.is_empty(), "premise: no candidate was tried");
			MESSAGE("MEASURE two view sizes under a standing brake: ", candidates.size(), " candidate attempts in ", FRAMES * views,
					" publication attempts (one size: at most ", backoff_log2_bound(uint64_t(FRAMES * views)), "), latch streak ", state.hlod_brake_latch_streak,
					", reason ", state.hlod_reason);
			continue;
		}
		if (candidates.size() < 6u) {
			FAIL(views, " views: only ", candidates.size(), " candidate attempts in ", FRAMES * views, " attempts");
			return;
		}
		String gaps;
		for (uint32_t i = 1; i < candidates.size(); ++i) {
			gaps += vformat("%d ", int64_t(candidates[i] - candidates[i - 1]));
			CHECK_MESSAGE(candidates[i] - candidates[i - 1] == uint64_t(gs_hlod_budget::brake_backoff_frames(i)), views, " views: wait ", i, " took ",
					candidates[i] - candidates[i - 1], " attempts, the backoff is ", gs_hlod_budget::brake_backoff_frames(i));
		}
		MESSAGE("brake backoff, ", views, " views: waits ", gaps, "attempts in ", FRAMES, " frames");
	}
}

// Lane G item 4 (audit Codex-4): G binds a scene of node instances only. A fresh renderer with no world read G from
// route_vram_budget_mb only through a world admission, so a nodes-only scene priced with the device limit L whatever the
// setting said. The real setting, no test override.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a fresh renderer with node instances only prices with the route budget setting") {
	GS_ROUTE_BUDGET_PREAMBLE();
	const uint64_t l = DeviceVramLedger::gs_limit_for_device(rd->get_device_memory_budget(), GaussianSplatHlodRuntimeData::UNKNOWN_HEAP_GS_BYTE_LIMIT);
	const int64_t setting_mb = 2048;
	const uint64_t g = uint64_t(setting_mb) * gs_hlod_budget::MIB;
	REQUIRE_MESSAGE(l > g, "premise: the device limit L ", l, " B is not above the setting ", g, " B");
	settings.budget.set(setting_mb);
	Scene scene(true, true); // A World3D of its own: a fresh renderer that never saw a world.
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("the object did not obtain its renderer"); return; }
	const auto &state = renderer->get_resource_state();
	REQUIRE_MESSAGE(state.hlod_snapshot.is_null(), "premise: the fresh renderer holds a world");
	using RS = GaussianRenderFacadeState::ResourceState;
	View view(target);
	const auto objects = TestGaussianSplatting::gs_pump_until([&]() {
		const FrameLight light = render_frame(scene.tree, renderer, target, view);
		return light.object > 0 && state.hlod_test_priced_limit[RS::HLOD_PRICING_OBJECTS_ONLY] != 0;
	});
	if (!objects.ready()) { FAIL("the objects-only bundle never drew (reason ", state.hlod_reason, ") ", objects.describe()); return; }
	CHECK_MESSAGE(state.hlod_test_priced_limit[RS::HLOD_PRICING_OBJECTS_ONLY] == g, "the objects-only publication priced with ",
			state.hlod_test_priced_limit[RS::HLOD_PRICING_OBJECTS_ONLY], " B; the setting is ", g, " B, L ", l, " B");
	CHECK_MESSAGE(state.hlod_test_priced_limit[RS::HLOD_PRICING_FRAME] == g, "the frame priced with ", state.hlod_test_priced_limit[RS::HLOD_PRICING_FRAME],
			" B; the setting is ", g, " B");
	CHECK_MESSAGE(state.hlod_budget_g_bytes == g, "G ", state.hlod_budget_g_bytes, " B, the setting ", g, " B");
	CHECK(String(renderer->get_render_stats().get("hlod_budget_g_source", "")) == "setting");
}

// Lane G item 5 (audit Codex-6): a world refused because its objects fill G is admitted when they are removed, with neither a
// reload (apply_world) nor a change of G. The refusal promised a retry on a change of the object set, but only a change of the
// G setting re-admitted a refused world. G is the test override, set once before the world is installed and never changed.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a world refused for its objects is admitted when they are removed, without a reload or a G change") {
	GS_ROUTE_BUDGET_PREAMBLE();
	Scene scene(true, true); // The small object keeps the renderer; a fresh one, so nothing of an earlier case is measured.
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("the object did not obtain its renderer"); return; }
	struct ClearOverride {
		Ref<GaussianSplatRenderer> renderer;
		~ClearOverride() { renderer->test_set_hlod_route_limit_override(0); }
	} clear_override{ renderer };
	constexpr uint32_t BIG_SPLATS = 200000;
	GaussianSplatNode3D *big = memnew(GaussianSplatNode3D);
	big->set_splat_asset(object_asset_of(BIG_SPLATS));
	big->set_position(Vector3(0.3f, -1.5f, -4.0f));
	scene.parent->add_child(big);
	struct RemoveBig {
		Scene &scene;
		GaussianSplatNode3D *&big;
		~RemoveBig() {
			if (!big) { return; }
			scene.parent->remove_child(big);
			memdelete(big);
			big = nullptr;
		}
	} remove_big{ scene, big };
	const auto &state = renderer->get_resource_state();
	View view(target);
	const auto objects = TestGaussianSplatting::gs_pump_until([&]() {
		const FrameLight light = render_frame(scene.tree, renderer, target, view);
		return light.object > 0 && state.hlod_instance_region.records >= BIG_SPLATS;
	});
	if (!objects.ready()) { FAIL("the objects never drew (reason ", state.hlod_reason, ", region ", uint64_t(state.hlod_instance_region.records), ") ", objects.describe()); return; }
	// A world of some weight (its whole bundle about a tenth of the large object), so the G chosen below sits well inside the
	// gap between "fits beside the objects" and "fits without them": the frame's measured terms (the view grid, the overlap
	// demand) move F by far less than that gap between the install and the frames after it.
	const Ref<GaussianSplatWorld> world = dense_wall_world(20000);
	if (world.is_null() || world->bake_hlod() != OK) { FAIL("the wall world could not be baked"); return; }
	Ref<GaussianSplatHlodRuntimeData> snapshot;
	String snapshot_reason;
	if (world->capture_hlod_runtime_snapshot(snapshot, snapshot_reason) != OK || snapshot.is_null()) { FAIL("no snapshot: ", snapshot_reason); return; }
	gs_hlod_budget::Classes with_objects;
	probe_classes(renderer, world, with_objects);
	// g0: the objects and the frame fit, the world class is empty. admits: the smallest G that admits the world beside them.
	const uint64_t g0 = uint64_t(g_without_world_class(with_objects));
	uint64_t lo = g0, admits = state.hlod_budget_g_bytes;
	REQUIRE_MESSAGE(probe_kind(renderer, snapshot, admits) != gs_hlod_budget::WorldAdmission::REFUSED, "premise: G ", admits, " does not admit the world");
	while (admits - lo > 4096) {
		const uint64_t mid = lo + (admits - lo) / 2;
		(probe_kind(renderer, snapshot, mid) == gs_hlod_budget::WorldAdmission::REFUSED ? lo : admits) = mid;
	}
	const uint64_t g = g0 + (admits - g0) / 2;
	MESSAGE("objects fill G: O ", with_objects.o, " B, G without a world class ", g0, " B, admitted beside the objects from ", admits, " B; G ", g, " B");
	renderer->test_set_hlod_route_limit_override(int64_t(g));
	scene.add_world(world);
	if (scene.renderer() != renderer) { FAIL("the world obtained another renderer"); return; }
	REQUIRE_MESSAGE(state.hlod_world_admission == gs_hlod_budget::WorldAdmission::REFUSED, "premise: the world was not refused beside the objects at G ", g,
			" (admission ", String(gs_hlod_budget::world_admission_name(state.hlod_world_admission)), ", O ", with_objects.o, ", F ", with_objects.f, ")");
	const auto classes_text = [](const gs_hlod_budget::Classes &c) {
		return vformat("O %d F %d (view %d sort %d fixed %d overlap %d caster %d cpu %d) W %d rows-bytes %d records %d reserve %d", int64_t(c.o), int64_t(c.f),
				int64_t(c.inputs.view_bytes), int64_t(c.inputs.sort_bytes), int64_t(c.inputs.fixed_scratch_bytes), int64_t(c.overlap),
				int64_t(c.inputs.shadow_caster_bytes), int64_t(c.inputs.cpu_view_bytes), int64_t(c.w), int64_t(c.inputs.object_rows_bytes),
				int64_t(c.inputs.object_records), int64_t(c.inputs.splat_reserve));
	};
	MESSAGE("at the refusal: ", classes_text(state.hlod_budget_classes), "; probe: ", classes_text(with_objects));
	for (int i = 0; i < 4; ++i) { render_frame(scene.tree, renderer, target, view); }
	MESSAGE("after 4 frames: ", String(gs_hlod_budget::world_admission_name(state.hlod_world_admission)), " ", classes_text(state.hlod_budget_classes));
	if (state.hlod_world_admission != gs_hlod_budget::WorldAdmission::REFUSED) {
		FAIL("premise: the refusal did not stand with the objects present");
		return;
	}
	const uint64_t applies = state.hlod_world_admissions;
	scene.parent->remove_child(big);
	memdelete(big);
	big = nullptr;
	scene.tree->process(0.0);
	FrameLight light;
	const auto admitted = TestGaussianSplatting::gs_pump_until([&]() {
		light = render_frame(scene.tree, renderer, target, view);
		return state.hlod_world_admission != gs_hlod_budget::WorldAdmission::REFUSED && state.hlod_frame_active && state.hlod_world_draw_records > 0;
	});
	MESSAGE("objects removed: admission ", String(gs_hlod_budget::world_admission_name(state.hlod_world_admission)), " (", state.hlod_world_admission_reason,
			"), admissions +", state.hlod_world_admissions - applies, ", G ", state.hlod_budget_g_bytes, " B (override ", g, " B), reason ", state.hlod_reason,
			", frame active ", state.hlod_frame_active, ", world records ", state.hlod_world_draw_records, ", world rows lit ", light.world, ", objects-only ",
			state.hlod_objects_only, ", route live ", state.hlod_route_ledger.live_bytes(), " B");
	CHECK_MESSAGE(admitted.ready(), "the world stayed refused after its objects were removed (admission ",
			String(gs_hlod_budget::world_admission_name(state.hlod_world_admission)), ", reason ", state.hlod_reason, ") ", admitted.describe());
	CHECK_MESSAGE(state.hlod_budget_g_bytes == g, "G changed: ", state.hlod_budget_g_bytes, " B, set ", g, " B");
}

// Lane G item 6 (audit Codex-8): the re-admission's hysteresis follows the overlap capacity actually admitted. A world
// admitted at its bare overlap peak P (its +10 % window did not fit G, review S2 of PR #1677) holds R_F = P; the re-admission
// skipped every demand up to 1.1 P, so a demand of 1.03 P was bounded at P for good although it fits G. Here the fallback is
// the admission of the re-admitted peak P; the next demand is 3 % above it, inside the old window, and fits G bare.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: after a fallback to the bare overlap peak, a demand inside the skipped window is re-admitted") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd || !SceneTree::get_singleton() || !SceneTree::get_singleton()->get_root() || !ProjectSettings::get_singleton()) {
		FAIL("WorldSceneTree GPU harness required");
		return;
	}
	const Size2i size(256, 256);
	TestGaussianSplatting::GsTestPresentTarget target(size);
	if (!target.is_valid()) { FAIL("present target: ", target.get_failure()); return; }
	DefaultRouteSettings settings;
	ScopedSortDevice manager_device(rd);
	Scene scene(true);
	scene.add_world(close_wall_world(WINDOW_WALL_LEAVES));
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	struct ClearOverride {
		Ref<GaussianSplatRenderer> renderer;
		~ClearOverride() { renderer->test_set_hlod_route_limit_override(0); }
	} clear_override{ renderer };
	View view(target);
	auto &state = renderer->get_resource_state();
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const Ref<TileRenderer> tile = renderer->get_tile_renderer();
	if (tile.is_null()) { FAIL("the renderer has no tile renderer"); return; }
	const Ref<GaussianSplatHlodRuntimeData> snapshot = state.hlod_snapshot;
	REQUIRE(snapshot.is_valid());
	const gs_hlod_budget::OverlapSort &overlap_sort = state.hlod_budget_classes.inputs.overlap_sort;
	const uint64_t peak = state.hlod_overlap_demand_peak_records;
	const uint64_t window_records = tile->clamp_hlod_overlap_records(uint32_t(MIN<uint64_t>(gs_hlod_budget::sat_add(peak, peak / 10u), UINT32_MAX)));
	const uint64_t bare_records = tile->clamp_hlod_overlap_records(uint32_t(MIN<uint64_t>(peak, UINT32_MAX)));
	const uint64_t demand = tile->clamp_hlod_overlap_records(uint32_t(MIN<uint64_t>(peak + peak * 3u / 100u, UINT32_MAX)));
	REQUIRE_MESSAGE((demand > bare_records && demand < window_records), "premise: the demand ", demand, " records is not inside the window (", bare_records,
			", ", window_records, ")");
	const uint64_t window_bytes = gs_hlod_budget::overlap_storage_bytes(window_records, overlap_sort) - gs_hlod_budget::overlap_storage_bytes(bare_records, overlap_sort);
	REQUIRE_MESSAGE(window_bytes > 16384u, "premise: the window ", window_bytes, " B is below the search resolution");
	const auto decide = [&](uint64_t p_g) {
		renderer->test_set_hlod_route_limit_override(int64_t(p_g));
		return renderer->admit_hlod_world(snapshot, renderer->get_max_splats());
	};
	const auto holds_window = [&](uint64_t p_g) {
		const gs_hlod_budget::WorldDecision d = decide(p_g);
		return d.kind != gs_hlod_budget::WorldAdmission::REFUSED && d.classes.overlap_records >= window_records;
	};
	const uint64_t g_installed = state.hlod_budget_g_bytes;
	uint64_t lo = 0, hi = g_installed;
	REQUIRE_MESSAGE(holds_window(hi), "premise: the installed G does not hold the window");
	while (hi - lo > 4096) {
		const uint64_t mid = lo + (hi - lo) / 2;
		(holds_window(mid) ? hi : lo) = mid;
	}
	// Half the window's bytes below it: the bare peak (and a demand 3 % above it) fits, the window does not.
	const uint64_t tight_g = hi - window_bytes / 2;
	const gs_hlod_budget::WorldDecision decision = decide(tight_g);
	REQUIRE_MESSAGE((decision.kind != gs_hlod_budget::WorldAdmission::REFUSED && decision.classes.overlap_records < window_records),
			"premise: at G ", tight_g, " B the world is not admitted at its bare peak (", gs_hlod_budget::world_admission_name(decision.kind), ", R_F ",
			decision.classes.overlap_records, " records)");
	renderer->apply_hlod_world_admission(snapshot, decision);
	// The state the re-admission of the peak leaves when it is the one that fell back.
	state.hlod_overlap_readmit_snapshot = uint64_t(snapshot->get_instance_id());
	state.hlod_overlap_readmit_peak_records = peak;
	REQUIRE_MESSAGE(state.hlod_budget_classes.overlap_records < demand, "premise: R_F ", state.hlod_budget_classes.overlap_records,
			" records already holds the demand ", demand);
	// The demand 3 % above the admitted peak, as the frame's overlap growth records it before it asks for a re-admission.
	state.hlod_overlap_demand_peak_records = demand;
	const uint64_t refusals = state.hlod_overlap_readmission_refusals;
	const bool readmitted = renderer->readmit_hlod_world_for_overlap_demand();
	MESSAGE("after the fallback: peak ", peak, ", demand ", demand, ", window ", window_records, " records; G ", tight_g, " B; re-admitted ", readmitted,
			", R_F ", state.hlod_budget_classes.overlap_records, " records, refusals +", state.hlod_overlap_readmission_refusals - refusals);
	CHECK_MESSAGE(readmitted, "a demand inside the skipped window was not re-admitted after the fallback to the bare peak");
	CHECK_MESSAGE(state.hlod_budget_classes.overlap_records >= demand, "R_F ", state.hlod_budget_classes.overlap_records, " records does not hold the demand ",
			demand, " records that fits G ", tight_g, " B: it is bounded without a re-admission or a refusal");
	// No re-admission per frame: the same demand again is not priced again.
	const uint64_t readmissions = state.hlod_overlap_readmissions;
	CHECK_FALSE(renderer->readmit_hlod_world_for_overlap_demand());
	CHECK(state.hlod_overlap_readmissions == readmissions);

	// Codex review of #1686: a peak admitted below itself (R_F clipped at OVERLAP_MAX_PERCENT of G or at the record cap) is
	// not priced again every frame either. A demand far beyond a quarter of the installed G is admitted clipped once; the
	// same demand again is skipped, and only a demand above its +10 % is priced again.
	const uint64_t g0 = g_installed;
	const gs_hlod_budget::WorldDecision roomy = decide(g0);
	REQUIRE_MESSAGE(roomy.kind == decision.kind, "premise: the world changes kind at G ", g0, " B");
	renderer->apply_hlod_world_admission(snapshot, roomy);
	const uint64_t per_record = MAX<uint64_t>(1u, gs_hlod_budget::overlap_bytes_per_record(overlap_sort));
	const uint64_t clipped_demand = MIN<uint64_t>(g0 / per_record * 2u, UINT32_MAX);
	state.hlod_overlap_demand_peak_records = clipped_demand;
	const bool clipped_admitted = renderer->readmit_hlod_world_for_overlap_demand();
	MESSAGE("clipped peak: demand ", clipped_demand, " records at G ", g0, " B; admitted ", clipped_admitted, ", R_F ",
			state.hlod_budget_classes.overlap_records, " records");
	REQUIRE_MESSAGE((clipped_admitted && state.hlod_budget_classes.overlap_records < clipped_demand),
			"premise: the demand ", clipped_demand, " records was not admitted below itself (R_F ", state.hlod_budget_classes.overlap_records, ")");
	const uint64_t clipped_readmissions = state.hlod_overlap_readmissions;
	const uint64_t clipped_refusals = state.hlod_overlap_readmission_refusals;
	for (int repeat = 0; repeat < 4; ++repeat) {
		CHECK_FALSE_MESSAGE(renderer->readmit_hlod_world_for_overlap_demand(), "the clipped peak was priced again in repeat ", repeat);
	}
	CHECK(state.hlod_overlap_readmissions == clipped_readmissions);
	CHECK(state.hlod_overlap_readmission_refusals == clipped_refusals);
	// Beyond its +10 % the peak is priced again (the suppression is a window, not a latch).
	state.hlod_overlap_demand_peak_records = clipped_demand + clipped_demand / 10u + 1u;
	renderer->readmit_hlod_world_for_overlap_demand();
	CHECK(state.hlod_overlap_readmissions + state.hlod_overlap_readmission_refusals == clipped_readmissions + clipped_refusals + 1u);
}

// Lane G item 7 (audit A1-2): the overlap storage R_F reserves in F is priced at what the overlap sort allocates per record
// (GPUSortingConstants::overlap_sort_total_bytes: keys, values, radix temporaries, histograms; about 28 B at radix 4 and
// 56 B at radix 8), and its growth is charged the same against the headroom. A constant 32 B under-priced radix 8 by
// 24 B per record. Both radix settings; the radix is only read for pricing here (nothing is sorted at radix 8).
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: the overlap storage is priced at what the sort allocates per record, at radix 4 and 8") {
	GS_ROUTE_BUDGET_PREAMBLE();
	struct RestoreRadix {
		uint32_t radix = g_gpu_sorting_config.radix_bits;
		~RestoreRadix() { g_gpu_sorting_config.radix_bits = radix; }
	} restore_radix;
	Scene scene(true);
	scene.add_world(wall_world());
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	View view(target);
	const String failure = pump_until_active(scene.tree, renderer, view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	const Ref<TileRenderer> tile = renderer->get_tile_renderer();
	if (tile.is_null()) { FAIL("the renderer has no tile renderer"); return; }
	const Ref<GaussianSplatWorld> world = baked_wall_world();
	if (world.is_null()) { FAIL("the wall world could not be baked"); return; }
	for (const uint32_t radix : { 4u, 8u }) {
		g_gpu_sorting_config.radix_bits = radix;
		const uint64_t real_per_record = tile->get_hlod_overlap_bytes_per_record();
		gs_hlod_budget::Classes classes;
		probe_classes(renderer, world, classes);
		const uint64_t records = classes.inputs.overlap_records;
		REQUIRE_MESSAGE(records > 0, "premise: no overlap records priced at radix ", radix);
		REQUIRE_MESSAGE(classes.overlap < classes.g / 100u * gs_hlod_budget::OVERLAP_MAX_PERCENT, "premise: R_F is at its cap at radix ", radix);
		MESSAGE("radix ", radix, ": the sort allocates ", real_per_record, " B per overlap record; F prices ", classes.overlap, " B for ", records, " records");
		// What the storage of exactly these records allocates (keys, values, radix temporaries, histograms and bins).
		const uint64_t allocated = tile->get_hlod_overlap_storage_bytes(uint32_t(MIN<uint64_t>(records, UINT32_MAX)));
		CHECK_MESSAGE(classes.overlap >= allocated, "radix ", radix, ": F prices ", classes.overlap, " B for ", records,
				" overlap records, their storage allocates ", allocated, " B");
		// The growth is charged what it allocates: a headroom one byte short of the real cost refuses it (nothing is allocated).
		const uint32_t needed = tile->clamp_hlod_overlap_records(uint32_t(MIN<uint64_t>(uint64_t(tile->get_allocated_overlap_capacity()) * 2u + 4096u, UINT32_MAX)));
		REQUIRE_MESSAGE(needed > tile->get_allocated_overlap_capacity(), "premise: the growth is clamped to the storage at radix ", radix);
		const uint64_t growth_bytes = tile->get_hlod_overlap_storage_bytes(needed);
		const uint64_t short_headroom = growth_bytes - 1u;
		const TileRenderer::HlodOverlapGrowth growth = tile->ensure_hlod_overlap_capacity(needed, needed, short_headroom);
		CHECK_MESSAGE(growth == TileRenderer::HlodOverlapGrowth::REFUSED_HEADROOM, "radix ", radix, ": a growth to ", needed, " records (",
				growth_bytes, " B) was not refused under a headroom of ", short_headroom, " B");
	}
	// Codex review of #1686: a device that cannot run the configured workgroup size sorts at a reduced one, whose histograms
	// are larger. The storage and F are priced at the size the device selects, not at the configured preference.
	g_gpu_sorting_config.radix_bits = 4u;
	{
		const uint32_t reduced = 256u;
		REQUIRE_MESSAGE(g_gpu_sorting_config.workgroup_size > reduced, "premise: the configured workgroup size ", g_gpu_sorting_config.workgroup_size,
				" is not above ", reduced);
		RadixSort::ScopedDeviceLimitsForTesting limits(reduced, reduced, UINT64_MAX);
		CHECK(tile->get_hlod_overlap_sort_workgroup_size() == reduced);
		// A storage of many workgroups (a few records fit one workgroup at either size and allocate the same).
		constexpr uint32_t many = 1u << 20;
		const uint64_t allocated = GPUSortingConstants::overlap_sort_total_bytes(many, 4u, reduced, tile->get_hlod_overlap_sort_key_bits());
		const uint64_t tile_priced = tile->get_hlod_overlap_storage_bytes(many);
		MESSAGE("workgroup ", reduced, ": a storage of ", many, " records allocates ", allocated, " B; the tile prices ", tile_priced, " B");
		CHECK(tile_priced == allocated);
		// F prices R_F with the same sort configuration (overlap_storage_bytes of its records at inputs.overlap_sort).
		gs_hlod_budget::Classes classes;
		probe_classes(renderer, world, classes);
		CHECK(classes.inputs.overlap_sort.workgroup_size == reduced);
		CHECK(gs_hlod_budget::overlap_storage_bytes(many, classes.inputs.overlap_sort) == allocated);
	}
}

// A world whose whole tree has no room while the world before it retires is streamed in a small pool first. Once those bytes are
// gone the whole tree fits beside that pool, and the refinement of the pool builds it: a bundle without a streamer.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a world exchanged under a tight G is streamed first and is whole once the old one has retired") {
	GS_ROUTE_BUDGET_PREAMBLE();
	const Ref<GaussianSplatWorld> first = dense_wall_world(70000u);
	const Ref<GaussianSplatWorld> second = dense_wall_world(70000u);
	if (first->bake_hlod() != OK || second->bake_hlod() != OK) { FAIL("a world could not be baked"); return; }
	for (const bool light : { false, true }) {
		CAPTURE(light);
		Scene scene(false);
		scene.add_world(second);
		Ref<GaussianSplatRenderer> renderer = scene.renderer();
		if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
		View view(target);
		const String failure = pump_until_active(scene.tree, renderer, view);
		if (!failure.is_empty()) { FAIL(failure); return; }
		const auto &state = renderer->get_resource_state();
		struct ClearOverride {
			Ref<GaussianSplatRenderer> renderer;
			~ClearOverride() { renderer->test_set_hlod_route_limit_override(0); }
		} clear_override{ renderer };
		const gs_light_view_cut::FrameCascades sun = latching_sun();
		const auto frame = [&]() {
			if (light) { renderer->prepare_hlod_light_views(sun); } // Latches the rows before the main view, in every frame.
			return render_frame(scene.tree, renderer, target, view).world;
		};
		const auto draws = [&](const Ref<GaussianSplatWorld> &p_world) {
			return state.hlod_frame_active && state.hlod_prepared_snapshot.is_valid() && state.hlod_prepared_snapshot->source_world == p_world;
		};
		int64_t expected = 0; // Lit pixels of the second world with room for everything.
		const auto ample = TestGaussianSplatting::gs_pump_until([&]() {
			expected = frame();
			return draws(second) && !state.hlod_streaming;
		}, TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, 8);
		if (!ample.ready() || expected <= 0) { FAIL("premise: the second world does not draw whole under the real G ", ample.describe()); return; }
		scene.world_node->set_world(first);
		scene.world_node->apply_world();
		const auto settled = TestGaussianSplatting::gs_pump_until([&]() {
			frame();
			return draws(first) && !state.hlod_streaming && state.hlod_route_ledger.retiring_bytes() == 0 &&
					(!light || state.hlod_light_view_stats.ready == 1);
		}, TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, 8);
		if (!settled.ready()) { FAIL("premise: the first world does not settle (", state.hlod_reason, ") ", settled.describe()); return; }
		// Room for what is there and half of another atlas.
		const uint64_t atlas = uint64_t(state.hlod_prepared_snapshot->leaf_count + state.hlod_prepared_snapshot->parent_count) * sizeof(PackedGaussian);
		const uint64_t tight = state.hlod_route_ledger.total() + atlas / 2u;
		renderer->test_set_hlod_route_limit_override(int64_t(tight));
		gs_hlod_budget::Classes probe;
		if (!probe_classes(renderer, second, probe)) { FAIL("premise: the world alone does not fit whole under G = ", tight); return; }
		const uint64_t refines = state.hlod_repriced_refines;
		scene.world_node->set_world(second);
		scene.world_node->apply_world();
		int64_t lit = 0;
		int streamed = 0, gone = 0;
		bool was_lit = false, was_streamed = false;
		uint64_t peak = 0, small_bundle = 0, exchange_peak = 0, exchange_bytes = 0;
		const auto whole = TestGaussianSplatting::gs_pump_until([&]() {
			renderer->test_reset_hlod_route_peak();
			small_bundle = state.hlod_relative.bytes;
			lit = frame();
			peak = MAX(peak, state.hlod_route_ledger.peak_bytes());
			if (was_streamed && draws(second) && !state.hlod_streaming && exchange_peak == 0) { // The frame that has both bundles.
				exchange_peak = state.hlod_route_ledger.peak_bytes();
				exchange_bytes = small_bundle + state.hlod_relative.bytes;
			}
			was_streamed = draws(second) && state.hlod_streaming;
			streamed += draws(second) && state.hlod_streaming ? 1 : 0;
			gone += was_lit && lit <= 0 ? 1 : 0;
			was_lit = was_lit || (draws(second) && lit > 0);
			return draws(second) && !state.hlod_streaming && state.hlod_route_ledger.retiring_bytes() == 0;
		});
		CHECK_MESSAGE(whole.ready(), "the world is not whole under G = ", tight, " (streaming ", state.hlod_streaming, ", ", state.hlod_reason, ") ", whole.describe());
		CHECK_MESSAGE(streamed > 0, "premise: the world was never streamed under G = ", tight);
		CHECK_MESSAGE(gone == 0, "the new world went away again in ", gone, " frames");
		CHECK_MESSAGE(lit == expected, "the world lights ", lit, " pixels, ", expected, " with room for everything");
		CHECK_MESSAGE((exchange_peak >= exchange_bytes && exchange_bytes > 0), "premise: the frame of the exchange was measured with ", exchange_peak, " bytes, both bundles have ", exchange_bytes);
		CHECK_MESSAGE(exchange_peak <= tight, "route peak ", exchange_peak, " over G ", tight, " while both bundles are there");
		CHECK_MESSAGE(peak <= tight, "route peak ", peak, " over G ", tight);
		CHECK(state.hlod_world_admission == gs_hlod_budget::WorldAdmission::WHOLE);
		CHECK(state.hlod_streamer.is_null());
		CHECK_FALSE(bool(state.hlod_page_store));
		CHECK(state.hlod_stream_atlas_records == 0u);
		CHECK_FALSE(state.hlod_repriced_refine_frame.is_set());
		CHECK(state.hlod_repriced_refines == refines + 1u);
		const uint64_t builds = state.hlod_bundle_builds;
		for (int i = 0; i < 8; ++i) { CHECK(frame() == expected); }
		CHECK_MESSAGE(state.hlod_bundle_builds == builds, "it was built again ", state.hlod_bundle_builds - builds, " times");
		MESSAGE("streamed for ", streamed, " frames, route peak ", peak, ", in the exchange ", exchange_peak, ", under G ", tight);
	}
}

// The second way there: a view was larger for a while, and G shrinks. The world is streamed until the large grid is given back.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a world streamed because G shrank after a large view is whole once the large grid is gone") {
	GS_ROUTE_BUDGET_PREAMBLE();
	const Ref<GaussianSplatWorld> world = dense_wall_world(70000u);
	if (world->bake_hlod() != OK) { FAIL("the world could not be baked"); return; }
	TestGaussianSplatting::GsTestPresentTarget large(Size2i(512, 512));
	if (!large.is_valid()) { FAIL("the large target could not be created"); return; }
	Scene scene(false);
	scene.add_world(world);
	Ref<GaussianSplatRenderer> renderer = scene.renderer();
	if (renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	const auto &state = renderer->get_resource_state();
	struct ClearOverride {
		Ref<GaussianSplatRenderer> renderer;
		~ClearOverride() { renderer->test_set_hlod_route_limit_override(0); }
	} clear_override{ renderer };
	View small_view(target), large_view(large);
	const String failure = pump_until_active(scene.tree, renderer, small_view);
	if (!failure.is_empty()) { FAIL(failure); return; }
	int64_t expected = 0;
	for (int i = 0; i < 12; ++i) { expected = render_frame(scene.tree, renderer, target, small_view).world; }
	const uint64_t small_bytes = state.hlod_route_ledger.total();
	for (int i = 0; i < 12; ++i) { render_frame(scene.tree, renderer, large, large_view); }
	const uint64_t large_bytes = state.hlod_route_ledger.total();
	for (int i = 0; i < 12; ++i) { render_frame(scene.tree, renderer, target, small_view); }
	if (expected <= 0 || large_bytes <= small_bytes || state.hlod_streaming) { FAIL("premise: ", expected, " lit pixels, ", small_bytes, " and ", large_bytes, " bytes"); return; }
	const uint64_t tight = small_bytes + (large_bytes - small_bytes) / 2u;
	renderer->test_set_hlod_route_limit_override(int64_t(tight));
	int streamed = 0;
	int64_t lit = 0;
	const auto whole = TestGaussianSplatting::gs_pump_until([&]() {
		renderer->test_reset_hlod_route_peak();
		lit = render_frame(scene.tree, renderer, target, small_view).world;
		if (state.hlod_streaming && state.hlod_frame_active) {
			++streamed;
		} else if (streamed > 0 && state.hlod_frame_active) {
			CHECK_MESSAGE(state.hlod_route_ledger.peak_bytes() <= tight, "route peak ", state.hlod_route_ledger.peak_bytes(), " over G ", tight, " while both bundles are there");
			return true;
		}
		return false;
	});
	CHECK_MESSAGE(whole.ready(), "the world is not whole under G = ", tight, " (streaming ", state.hlod_streaming, ", ", state.hlod_reason, ") ", whole.describe());
	CHECK_MESSAGE(streamed > 0, "premise: the world was never streamed under G = ", tight);
	CHECK(state.hlod_streamer.is_null());
	CHECK(state.hlod_world_admission == gs_hlod_budget::WorldAdmission::WHOLE);
	CHECK_MESSAGE(lit == expected, "the world lights ", lit, " pixels, ", expected, " before");
	for (int i = 0; i < 8; ++i) { CHECK(render_frame(scene.tree, renderer, target, small_view).world == expected); }
}

// ---- #2048: the splats of a hidden object stay in the atlas until their memory is needed ----

// A whole world, a small object that always draws, and a large one that hides. A frame has a gap when one of the first two is missing.
struct HiddenObjectStage {
	Scene scene{ true };
	TestGaussianSplatting::GsTestPresentTarget &target;
	View view;
	Ref<GaussianSplatRenderer> renderer;
	GaussianSplatNode3D *large = nullptr;
	GaussianSplatNode3D *added = nullptr;
	bool light_first = false;
	int frames = 0, gaps = 0, unshadowed = 0;
	String gap;

	HiddenObjectStage(TestGaussianSplatting::GsTestPresentTarget &p_target, const Ref<GaussianSplatWorld> &p_world) :
			target(p_target), view(p_target) {
		scene.add_world(p_world);
		renderer = scene.renderer();
		// The first picture of a process makes the shaders, on a busy machine for more than the deadline of a settle().
		for (int i = 0; i < 2 && renderer.is_valid(); ++i) { frame(); }
	}
	~HiddenObjectStage() {
		if (renderer.is_valid()) {
			renderer->test_set_hlod_route_limit_override(0);
			renderer->test_set_hlod_foreign_device_bytes(0);
		}
		for (GaussianSplatNode3D *node : { large, added }) {
			if (!node) { continue; }
			scene.parent->remove_child(node);
			memdelete(node);
		}
	}
	const GaussianRenderFacadeState::ResourceState &state() const { return renderer->get_resource_state(); }
	GaussianSplatNode3D *add(uint32_t p_splats) {
		GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
		node->set_splat_asset(object_asset_of(p_splats));
		node->set_position(Vector3(0.1f, -1.5f, -4.0f));
		scene.parent->add_child(node);
		return node;
	}
	void frame(TestGaussianSplatting::GsTestPresentTarget &p_target, View &p_view) {
		if (light_first) {
			scene.tree->process(0.0);
			unshadowed += renderer->refresh_hlod_shadow_rows() == gs_shadow_caster::Refusal::NONE ? 0 : 1;
		}
		const FrameLight light = render_frame(scene.tree, renderer, p_target, p_view);
		++frames;
		if (state().hlod_frame_active && state().has_hlod_prepared_bundle() && light.world > 0 && light.object > 0 &&
				state().hlod_world_draw_records > 0 && state().hlod_instance_draw_records > 0) { return; }
		if (gaps++ == 0) {
			gap = vformat("first in frame %d: world %d, object %d, reason %s", frames, light.world, light.object, state().hlod_reason);
		}
	}
	void frame() { frame(target, view); }
	// Frames until `p_done` holds and nothing retires or loads.
	template <typename F>
	TestGaussianSplatting::GSPumpOutcome settle(F p_done) {
		return TestGaussianSplatting::gs_pump_until([&]() {
			frame();
			return state().hlod_frame_active && !state().hlod_route_ledger.retiring_bytes() && !state().hlod_pending_candidate.active && p_done();
		});
	}
	// The large object draws once and hides. Its splats stay.
	bool hide_large(uint32_t p_splats) {
		if (!large) { large = add(p_splats); }
		large->set_visible(true);
		if (!settle([&]() { return state().hlod_instance_region.records >= p_splats + 4u && !state().hlod_instance_region.unused_assets; }).ready()) { return why("does not draw"); }
		large->set_visible(false);
		const bool hidden = settle([&]() { return state().hlod_instance_region.unused_records == p_splats; }).ready();
		count_from_here();
		return (hidden && !state().hlod_streaming && state().hlod_world_admission == gs_hlod_budget::WorldAdmission::WHOLE) || why("is not kept");
	}
	bool why(const char *p_step) const { // False, and what the stage looks like.
		const auto &now = state();
		MESSAGE("the large object ", p_step, ": ", now.hlod_reason, ", visible ", large->is_visible_in_tree(), ", rows ", now.hlod_instance_rows, ", records ",
				now.hlod_instance_region.records, ", unused ", now.hlod_instance_region.unused_records, ", retiring ", now.hlod_route_ledger.retiring_bytes(),
				", active ", now.hlod_frame_active, ", pending ", now.hlod_pending_candidate.active, ", streaming ", now.hlod_streaming, ", keeps ",
				now.hlod_instance_region_keeps, ", builds ", now.hlod_bundle_builds, " (", now.hlod_last_rebuild_reason, "), frames ", frames);
		return false;
	}
	void count_from_here() {
		frames = gaps = unshadowed = 0;
		gap = String();
	}
	// What a bundle without the hidden splats takes (no quantization here).
	uint64_t packed_bytes() const { return state().hlod_relative.bytes - state().hlod_instance_region.unused_records * sizeof(PackedGaussian); }
};

// A frame that finds out that memory lacks draws on with the bundle it began with; a later one packs beside it, without the
// hidden splats. Mutation: the wish counts at once (red: gaps, the world too).
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: hidden objects give their memory back without a gap beside a whole world (#2048)") {
	GS_ROUTE_BUDGET_PREAMBLE();
	constexpr uint32_t LARGE = 100000;
	for (const String &trigger : { String("device guard"), String("device guard, light first"), String("overlap storage"), String("larger view") }) {
		// The storage starts with what the world needs at most: next to nothing where it has to grow.
		HiddenObjectStage stage(target, trigger == "overlap storage" ? wall_world() : dense_wall_world(4096, 0.06f));
		if (stage.renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
		const auto &state = stage.state();
		if (trigger == "overlap storage") {
			stage.added = stage.add(20000);
			if (!stage.settle([&]() { return state.hlod_instance_region.assets.size() == 2; }).ready()) { FAIL("premise: ", state.hlod_reason); continue; }
		}
		if (!stage.hide_large(LARGE)) { FAIL(trigger, ": premise: the large object is not hidden beside a whole world"); continue; }
		const uint64_t builds = state.hlod_bundle_builds, packed = stage.packed_bytes();
		const auto gone = [&]() { return state.hlod_instance_region.unused_assets == 0; };
		if (trigger.begins_with("device guard")) {
			stage.light_first = trigger.ends_with("light first");
			stage.renderer->test_set_hlod_foreign_device_bytes(int64_t(state.device_vram_ledger.limit()));
			const auto settled = stage.settle(gone);
			CHECK_MESSAGE(settled.ready(), trigger, ": unused ", state.hlod_instance_region.unused_records, " ", settled.describe());
			// The guard holds for good. One packing was enough.
			for (int i = 0; i < 60; ++i) { stage.frame(); }
			CHECK(state.hlod_bundle_builds == builds + 1);
			CHECK_MESSAGE(stage.unshadowed <= 2, trigger, ": ", stage.unshadowed, " frames without splat shadows");
			// Where old and new do not fit beside each other, the whole picture is worth more than the memory.
			stage.renderer->test_set_hlod_foreign_device_bytes(0);
			if (!stage.settle([]() { return true; }).ready() || state.hlod_instance_region.unused_assets) { FAIL("premise: not settled"); continue; }
			const int gaps = stage.gaps;
			CHECK_MESSAGE(gaps == 0, trigger, ": ", gaps, " gaps, ", stage.gap);
			if (!stage.hide_large(LARGE)) { FAIL(trigger, ": premise: not hidden again"); continue; }
			stage.renderer->test_set_hlod_route_limit_override(int64_t(state.hlod_route_ledger.total() + stage.packed_bytes() / 2));
			stage.renderer->test_set_hlod_foreign_device_bytes(int64_t(state.device_vram_ledger.limit()));
			const uint64_t before = state.hlod_bundle_builds;
			for (int i = 0; i < 60; ++i) { stage.frame(); }
			CHECK(state.hlod_bundle_builds == before);
			CHECK(state.hlod_instance_region.unused_records == LARGE);
		} else if (trigger == "overlap storage") {
			const uint32_t storage = stage.renderer->get_tile_renderer()->get_allocated_overlap_capacity();
			const uint64_t limit = state.hlod_route_ledger.total() + packed + 65536;
			stage.renderer->test_set_hlod_route_limit_override(int64_t(limit));
			stage.added->set_scale(Vector3(40, 40, 40)); // Each of its splats now covers many tiles.
			const auto settled = stage.settle(gone);
			CHECK_MESSAGE(settled.ready(), trigger, ": unused ", state.hlod_instance_region.unused_records, ", storage ", storage, " -> ",
					stage.renderer->get_tile_renderer()->get_allocated_overlap_capacity(), " ", settled.describe());
			for (int i = 0; i < 10; ++i) { stage.frame(); }
			CHECK(stage.renderer->get_tile_renderer()->get_allocated_overlap_capacity() > storage);
			CHECK(state.hlod_route_ledger.total() <= limit);
		} else {
			// The larger view finds no room. Base and fix draw nothing in it then; the bundle must live on, and the view draws soon.
			stage.renderer->test_set_hlod_route_limit_override(int64_t(state.hlod_route_ledger.total() + packed + 65536));
			TestGaussianSplatting::GsTestPresentTarget larger(Size2i(512, 512));
			if (!larger.is_valid()) { FAIL("present target: ", larger.get_failure()); continue; }
			View larger_view(larger);
			int dark = 0, released = 0;
			const auto drawn = TestGaussianSplatting::gs_pump_until([&]() {
				stage.scene.tree->process(0.0);
				if (!larger.clear_to_black()) { return false; }
				stage.renderer->render_scene_instance(&larger_view.render);
				advance_device_frame();
				released += state.has_hlod_prepared_bundle() ? 0 : 1;
				const bool lit = state.hlod_frame_active && state.hlod_world_draw_records > 0 && state.hlod_instance_draw_records > 0;
				dark += lit ? 0 : 1;
				return lit;
			});
			CHECK_MESSAGE(drawn.ready(), trigger, ": ", state.hlod_reason, " ", drawn.describe());
			CHECK_MESSAGE(dark > 0, "premise: the larger view was never refused");
			CHECK_MESSAGE(released == 0, trigger, ": ", released, " of ", dark, " dark frames had no bundle");
			CHECK_MESSAGE(gone(), trigger, ": unused ", state.hlod_instance_region.unused_records);
			MESSAGE(trigger, ": ", dark, " frames until it draws");
		}
		CHECK_MESSAGE(stage.gaps == 0, trigger, ": ", stage.gaps, " gaps, ", stage.gap);
	}
}

// Hidden splats are no reason to refuse a world or a lower budget. The control packs them out, finds the limits and
// draws under them. Then the same limits with hidden splats. Mutation: they are priced (red: both refused).
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: hidden objects do not refuse another world or a lower budget (#2048)") {
	GS_ROUTE_BUDGET_PREAMBLE();
	using gs_hlod_budget::WorldAdmission;
	constexpr uint32_t LARGE = 200000; // 34 MiB.
	constexpr uint64_t ROOM = 2 * gs_hlod_budget::MIB;
	const Ref<GaussianSplatWorld> first = dense_wall_world(4096, 0.06f), next = dense_wall_world(20000, 0.02f);
	Ref<GaussianSplatHlodRuntimeData> snapshot;
	String reason;
	if (next->bake_hlod() != OK || next->capture_hlod_runtime_snapshot(snapshot, reason) != OK) { FAIL("premise: ", reason); return; }
	int64_t mb = 1;
	uint64_t hi = 0;
	for (bool hidden : { false, true }) {
		const String arm = hidden ? "hidden" : "control";
		HiddenObjectStage stage(target, first);
		if (stage.renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
		const auto &state = stage.state();
		const auto &renderer = stage.renderer;
		const auto whole = [&]() { return !state.hlod_streaming && !state.hlod_instance_region.unused_assets; };
		// Both arms draw the large object once and hide it, so the route holds the same sorter and storage. The control packs it out.
		const auto hide = [&]() {
			if (!stage.hide_large(LARGE)) { return false; }
			if (!hidden) {
				stage.renderer->hlod_yield_unused_assets();
				if (!stage.settle(whole).ready()) { return false; }
			}
			stage.count_from_here();
			return true;
		};
		const auto held = [&]() { return state.hlod_route_ledger.total() - state.hlod_instance_region.unused_records * sizeof(PackedGaussian); };
		if (!hide()) { FAIL(arm, ": premise: not hidden: ", state.hlod_reason); continue; }

		// A lower budget.
		while (!hidden && mb < 4096 && renderer->admit_hlod_world(state.hlod_snapshot, renderer->get_max_splats(), mb).kind != WorldAdmission::WHOLE) { ++mb; }
		if (!hidden) { mb = MAX(mb, int64_t((held() + ROOM) / gs_hlod_budget::MIB)); }
		CHECK_MESSAGE((state.hlod_route_ledger.total() > uint64_t(mb) * gs_hlod_budget::MIB) == hidden, "premise: ", arm, " ", state.hlod_route_ledger.total(), " B, ", mb, " MiB");
		const uint64_t refusals = state.hlod_budget_change_refusals;
		settings.budget.set(mb);
		const auto lowered = stage.settle([&]() { return state.hlod_budget_g_bytes == uint64_t(mb) * gs_hlod_budget::MIB; });
		CHECK_MESSAGE(lowered.ready(), arm, ": ", mb, " MiB: ", state.hlod_budget_change_last_refusal, " ", lowered.describe());
		for (int i = 0; i < 20; ++i) { stage.frame(); }
		CHECK(state.hlod_budget_change_refusals == refusals);
		CHECK(state.hlod_world_admission == WorldAdmission::WHOLE);
		CHECK(state.hlod_instance_region.unused_assets == 0);
		CHECK_MESSAGE(state.hlod_route_ledger.total() <= uint64_t(mb) * gs_hlod_budget::MIB, arm, ": ", state.hlod_route_ledger.total(), " B under ", mb, " MiB");
		CHECK_MESSAGE(stage.gaps == 0, arm, ": lower budget: ", stage.gaps, " gaps, ", stage.gap);
		settings.budget.set(0);
		if (!stage.settle([&]() { return state.hlod_budget_g_bytes > uint64_t(mb) * gs_hlod_budget::MIB && !state.hlod_streaming; }).ready()) { FAIL(arm, ": premise: not back: ", state.hlod_reason); continue; }

		// Another world.
		if (!hide()) { FAIL(arm, ": premise: not hidden again: ", state.hlod_reason); continue; }
		if (!hidden) {
			hi = state.hlod_budget_g_bytes;
			for (uint64_t lo = 0; hi - lo > 65536;) {
				const uint64_t mid = lo + (hi - lo) / 2;
				(probe_kind(renderer, snapshot, mid) == WorldAdmission::WHOLE ? hi : lo) = mid;
			}
			hi = MAX(hi, held() + uint64_t(snapshot->leaf_count + snapshot->parent_count) * sizeof(PackedGaussian)) + ROOM;
		}
		renderer->test_set_hlod_route_limit_override(0);
		stage.large->set_visible(true);
		if (!stage.settle([&]() { return state.hlod_instance_region.records >= LARGE; }).ready()) { FAIL("premise: the large object does not draw: ", state.hlod_reason); continue; }
		CHECK_MESSAGE(probe_kind(renderer, snapshot, hi) == WorldAdmission::REFUSED, "premise: the world fits beside the drawn object");
		renderer->test_set_hlod_route_limit_override(0);
		if (!hide()) { FAIL(arm, ": premise: not hidden at last: ", state.hlod_reason); continue; }
		renderer->test_set_hlod_route_limit_override(int64_t(hi));
		stage.scene.world_node->set_world(next);
		stage.scene.world_node->apply_world(); // At once, not prepared beside the drawn one.
		const auto replaced = stage.settle([&]() { return state.hlod_snapshot.is_valid() && state.hlod_snapshot->leaf_count == 20000 && whole(); });
		CHECK_MESSAGE(replaced.ready(), arm, ": leaves ", state.hlod_snapshot.is_valid() ? state.hlod_snapshot->leaf_count : 0u, ", ", state.hlod_reason, ", ",
				state.hlod_world_admission_last_refusal, " ", replaced.describe());
		CHECK(state.hlod_world_admission == WorldAdmission::WHOLE);
		CHECK_MESSAGE(state.hlod_route_ledger.total() <= hi, arm, ": ", state.hlod_route_ledger.total(), " B under ", hi);
		// The old atlas, hidden splats included, goes before the new world is drawn. Without hidden ones both fit.
		CHECK_MESSAGE(stage.gaps <= (hidden ? 2 : 0), arm, ": another world under ", hi, " B: ", stage.gaps, " of ", stage.frames, " frames dark, ", stage.gap);
		MESSAGE(arm, ": ", mb, " MiB, then a world under ", hi, " B: ", stage.gaps, " of ", stage.frames, " frames dark, ", stage.gap);
	}
}

// A world that loads beside the drawn one (#1933) takes no hidden splats along, so it needs no room for them.
// Mutation: they are priced a second time (red: refused, and nothing is uploaded).
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a world is prepared beside the drawn one and a hidden object (#2048)") {
	GS_ROUTE_BUDGET_PREAMBLE();
	constexpr uint32_t LARGE = 200000;
	const Ref<GaussianSplatWorld> first = dense_wall_world(4096, 0.06f), next = dense_wall_world(20000, 0.02f);
	if (first->bake_hlod() != OK || next->bake_hlod() != OK) { FAIL("premise: a world has no tree"); return; }
	HiddenObjectStage stage(target, first);
	if (stage.renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	const auto &state = stage.state();
	if (!stage.hide_large(LARGE)) { FAIL("premise: not hidden beside a whole world: ", state.hlod_reason); return; }
	// Room for all that is there, the new world and half of the hidden splats.
	const uint64_t limit = state.hlod_route_ledger.total() + 2u * 20000u * sizeof(PackedGaussian) + uint64_t(LARGE) / 2u * sizeof(PackedGaussian);
	stage.renderer->test_set_hlod_route_limit_override(int64_t(limit));
	stage.renderer->test_reset_hlod_route_peak();
	stage.scene.world_node->set_world(next);
	REQUIRE_MESSAGE(stage.scene.world_node->get_edit_status() == GaussianSplatWorld3D::EDIT_STATUS_UPDATING, "premise: the world was not prepared");
	bool uploaded = false, refused = false, hidden = true;
	const auto shown = TestGaussianSplatting::gs_pump_until([&]() {
		RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
		if (!uploaded && !refused) { hidden = state.hlod_instance_region.unused_records == LARGE; }
		uploaded = uploaded || state.hlod_incoming.atlas.owned_count != 0;
		refused = refused || stage.renderer->get_incoming_world_state() == GaussianSplatRenderer::IncomingWorldState::REFUSED;
		stage.frame();
		return state.hlod_frame_active && state.hlod_prepared_snapshot.is_valid() && state.hlod_prepared_snapshot->source_world == next;
	});
	CHECK_MESSAGE(shown.ready(), state.hlod_reason, " ", shown.describe());
	CHECK_MESSAGE(hidden, "premise: the hidden splats went before the world was loaded");
	CHECK(uploaded);
	CHECK_FALSE(refused);
	CHECK_MESSAGE(stage.gaps == 0, stage.gaps, " of ", stage.frames, " frames with a gap, ", stage.gap);
	CHECK_MESSAGE(state.hlod_route_ledger.peak_bytes() <= limit, "route peak ", state.hlod_route_ledger.peak_bytes(), " over ", limit);
	MESSAGE("prepared and shown after ", stage.frames, " frames, ", stage.gaps, " gaps, peak ", state.hlod_route_ledger.peak_bytes(), " of ", limit);
}

// A new object must not stay out because an invisible one holds the place. Mutation: no call in hlod_refuse_new_objects (red: it stays out).
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a hidden object makes room for a new one (#2048)") {
	GS_ROUTE_BUDGET_PREAMBLE();
	constexpr uint32_t LARGE = 40000, ADDED = 20000;
	HiddenObjectStage stage(target, dense_wall_world(4096, 0.06f));
	if (stage.renderer.is_null()) { FAIL("World3D did not obtain its shared renderer"); return; }
	const auto &state = stage.state();
	if (!stage.hide_large(LARGE)) { FAIL("premise: not hidden beside a whole world: ", state.hlod_reason); return; }
	// Old and new fit beside each other without the hidden splats, and not with them.
	const uint64_t limit = state.hlod_route_ledger.total() + stage.packed_bytes() + uint64_t(ADDED) * sizeof(PackedGaussian) / 2u;
	stage.renderer->test_set_hlod_route_limit_override(int64_t(limit));
	const uint64_t refusals = state.hlod_object_admission_refusals;
	stage.added = stage.add(ADDED);
	const auto drawn = stage.settle([&]() { return state.hlod_instance_region.assets.size() == 2 && !state.hlod_instance_region.unused_assets; });
	CHECK_MESSAGE(drawn.ready(), "assets ", state.hlod_instance_region.assets.size(), ", unused ", state.hlod_instance_region.unused_records, ", ",
			state.hlod_last_object_admission_refusal, " ", drawn.describe());
	CHECK_MESSAGE(state.hlod_object_admission_refusals > refusals, "premise: the new object was never refused");
	CHECK_MESSAGE(stage.gaps == 0, stage.gaps, " of ", stage.frames, " frames with a gap, ", stage.gap);
	CHECK(state.hlod_route_ledger.total() <= limit);
	MESSAGE("the new object drew after ", stage.frames, " frames");
}

} // namespace TestHlodRouteBudget

extern "C" int test_hlod_route_budget_gpu_cpp_force_link() { return 0; }
