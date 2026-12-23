// What a user of a large world is promised, checked on the HLOD route. Before this file only tests of the chunk streaming
// route checked these promises (deletion plan 2026-12-23, package A3), so deleting that route would have deleted them:
//   - a camera jump under a tight pool: every frame shows something, then the detail arrives; what was evicted comes back
//     as the same image;
//   - per-chunk quantization switched while uploads are waiting (the chunk route's #513, #757 and #766 cases);
//   - a camera with NaN or infinite values;
//   - no graphics device (#352);
//   - the sorting settings reloaded while a world streams (#980).
// The world is a small generated V4 package: it can only stream. The oracle is the presented image, with the route's own
// counts as the proof that the case forced what it claims to force.
#include "test_macros.h"
#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_hlod_bake.h"
#include "../core/gaussian_splat_hlod_runtime_data.h"
#include "../core/gaussian_splat_manager.h"
#include "../core/gaussian_splat_scene_director.h"
#include "../core/gaussian_splat_world.h"
#include "../io/gaussian_splat_world_io.h"
#include "../interfaces/gpu_sorting_pipeline.h"
#include "../lod/lod_config.h"
#include "../nodes/gaussian_splat_world_3d.h"
#include "../renderer/gaussian_splat_renderer.h"
#include "../renderer/quantization_config.h"
#include "gs_test_present_target.h"
#include "gs_test_pump.h"
#include "gs_test_real_frame.h"
#include "core/config/project_settings.h"
#include "core/error/error_macros.h"
#include "core/io/dir_access.h"
#include "core/os/os.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"
#include "servers/rendering/renderer_rd/storage_rd/render_data_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/render_scene_data_rd.h"

#include <functional>
#include <limits>

namespace TestHlodStreamedPromises {

using gs_hlod_runtime::NodeResidency;

static const Size2i VIEW_SIZE(64, 64);
static const char *ATLAS_KEY = "rendering/gaussian_splatting/resident/atlas_vram_budget_override_mb";

// One long wall of 512 x 32 splats, 51.2 m wide and 3.2 m high, and two places 4 m in front of it, 40 m apart. Neighbouring
// splats differ in colour, so a merged ancestor never shows the leaves' image.
static constexpr uint32_t WALL_COLUMNS = 512, WALL_ROWS = 32;
static constexpr uint32_t WALL_SPLATS = WALL_COLUMNS * WALL_ROWS;

static Transform3D camera_at(int p_place) {
	return Transform3D(Basis(), Vector3(p_place == 0 ? 12.0f : 52.0f, 10.0f, 0.0f));
}

// The wall baked with at most 512 splats per node (one atlas page each, 2 m leaves), written as a
// V4 package and loaded the way a scene loads it.
static Ref<GaussianSplatWorld> wall_paged_world(const String &p_path) {
	Ref<GaussianData> data;
	data.instantiate();
	LocalVector<Gaussian> splats;
	splats.resize(WALL_SPLATS);
	for (uint32_t i = 0; i < splats.size(); ++i) {
		const uint32_t x = i % WALL_COLUMNS, y = i / WALL_COLUMNS;
		splats[i].position = Vector3(8.05f + float(x) * 0.1f, 8.45f + float(y) * 0.1f, -4.0f);
		splats[i].scale = Vector3(0.08f, 0.08f, 0.08f);
		splats[i].rotation = Quaternion();
		splats[i].opacity = 0.9f;
		splats[i].sh_dc = (x / 2u + y / 2u) % 2u ? Color(1.5f, -1.5f, -1.5f, 1.0f) : Color(-1.5f, 1.5f, 1.5f, 1.0f);
	}
	LocalVector<Vector3> sh;
	data->set_gaussian_payload(splats, sh, 0u, 0u, false, false);
	GaussianData::SaveSnapshot snapshot;
	if (data->capture_save_snapshot(snapshot) != OK) { return Ref<GaussianSplatWorld>(); }
	gs_hlod::BakeInput input;
	input.gaussians = snapshot.get_gaussians().ptr();
	input.count = snapshot.get_gaussians().size();
	gs_hlod::BakeParams params;
	params.leaf_max_splats = 512;
	params.interior.node_max_splats = 512;
	gs_hlod::BakeResult baked;
	String reason;
	Vector<StaticChunk> chunks;
	if (!gs_hlod::bake_world(input, params, baked, &reason) || !GaussianSplatWorld::build_hlod_leaf_chunks(baked.tree, chunks)) {
		return Ref<GaussianSplatWorld>();
	}
	Ref<GaussianData> leaves;
	leaves.instantiate();
	leaves->set_gaussian_payload(baked.leaf_gaussians, baked.leaf_sh_high_order, 0u, 0u, false, false);
	Ref<GaussianSplatWorld> source;
	source.instantiate();
	source->set_gaussian_data(leaves);
	source->set_static_chunks(chunks);
	source->set_hlod_tree(std::move(baked.tree));
	if (source->save_hlod_paged(p_path) != OK) { return Ref<GaussianSplatWorld>(); }
	Error err = ERR_BUG;
	ResourceFormatLoaderGaussianSplatWorld loader;
	Ref<GaussianSplatWorld> paged = loader.load(p_path, "", &err);
	return err == OK && paged.is_valid() && paged->has_hlod_paged_source() ? paged : Ref<GaussianSplatWorld>();
}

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
	~ScopedSetting() {
		if (had) { ps->set_setting(key, previous); } else { ps->clear(key); }
	}
};

// The cut and route settings at their registered defaults and the renderer's device; restored afterwards.
struct RouteEnvironment {
	ProjectSettings *ps = ProjectSettings::get_singleton();
	ScopedSetting cut{ LOD_CONFIG_HLOD_RUNTIME_ENABLED_PATH, ps->property_get_revert(LOD_CONFIG_HLOD_RUNTIME_ENABLED_PATH) };
	ScopedSetting route{ "rendering/gaussian_splatting/streaming/route_policy",
		ps->property_get_revert("rendering/gaussian_splatting/streaming/route_policy") };
	bool quantized_before = g_quantization_config.per_chunk_quantization;
	GaussianSplatManager *manager = GaussianSplatManager::get_singleton();
	GaussianSplatManager *owned_manager = nullptr;
	RenderingDevice *previous_device = nullptr;
	RouteEnvironment() {
		g_quantization_config.per_chunk_quantization = false;
		if (!manager) { manager = owned_manager = memnew(GaussianSplatManager); }
		previous_device = manager->set_primary_rendering_device_for_testing(RenderingDevice::get_singleton());
	}
	~RouteEnvironment() {
		manager->set_primary_rendering_device_for_testing(previous_device);
		if (owned_manager) { memdelete(owned_manager); }
		g_quantization_config.per_chunk_quantization = quantized_before;
	}
};

// A paged World3D of the wall on a present target. Every frame ends as a real frame (gs_test_real_frame.h).
struct Stage {
	SceneTree *tree = SceneTree::get_singleton();
	TestGaussianSplatting::GsTestPresentTarget target{ VIEW_SIZE };
	RouteEnvironment environment;
	GaussianSplatSceneDirector *owned_director = nullptr;
	String path;
	Ref<GaussianSplatWorld> world;
	GaussianSplatWorld3D *node = nullptr;
	Ref<GaussianSplatRenderer> renderer;
	RenderSceneDataRD scene_data;
	RenderDataRD render_data;
	String failure;

	Stage() {
		if (!tree || !tree->get_root() || !target.is_valid()) {
			failure = "WorldSceneTree GPU harness required: " + target.get_failure();
			return;
		}
		path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_streamed_promise_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
		world = wall_paged_world(path);
		if (world.is_null()) {
			failure = "the V4 package could not be baked, written or loaded as a paged world";
			return;
		}
		if (!GaussianSplatSceneDirector::get_singleton()) { owned_director = memnew(GaussianSplatSceneDirector); }
		add_node();
	}
	~Stage() {
		remove_node();
		world.unref();
		if (owned_director) { memdelete(owned_director); }
		if (!path.is_empty()) { DirAccess::remove_absolute(path); }
	}
	void add_node() {
		node = memnew(GaussianSplatWorld3D);
		node->set_auto_apply_on_ready(false);
		node->set_world(world);
		tree->get_root()->add_child(node);
		tree->process(0.0);
		node->apply_world();
		node->set_hlod_tau_px(0.01f); // The leaves of whatever the camera sees are wanted.
		renderer = node->get_renderer();
		if (renderer.is_null()) { failure = "World3D did not obtain its shared renderer"; }
		scene_data.cam_transform = camera_at(0);
		scene_data.cam_projection.set_perspective(70.0f, 1.0f, 0.1f, 200.0f);
		render_data.scene_data = &scene_data;
		render_data.render_buffers = target.get_buffers();
	}
	void remove_node() {
		renderer.unref();
		if (!node) { return; }
		tree->get_root()->remove_child(node);
		memdelete(node);
		node = nullptr;
		tree->process(0.0);
	}

	auto &state() { return renderer->get_resource_state(); }

	// One main view on the cleared target; its pixels (empty: unreadable).
	Vector<uint8_t> frame() {
		tree->process(0.0);
		if (!target.clear_to_black()) { return Vector<uint8_t>(); }
		renderer->render_scene_instance(&render_data);
		const Vector<uint8_t> pixels = target.read_pixels();
		TestGaussianSplatting::gs_end_real_frame(renderer->get_device_state().rd);
		return pixels;
	}
	bool drew() { return state().hlod_frame_active && state().hlod_reason == String("active") && state().hlod_world_draw_records > 0; }

	// Leaves in the middle of one place's view, by residency.
	int leaves(int p_place, bool p_resident) {
		const auto &s = state();
		if (s.hlod_streamer.is_null() || s.hlod_snapshot.is_null()) { return -1; }
		int count = 0;
		for (int i = 0; i < s.hlod_snapshot->nodes.size(); ++i) {
			const GaussianSplatHlodRuntimeData::Node &n = s.hlod_snapshot->nodes[i];
			if (!n.topology.is_leaf() || Math::abs(n.bounds_center.x - camera_at(p_place).origin.x) > 2.0f) { continue; }
			count += (s.hlod_streamer->get_residency().state(i) == NodeResidency::RESIDENT) == p_resident ? 1 : 0;
		}
		return count;
	}
	String describe() {
		const auto &s = state();
		String out = vformat("reason %s, selected %d nodes (%d parents, %d splats)", s.hlod_reason, int64_t(s.hlod_selected_nodes),
				int64_t(s.hlod_selected_parents), int64_t(s.hlod_selected_splats));
		if (s.hlod_streamer.is_valid()) {
			const HlodNodeStreamer::Telemetry &t = s.hlod_streamer->get_telemetry();
			out += vformat(", pages %d/%d, resident %d, loading %d, desired %d, stalled %d, evicted %d, reads %d", int64_t(t.pages_resident),
					int64_t(t.pages_capacity), int64_t(t.resident), int64_t(t.loading), int64_t(t.desired), int64_t(t.stall_frames),
					int64_t(t.evicted_total), int64_t(t.payload_reads_total));
		}
		return out;
	}
};

static int64_t lit_pixels(const Vector<uint8_t> &p_pixels) {
	int64_t lit = p_pixels.is_empty() ? -1 : 0;
	for (int64_t i = 0; i + 3 < p_pixels.size(); i += 4) {
		lit += p_pixels[i] != 0 || p_pixels[i + 1] != 0 || p_pixels[i + 2] != 0 ? 1 : 0;
	}
	return lit;
}

// Pixels whose colour differs, and the largest difference of one channel.
static int64_t differing_pixels(const Vector<uint8_t> &p_a, const Vector<uint8_t> &p_b, int *r_max = nullptr) {
	if (p_a.is_empty() || p_a.size() != p_b.size()) { return -1; }
	int64_t count = 0;
	int largest = 0;
	for (int64_t i = 0; i + 3 < p_a.size(); i += 4) {
		int d = 0;
		for (int c = 0; c < 3; ++c) { d = MAX(d, Math::abs(int(p_a[i + c]) - int(p_b[i + c]))); }
		count += d != 0 ? 1 : 0;
		largest = MAX(largest, d);
	}
	if (r_max) { *r_max = largest; }
	return count;
}

// What the frames of one transition showed.
struct Watch {
	int frames = 0;
	int dark = 0; // Frames with no lit pixel or no world record.
	int first_dark = -1;
	int coarse = 0; // Frames whose cut still held a merged ancestor.
	String first_dark_state;
	Vector<uint8_t> pixels; // The last frame's.
};

// Longer than a level cross-fade (kDefaultFadeFrames), so a settled image holds no half-faded node.
static constexpr int STEADY_FRAMES = int(gs_hlod_runtime::kDefaultFadeFrames) + 8;

// Renders until the view's cut is leaves only and its image, which must show something, has not changed for STEADY_FRAMES
// frames; every frame before that is watched. False when that never happened before the deadline.
static bool watch_until_detailed(Stage &p_stage, Watch &r_watch, String &r_failure) {
	int steady = 0;
	const auto detailed = TestGaussianSplatting::gs_pump_until([&]() {
		const Vector<uint8_t> now = p_stage.frame();
		const bool drew = p_stage.drew();
		const bool shown = drew && lit_pixels(now) > 0; // The counts alone would accept a black target as a settled image.
		if (!shown) {
			if (r_watch.dark++ == 0) {
				r_watch.first_dark = r_watch.frames;
				r_watch.first_dark_state = p_stage.describe();
			}
		}
		++r_watch.frames;
		const bool leaves_only = drew && p_stage.state().hlod_selected_parents == 0;
		r_watch.coarse += drew && !leaves_only ? 1 : 0;
		steady = shown && leaves_only && differing_pixels(now, r_watch.pixels) == 0 ? steady + 1 : 0;
		r_watch.pixels = now;
		return steady >= STEADY_FRAMES;
	});
	if (!detailed.ready()) { r_failure = p_stage.describe() + " " + detailed.describe(); }
	return detailed.ready();
}

// Counts what the engine prints while it lives (errors and warnings; the first few texts for the failure message).
struct ScopedLog : public ErrorHandlerList {
	int errors = 0, warnings = 0;
	String text;
	static void capture(void *p_userdata, const char *, const char *, int, const char *p_error, const char *p_message, bool, ErrorHandlerType p_type) {
		ScopedLog *self = static_cast<ScopedLog *>(p_userdata);
		(p_type == ERR_HANDLER_WARNING ? self->warnings : self->errors)++;
		if (self->errors + self->warnings <= 4) {
			self->text += String::utf8(p_error ? p_error : "") + " " + String::utf8(p_message ? p_message : "") + " | ";
		}
	}
	ScopedLog() {
		errfunc = capture;
		userdata = this;
		add_error_handler(this);
	}
	~ScopedLog() { remove_error_handler(this); }
};

// Jumps between two places of a world that is several times its pool (5 MB). Every frame of a jump draws the world (the resident
// ancestors stand in), the detail arrives, and it needed the pages of the place left behind. Each return reads the evicted
// nodes from the file again and ends in the image the first visit ended in, bit for bit.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] streamed promise: a camera jump under a tight pool draws in every frame, then shows the detail, and evicted detail returns as the same image") {
	ScopedSetting pool(ATLAS_KEY, 5);
	Stage stage;
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	String failure;
	Watch start;
	if (!watch_until_detailed(stage, start, failure)) { FAIL("the first place never reached its leaves: ", failure); return; }
	const auto &state = stage.state();
	if (!state.hlod_streaming || state.hlod_streamer.is_null()) { FAIL("forcing premise: the paged world does not stream"); return; }
	// A copy, read through the current streamer: a rebuild replaces the streamer, and a kept reference would dangle in exactly
	// the case the epoch check below is there for. Without a streamer the epoch is 0, which no running one has.
	const auto telemetry = [&]() { return state.hlod_streamer.is_valid() ? state.hlod_streamer->get_telemetry() : HlodNodeStreamer::Telemetry(); };
	const uint64_t epoch = telemetry().pressure_epoch;
	CHECK_MESSAGE(epoch != 0, "forcing premise: the streamer reports no epoch, so a rebuild could not be seen");
	MESSAGE("world of ", state.hlod_snapshot->nodes.size(), " nodes, ", stage.describe());
	CHECK_MESSAGE(int64_t(state.hlod_snapshot->nodes.size()) > 2 * int64_t(telemetry().pages_capacity), "forcing premise: the pool holds more than half of the world");
	CHECK_MESSAGE(stage.leaves(1, true) == 0, "forcing premise: ", stage.leaves(1, true), " leaves of the unseen place are resident");
	CHECK_MESSAGE(lit_pixels(start.pixels) > 1000, "the first place lights ", lit_pixels(start.pixels), " pixels");
	Vector<uint8_t> images[2] = { start.pixels, Vector<uint8_t>() };

	for (const int place : { 1, 0, 1 }) { // First visit, return, return.
		const bool known = !images[place].is_empty();
		const String what = vformat("%s place %d", known ? "return to" : "first visit of", place);
		const HlodNodeStreamer::Telemetry before = telemetry();
		const int absent = stage.leaves(place, false);
		CHECK_MESSAGE(absent > 0, what, ": forcing premise: every leaf of the target is still resident before the jump");
		stage.scene_data.cam_transform = camera_at(place);
		Watch jump;
		const bool detailed = watch_until_detailed(stage, jump, failure);
		MESSAGE(what, ": ", jump.frames, " frames, ", jump.coarse, " coarse, ", absent, " leaves missing before, ", stage.describe());
		CHECK_MESSAGE(jump.dark == 0, what, ": ", jump.dark, " of ", jump.frames, " frames showed no world; the first was frame ",
				jump.first_dark, " (", jump.first_dark_state, ")");
		if (!detailed) { FAIL(what, ": the detail never arrived: ", failure); return; }
		const HlodNodeStreamer::Telemetry after = telemetry();
		if (after.pressure_epoch != epoch) { FAIL(what, ": the streamer was rebuilt; the case must evict within one pool"); return; }
		CHECK_MESSAGE(jump.coarse > 0, what, ": forcing premise: no frame drew a stand-in for the missing detail");
		CHECK_MESSAGE(after.evicted_total > before.evicted_total, what, ": forcing premise: nothing was evicted, the pool is not tight");
		CHECK_MESSAGE(after.payload_reads_total - before.payload_reads_total >= uint64_t(absent), what, ": ", after.payload_reads_total - before.payload_reads_total, " reads for ", absent, " missing leaves");
		CHECK_MESSAGE(state.hlod_stream_nonresident_drawn == 0, what, ": ", int64_t(state.hlod_stream_nonresident_drawn), " nonresident nodes drawn");
		if (known) {
			int largest = 0;
			const int64_t differing = differing_pixels(images[place], jump.pixels, &largest);
			CHECK_MESSAGE(differing == 0, what, ": the detail read again differs from the first visit in ", differing, " pixels (largest difference ", largest, ")");
		}
		images[place] = jump.pixels;
	}
}

// Per-chunk quantization switched while node payloads of the old layout wait for their upload. The two layouts have different
// record sizes (sizeof(PackedGaussian) and sizeof(PackedGaussianQuantized)); a payload of one written into an atlas of the
// other overwrites its neighbours (the chunk route's #766). On this route the atlas is replaced with the layout: the switch ends
// in the image a fresh start with the new setting shows. The frames without the world in between are only reported: the
// rebuilt pool starts empty and loads its root first.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] streamed promise: switching per-chunk quantization while uploads wait ends in the image of a fresh start") {
	Vector<uint8_t> fresh[2]; // Place 1 with quantization, place 0 without: what each switch must end in.
	String failure;
	for (const bool quantized : { true, false }) {
		Stage stage;
		if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
		g_quantization_config.per_chunk_quantization = quantized;
		stage.scene_data.cam_transform = camera_at(quantized ? 1 : 0);
		Watch start;
		if (!watch_until_detailed(stage, start, failure)) { FAIL("fresh start (quantized ", quantized, "): ", failure); return; }
		CHECK(stage.state().hlod_relative.quantized == quantized);
		fresh[quantized ? 0 : 1] = start.pixels;
		if (quantized) { continue; }

		// The unquantized stage goes on: it sees place 0, and place 1 is not loaded.
		for (const bool to_quantized : { true, false }) {
			const String what = to_quantized ? "quantization on" : "quantization off";
			const int place = to_quantized ? 1 : 0;
			auto &state = stage.state();
			// The waiting payloads are of a place the pool does not hold yet.
			if (stage.leaves(place, false) == 0) { FAIL(what, ": forcing premise: the target place is already resident"); return; }
			if (state.hlod_streamer->_test_set_upload_hold(true) != OK) { FAIL(what, ": the upload hold must control the real streamer"); return; }
			stage.scene_data.cam_transform = camera_at(place);
			const auto waiting = TestGaussianSplatting::gs_pump_until([&]() {
				stage.frame();
				const HlodNodeStreamer::TestSnapshot s = state.hlod_streamer->_test_snapshot();
				return s.observation_error == OK && s.ready_outputs > 0;
			});
			if (!waiting.ready()) { FAIL(what, ": no decoded payload ever waited for its upload: ", stage.describe(), " ", waiting.describe()); return; }
			const uint64_t builds = state.hlod_bundle_builds;
			const uint32_t held = state.hlod_streamer->_test_snapshot().ready_outputs;
			g_quantization_config.per_chunk_quantization = to_quantized;
			state.hlod_streamer->_test_set_upload_hold(false); // The old payloads may be written from here on, wherever they fit.
			Watch change;
			const bool detailed = watch_until_detailed(stage, change, failure);
			MESSAGE(what, ": ", held, " payloads waited, ", change.frames, " frames, ", change.coarse, " coarse, ", change.dark, " without the world, builds +", state.hlod_bundle_builds - builds,
					" (", state.hlod_last_rebuild_reason, "), ", stage.describe());
			if (!detailed) { FAIL(what, ": the detail never arrived: ", failure); return; }
			CHECK_MESSAGE(state.hlod_relative.quantized == to_quantized, what, ": the drawn atlas kept the old layout");
			int largest = 0;
			const int64_t differing = differing_pixels(fresh[to_quantized ? 0 : 1], change.pixels, &largest);
			CHECK_MESSAGE(differing == 0, what, ": ", differing, " pixels differ from a fresh start (largest difference ", largest, ")");
		}
	}
}

// A camera with NaN or infinite values (a broken script, a division by zero) draws no world splat, says why, neither crashes
// nor floods the log, changes nothing that is loaded, and the next valid camera shows the old image at once.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] streamed promise: a NaN or infinite camera is refused quietly and the next valid camera shows the old image") {
	Stage stage;
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	String failure;
	Watch start;
	if (!watch_until_detailed(stage, start, failure)) { FAIL("the view never reached its leaves: ", failure); return; }
	const auto &state = stage.state();
	const float nan = std::numeric_limits<float>::quiet_NaN(), inf = std::numeric_limits<float>::infinity();
	struct Broken {
		const char *name;
		Transform3D camera;
		Projection projection;
	};
	LocalVector<Broken> cameras;
	const Projection good = stage.scene_data.cam_projection;
	cameras.push_back({ "NaN position", Transform3D(Basis(), Vector3(nan, 0, 0)), good });
	cameras.push_back({ "infinite position", Transform3D(Basis(), Vector3(0, inf, 0)), good });
	cameras.push_back({ "NaN rotation", Transform3D(Basis(Vector3(nan, 0, 0), Vector3(0, 1, 0), Vector3(0, 0, 1)), camera_at(0).origin), good });
	Projection bad = good;
	bad.columns[1][1] = nan;
	cameras.push_back({ "NaN projection", camera_at(0), bad });
	bad = good;
	bad.columns[1][1] = inf;
	cameras.push_back({ "infinite projection", camera_at(0), bad });
	for (const Broken &broken : cameras) {
		const String what = broken.name;
		const uint64_t builds = state.hlod_bundle_builds, evicted = state.hlod_streamer->get_telemetry().evicted_total;
		const int resident = stage.leaves(0, true);
		stage.scene_data.cam_transform = broken.camera;
		stage.scene_data.cam_projection = broken.projection;
		int active = 0, drawn = 0;
		int64_t lit = 0;
		{
			ScopedLog log;
			for (int i = 0; i < 8; ++i) {
				lit = MAX(lit, lit_pixels(stage.frame()));
				active += state.hlod_frame_active ? 1 : 0;
				drawn += state.hlod_world_draw_records > 0 ? 1 : 0;
			}
			MESSAGE(what, ": reason ", state.hlod_reason, ", active ", active, ", with records ", drawn, ", lit ", lit, ", errors ", log.errors,
					", warnings ", log.warnings, ": ", log.text);
			CHECK_MESSAGE(log.errors + log.warnings <= 2, what, ": ", log.errors, " errors and ", log.warnings, " warnings in 8 frames: ", log.text);
		}
		CHECK_MESSAGE((active == 0 && drawn == 0), what, ": the route drew ", active, " frames from a broken camera (reason ", state.hlod_reason, ")");
		CHECK_MESSAGE((state.hlod_reason != String("active") && !state.hlod_reason.is_empty()), what, ": no reason is given");
		CHECK_MESSAGE(lit == 0, what, ": ", lit, " pixels lit from a broken camera");
		stage.scene_data.cam_transform = camera_at(0);
		stage.scene_data.cam_projection = good;
		const Vector<uint8_t> after = stage.frame();
		int largest = 0;
		const int64_t differing = differing_pixels(start.pixels, after, &largest);
		CHECK_MESSAGE(stage.drew(), what, ": the first valid camera did not draw (", stage.describe(), ")");
		CHECK_MESSAGE(differing == 0, what, ": the first valid frame differs in ", differing, " pixels (largest difference ", largest, ")");
		CHECK_MESSAGE((state.hlod_bundle_builds == builds && state.hlod_streamer->get_telemetry().evicted_total == evicted && stage.leaves(0, true) == resident),
				what, ": the broken camera changed what is loaded (builds +", state.hlod_bundle_builds - builds, ", resident leaves ", resident, " -> ",
				stage.leaves(0, true), ")");
	}
}

// A runtime reload of the sorting settings (#980): the sorter and its buffers are replaced while a world streams. The published
// contract must name the new buffers and every following frame must show the world unchanged. The case that found the defect
// ("Runtime sorting-config reload keeps the resident instance route rendering", test_scene_director_submission_scaffolding.h)
// pins the resident direct publisher and goes with it.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] streamed promise: reloading the sorting settings replaces the sort buffers and the next frames show the same image (#980)") {
	Stage stage;
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	String failure;
	Watch start;
	if (!watch_until_detailed(stage, start, failure)) { FAIL("the view never reached its leaves: ", failure); return; }
	const Ref<GPUSortingPipeline> sorting = stage.renderer->get_subsystem_state().sorting_pipeline;
	if (sorting.is_null() || !sorting->get_buffer_handles().valid) { FAIL("forcing premise: the route has no sort buffers"); return; }
	const auto contract_is_current = [&]() {
		const SortBufferHandles handles = sorting->get_buffer_handles();
		const auto &published = stage.renderer->get_instance_pipeline_buffers();
		return handles.valid && published.sort_key_buffer == handles.keys_buffer && published.sort_value_buffer == handles.indices_buffer;
	};
	CHECK_MESSAGE(contract_is_current(), "forcing premise: the contract does not name the sort buffers before the reload");
	const RID keys = sorting->get_buffer_handles().keys_buffer;
	const uint64_t rebuilds = sorting->get_sorter_rebuild_count();
	stage.renderer->reload_gpu_sorting_config_from_project_settings();
	for (int i = 0; i < 5; ++i) {
		const Vector<uint8_t> now = stage.frame();
		int largest = 0;
		const int64_t differing = differing_pixels(start.pixels, now, &largest);
		CHECK_MESSAGE(stage.drew(), "frame ", i + 1, " after the reload drew no world (", stage.describe(), ")");
		CHECK_MESSAGE(differing == 0, "frame ", i + 1, " after the reload differs in ", differing, " pixels (largest difference ", largest, ")");
		CHECK_MESSAGE(contract_is_current(), "frame ", i + 1, " after the reload: the contract names other sort buffers than the sorter's");
	}
	CHECK_MESSAGE((sorting->get_sorter_rebuild_count() > rebuilds && sorting->get_buffer_handles().keys_buffer != keys),
			"forcing premise: the reload did not replace the sorter and its buffers (rebuilds +", sorting->get_sorter_rebuild_count() - rebuilds, ")");
}

// #352 on this route: a machine without a graphics device (a dedicated server) loads the scene, draws nothing and prints a
// bounded number of messages, not one per frame: neither the scene, whose nodes obtain no renderer, nor a renderer that is
// asked for frames. Runs in the headless [World] lane, which has no device; where there is one it fails instead of passing.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree] streamed promise: a paged world without a graphics device stays loaded and does not print in every frame") {
	SceneTree *tree = SceneTree::get_singleton();
	if (!tree || !tree->get_root() || !RenderingServer::get_singleton()) { FAIL("a SceneTree and a RenderingServer are required"); return; }
	if (RenderingDevice::get_singleton() || RenderingServer::get_singleton()->get_rendering_device()) {
		FAIL("this case needs a run without a graphics device (--headless --test)");
		return;
	}
	RouteEnvironment environment;
	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_no_device_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
	struct RemovePackage {
		String path;
		~RemovePackage() { DirAccess::remove_absolute(path); }
	} remove_package{ path };
	const Ref<GaussianSplatWorld> world = wall_paged_world(path);
	if (world.is_null()) { FAIL("the V4 package could not be baked, written or loaded as a paged world"); return; }
	GaussianSplatSceneDirector *owned_director = GaussianSplatSceneDirector::get_singleton() ? nullptr : memnew(GaussianSplatSceneDirector);
	static constexpr int WARM_UP = 4, FRAMES = 32;
	const auto check_quiet = [](const String &p_what, const std::function<void()> &p_frame) {
		ScopedLog log;
		for (int i = 0; i < WARM_UP; ++i) { p_frame(); }
		const int before = log.errors + log.warnings;
		CHECK_MESSAGE(before <= 12, p_what, ": ", before, " messages in the first ", WARM_UP, " frames: ", log.text);
		for (int i = 0; i < FRAMES; ++i) { p_frame(); }
		CHECK_MESSAGE(log.errors + log.warnings == before, p_what, ": ", (log.errors + log.warnings - before), " more messages in ", FRAMES, " further frames: ", log.text);
	};
	{
		GaussianSplatWorld3D *node = memnew(GaussianSplatWorld3D);
		node->set_auto_apply_on_ready(false);
		node->set_world(world);
		tree->get_root()->add_child(node);
		check_quiet("the scene", [&]() {
			tree->process(0.016);
			node->apply_world(); // As a script that keeps the world applied does.
		});
		CHECK_MESSAGE(node->get_renderer().is_null(), "a renderer exists without a graphics device: drive its frames here too");
		CHECK_MESSAGE((world->has_hlod_paged_source() && !world->has_resident_gaussian_data()), "the world did not stay a paged world");
		tree->get_root()->remove_child(node);
		memdelete(node);
		tree->process(0.0);
	}
	{
		Ref<GaussianSplatRenderer> renderer;
		renderer.instantiate();
		RenderSceneDataRD scene_data;
		scene_data.cam_projection.set_perspective(70.0f, 1.0f, 0.1f, 200.0f);
		RenderDataRD render_data;
		render_data.scene_data = &scene_data;
		check_quiet("a renderer", [&]() { renderer->render_scene_instance(&render_data); });
		CHECK_FALSE(renderer->has_rendered_content());
	}
	if (owned_director) { memdelete(owned_director); }
}

} // namespace TestHlodStreamedPromises

extern "C" int test_hlod_streamed_promises_cpp_force_link() { return 0; }
