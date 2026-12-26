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
#include "../lod/hlod_edit.h"
#include "../lod/lod_config.h"
#include "../nodes/gaussian_splat_node_3d.h"
#include "../nodes/gaussian_splat_world_3d.h"
#include "../renderer/gaussian_splat_renderer.h"
#include "../renderer/hlod_budget_classes.h"
#include "../renderer/hlod_light_view_cut.h"
#include "../renderer/pipeline_feature_set.h"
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

#include <cstdio>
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
// p_dense: 814,000 splats within one view instead, each some pixels wide, so that a view lives on overlap records.
static constexpr uint32_t DENSE_COLUMNS = 1100, DENSE_ROWS = 740;
static Ref<GaussianSplatWorld> wall_paged_world(const String &p_path, bool p_dense = false) {
	Ref<GaussianData> data;
	data.instantiate();
	LocalVector<Gaussian> splats;
	splats.resize(p_dense ? DENSE_COLUMNS * DENSE_ROWS : WALL_SPLATS);
	for (uint32_t i = 0; i < splats.size(); ++i) {
		const uint32_t x = i % WALL_COLUMNS, y = i / WALL_COLUMNS;
		splats[i].position = Vector3(8.05f + float(x) * 0.1f, 8.45f + float(y) * 0.1f, -4.0f);
		splats[i].scale = Vector3(0.08f, 0.08f, 0.08f);
		splats[i].rotation = Quaternion();
		splats[i].opacity = 0.9f;
		splats[i].sh_dc = (x / 2u + y / 2u) % 2u ? Color(1.5f, -1.5f, -1.5f, 1.0f) : Color(-1.5f, 1.5f, 1.5f, 1.0f);
		if (p_dense) { // Centred on camera_at(0).
			const uint32_t column = i % DENSE_COLUMNS, row = i / DENSE_COLUMNS;
			splats[i].position = Vector3(12.0f + 0.008f * (float(column) - 0.5f * DENSE_COLUMNS), 10.0f + 0.008f * (float(row) - 0.5f * DENSE_ROWS), -4.0f);
			splats[i].scale = Vector3(0.012f, 0.012f, 0.012f);
			splats[i].sh_dc = Color(1.5f * Math::sin(0.05f * float(column)), 1.5f * Math::cos(0.07f * float(row)), 0.0f, 1.0f);
		}
	}
	LocalVector<Vector3> sh;
	data->set_gaussian_payload(splats, sh, 0u, 0u, false, false);
	GaussianData::SaveSnapshot snapshot;
	if (data->capture_save_snapshot(snapshot) != OK) { return Ref<GaussianSplatWorld>(); }
	gs_hlod::BakeInput input;
	input.gaussians = snapshot.get_gaussians().ptr();
	input.count = snapshot.get_gaussians().size();
	gs_hlod::BakeParams params;
	params.leaf_max_splats = p_dense ? 2048 : 512;
	params.interior.node_max_splats = p_dense ? 2048 : 512;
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

// The dense wall is baked once for all cases that use it and stays on disk until the process ends.
struct DenseWorldFile {
	String path;
	bool baked = false;
	~DenseWorldFile() {
		if (!path.is_empty()) { std::remove(path.utf8().get_data()); }
	}
	static Ref<GaussianSplatWorld> load() {
		static DenseWorldFile file;
		if (!file.baked) {
			file.path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_dense_wall_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
			file.baked = wall_paged_world(file.path, true).is_valid();
		}
		Error err = ERR_BUG;
		ResourceFormatLoaderGaussianSplatWorld loader;
		const Ref<GaussianSplatWorld> world = file.baked ? Ref<GaussianSplatWorld>(loader.load(file.path, "", &err)) : Ref<GaussianSplatWorld>();
		return err == OK ? world : Ref<GaussianSplatWorld>();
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
	~ScopedSetting() {
		if (had) { ps->set_setting(key, previous); } else { ps->clear(key); }
	}
};

// The cut and route settings at their registered defaults and the renderer's device; restored afterwards.
struct RouteEnvironment {
	ProjectSettings *ps = ProjectSettings::get_singleton();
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

	explicit Stage(bool p_dense = false) {
		if (!tree || !tree->get_root() || !target.is_valid()) {
			failure = "WorldSceneTree GPU harness required: " + target.get_failure();
			return;
		}
		if (p_dense) {
			world = DenseWorldFile::load();
		} else {
			path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_streamed_promise_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
			world = wall_paged_world(path);
		}
		if (world.is_null()) {
			failure = "the V4 package could not be baked, written or loaded as a paged world";
			return;
		}
		if (!GaussianSplatSceneDirector::get_singleton()) { owned_director = memnew(GaussianSplatSceneDirector); }
		add_node();
	}
	~Stage() {
		while (!objects.is_empty()) { remove_object(objects.size() - 1); }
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
		node->set_hlod_tau_px(tau); // The leaves of whatever the camera sees are wanted.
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
	float tau = 0.01f; // Of the next add_node().
	LocalVector<GaussianSplatNode3D *> objects;
	Ref<GaussianSplatAsset> object_asset;
	int object_splats = 4;
	bool casting_light = false; // A light view latches the shadow rows before each publication, as a casting world does.

	// One more instance of the one object asset, on the bare background above the wall, in its plane unless p_z says otherwise.
	void add_object(float p_x, float p_z = -4.0f) {
		if (object_asset.is_null()) {
			object_asset.instantiate();
			object_asset->set_splat_count(object_splats);
			PackedFloat32Array positions, scales, rotations, dc, opacity;
			for (int i = 0; i < object_splats; ++i) {
				positions.append_array(PackedFloat32Array({ 0.15f * float(object_splats > 1024 ? i / 1024 : i), 0.0f, 0.0f }));
				scales.append_array(PackedFloat32Array({ 0.08f, 0.08f, 0.08f }));
				rotations.append_array(PackedFloat32Array({ 0.0f, 0.0f, 0.0f, 1.0f }));
				dc.append_array(PackedFloat32Array({ 1.0f, 1.0f, -1.0f }));
				opacity.push_back(6.0f);
			}
			object_asset->set_positions(positions);
			object_asset->set_scales(scales);
			object_asset->set_rotations(rotations);
			object_asset->set_sh_dc_coefficients(dc);
			object_asset->set_opacity_logits(opacity);
		}
		GaussianSplatNode3D *object = memnew(GaussianSplatNode3D);
		object->set_splat_asset(object_asset);
		object->set_position(Vector3(p_x, 12.3f, p_z));
		tree->get_root()->add_child(object);
		objects.push_back(object);
	}
	void remove_object(uint32_t p_index) {
		tree->get_root()->remove_child(objects[p_index]);
		memdelete(objects[p_index]);
		objects.remove_at(p_index);
	}
	// The visible leaf in the middle of the view painted blue, and p_others leaves spread over the wall, staged on the streamed
	// route. Empty: staged.
	String paint_leaf(int p_others = 0) {
		const Ref<GaussianSplatHlodRuntimeData> served = renderer->get_hlod_served_snapshot();
		if (served.is_null()) { return "no streamed snapshot"; }
		String reason;
		LocalVector<gs_hlod_runtime::LeafEdit> edits;
		for (int i = 0; i <= p_others; ++i) {
			const Vector3 wanted = i == 0 ? scene_data.cam_transform.origin : Vector3(8.0f + 51.2f * (float(i) - 0.5f) / float(p_others), 10.0f, -4.0f);
			gs_hlod_runtime::LeafEdit edit;
			real_t nearest = 1e9;
			for (uint32_t n = 0; n < uint32_t(served->nodes.size()); ++n) {
				bool taken = served->nodes[n].topology.child_count != 0;
				for (const gs_hlod_runtime::LeafEdit &other : edits) { taken = taken || other.node == n; }
				const real_t d = served->nodes[n].bounds_center.distance_to(wanted);
				if (!taken && d < nearest) { nearest = d; edit.node = n; }
			}
			if (served->paged_source->read_node_payload(edit.node, edit.gaussians, edit.sh, reason) != OK) { return reason; }
			for (Gaussian &g : edit.gaussians) { g.sh_dc = Color(-1.5f, -1.5f, 1.5f, 1.0f); }
			edits.push_back(edit);
		}
		Ref<GaussianSplatHlodRuntimeData> edited;
		if (gs_hlod_runtime::make_edited_snapshot(served, served->edit_revision, edits.ptr(), edits.size(), edited, reason) != gs_hlod_runtime::EditStatus::OK) { return reason; }
		if (!renderer->stage_hlod_edit(edited, reason)) { return reason; }
		return renderer->has_unsaved_hlod_edits() ? String() : String("the staged edit does not protect its world before the next frame");
	}
	bool resize(const Size2i &p_size) {
		scene_data.cam_projection.set_perspective(70.0f, float(p_size.x) / float(p_size.y), 0.1f, 200.0f);
		return target.resize(p_size);
	}

	// One main view on the cleared target; its pixels (empty: unreadable, or not asked for).
	Vector<uint8_t> frame(bool p_read = true) {
		tree->process(0.0);
		if (!target.clear_to_black()) { return Vector<uint8_t>(); }
		if (casting_light) {
			gs_light_view_cut::FrameCascades sun;
			sun.viewport_id = 0x7711;
			gs_light_view_cut::Cascade cascade;
			cascade.light_id = 0x77;
			cascade.cascade_count = 1;
			cascade.projection.set_orthogonal(-4.0f, 4.0f, -4.0f, 4.0f, 0.1f, 20.0f);
			cascade.transform = scene_data.cam_transform;
			cascade.texel_world_size = 8.0 / 1024.0;
			sun.cascades.push_back(cascade);
			renderer->prepare_hlod_light_views(sun);
			light_frames += state().hlod_light_view_stats.ready == 1 ? 1 : 0;
		}
		renderer->render_scene_instance(&render_data);
		const Vector<uint8_t> pixels = p_read ? target.read_pixels() : Vector<uint8_t>();
		TestGaussianSplatting::gs_end_real_frame(renderer->get_device_state().rd);
		return pixels;
	}
	int light_frames = 0; // Frames whose light view was ready.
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
	uint64_t resident_nodes() { return state().hlod_streamer.is_valid() ? uint64_t(state().hlod_streamer->get_telemetry().resident) : 0u; }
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
	int extended = 0; // Deadlines granted beyond the first, each for more loaded nodes (watch_large_until_steady).
	String first_dark_state;
	Vector<uint8_t> pixels; // The last frame's.
};

// Longer than a level cross-fade (kDefaultFadeFrames), so a settled image holds no half-faded node.
static constexpr int STEADY_FRAMES = int(gs_hlod_runtime::kDefaultFadeFrames) + 8;

// Renders until `p_wanted` held and the image, which must show something, did not change for STEADY_FRAMES frames; every
// frame before that is watched. False when that never happened before the deadline.
static bool watch_until_steady(Stage &p_stage, Watch &r_watch, String &r_failure, const std::function<bool()> &p_wanted) {
	int steady = 0;
	const auto reached = TestGaussianSplatting::gs_pump_until([&]() {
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
		r_watch.coarse += drew && p_stage.state().hlod_selected_parents != 0 ? 1 : 0;
		steady = shown && p_wanted() && differing_pixels(now, r_watch.pixels) == 0 ? steady + 1 : 0;
		r_watch.pixels = now;
		return steady >= STEADY_FRAMES;
	});
	if (!reached.ready()) { r_failure = p_stage.describe() + " " + reached.describe(); }
	return reached.ready();
}

// The same, and the view's cut is leaves only.
static bool watch_until_detailed(Stage &p_stage, Watch &r_watch, String &r_failure) {
	return watch_until_steady(p_stage, r_watch, r_failure, [&]() { return p_stage.state().hlod_selected_parents == 0; });
}

// What a change did, for the messages.
static String changed(Stage &p_stage, const Watch &p_watch, uint64_t p_builds) {
	return vformat("%d frames, %d coarse, %d dark, builds +%d (%s), ", p_watch.frames, p_watch.coarse, p_watch.dark,
				   int64_t(p_stage.state().hlod_bundle_builds - p_builds), p_stage.state().hlod_last_rebuild_reason) +
			p_stage.describe();
}
#define CHECK_NEVER_DARK(m_watch, m_what)                                                                                             \
	CHECK_MESSAGE(m_watch.dark == 0, m_what, ": ", m_watch.dark, " of ", m_watch.frames, " frames showed no world; the first was frame ", \
			m_watch.first_dark, " (", m_watch.first_dark_state, ")")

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
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: a camera jump under a tight pool draws in every frame, then shows the detail, and evicted detail returns as the same image") {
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
// other overwrites its neighbours (the chunk route's #766). On this route the atlas is replaced with the layout: the world draws in
// every frame, from the atlas of the old layout until the new one holds the root, and the switch ends in the image a fresh start
// with the new setting shows.
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: switching per-chunk quantization while uploads wait draws in every frame and ends in the image of a fresh start") {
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
			CHECK_NEVER_DARK(change, what);
			if (!detailed) { FAIL(what, ": the detail never arrived: ", failure); return; }
			CHECK_MESSAGE(state.hlod_relative.quantized == to_quantized, what, ": the drawn atlas kept the old layout");
			int largest = 0;
			const int64_t differing = differing_pixels(fresh[to_quantized ? 0 : 1], change.pixels, &largest);
			CHECK_MESSAGE(differing == 0, what, ": ", differing, " pixels differ from a fresh start (largest difference ", largest, ")");
		}
	}
}

// ---- The drawn world stays until its replacement can be drawn. A change of max_splats, of the quantization, of the window or of
// the budget replaces the page pool, its layout or its size. The new pool starts empty. The accepted one draws until the new
// one holds the root, so none of these changes shows a frame without the world. Judged on the presented pixels of every frame.

TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: raising and lowering max_splats on a paged world draws in every frame and brings the detail the old budget refused") {
	Stage stage;
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	constexpr int SMALL = 64, LARGE = int(WALL_SPLATS);
	stage.renderer->set_max_splats(SMALL); // Before the first publication, so the route reserves its sort for it.
	auto &state = stage.state();
	String failure;
	Watch start;
	if (!watch_until_steady(stage, start, failure, []() { return true; })) { FAIL("no steady view at the small budget: ", failure); return; }
	if (!state.hlod_streaming || stage.renderer->get_max_splats() != SMALL || state.hlod_selected_parents == 0 ||
			stage.renderer->hlod_route_splat_reserve() >= uint32_t(WALL_SPLATS)) {
		FAIL("forcing premise: a streamed view whose budget holds back the detail (max_splats ", stage.renderer->get_max_splats(), ", reserve ",
				stage.renderer->hlod_route_splat_reserve(), "): ", stage.describe());
		return;
	}
	CHECK_MESSAGE(state.hlod_selected_splats <= uint64_t(SMALL), "selected ", int64_t(state.hlod_selected_splats));
	const uint64_t builds = state.hlod_bundle_builds;
	stage.renderer->set_max_splats(LARGE);
	CHECK_MESSAGE(stage.renderer->get_max_splats() == LARGE, "the raise was refused (", state.max_splats_last_refusal, ")");
	Watch raised;
	const bool detailed = watch_until_detailed(stage, raised, failure);
	MESSAGE("raised: ", changed(stage, raised, builds));
	CHECK_NEVER_DARK(raised, "the raise");
	if (!detailed) { FAIL("the detail never arrived after the raise: ", failure); return; }
	CHECK_MESSAGE(state.hlod_bundle_builds > builds, "forcing premise: the raise replaced no pool");
	CHECK_MESSAGE(differing_pixels(start.pixels, raised.pixels) > 500, "the raise changed only ", differing_pixels(start.pixels, raised.pixels), " pixels");
	CHECK_MESSAGE((stage.world->has_hlod_paged_source() && !stage.world->has_resident_gaussian_data()), "the raise loaded the paged world into memory");
	stage.renderer->set_max_splats(SMALL);
	CHECK_MESSAGE(stage.renderer->get_max_splats() == SMALL, "the lower value was refused (", state.max_splats_last_refusal, ")");
	Watch lowered;
	const bool coarse = watch_until_steady(stage, lowered, failure, [&]() { return state.hlod_selected_splats <= uint64_t(SMALL); });
	MESSAGE("lowered: ", changed(stage, lowered, builds));
	CHECK_NEVER_DARK(lowered, "the lower value");
	if (!coarse) { FAIL("the view never became coarser: ", failure); }
}

// The rule itself, with the loader held: the replacement's root cannot arrive, so the accepted pool has to draw the old image for as
// long as that takes, also past the 600 polls after which a replacement is given up and built again. It is never adopted empty.
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: while a replacement pool waits for its root the accepted pool draws the old image, however long that takes") {
	ScopedSetting budget(gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, 0);
	Stage stage;
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	constexpr int SMALL = 1024;
	stage.renderer->set_max_splats(SMALL);
	auto &state = stage.state();
	String failure;
	Watch start;
	if (!watch_until_steady(stage, start, failure, []() { return true; })) { FAIL("no steady view: ", failure); return; }
	struct ReleaseWorkers {
		std::atomic<bool> &hold;
		~ReleaseWorkers() { hold.store(false); }
	} release_workers{ state.hlod_test_hold_candidate_workers };
	struct Change {
		const char *name;
		std::function<void()> apply;
	};
	const int64_t less = int64_t(state.hlod_route_ledger.total() >> 20) - 11;
	const Change changes[] = {
		{ "quantization", []() { g_quantization_config.per_chunk_quantization = true; } },
		{ "max_splats", [&]() { stage.renderer->set_max_splats(int(WALL_SPLATS)); } },
		{ "budget", [&]() { budget.ps->set_setting(budget.key, less); } },
	};
	for (const Change &change : changes) {
		const String what = change.name;
		const Vector<uint8_t> before = start.pixels;
		const uint64_t builds = state.hlod_bundle_builds, given_up = state.hlod_candidate_root_prime_failures;
		// The first change waits long, and its replacement is never thrown away and built again; the others only show that they wait.
		const bool past = &change == &changes[0];
		const int wanted = past ? 640 : 40;
		release_workers.hold.store(true);
		change.apply();
		int frames = 0, dark = 0, waiting = 0, different = 0;
		const auto held = TestGaussianSplatting::gs_pump_until([&]() {
			const Vector<uint8_t> now = stage.frame();
			dark += !stage.drew() || lit_pixels(now) <= 0 ? 1 : 0;
			different += differing_pixels(before, now) != 0 ? 1 : 0;
			waiting += state.hlod_pending_candidate.active ? 1 : 0;
			return ++frames >= wanted;
		}, TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, wanted - 1);
		if (!held.ready()) { FAIL(what, ": the held frames did not complete ", held.describe()); return; }
		CHECK_MESSAGE(dark == 0, what, ": ", dark, " of ", frames, " frames showed no world (", stage.describe(), ")");
		CHECK_MESSAGE(waiting == frames, what, ": forcing premise: a replacement waited in ", waiting, " of ", frames, " frames");
		CHECK_MESSAGE(different == 0, what, ": ", different, " frames differ from the image before the change");
		CHECK_MESSAGE(state.hlod_bundle_builds == builds, what, ": a pool without its root was adopted");
		CHECK_MESSAGE(state.hlod_candidate_root_prime_failures == given_up, what, ": given up +", state.hlod_candidate_root_prime_failures - given_up);
		release_workers.hold.store(false);
		Watch after;
		const bool steady = watch_until_steady(stage, after, failure, [&]() { return state.hlod_bundle_builds > builds && !state.hlod_pending_candidate.active; });
		MESSAGE(what, ": ", changed(stage, after, builds));
		CHECK_NEVER_DARK(after, what);
		if (!steady) { FAIL(what, ": the replacement never came: ", failure); return; }
		start.pixels = after.pixels;
	}
	CHECK_MESSAGE((state.hlod_relative.quantized && state.hlod_relative_capacity > uint32_t(SMALL) && state.hlod_budget_g_bytes == uint64_t(less) << 20),
			"forcing premise: a change was not applied (quantized ", state.hlod_relative.quantized, ", capacity ", state.hlod_relative_capacity, ", G ", state.hlod_budget_g_bytes, ")");
}

// Under a tight budget a larger view needs room the pool holds: the frames in between are the game window's own path (Forward+
// composites before the upscale), which this harness cannot present. The runtime scenario "Streamed HLOD Resize Views" draws them.
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: resizing the view of a streamed world draws in every frame") {
	Stage stage;
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	String failure;
	Watch start;
	if (!watch_until_detailed(stage, start, failure)) { FAIL("the view never reached its leaves: ", failure); return; }
	const uint64_t builds = stage.state().hlod_bundle_builds;
	for (const Size2i size : { Size2i(96, 64), Size2i(160, 96), Size2i(224, 160), Size2i(96, 96), VIEW_SIZE }) {
		if (!stage.resize(size)) { FAIL("the target could not be resized"); return; }
		Watch resized;
		const bool steady = watch_until_steady(stage, resized, failure, []() { return true; });
		MESSAGE(size, ": ", changed(stage, resized, builds));
		CHECK_NEVER_DARK(resized, size);
		if (!steady) { FAIL(size, ": never steady again: ", failure); return; }
	}
}

// The budget goes down in steps until the route refuses a step (the root no longer fits), then back up.
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: lowering and raising the route's budget at run time draws in every frame until the refusal, and after it") {
	ScopedSetting budget(gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, 0);
	Stage stage;
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	String failure;
	Watch start;
	if (!watch_until_detailed(stage, start, failure)) { FAIL("the view never reached its leaves: ", failure); return; }
	auto &state = stage.state();
	const int64_t roomy = int64_t(state.hlod_route_ledger.total() >> 20) + 1;
	const uint32_t pool = state.hlod_stream_atlas_records;
	const uint64_t builds = state.hlod_bundle_builds;
	int64_t lowest = 0;
	for (int64_t mb = roomy; mb > 0; --mb) {
		budget.ps->set_setting(budget.key, mb);
		Watch lowered;
		const bool steady = watch_until_steady(stage, lowered, failure, []() { return true; });
		const bool refused = state.hlod_budget_g_bytes != uint64_t(mb) << 20;
		MESSAGE(mb, String(refused ? " MiB refused" : " MiB"), ": pool ", state.hlod_stream_atlas_records, ", total ", state.hlod_route_ledger.total(), ", ", changed(stage, lowered, builds));
		CHECK_NEVER_DARK(lowered, vformat("%d MiB", mb));
		if (!steady) { FAIL(mb, " MiB: never steady again: ", failure); return; }
		if (refused) { break; }
		CHECK_MESSAGE(state.hlod_route_ledger.total() <= state.hlod_budget_g_bytes, mb, " MiB: the route holds ", state.hlod_route_ledger.total(), " bytes");
		lowest = mb;
	}
	CHECK_MESSAGE((lowest > 0 && lowest < roomy), "forcing premise: no step was taken (roomy ", roomy, ", lowest ", lowest, ")");
	CHECK_MESSAGE(state.hlod_stream_atlas_records < pool, "forcing premise: the pool never shrank from ", pool);
	budget.ps->set_setting(budget.key, 0);
	Watch raised;
	const bool steady = watch_until_steady(stage, raised, failure, []() { return true; });
	MESSAGE("no limit: ", changed(stage, raised, builds));
	CHECK_NEVER_DARK(raised, "the raised budget");
	if (!steady) { FAIL("the raised budget: never steady again: ", failure); }
}

// Under a tight budget the new pool does not fit beside the old one at a useful size. It got the scraps and kept them: the world
// drew in every frame and stayed coarse for good. Now the root bridges the change and the full pool follows. A strip-shaped view
// sees the whole wall, so its leaves need more pages than the budget's free margin holds.
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: under a tight budget a replaced pool ends with the detail the old one had") {
	ScopedSetting budget(gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, 0);
	Stage stage;
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	if (!stage.resize(Size2i(1024, 64))) { FAIL("the target could not be resized"); return; }
	stage.scene_data.cam_transform = Transform3D(Basis(), Vector3(33.6f, 10.0f, 0.0f));
	g_quantization_config.per_chunk_quantization = true;
	String failure;
	Watch start;
	if (!watch_until_steady(stage, start, failure, []() { return true; })) { FAIL("no steady view: ", failure); return; }
	auto &state = stage.state();
	const uint64_t detail = state.hlod_selected_splats; // Bounded by the view's record budget, not by the leaves.
	const auto as_before = [&]() { return state.hlod_selected_splats >= detail - detail / 20u; };
	// A pool of this view takes 6 to 7 MB in either layout: room for one of them and its margin, not for a second one beside it.
	budget.ps->set_setting(budget.key, int64_t(state.hlod_route_ledger.total() >> 20) + 6);
	Watch tight;
	if (!watch_until_steady(stage, tight, failure, as_before)) { FAIL("the tight budget itself cost the detail: ", failure); return; }
	const uint32_t resident = state.hlod_streamer->get_telemetry().pages_resident;
	for (const bool quantized : { false, true, false }) {
		const String what = quantized ? "quantization on" : "quantization off";
		const uint64_t builds = state.hlod_bundle_builds;
		g_quantization_config.per_chunk_quantization = quantized;
		Watch change;
		const bool detailed = watch_until_steady(stage, change, failure, as_before);
		MESSAGE(what, ": ", detail, " splats before, G ", state.hlod_budget_g_bytes, ", total ", state.hlod_route_ledger.total(), ", ", resident, " pages before, ", changed(stage, change, builds));
		CHECK_NEVER_DARK(change, what);
		CHECK_MESSAGE(state.hlod_route_ledger.total() <= state.hlod_budget_g_bytes, what, ": the route holds ", state.hlod_route_ledger.total(), " bytes");
		if (!detailed) { FAIL(what, ": the detail never came back: ", failure); return; }
	}
}

// A budget is accepted only if the world can be drawn in it. The route keeps storage that never shrinks (the overlap records),
// which the classes of a fresh admission do not know: a budget just above the first refused one was accepted, the pool released,
// its root did not fit beside that storage, and the world never came back. Now that value is refused, with its key and one
// warning, and the world draws on under the budget before it.
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: a run-time budget the coarsest world does not fit is refused aloud and the world draws on under the old one") {
	ScopedSetting budget(gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, 0);
	Stage stage;
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	String failure;
	Watch start;
	if (!watch_until_detailed(stage, start, failure)) { FAIL("the view never reached its leaves: ", failure); return; }
	auto &state = stage.state();
	constexpr int FRAMES = 40; // Well past the device's frame delay and the first retries.
	const int64_t roomy = int64_t(state.hlod_route_ledger.total() >> 20) + 1;
	int64_t accepted = 0;
	for (int64_t mb = roomy; mb > 0; --mb) {
		const uint64_t refusals = state.hlod_budget_change_refusals;
		int frames = 0, last_dark = -1;
		ScopedLog log;
		budget.ps->set_setting(budget.key, mb);
		const auto drawn = TestGaussianSplatting::gs_pump_until([&]() {
			const Vector<uint8_t> now = stage.frame();
			if (!stage.drew() || lit_pixels(now) <= 0) { last_dark = frames; }
			return ++frames >= FRAMES;
		}, TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, FRAMES - 1);
		if (!drawn.ready()) { FAIL(mb, " MiB: ", drawn.describe()); return; }
		if (last_dark == FRAMES - 1) {
			FAIL(mb, " MiB was ", String(state.hlod_budget_change_refusals > refusals ? "refused" : "accepted"), " and the world stays dark (", stage.describe(), ")");
			return;
		}
		if (state.hlod_budget_change_refusals == refusals) {
			accepted = mb;
			continue;
		}
		MESSAGE(mb, " MiB refused (", state.hlod_budget_change_last_refusal, "), ", accepted, " MiB stays, ", stage.describe());
		CHECK_MESSAGE(state.hlod_budget_change_refusals == refusals + 1, mb, " MiB: refused ", state.hlod_budget_change_refusals - refusals, " times");
		CHECK_MESSAGE(state.hlod_budget_change_last_refusal == String("hlod_budget_change_refused:coarsest_cut_exceeds_world_class"), "key ", state.hlod_budget_change_last_refusal);
		CHECK_MESSAGE((log.warnings >= 1 && log.text.contains("hlod_budget_change_refused")), mb, " MiB: ", log.warnings, " warnings: ", log.text);
		CHECK_MESSAGE(last_dark == -1, mb, " MiB: the refused value darkened the world in frame ", last_dark);
		CHECK_MESSAGE((accepted > 0 && state.hlod_budget_g_bytes == uint64_t(accepted) << 20), "G ", state.hlod_budget_g_bytes, " (accepted before: ", accepted, " MiB)");
		return;
	}
	FAIL("no budget was refused");
}

// ---- The hand-over beside other changes: objects, edits, a shadow light, a resize, a second change. ----

// Blue pixels: the painted leaf (Stage::paint_leaf) and nothing else in the scene.
static int64_t blue_pixels(const Vector<uint8_t> &p_pixels) {
	int64_t blue = 0;
	for (int64_t i = 0; i + 3 < p_pixels.size(); i += 4) { blue += p_pixels[i + 2] > 120 && p_pixels[i] < 90 && p_pixels[i + 1] < 90 ? 1 : 0; }
	return blue;
}

// One more instance of an object the pool already packs, in the frame that replaces the pool, and while only the root's pool is
// there. The rows of the drawing pool no longer match the scene then.
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: an object instance added or removed during a pool change is drawn, and so is the world in every frame") {
	for (const bool root_only : { false, true }) {
		ScopedSetting budget(gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, 0);
		Stage stage;
		if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
		const String what = root_only ? "while the root's pool draws" : "in the frame of the change";
		stage.add_object(11.0f);
		auto &state = stage.state();
		String failure;
		Watch start;
		if (!watch_until_steady(stage, start, failure, [&]() { return state.hlod_selected_parents == 0 && state.hlod_instance_draw_records == 1; })) { FAIL("no steady view with an object: ", failure); return; }
		for (const bool add : { true, false }) {
			Watch change;
			if (root_only) {
				const uint64_t builds = state.hlod_bundle_builds;
				budget.ps->set_setting(budget.key, int64_t((add ? state.hlod_route_ledger.total() : state.hlod_budget_g_bytes) >> 20) - 3);
				const auto root = TestGaussianSplatting::gs_pump_until([&]() {
					const Vector<uint8_t> now = stage.frame();
					change.dark += !stage.drew() || lit_pixels(now) <= 0 ? 1 : 0;
					return state.hlod_bundle_builds > builds;
				});
				if (!root.ready() || state.hlod_streamer.is_null() || state.hlod_streamer->get_telemetry().pages_capacity != 1) { FAIL("forcing premise: no pool of the root alone (", stage.describe(), ")"); return; }
			} else {
				g_quantization_config.per_chunk_quantization = add;
			}
			if (add) { stage.add_object(12.5f); } else { stage.remove_object(0); }
			const uint32_t wanted = add ? 2u : 1u;
			const bool steady = watch_until_steady(stage, change, failure, [&]() {
				return state.hlod_selected_parents == 0 && state.hlod_instance_draw_records == wanted && state.hlod_relative.quantized == g_quantization_config.per_chunk_quantization;
			});
			MESSAGE(what, add ? String(", added: ") : String(", removed: "), changed(stage, change, 0), ", objects ", state.hlod_instance_draw_records);
			CHECK_NEVER_DARK(change, what);
			if (!steady) { FAIL(what, ": the scene was never complete: ", failure); return; }
		}
	}
}

// An edited world: the ancestors of an edited leaf, the root among them, are stale and never loaded again. A new pool can still
// draw it, from the fresh nodes below them. It takes the setting and the object, keeps the edit, and draws in every frame.
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: an edited world takes a new setting and a new object, keeps the edit and draws in every frame") {
	Stage stage;
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	auto &state = stage.state();
	String failure;
	Watch start;
	if (!watch_until_detailed(stage, start, failure)) { FAIL("the view never reached its leaves: ", failure); return; }
	const String refused = stage.paint_leaf();
	if (!refused.is_empty()) { FAIL("the edit was not staged: ", refused); return; }
	Watch edited;
	if (!watch_until_steady(stage, edited, failure, [&]() { return stage.renderer->hlod_edit_served() && state.hlod_selected_parents == 0; })) { FAIL("the edit never came: ", failure); return; }
	const int64_t blue = blue_pixels(edited.pixels);
	if (blue < 100 || !stage.renderer->get_hlod_served_snapshot()->is_stale(0)) { FAIL("forcing premise: ", blue, " blue pixels, or the root is not stale"); return; }
	struct Change {
		const char *name;
		std::function<void()> apply;
		std::function<bool()> taken;
	};
	const Change changes[] = {
		{ "quantization", []() { g_quantization_config.per_chunk_quantization = true; }, [&]() { return state.hlod_relative.quantized; } },
		{ "an object", [&]() { stage.add_object(11.0f); }, [&]() { return state.hlod_instance_draw_records == 1; } },
	};
	for (const Change &change : changes) {
		const String what = change.name;
		const uint64_t builds = state.hlod_bundle_builds;
		change.apply();
		Watch watch;
		const bool taken = watch_until_steady(stage, watch, failure, [&]() { return change.taken() && state.hlod_selected_parents == 0; });
		MESSAGE(what, ": ", changed(stage, watch, builds), ", blue ", blue_pixels(watch.pixels), " of ", blue);
		CHECK_NEVER_DARK(watch, what);
		if (!taken) { FAIL(what, ": the edited world never took it: ", failure); return; }
		CHECK_MESSAGE(blue_pixels(watch.pixels) > blue / 2, what, ": the edit is gone (", blue_pixels(watch.pixels), " blue pixels of ", blue, ")");
	}
}

// Many edits far apart: the fresh nodes below the stale ones, all over the world, no longer fit a small pool together. The view needs
// only the few it sees. Whatever is changed then, the world draws in every frame, takes the change and keeps the edits.
// The edits come first, with a large pool: staging them needs all those nodes at once, so a small pool refuses such an edit from the
// start. A budget lowered afterwards is the way into this state.
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: a world with scattered edits and a small pool takes a lowered budget, a new setting and a lower budget again without a dark frame") {
	ScopedSetting budget(gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, 0);
	Stage stage;
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	stage.renderer->set_max_splats(999999); // Its large sorter makes the budget below one that the old and the new pool fit together (#1884).
	auto &state = stage.state();
	String failure;
	Watch start;
	if (!watch_until_detailed(stage, start, failure)) { FAIL("the view never reached its leaves: ", failure); return; }
	const String refused = stage.paint_leaf(12);
	if (!refused.is_empty()) { FAIL("the edits were not staged: ", refused); return; }
	Watch edited;
	if (!watch_until_steady(stage, edited, failure, [&]() { return stage.renderer->hlod_edit_served() && state.hlod_selected_parents == 0; })) { FAIL("the edits never came: ", failure); return; }
	const int64_t blue = blue_pixels(edited.pixels);
	const Ref<GaussianSplatHlodRuntimeData> served = stage.renderer->get_hlod_served_snapshot();
	uint32_t fresh_tops = 0; // The coarsest cut of the whole world, one page each.
	for (uint32_t n = 1; n < uint32_t(served->nodes.size()); ++n) { fresh_tops += !served->is_stale(n) && served->is_stale(served->nodes[n].topology.parent) ? 1 : 0; }
	const uint32_t full = state.hlod_stream_atlas_records / 1024u;
	// The pool gives up what a lower budget takes: to about ten pages, then two fewer.
	const int64_t small = int64_t(state.hlod_route_ledger.total() >> 20) - int64_t(uint64_t(full - 10u) * 1024u * sizeof(PackedGaussian) >> 20);
	struct Change {
		String name;
		std::function<void()> apply;
		std::function<bool()> taken;
	};
	const Change changes[] = {
		{ vformat("budget %d MiB", small), [&]() { budget.ps->set_setting(budget.key, small); }, [&]() { return state.hlod_budget_g_bytes == uint64_t(small) << 20; } },
		{ "quantization", []() { g_quantization_config.per_chunk_quantization = true; }, [&]() { return state.hlod_relative.quantized; } },
		{ "quantization back", []() { g_quantization_config.per_chunk_quantization = false; }, [&]() { return !state.hlod_relative.quantized; } },
		{ vformat("budget %d MiB", small - 1), [&]() { budget.ps->set_setting(budget.key, small - 1); }, [&]() { return state.hlod_budget_g_bytes == uint64_t(small - 1) << 20 || state.hlod_budget_g_refused_setting_mb == small - 1; } },
	};
	uint32_t smallest = UINT32_MAX;
	for (const Change &change : changes) {
		const uint64_t builds = state.hlod_bundle_builds;
		change.apply();
		Watch watch;
		const bool taken = watch_until_steady(stage, watch, failure, [&]() { return change.taken() && !state.hlod_pending_candidate.active; });
		smallest = MIN(smallest, state.hlod_stream_atlas_records / 1024u);
		MESSAGE(change.name, ": ", changed(stage, watch, builds), ", ", fresh_tops, " fresh tops, blue ", blue_pixels(watch.pixels), " of ", blue);
		CHECK_NEVER_DARK(watch, change.name);
		if (!taken) { FAIL(change.name, ": never taken: ", failure); return; }
		CHECK_MESSAGE(blue_pixels(watch.pixels) > blue / 2, change.name, ": the edit is gone (", blue_pixels(watch.pixels), " blue pixels of ", blue, ")");
	}
	if (smallest >= fresh_tops) { FAIL("forcing premise: the smallest pool of ", smallest, " pages holds the ", fresh_tops, " fresh tops of the world"); }
}

// The coarsest level of the new pool can never be read. The world goes on as it was, with one replacement and not one after another.
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: a change whose data cannot be read leaves the world drawing and does not build again and again") {
	Stage stage;
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	auto &state = stage.state();
	String failure;
	Watch start;
	if (!watch_until_detailed(stage, start, failure)) { FAIL("the view never reached its leaves: ", failure); return; }
	struct ReleaseWorkers {
		std::atomic<bool> &hold;
		~ReleaseWorkers() { hold.store(false); }
	} release_workers{ state.hlod_test_hold_candidate_workers };
	release_workers.hold.store(true); // Until the loader is broken: no read of the new pool starts before.
	g_quantization_config.per_chunk_quantization = true;
	int frames = 0, dark = 0, replacements = 0, failed = 0;
	Ref<HlodNodeStreamer> seen;
	const auto run = TestGaussianSplatting::gs_pump_until([&]() {
		const Vector<uint8_t> now = stage.frame();
		dark += !stage.drew() || lit_pixels(now) <= 0 ? 1 : 0;
		const Ref<HlodNodeStreamer> streamer = state.hlod_pending_candidate.streamer;
		if (streamer.is_valid() && streamer != seen) {
			seen = streamer;
			++replacements;
			HlodNodeStreamer::TestControl broken;
			broken.fail_validation = true;
			streamer->_test_set_control(broken);
		}
		failed += streamer.is_valid() && streamer->base_failed() ? 1 : 0;
		return ++frames >= 700;
	}, TestGaussianSplatting::GS_PUMP_DEADLINE_USEC, 699);
	if (!run.ready()) { FAIL("the frames did not complete ", run.describe()); return; }
	MESSAGE(frames, " frames, dark ", dark, ", replacements ", replacements, ", failed for good in ", failed);
	if (failed == 0) { FAIL("forcing premise: the root never failed for good"); return; }
	CHECK_MESSAGE(dark == 0, dark, " of ", frames, " frames showed no world");
	CHECK_MESSAGE(replacements == 1, replacements, " replacements were built for one change");
	seen.unref();
	release_workers.hold.store(false);
	// The next change is taken.
	g_quantization_config.per_chunk_quantization = false;
	Watch back;
	if (!watch_until_steady(stage, back, failure, [&]() { return !state.hlod_pending_candidate.active; })) { FAIL("never steady again: ", failure); return; }
	CHECK_NEVER_DARK(back, "taken back");
}

// The full pool must come back whenever the changes come: right after loading, when almost nothing is loaded yet, and twice in
// quick succession, while the bytes of the pool before still wait for the device.
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: changes right after loading and in quick succession under a tight budget still end with the full detail") {
	ScopedSetting budget(gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, 0);
	Stage stage;
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	if (!stage.resize(Size2i(1024, 64))) { FAIL("the target could not be resized"); return; }
	stage.scene_data.cam_transform = Transform3D(Basis(), Vector3(33.6f, 10.0f, 0.0f));
	String failure;
	Watch start;
	if (!watch_until_steady(stage, start, failure, []() { return true; })) { FAIL("no steady view: ", failure); return; }
	const uint64_t detail = stage.state().hlod_selected_splats;
	const uint32_t full = stage.state().hlod_stream_atlas_records;
	const auto as_before = [&]() { return stage.state().hlod_selected_splats >= detail - detail / 20u; };
	budget.ps->set_setting(budget.key, int64_t(stage.state().hlod_route_ledger.total() >> 20) + 6);
	bool &quantized = g_quantization_config.per_chunk_quantization;
	const auto until_drawn = [&]() { // From the full pool, almost empty yet.
		return TestGaussianSplatting::gs_pump_until([&]() {
			stage.frame();
			return stage.drew() && stage.state().hlod_stream_atlas_records >= full;
		});
	};
	const auto until_built = [&](Watch &r_watch) {
		const uint64_t builds = stage.state().hlod_bundle_builds;
		return TestGaussianSplatting::gs_pump_until([&]() {
			const Vector<uint8_t> now = stage.frame();
			r_watch.dark += !stage.drew() || lit_pixels(now) <= 0 ? 1 : 0;
			return stage.state().hlod_bundle_builds > builds;
		});
	};
	struct Arm {
		const char *name;
		int changes; // Of the quantization; each in the frame after the pool of the one before was adopted.
		bool reload; // The world is loaded again first: changed in the first frame that shows it.
		bool back_at_once; // The second change comes in the frame after the first, before any pool was adopted.
	};
	const Arm arms[] = { { "right after loading", 1, true, false }, { "right after loading, to the larger layout", 1, true, false }, { "twice", 2, false, false }, { "three times", 3, false, false }, { "there and back at once", 2, false, true } };
	for (const Arm &arm : arms) {
		const String what = arm.name;
		Watch watch;
		if (arm.reload) {
			stage.remove_node();
			stage.add_node();
			stage.scene_data.cam_transform = Transform3D(Basis(), Vector3(33.6f, 10.0f, 0.0f));
			stage.scene_data.cam_projection.set_perspective(70.0f, 16.0f, 0.1f, 200.0f);
			const auto drawn = until_drawn();
			if (!drawn.ready()) { FAIL(what, ": the reloaded world never drew ", drawn.describe()); return; }
			MESSAGE(what, ": ", stage.describe());
		}
		for (int i = 0; i < arm.changes; ++i) {
			quantized = !quantized;
			if (i + 1 == arm.changes) { break; }
			if (arm.back_at_once) {
				stage.frame();
				continue;
			}
			const auto built = until_built(watch);
			if (!built.ready()) { FAIL(what, ": no pool was adopted ", built.describe()); return; }
		}
		const uint64_t builds = stage.state().hlod_bundle_builds;
		const bool detailed = watch_until_steady(stage, watch, failure, as_before);
		MESSAGE(what, ": pool ", stage.state().hlod_stream_atlas_records, " of ", full, ", ", changed(stage, watch, builds));
		CHECK_NEVER_DARK(watch, what);
		CHECK_MESSAGE(stage.state().hlod_relative.quantized == quantized, what, ": the drawn pool has the old layout");
		CHECK_MESSAGE(stage.state().hlod_stream_atlas_records >= full, what, ": the pool stayed at ", stage.state().hlod_stream_atlas_records, " of ", full, " records");
		if (!detailed) { FAIL(what, ": the detail never came back: ", failure); return; }
	}
}

// What the hand-over may hold on the device. Only a budget lowered under the pool that draws lets the coarsest pool go over it, by
// at most the transition's margin, however often the budget moves meanwhile. A coarsest pool larger than that margin (beside a
// large object, whose splats every pool holds) never goes beside the old one then: that goes first and the view may be dark until
// its bytes are freed, but the peak stays. A change under an unchanged budget never goes over it.
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: the memory peak of a pool change stays within the budget, or within the margin when the budget itself was lowered") {
	for (const int object_splats : { 0, 8000, 20000 }) { // The middle one fits the margin once, not three times (released bytes stay for that long).
		const bool large = object_splats > 8000;
		ScopedSetting budget(gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, 0);
		Stage stage;
		if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
		auto &state = stage.state();
		const String what = vformat("object of %d splats", object_splats);
		String failure;
		Watch start;
		if (object_splats) {
			stage.object_splats = object_splats;
			stage.add_object(11.0f);
		}
		if (!watch_until_steady(stage, start, failure, [&]() { return state.hlod_selected_parents == 0 && state.hlod_instance_draw_records == (object_splats ? 1u : 0u); })) { FAIL("no steady view: ", failure); return; }
		const uint64_t held = state.hlod_route_ledger.total();
		const int64_t first = int64_t(held >> 20) - 1;
		stage.renderer->test_reset_hlod_route_peak();
		int dark = 0;
		// A dragged slider: another value in every frame.
		for (int i = 0; i < 8; ++i) {
			budget.ps->set_setting(budget.key, first - i);
			const Vector<uint8_t> now = stage.frame();
			dark += !stage.drew() || lit_pixels(now) <= 0 ? 1 : 0;
		}
		Watch after;
		const bool steady = watch_until_steady(stage, after, failure, []() { return true; });
		const uint64_t g = state.hlod_budget_g_bytes, peak = state.hlod_route_ledger.peak_bytes();
		const uint64_t margin = g / 100u * gs_hlod_budget::MARGIN_PERCENT, allowed = held + margin;
		const uint64_t root = (1024u + object_splats) * sizeof(PackedGaussian); // One page and the object.
		if ((root > margin) != large) { FAIL("forcing premise: a coarsest pool of ", root, " bytes, margin ", margin); return; }
		MESSAGE(what, ": held ", held, ", peak +", int64_t(peak) - int64_t(held), ", allowed +", allowed - held, ", G ", g, ", dark ", dark + after.dark);
		CHECK_MESSAGE(state.hlod_route_ledger.peak_samples() > 0, what, ": no peak was measured");
		CHECK_MESSAGE(peak <= allowed, what, ": the peak ", peak, " is over the ", held, " bytes held before by ", int64_t(peak) - int64_t(held));
		if (!large) { CHECK_MESSAGE(dark + after.dark == 0, what, ": ", dark + after.dark, " dark frames"); }
		if (!steady) { FAIL(what, ": never steady again: ", failure); return; }
		stage.renderer->test_reset_hlod_route_peak();
		for (const bool quantized : { true, false }) {
			g_quantization_config.per_chunk_quantization = quantized;
			Watch change;
			if (!watch_until_steady(stage, change, failure, []() { return true; })) { FAIL(what, ": quantization: ", failure); return; }
			if (object_splats == 0) { CHECK_NEVER_DARK(change, what); }
			MESSAGE(what, ": quantization ", quantized, ": ", change.dark, " dark of ", change.frames);
		}
		CHECK_MESSAGE(state.hlod_route_ledger.peak_bytes() <= g, what, ": quantization under an unchanged budget: peak ", state.hlod_route_ledger.peak_bytes(), " over G ", g);
	}
}

// A casting light latches the rows of the drawing pool before the publication hears of a new budget.
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: with a shadow light a lowered budget and a switched quantization draw the world in every frame") {
	ScopedSetting budget(gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, 0);
	Stage stage;
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	stage.casting_light = true;
	auto &state = stage.state();
	String failure;
	Watch start;
	if (!watch_until_detailed(stage, start, failure)) { FAIL("the view never reached its leaves: ", failure); return; }
	if (stage.light_frames < STEADY_FRAMES) { FAIL("forcing premise: the light view was ready in ", stage.light_frames, " frames"); return; }
	const int64_t mb = int64_t(state.hlod_route_ledger.total() >> 20);
	for (int i = 0; i < 4; ++i) {
		const String what = i < 3 ? vformat("budget %d MiB", mb - 2 * (i + 1)) : String("quantization");
		const uint64_t builds = state.hlod_bundle_builds;
		if (i < 3) { budget.ps->set_setting(budget.key, mb - 2 * (i + 1)); } else { g_quantization_config.per_chunk_quantization = true; }
		stage.light_frames = 0;
		Watch change;
		const bool steady = watch_until_steady(stage, change, failure, [&]() { return state.hlod_bundle_builds > builds; });
		MESSAGE(what, ": ", changed(stage, change, builds), ", light ready in ", stage.light_frames);
		CHECK_NEVER_DARK(change, what);
		CHECK_MESSAGE(stage.light_frames >= change.frames - 8, what, ": the light view was missing in ", change.frames - stage.light_frames, " frames");
		if (!steady) { FAIL(what, ": never steady again: ", failure); return; }
	}
}

// With amortized colours, a splat's colour is kept from frame to frame by its place in the atlas. The new pool puts other splats
// there: the object's colours must be its own from the first frame of the new pool on.
// Not a proof of the clearing at the commit: without it this case stays green (the splats seen here are never cached ones yet).
// The object stands in front of the wall and only its own opaque pixels are compared. The coarsest level, drawn while the new
// pool holds the root's page alone, is one node of the whole wall whose merged splats light the whole view above the wall's edge
// (#1852: with bake rule 5 they keep the leaves' coverage). In the wall's plane they blend over the object in either order, and
// no row next to the object is dark at that level.
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: with amortized colours an object keeps its colours through a pool change") {
	struct Features {
		PipelineFeatureSet before = g_pipeline_feature_set;
		~Features() { g_pipeline_feature_set = before; }
	} features;
	ScopedSetting budget(gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, 0);
	g_pipeline_feature_set.enable_sh_amortization = true;
	g_pipeline_feature_set.sh_amortization_divisor = 8;
	Stage stage;
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	stage.object_splats = 15500; // 16 pages, side by side in the image: in the root's pool they lie where the old pool had the wall.
	stage.add_object(11.8f, -3.8f); // 0.2 m in front of the wall: every splat of it is nearer than every splat of the wall.
	auto &state = stage.state();
	String failure;
	Watch start;
	if (!watch_until_steady(stage, start, failure, [&]() { return state.hlod_selected_parents == 0 && state.hlod_instance_draw_records == 1; })) { FAIL("no steady view with an object: ", failure); return; }
	if (!stage.renderer->get_performance_state().metrics.raster_feature_sh_amortization) { FAIL("forcing premise: the colours are not amortized"); return; }
	// Tight: the new root's pool puts the object right behind its one page.
	budget.ps->set_setting(budget.key, int64_t(state.hlod_route_ledger.total() >> 20) + 4);
	Watch tight;
	if (!watch_until_steady(stage, tight, failure, [&]() { return state.hlod_selected_parents == 0 && state.hlod_instance_draw_records == 1; })) { FAIL("no steady view under the tight budget: ", failure); return; }
	// The object's rows: beyond the wall's edge, which side of the picture that is. Its own pixels there: those in its own
	// colour in the settled view (the leaves light none of these rows), which its opaque splats cover completely.
	const auto lit_in = [&](int p_from) { return lit_pixels(start.pixels.slice(VIEW_SIZE.x * 4 * p_from, VIEW_SIZE.x * 4 * (p_from + 10))); };
	const int first_row = lit_in(0) > 0 ? 0 : VIEW_SIZE.y - 10;
	const auto object_rows = [&](const Vector<uint8_t> &p_pixels) { return p_pixels.slice(VIEW_SIZE.x * 4 * first_row, VIEW_SIZE.x * 4 * (first_row + 10)); };
	const Vector<uint8_t> object = object_rows(start.pixels);
	const auto colour_at = [](const Vector<uint8_t> &p_pixels, int64_t p_i) { return uint32_t(p_pixels[p_i]) | uint32_t(p_pixels[p_i + 1]) << 8 | uint32_t(p_pixels[p_i + 2]) << 16; };
	LocalVector<uint32_t> colours, counts; // The lit colours of the object's rows and how often each occurs.
	uint32_t own_colour = 0, own_count = 0;
	for (int64_t i = 0; i + 3 < object.size(); i += 4) {
		const uint32_t c = colour_at(object, i);
		if (c == 0) { continue; }
		int64_t k = colours.find(c);
		if (k < 0) {
			colours.push_back(c);
			counts.push_back(0);
			k = colours.size() - 1;
		}
		if (++counts[k] > own_count) {
			own_count = counts[k];
			own_colour = c;
		}
	}
	LocalVector<int64_t> own; // Byte offsets of the object's own pixels in its rows.
	for (int64_t i = 0; own_colour != 0 && i + 3 < object.size(); i += 4) {
		if (colour_at(object, i) == own_colour) { own.push_back(i); }
	}
	if (own.size() < 20) { FAIL("forcing premise: the object shows its own colour in ", int64_t(own.size()), " pixels of its rows"); return; }
	// The largest difference of one channel at the object's own pixels.
	const auto own_difference = [&](const Vector<uint8_t> &p_pixels) {
		const Vector<uint8_t> rows = object_rows(p_pixels);
		if (rows.size() != object.size()) { return 255; } // An unreadable frame is no proof of the right colours.
		int largest = 0;
		for (const int64_t i : own) {
			for (int c = 0; c < 3; ++c) { largest = MAX(largest, Math::abs(int(object[i + c]) - int(rows[i + c]))); }
		}
		return largest;
	};
	// Both quantization changes, every frame until 24 frames after the new pool. p_frame sees each frame.
	const auto change_pools = [&](const char *p_what, uint32_t &r_smallest, const std::function<void(const Vector<uint8_t> &, bool)> &p_frame) {
		r_smallest = UINT32_MAX;
		for (const bool quantized : { true, false }) {
			const uint64_t builds = state.hlod_bundle_builds;
			g_quantization_config.per_chunk_quantization = quantized;
			int after = 0;
			uint32_t smallest = UINT32_MAX;
			const auto changed_pool = TestGaussianSplatting::gs_pump_until([&]() {
				p_frame(stage.frame(), quantized);
				after += state.hlod_bundle_builds > builds ? 1 : 0;
				smallest = MIN(smallest, state.hlod_stream_atlas_records);
				return after >= 24;
			});
			if (!changed_pool.ready()) { FAIL(String(p_what), ": the pool was never replaced: ", changed_pool.describe()); return false; }
			if (smallest > 1024) { FAIL(String(p_what), ": forcing premise: no pool of the root alone, the smallest held ", smallest, " records"); return false; }
			r_smallest = MIN(r_smallest, smallest);
		}
		return true;
	};
	int wrong[2] = {}, worst[2] = {}, frames[2] = {};
	uint32_t smallest = 0;
	if (!change_pools("with the object", smallest, [&](const Vector<uint8_t> &p_now, bool p_quantized) {
			const int largest = own_difference(p_now);
			worst[p_quantized] = MAX(worst[p_quantized], largest);
			wrong[p_quantized] += largest > 24 ? 1 : 0; // The two layouts round differently; another splat's colour is far off.
			++frames[p_quantized];
		})) { return; }
	for (const bool quantized : { true, false }) {
		CHECK_MESSAGE(wrong[quantized] == 0, "quantized ", quantized, ": the object had wrong colours in ", wrong[quantized], " of ", frames[quantized], " frames (largest difference ", worst[quantized], ")");
	}
	// The same sequence without the object, as tight: the wall's coarsest level must light the object's own pixels, or this case
	// does not look where the root's light falls. The smallest margin of 1, 2, 4 and 8 MiB whose pool holds the root's page alone.
	stage.remove_object(0);
	Watch leaves;
	if (!watch_until_steady(stage, leaves, failure, [&]() { return state.hlod_selected_parents == 0 && state.hlod_instance_draw_records == 0; })) { FAIL("no steady view of the wall alone: ", failure); return; }
	const int64_t held = int64_t(state.hlod_route_ledger.total() >> 20);
	LocalVector<uint8_t> reached;
	reached.resize(own.size());
	bool root_pool = false;
	for (const int64_t margin : { 1, 2, 4, 8 }) {
		budget.ps->set_setting(budget.key, held + margin);
		Watch alone;
		if (!watch_until_steady(stage, alone, failure, [&]() { return state.hlod_selected_parents == 0; })) { continue; }
		for (uint8_t &r : reached) { r = 0; }
		bool changed = true;
		uint32_t alone_smallest = UINT32_MAX;
		for (const bool quantized : { true, false }) {
			const uint64_t builds = state.hlod_bundle_builds;
			g_quantization_config.per_chunk_quantization = quantized;
			int after = 0;
			const auto changed_pool = TestGaussianSplatting::gs_pump_until([&]() {
				const Vector<uint8_t> rows = object_rows(stage.frame());
				for (uint32_t k = 0; rows.size() == object.size() && k < own.size(); ++k) {
					reached[k] |= rows[own[k]] != 0 || rows[own[k] + 1] != 0 || rows[own[k] + 2] != 0 ? 1 : 0;
				}
				after += state.hlod_bundle_builds > builds ? 1 : 0;
				alone_smallest = MIN(alone_smallest, state.hlod_stream_atlas_records);
				return after >= 24;
			});
			changed = changed && changed_pool.ready();
		}
		if (changed && alone_smallest <= 1024) {
			root_pool = true;
			break;
		}
	}
	if (!root_pool) { FAIL("the wall alone: forcing premise: no pool of the root alone at a margin of 1, 2, 4 or 8 MiB"); return; }
	int64_t lit = 0;
	for (const uint8_t r : reached) { lit += r; }
	MESSAGE("the object's own pixels: ", int64_t(own.size()), ", of them lit by the wall alone in its pool changes: ", lit);
	CHECK_MESSAGE(lit >= 20, "forcing premise: the wall's coarsest level lights ", lit, " of the object's ", int64_t(own.size()), " own pixels");
}

// ---- The record limit of a streamed view follows from max_splats, its size and the budget alone (gs_hlod_bundle::view_overlap_limit).
// What was drawn before leaves no trace: the cut, its blended pairs, the image and what is asked of the storage are those of a fresh start.

// As watch_until_steady() for the large views of the dense wall, whose pixels are too many to read in every frame: a frame is dark when
// the route draws no world, and steady when nodes and fades did not change. The settled image is read once.
static constexpr int MAX_EXTENSIONS = 5;
static bool watch_large_until_steady(Stage &p_stage, Watch &r_watch, String &r_failure, const std::function<bool()> &p_wanted) {
	const auto &cut = p_stage.state().hlod_cut_telemetry;
	String digest;
	PackedFloat32Array fades;
	int steady = 0;
	const auto step = [&]() {
		p_stage.frame(false);
		const bool drew = p_stage.drew();
		r_watch.dark += drew ? 0 : 1;
		++r_watch.frames;
		steady = drew && p_wanted() && cut.drawn_digest == digest && cut.drawn_fades == fades ? steady + 1 : 0;
		digest = cut.drawn_digest;
		fades = cut.drawn_fades;
		return steady >= STEADY_FRAMES;
	};
	// A slow machine loads the pages of a dense view for longer than one deadline: another one follows as long as each finds more of the
	// nodes loaded than the one before, MAX_EXTENSIONS at most. A view that makes no progress fails after one deadline, as before.
	for (uint64_t loaded = p_stage.resident_nodes();; ++r_watch.extended) {
		const auto reached = TestGaussianSplatting::gs_pump_until(step);
		if (reached.ready()) { break; }
		const uint64_t now = p_stage.resident_nodes();
		if (now <= loaded || r_watch.extended >= MAX_EXTENSIONS) {
			r_failure = p_stage.describe() + " " + reached.describe();
			return false;
		}
		loaded = now;
	}
	r_watch.pixels = p_stage.frame();
	if (lit_pixels(r_watch.pixels) <= 0) { r_failure = "the settled view is black"; }
	return lit_pixels(r_watch.pixels) > 0;
}

// A settled view and what it was drawn with.
struct SettledView {
	uint64_t splats = 0, records = 0;
	int64_t limit = 0, store = 0;
	int dark = 0;
	uint32_t pairs = 0, refused_pairs = 0;
	uint32_t asked = 0;
	String digest;
	PackedFloat32Array fades;
	Vector<uint8_t> pixels;
};
static bool settle_view(Stage &p_stage, const Size2i &p_size, int p_max_splats, const Transform3D &p_camera, const String &p_what, SettledView &r_view, String &r_failure) {
	if (p_stage.target.get_buffers()->get_internal_size() != p_size && !p_stage.resize(p_size)) {
		r_failure = "the target could not be resized";
		return false;
	}
	p_stage.scene_data.cam_projection.set_perspective(70.0f, float(p_size.x) / float(p_size.y), 0.1f, 200.0f);
	p_stage.scene_data.cam_transform = p_camera;
	p_stage.renderer->set_max_splats(p_max_splats);
	auto &state = p_stage.state();
	const uint64_t growths = state.hlod_world_overlap_growths;
	Watch watch;
	if (!watch_large_until_steady(p_stage, watch, r_failure, [&]() { return p_stage.renderer->get_max_splats() == p_max_splats && !state.hlod_pending_candidate.active; })) { return false; }
	const auto &cut = state.hlod_cut_telemetry;
	r_view.splats = state.hlod_selected_splats;
	r_view.records = uint64_t(cut.page_report.estimated_records);
	r_view.limit = state.hlod_world_overlap_target_records;
	r_view.store = state.hlod_overlap_capacity_records;
	r_view.asked = MAX(state.hlod_world_overlap_demand_records, state.hlod_world_overlap_wish_records);
	r_view.dark = watch.dark;
	r_view.pairs = cut.fade_pairs;
	r_view.refused_pairs = cut.fade_refused;
	r_view.digest = cut.drawn_digest;
	r_view.fades = cut.drawn_fades;
	r_view.pixels = watch.pixels;
	MESSAGE(p_what, " ", p_size, ", max_splats ", p_max_splats, ": ", r_view.splats, " splats, ", r_view.records, " records, limit ", r_view.limit, ", store ", r_view.store, ", admitted ",
			state.hlod_world_overlap_admitted_records, ", asked ", r_view.asked, ", growths +", state.hlod_world_overlap_growths - growths, ", pairs ", int64_t(cut.fade_pairs), " (", int64_t(cut.fade_refused), " refused), G ", int64_t(state.hlod_budget_g_bytes >> 20), " MiB, live ",
			int64_t(state.hlod_route_ledger.live_bytes() >> 20), " MiB, ", watch.frames, " frames (", watch.extended, " more deadlines), ", watch.dark, " dark, ", p_stage.describe());
	return true;
}
// p_limited: max_splats gives the view a limit of its own; without one the statistic names the storage admitted instead.
static void check_same_view(const SettledView &p_view, const SettledView &p_fresh, const String &p_what, bool p_limited = true) {
	int largest = 0;
	const int64_t differing = differing_pixels(p_view.pixels, p_fresh.pixels, &largest);
	CHECK_MESSAGE(p_view.splats == p_fresh.splats, p_what, ": ", p_view.splats, " splats, ", p_fresh.splats, " expected");
	CHECK_MESSAGE((!p_view.digest.is_empty() && p_view.digest == p_fresh.digest), p_what, ": another set of nodes is drawn");
	CHECK_MESSAGE(p_view.fades == p_fresh.fades, p_what, ": the nodes are blended differently");
	CHECK_MESSAGE((!p_limited || p_view.limit == p_fresh.limit), p_what, ": limit ", p_view.limit, ", ", p_fresh.limit, " expected");
	CHECK_MESSAGE(p_view.asked == p_fresh.asked, p_what, ": asks the storage for ", p_view.asked, ", ", p_fresh.asked, " expected");
	CHECK_MESSAGE(differing == 0, p_what, ": ", differing, " pixels differ (largest difference ", largest, ")");
}
static const Size2i REFERENCE_SIZE(1920, 1080), LARGE_SIZE(2560, 1440);
static constexpr int DENSE_MAX_SPLATS = 750000; // Enough for a limit of its own (WORLD_OVERLAP_SEED_FLOOR_RECORDS); below it the demand alone counts.
static constexpr int DENSE_LOW_SPLATS = 600000; // Below it.
static Transform3D dense_camera(float p_distance) { return Transform3D(Basis(), Vector3(12.0f, 10.0f, -4.0f + p_distance)); }

TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: a larger view draws no fewer splats at the same max_splats, and a view shows the same after other sizes and values as in a fresh renderer") {
	Stage stage(true);
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	const Transform3D camera = stage.scene_data.cam_transform;
	String failure;
	SettledView large, raised, back, low, again, smaller;
	if (!settle_view(stage, LARGE_SIZE, DENSE_MAX_SPLATS, camera, "larger view first", large, failure) ||
			!settle_view(stage, LARGE_SIZE, DENSE_MAX_SPLATS + 60000, camera, "raised", raised, failure) ||
			!settle_view(stage, LARGE_SIZE, DENSE_MAX_SPLATS, camera, "lowered again", back, failure) ||
			!settle_view(stage, LARGE_SIZE, DENSE_LOW_SPLATS, camera, "lowered below a limit", low, failure) ||
			!settle_view(stage, LARGE_SIZE, DENSE_MAX_SPLATS, camera, "raised again", again, failure) ||
			!settle_view(stage, REFERENCE_SIZE, DENSE_MAX_SPLATS, camera, "smaller view after it", smaller, failure)) {
		FAIL(failure);
		return;
	}
	const auto restart = [&]() {
		const ObjectID used = stage.renderer->get_instance_id();
		stage.remove_node();
		stage.add_node();
		return stage.renderer.is_valid() && stage.renderer->get_instance_id() != used;
	};
	SettledView fresh, fresh_low;
	if (!restart()) { FAIL("forcing premise: no fresh renderer"); return; }
	if (!settle_view(stage, REFERENCE_SIZE, DENSE_MAX_SPLATS, camera, "the smaller view, fresh", fresh, failure)) { FAIL(failure); return; }
	const uint32_t target = stage.state().hlod_budget_classes.streamed_world_target;
	if (!restart()) { FAIL("forcing premise: no fresh renderer"); return; }
	if (!settle_view(stage, LARGE_SIZE, DENSE_LOW_SPLATS, camera, "the low value, fresh", fresh_low, failure)) { FAIL(failure); return; }
	CHECK_MESSAGE(large.splats >= fresh.splats, "the larger view drew ", large.splats, " splats, the smaller one ", fresh.splats);
	CHECK_MESSAGE(raised.splats > large.splats, "a raised max_splats drew ", raised.splats, " splats, ", large.splats, " before");
	check_same_view(back, large, "max_splats raised and lowered");
	check_same_view(low, fresh_low, "max_splats lowered below a limit of its own", false);
	check_same_view(again, large, "max_splats raised from there");
	check_same_view(smaller, fresh, "a smaller view after a larger one");
	// Both sides of the target: the smaller view fits it, the larger one needs more.
	const double usable = gs_hlod_runtime::kRecordAdmissionFactor * double(target);
	if (target == 0 || double(fresh.records) > usable || double(large.records) <= usable) {
		FAIL("forcing premise: the smaller view needs ", fresh.records, " records, the larger one ", large.records, ", the target allows ", usable);
	}
	CHECK_MESSAGE(fresh.limit == int64_t(target), "the limit at 1920 x 1080 is ", fresh.limit, ", the target ", target);
}

// The estimate of a node has no upper bound in pixels: a camera inside the splats asks for any number of records.
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: a view shows the same after a close-up and after one extreme frame as in a fresh renderer") {
	Stage stage(true);
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	const Transform3D camera = stage.scene_data.cam_transform;
	String failure;
	for (const Size2i &size : { REFERENCE_SIZE, LARGE_SIZE }) {
		SettledView fresh, near, back, after;
		if (size == LARGE_SIZE) { stage.tau = 6.5f; } // Many blended pairs, for which the target's storage has no room.
		stage.remove_node();
		stage.add_node();
		if (!settle_view(stage, size, DENSE_MAX_SPLATS, camera, "fresh", fresh, failure) ||
				!settle_view(stage, size, DENSE_MAX_SPLATS, dense_camera(0.6f), "close-up", near, failure) ||
				!settle_view(stage, size, DENSE_MAX_SPLATS, camera, "back", back, failure)) {
			FAIL(failure);
			return;
		}
		check_same_view(back, fresh, "after a close-up");
		CHECK_MESSAGE(near.digest != fresh.digest, "forcing premise: the close-up draws the same nodes");
		CHECK_MESSAGE((size != LARGE_SIZE || fresh.pairs > 0), "forcing premise: no blended pair is drawn");
		CHECK_MESSAGE(fresh.refused_pairs == 0, "a fresh view leaves ", fresh.refused_pairs, " blended pairs out");
		const int64_t store = stage.state().hlod_overlap_capacity_records;
		stage.scene_data.cam_transform = dense_camera(0.02f);
		stage.frame();
		MESSAGE("extreme frame: ", stage.describe(), ", asked ", MAX(stage.state().hlod_world_overlap_demand_records, stage.state().hlod_world_overlap_wish_records));
		if (!settle_view(stage, size, DENSE_MAX_SPLATS, camera, "after one extreme frame", after, failure)) { FAIL(failure); return; }
		check_same_view(after, fresh, "after one extreme frame");
		CHECK_MESSAGE(after.store == store, "one extreme frame took the storage from ", store, " to ", after.store, " records");
		CHECK_MESSAGE(after.store >= after.limit, "forcing premise: the storage of ", after.store, " records does not hold the limit of ", after.limit);
	}
}

// A blended pair whose nodes are all loaded names no demand when it lacks records; the storage grows for it all the same. The threshold
// in pixels follows the size, so the larger view picks the levels the smaller one has loaded, and only the records are short.
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: loaded pairs of blended levels are drawn in a larger view, also when they alone lack records") {
	static constexpr int EVERY_LEAF = int(DENSE_COLUMNS * DENSE_ROWS) + 6000;
	static constexpr float LARGE_TAU = 6.4f;
	Stage stage(true);
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	const Transform3D camera = stage.scene_data.cam_transform;
	stage.tau = LARGE_TAU * float(REFERENCE_SIZE.y) / float(LARGE_SIZE.y);
	stage.remove_node();
	stage.add_node();
	String failure;
	SettledView small, large;
	if (!settle_view(stage, REFERENCE_SIZE, EVERY_LEAF, camera, "smaller view", small, failure)) { FAIL(failure); return; }
	auto &state = stage.state();
	state.hlod_tau_px = LARGE_TAU; // Not through the node, which would submit the world anew and load it again.
	if (!stage.resize(LARGE_SIZE)) { FAIL("the target could not be resized"); return; }
	stage.frame();
	MESSAGE("first larger frame: pairs ", int64_t(state.hlod_cut_telemetry.fade_pairs), " (", int64_t(state.hlod_cut_telemetry.fade_refused), " refused), demand ", state.hlod_world_overlap_demand_records, ", wish ",
			state.hlod_world_overlap_wish_records, ", store ", state.hlod_overlap_capacity_records, ", ", stage.describe());
	CHECK_MESSAGE((state.hlod_cut_telemetry.fade_refused > 0 && state.hlod_world_overlap_demand_records == 0), "forcing premise: pairs alone lack records");
	if (!settle_view(stage, LARGE_SIZE, EVERY_LEAF, camera, "larger view", large, failure)) { FAIL(failure); return; }
	CHECK_MESSAGE(large.refused_pairs == 0, large.refused_pairs, " of ", large.pairs + large.refused_pairs, " blended pairs are left out");
	CHECK_MESSAGE(large.pairs == small.pairs, "the larger view blends ", large.pairs, " pairs, the smaller one ", small.pairs);
}

// Two views of different size in every frame share the storage: each is drawn as it is alone.
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: two views of different size in one frame each show what they show alone") {
	Stage stage(true);
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	const Transform3D camera = stage.scene_data.cam_transform;
	String failure;
	SettledView alone[2];
	const Size2i sizes[2] = { REFERENCE_SIZE, LARGE_SIZE };
	for (int i = 0; i < 2; ++i) {
		if (!settle_view(stage, sizes[i], DENSE_MAX_SPLATS, camera, "alone", alone[i], failure)) { FAIL(failure); return; }
		stage.remove_node();
		stage.add_node();
	}
	stage.renderer->set_max_splats(DENSE_MAX_SPLATS);
	TestGaussianSplatting::GsTestPresentTarget targets[2]{ TestGaussianSplatting::GsTestPresentTarget(sizes[0]), TestGaussianSplatting::GsTestPresentTarget(sizes[1]) };
	if (!targets[0].is_valid() || !targets[1].is_valid()) { FAIL("the targets could not be created"); return; }
	Vector<uint8_t> shown[2];
	String digests[2];
	int64_t limits[2] = {};
	int steady = 0;
	const auto reached = TestGaussianSplatting::gs_pump_until([&]() {
		stage.tree->process(0.0);
		bool same = true;
		for (int i = 0; i < 2; ++i) {
			if (!targets[i].clear_to_black()) { return false; }
			stage.render_data.render_buffers = targets[i].get_buffers();
			stage.scene_data.cam_projection.set_perspective(70.0f, float(sizes[i].x) / float(sizes[i].y), 0.1f, 200.0f);
			stage.renderer->render_scene_instance(&stage.render_data);
			const String digest = stage.state().hlod_cut_telemetry.drawn_digest;
			same = same && stage.drew() && digest == digests[i];
			digests[i] = digest;
			if (steady + 1 >= STEADY_FRAMES) { shown[i] = targets[i].read_pixels(); }
			limits[i] = stage.state().hlod_world_overlap_target_records;
		}
		TestGaussianSplatting::gs_end_real_frame(stage.renderer->get_device_state().rd);
		steady = same ? steady + 1 : 0;
		return steady >= STEADY_FRAMES;
	});
	stage.render_data.render_buffers = stage.target.get_buffers();
	if (!reached.ready()) { FAIL("never steady: ", stage.describe(), " ", reached.describe()); return; }
	for (int i = 0; i < 2; ++i) {
		int largest = 0;
		const int64_t differing = differing_pixels(shown[i], alone[i].pixels, &largest);
		CHECK_MESSAGE(limits[i] == alone[i].limit, sizes[i], ": limit ", limits[i], ", alone ", alone[i].limit);
		CHECK_MESSAGE(differing == 0, sizes[i], ": ", differing, " pixels differ from the view alone (largest difference ", largest, ")");
	}
	CHECK_MESSAGE(limits[0] < limits[1], "forcing premise: both views have the same limit ", limits[0]);
}

// Under a lowered budget that holds all that is there, a view may keep more than a fresh renderer gets, never less. Raised again, the
// budget gives back what was there.
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: a larger view under a lowered budget draws in every frame, no fewer splats than a fresh renderer, and all of them once it is raised again") {
	ScopedSetting budget(gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, 0);
	Stage stage(true);
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	const Transform3D camera = stage.scene_data.cam_transform;
	String failure;
	SettledView ample, lowered, raised, fresh, tight;
	if (!settle_view(stage, LARGE_SIZE, DENSE_MAX_SPLATS, camera, "ample", ample, failure)) { FAIL(failure); return; }
	const int64_t held = int64_t(stage.state().hlod_route_ledger.live_bytes() >> 20);
	const int64_t mb = held + 16; // All that is held fits; a second storage of the whole limit beside the first one does not.
	budget.ps->set_setting(budget.key, mb);
	if (!settle_view(stage, LARGE_SIZE, DENSE_MAX_SPLATS, camera, "lowered", lowered, failure)) { FAIL(failure); return; }
	CHECK_MESSAGE(stage.state().hlod_budget_g_bytes == uint64_t(mb) << 20, "forcing premise: ", mb, " MiB was refused");
	budget.ps->set_setting(budget.key, 0);
	if (!settle_view(stage, LARGE_SIZE, DENSE_MAX_SPLATS, camera, "raised", raised, failure)) { FAIL(failure); return; }
	// Known gap: a budget that makes the pool smaller. The storage never shrinks and leaves less for the pages, so this view ends
	// with fewer splats than a fresh one (ADR 13.4). It draws in every frame; the numbers are in the message above.
	budget.ps->set_setting(budget.key, held - 85);
	if (!settle_view(stage, LARGE_SIZE, DENSE_MAX_SPLATS, camera, "lowered below what is held", tight, failure)) { FAIL(failure); return; }
	budget.ps->set_setting(budget.key, mb);
	stage.remove_node();
	stage.add_node();
	if (!settle_view(stage, LARGE_SIZE, DENSE_MAX_SPLATS, camera, "fresh", fresh, failure)) { FAIL(failure); return; }
	for (const SettledView &view : { lowered, raised, tight }) { CHECK_MESSAGE(view.dark == 0, view.dark, " frames showed no world"); }
	CHECK(lowered.limit == fresh.limit);
	CHECK_MESSAGE(lowered.splats >= fresh.splats, "the lowered budget left ", lowered.splats, " splats, a fresh renderer draws ", fresh.splats);
	check_same_view(raised, ample, "the budget lowered and raised");
}

// Objects and the world share the storage. While it grows for the world, and where the world's whole limit does not fit the budget, an
// object in view is drawn in every frame. At no budget tried (480 to 640 MiB) both hold at once.
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: objects in view are drawn in every frame while the storage grows, also when the world's whole limit does not fit") {
	struct Row {
		int64_t mb;
		bool grows, fits;
	};
	for (const Row &row : { Row{ 0, true, true }, Row{ 520, true, true }, Row{ 480, false, false } }) {
		const int64_t mb = row.mb;
		ScopedSetting budget(gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, mb);
		Stage stage(true);
		if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
		stage.object_splats = 2000;
		stage.add_object(11.0f);
		auto &state = stage.state();
		if (!stage.resize(LARGE_SIZE)) { FAIL("the target could not be resized"); return; }
		stage.renderer->set_max_splats(DENSE_MAX_SPLATS);
		String failure;
		int missing = 0, shown = 0;
		Watch watch;
		const bool settled = watch_large_until_steady(stage, watch, failure, [&]() {
			const bool there = stage.drew() && state.hlod_instance_draw_records > 0 && state.hlod_instance_refused_objects == 0;
			shown += there ? 1 : 0;
			missing += shown > 0 && !there ? 1 : 0;
			return there;
		});
		const String what = mb ? vformat("%d MiB", mb) : String("no budget");
		MESSAGE(what, ": ", watch.frames, " frames, object missing in ", missing, ", limit ", state.hlod_world_overlap_target_records, ", store ", state.hlod_overlap_capacity_records, ", growths ",
				state.hlod_world_overlap_growths, " / ", state.hlod_instance_overlap_growths, ", object records ", state.hlod_instance_reserve_records, ", ", stage.describe());
		if (!settled) { FAIL(what, ": ", failure); return; }
		CHECK_MESSAGE(missing == 0, what, ": the object was missing in ", missing, " of ", watch.frames, " frames");
		if (row.grows) { CHECK_MESSAGE(state.hlod_world_overlap_growths > 0, what, ": forcing premise: the storage never grew for the world"); }
		CHECK_MESSAGE((int64_t(state.hlod_overlap_capacity_records) < state.hlod_world_overlap_target_records) == !row.fits, what, ": forcing premise: store ", state.hlod_overlap_capacity_records, ", limit ", state.hlod_world_overlap_target_records);
	}
}

// A camera with NaN or infinite values (a broken script, a division by zero) draws no world splat, says why, neither crashes
// nor floods the log, changes nothing that is loaded, and the next valid camera shows the old image at once.
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: a NaN or infinite camera is refused quietly and the next valid camera shows the old image") {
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
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: reloading the sorting settings replaces the sort buffers and the next frames show the same image (#980)") {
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

// ---- The room that is left: pools that were priced too small (#1899, #1900, #1903).
static constexpr int SMALL_SORTER = 32768; // max_splats: a sorter for a million splats hides the fault.

// A game changes its level: `world` becomes another one. The same splats, view and budget show the same detail as in the first world.
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: a world that replaces another one shows its full detail") {
	ScopedSetting budget(gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, 400);
	static constexpr int MAX_SPLATS = 1000000; // The default.
	Stage stage(true);
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	const Transform3D camera = stage.scene_data.cam_transform;
	String failure;
	SettledView first, second;
	if (!settle_view(stage, Size2i(1920, 1080), MAX_SPLATS, camera, "the first world", first, failure)) { FAIL("the first world: ", failure); return; }
	stage.node->set_world(DenseWorldFile::load());
	stage.node->apply_world();
	if (!settle_view(stage, Size2i(1920, 1080), MAX_SPLATS, camera, "the second world", second, failure)) { FAIL("the second world: ", failure); return; }
	CHECK_MESSAGE(second.splats >= first.splats - first.splats / 20u, "the second world draws ", second.splats, " splats, the first one ", first.splats, ", with ", int64_t(stage.state().hlod_route_ledger.total() >> 20), " of 400 MiB in use");
}

// The full pool fits this budget: the same world and view drew with it before.
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: a world loaded again under a tight budget grows its pool into the room that is left") {
	ScopedSetting budget(gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, 0);
	Stage stage;
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	if (!stage.resize(Size2i(1024, 64))) { FAIL("the target could not be resized"); return; }
	const auto look = [&]() {
		stage.renderer->set_max_splats(SMALL_SORTER);
		stage.scene_data.cam_transform = Transform3D(Basis(), Vector3(33.6f, 10.0f, 0.0f));
		stage.scene_data.cam_projection.set_perspective(70.0f, 16.0f, 0.1f, 200.0f);
	};
	look();
	String failure;
	Watch start, again;
	if (!watch_until_steady(stage, start, failure, []() { return true; })) { FAIL("no steady view: ", failure); return; }
	const uint32_t full = stage.state().hlod_stream_atlas_records;
	const uint64_t bytes = stage.state().hlod_route_ledger.total();
	budget.ps->set_setting(budget.key, 75);
	stage.remove_node();
	stage.add_node();
	look();
	if (!watch_until_steady(stage, again, failure, []() { return true; })) { FAIL("the world loaded again never drew: ", failure); return; }
	const uint32_t pool = stage.state().hlod_stream_atlas_records;
	if (bytes >= uint64_t(75) << 20) { FAIL("forcing premise: the full pool does not fit 75 MiB"); return; }
	CHECK_MESSAGE(pool >= full, "loaded again: a pool of ", pool, " records, ", full, " before, with ", int64_t(stage.state().hlod_route_ledger.total() >> 20), " of 75 MiB in use");
}

// A world with scattered edits takes a lower budget. The next change builds its pool anew: the pool must hold what the views need of an
// edited world, or the budget must not be taken. Refused is fine: the world then draws on under the old one.
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: an edited world that took a lower budget draws again after the next change") {
	for (const bool again : { false, true }) { // The next change: another layout, or a budget one MiB lower again.
		ScopedSetting budget(gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, 0);
		Stage stage;
		if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
		stage.renderer->set_max_splats(SMALL_SORTER);
		auto &state = stage.state();
		String failure;
		Watch start, edited;
		if (!watch_until_detailed(stage, start, failure)) { FAIL("the view never reached its leaves: ", failure); return; }
		const String refused = stage.paint_leaf(12);
		if (!refused.is_empty()) { FAIL("the edits were not staged: ", refused); return; }
		if (!watch_until_steady(stage, edited, failure, [&]() { return stage.renderer->hlod_edit_served() && state.hlod_selected_parents == 0; })) { FAIL("the edits never came: ", failure); return; }
		const int64_t mb = again ? 32 : 28;
		const auto budget_answered = [&](int64_t p_mb) { return state.hlod_budget_g_bytes == uint64_t(p_mb) << 20 || state.hlod_budget_g_refused_setting_mb == p_mb; };
		budget.ps->set_setting(budget.key, mb);
		Watch lowered, changed_again;
		if (!watch_until_steady(stage, lowered, failure, [&]() { return budget_answered(mb); })) { FAIL("the lower budget: ", failure); return; }
		const bool taken = state.hlod_budget_g_bytes == uint64_t(mb) << 20;
		if (again) { budget.ps->set_setting(budget.key, mb - 1); } else { g_quantization_config.per_chunk_quantization = true; }
		const bool drawn = watch_until_steady(stage, changed_again, failure, [&]() { return again ? budget_answered(mb - 1) : state.hlod_relative.quantized; });
		g_quantization_config.per_chunk_quantization = false;
		CHECK_MESSAGE(drawn, mb, " MiB (", String(taken ? "taken" : "refused"), "), then ", String(again ? "one MiB less" : "another layout"), ": ", changed_again.dark, " of ", changed_again.frames, " frames dark: ", failure);
	}
}

// #1934: loaded again, a world is priced for the project's window before its view is known. The view is smaller: the world draws. Under
// a budget that no view fits it stays refused, and is not asked again in every frame.
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: a world refused for the window size draws once its smaller view is known") {
	ScopedSetting budget(gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, 0);
	Stage stage;
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	if (!stage.resize(Size2i(1024, 64))) { FAIL("the target could not be resized"); return; }
	const auto load_again = [&](int64_t p_mb) {
		budget.ps->set_setting(budget.key, p_mb);
		stage.remove_node();
		stage.add_node();
		stage.scene_data.cam_transform = Transform3D(Basis(), Vector3(33.6f, 10.0f, 0.0f));
		stage.scene_data.cam_projection.set_perspective(70.0f, 16.0f, 0.1f, 200.0f);
		return stage.state().hlod_world_admission == gs_hlod_budget::WorldAdmission::REFUSED;
	};
	if (!load_again(60)) { FAIL("forcing premise: 60 MiB hold the world and a view of the window's size"); return; }
	String failure;
	Watch again;
	const bool drawn = watch_until_steady(stage, again, failure, []() { return true; });
	CHECK_MESSAGE(drawn, "loaded again under 60 MiB: ", again.dark, " of ", again.frames, " frames dark: ", failure);
	if (!load_again(8)) { FAIL("forcing premise: 8 MiB hold the world"); return; }
	for (int i = 0; i < 10; ++i) { stage.frame(false); }
	const uint64_t asked = stage.state().hlod_world_admissions;
	for (int i = 0; i < 100; ++i) { stage.frame(false); }
	CHECK_MESSAGE(stage.state().hlod_world_admission == gs_hlod_budget::WorldAdmission::REFUSED, "8 MiB were taken");
	CHECK_MESSAGE(stage.state().hlod_world_admissions == asked, "refused and unchanged, the world was asked again ", stage.state().hlod_world_admissions - asked, " times in 100 frames");
}

// #1928: a lower budget is refused, or the edited world draws under it. It never stays dark.
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: an edited world draws under every lower budget it takes") {
	int taken = 0, refused = 0;
	for (int64_t mb = 30; mb >= 26; --mb) {
		ScopedSetting budget(gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, 0);
		Stage stage;
		if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
		stage.renderer->set_max_splats(SMALL_SORTER);
		g_quantization_config.per_chunk_quantization = true;
		auto &state = stage.state();
		String failure;
		Watch start, edited, lowered;
		if (!watch_until_detailed(stage, start, failure)) { FAIL("the view never reached its leaves: ", failure); return; }
		const String reason = stage.paint_leaf(12);
		if (!reason.is_empty()) { FAIL("the edits were not staged: ", reason); return; }
		if (!watch_until_steady(stage, edited, failure, [&]() { return stage.renderer->hlod_edit_served() && state.hlod_selected_parents == 0; })) { FAIL("the edits never came: ", failure); return; }
		if (!state.hlod_relative.quantized) { FAIL("forcing premise: the pages are not quantized"); return; }
		budget.ps->set_setting(budget.key, mb);
		const bool drawn = watch_until_steady(stage, lowered, failure, [&]() { return state.hlod_budget_g_bytes == uint64_t(mb) << 20 || state.hlod_budget_g_refused_setting_mb == mb; });
		const bool took = state.hlod_budget_g_bytes == uint64_t(mb) << 20;
		(took ? taken : refused)++;
		const uint64_t builds = state.hlod_bundle_builds, absent = state.hlod_world_absent_frames;
		for (int i = 0; drawn && i < 100; ++i) { stage.frame(false); }
		// The pool may be priced once more when the old bytes are gone.
		CHECK_MESSAGE(state.hlod_bundle_builds <= builds + 1, mb, " MiB: ", state.hlod_bundle_builds - builds, " pools built in 100 frames of a scene that stands still");
		CHECK_MESSAGE(state.hlod_world_absent_frames == absent, mb, " MiB: ", state.hlod_world_absent_frames - absent, " of 100 later frames without the world");
		g_quantization_config.per_chunk_quantization = false;
		MESSAGE(mb, " MiB ", String(took ? "taken" : "refused"), ": ", lowered.dark, " of ", lowered.frames, " frames dark, ", stage.describe());
		CHECK_MESSAGE(drawn, mb, " MiB (", String(took ? "taken" : "refused"), "): ", lowered.dark, " of ", lowered.frames, " frames dark: ", failure);
	}
	if (taken == 0 || refused == 0) { FAIL("forcing premise: ", taken, " budgets taken, ", refused, " refused"); }
}

// Room that comes free later: a larger budget, or an object that goes. The world ends in the detail of a fresh start, and nothing is
// built while the scene stands still.
// Green without the fixes for #1900 and #1903 as well: it guards the way back.
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: a pool without room grows once room comes free, and is not built again and again") {
	static constexpr int MAX_SPLATS = 1000000;
	static constexpr int64_t TIGHT = 300, WIDE = 420;
	const Size2i size(1920, 1080);
	ScopedSetting budget(gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, WIDE);
	String failure;
	SettledView fresh, view;
	auto camera = Transform3D();
	uint32_t full_pool = 0;
	const auto stands_still = [&](Stage &p_stage, const String &p_what) {
		CHECK_MESSAGE(view.splats * 20 >= fresh.splats * 19, p_what, ": ", view.splats, " splats once the room is free, ", fresh.splats, " in a fresh start");
		const uint64_t still = p_stage.state().hlod_bundle_builds;
		for (int i = 0; i < 300; ++i) { p_stage.frame(false); }
		CHECK_MESSAGE(p_stage.state().hlod_bundle_builds == still, p_what, ": ", p_stage.state().hlod_bundle_builds - still, " builds while nothing changed");
	};
	{
		Stage stage(true);
		if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
		camera = stage.scene_data.cam_transform;
		auto &state = stage.state();
		if (!settle_view(stage, size, MAX_SPLATS, camera, "a fresh start", fresh, failure)) { FAIL(failure); return; }
		full_pool = state.hlod_stream_atlas_records;
		for (int turn = 0; turn < 2; ++turn) {
			budget.ps->set_setting(budget.key, TIGHT);
			if (!settle_view(stage, size, MAX_SPLATS, camera, "a lower budget", view, failure)) { FAIL(failure); return; }
			if (view.splats * 10 >= fresh.splats * 9) { FAIL("forcing premise: the lower budget leaves ", view.splats, " of ", fresh.splats, " splats"); return; }
			const uint64_t builds = state.hlod_bundle_builds;
			budget.ps->set_setting(budget.key, WIDE);
			if (!settle_view(stage, size, MAX_SPLATS, camera, "the budget raised again", view, failure)) { FAIL(failure); return; }
			CHECK_MESSAGE(state.hlod_bundle_builds - builds <= 3, "turn ", turn, ": ", state.hlod_bundle_builds - builds, " builds for one change"); // Measured: 3 on master and here. The coarsest cut, then the pool, then its final size.
		}
		stands_still(stage, "a larger budget");
	}
	// An object that comes later than the world is refused where it does not fit. This one is there first. It stands beside the picture.
	Stage stage(true);
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	stage.remove_node();
	stage.object_splats = 400000;
	stage.add_object(60.0f);
	stage.add_node();
	auto &state = stage.state();
	if (!settle_view(stage, size, MAX_SPLATS, camera, "beside an object", view, failure)) { FAIL(failure); return; }
	const uint32_t small_pool = state.hlod_stream_atlas_records;
	MESSAGE("pool: ", full_pool, " records alone, ", small_pool, " beside the object of ", int64_t(state.hlod_instance_region.records));
	if (view.splats * 10 >= fresh.splats * 9 || small_pool >= full_pool) { FAIL("forcing premise: beside the object ", view.splats, " of ", fresh.splats, " splats, a pool of ", small_pool, " of ", full_pool, " records"); return; }
	const uint64_t builds = state.hlod_bundle_builds;
	stage.remove_object(0);
	if (!settle_view(stage, size, MAX_SPLATS, camera, "the object is gone", view, failure)) { FAIL(failure); return; }
	CHECK_MESSAGE(state.hlod_bundle_builds - builds <= 3, "the object is gone: ", state.hlod_bundle_builds - builds, " builds for one change");
	stands_still(stage, "an object that went");
}

// #1939: under a tight budget the pages and the overlap records share the room. A higher max_splats once drew fewer splats, because the
// storage was kept small for a pool the view never filled. A pool of the coarsest level alone may come first: the world shows earlier.
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: under a tight budget a higher max_splats draws no fewer splats") {
	const Size2i size(3840, 2160);
	for (int64_t mb : { 550, 600, 650, 700, 750, 800, 900 }) {
		ScopedSetting budget(gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, mb);
		SettledView views[2];
		const int values[] = { DENSE_LOW_SPLATS, 1000000 };
		for (int i = 0; i < 2; ++i) {
			const String what = vformat("%d MiB, max_splats %d", mb, values[i]);
			Stage stage(true);
			if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
			if (!stage.resize(size)) { FAIL("the target could not be resized"); return; }
			stage.scene_data.cam_projection.set_perspective(70.0f, float(size.x) / float(size.y), 0.1f, 200.0f);
			stage.renderer->set_max_splats(values[i]);
			auto &state = stage.state();
			for (int frame = 0; frame < 200 && state.hlod_bundle_builds == 0; ++frame) { stage.frame(false); }
			if (state.hlod_bundle_builds != 1) { FAIL(what, ": ", state.hlod_bundle_builds, " builds where the first pool is looked at"); return; }
			const uint64_t first = state.hlod_stream_atlas_records;
			String failure;
			if (!settle_view(stage, size, values[i], stage.scene_data.cam_transform, what, views[i], failure)) { FAIL_CHECK(what, ": ", failure); }
			const uint64_t builds = state.hlod_bundle_builds, live = state.hlod_route_ledger.live_bytes();
			const uint64_t coarsest = (uint64_t(state.hlod_snapshot->nodes[0].topology.payload_count) + 1023u) / 1024u * 1024u;
			MESSAGE(what, ": ", builds, " builds, the first of ", first / 1024u, " pages, now ", state.hlod_stream_atlas_records / 1024u, " pages, ", int64_t(live >> 20), " MiB in use");
			CHECK_MESSAGE((builds == 1 || (builds == 2 && first <= coarsest)), what, ": ", builds, " builds, the first pool of ", first, " records, the coarsest level has ", coarsest);
			CHECK_MESSAGE(live <= uint64_t(mb) << 20, what, ": ", int64_t(live), " bytes in use");
			int dark = 0;
			for (int frame = 0; frame < 100; ++frame) {
				stage.frame(false);
				dark += state.hlod_selected_splats == 0 ? 1 : 0;
			}
			CHECK_MESSAGE((dark == 0 && state.hlod_bundle_builds == builds), what, ": ", dark, " dark frames and ", state.hlod_bundle_builds - builds, " builds in 100 frames of a view that stands");
		}
		CHECK_MESSAGE(views[1].splats >= views[0].splats, mb, " MiB: ", views[1].splats, " splats with the higher max_splats, ", views[0].splats, " with the lower one");
	}
}

// Green without the fix for #1903 as well, as long as the sorter is large: then the route goes over the budget, draws nothing for two frames
// and prices the pool after the old bytes are gone. With the small sorter of #1884 it needs the fix.
TEST_CASE("[GaussianSplatting][HLOD][World][StreamedPromise][SceneTree][RequiresGPU] streamed promise: a world that is removed and added again under one budget keeps its detail") {
	ScopedSetting budget(gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, 400);
	static constexpr int MAX_SPLATS = 1000000; // The default.
	Stage stage(true);
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	const Transform3D camera = stage.scene_data.cam_transform;
	stage.object_splats = 2000;
	stage.add_object(11.0f);
	uint64_t first = 0;
	for (int run = 0; run < 3; ++run) {
		stage.remove_node();
		if (!stage.resize(Size2i(1920, 1080))) { FAIL("the target could not be resized"); return; }
		stage.add_node();
		stage.renderer->set_max_splats(MAX_SPLATS);
		String failure;
		SettledView view;
		if (!settle_view(stage, Size2i(1920, 1080), MAX_SPLATS, camera, vformat("load %d", run + 1), view, failure)) { FAIL("load ", run + 1, ": ", failure); return; }
		first = run == 0 ? view.splats : first;
		CHECK_MESSAGE(view.splats >= first - first / 20u, "load ", run + 1, ": ", view.splats, " splats drawn, ", first, " at first, pool ", stage.state().hlod_stream_atlas_records, " records, ", int64_t(stage.state().hlod_route_ledger.total() >> 20), " of 400 MiB in use");
	}
}

// ---- A resolution that changes while the game runs (#1844): a view that fits into the grid it finds draws into a part of it.

static Vector2i grid_of(Stage &p_stage) {
	const Ref<TileRenderer> tile = p_stage.renderer->get_tile_renderer();
	return tile.is_valid() ? tile->get_provisioned_viewport() : Vector2i();
}
static RID grid_texture_of(Stage &p_stage) {
	const Ref<TileRenderer> tile = p_stage.renderer->get_tile_renderer();
	return tile.is_valid() ? tile->get_output_texture() : RID();
}

// Dynamic resolution, as games use it: 100 and 80 percent, a new size every seven frames, under budgets that have no room for a second grid.
// The object is there before the world, and every world after the first is a later one of this process.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a changing resolution draws the world in every picture, at full detail, and builds no pool") {
	struct Row {
		Size2i size, small;
		int64_t mb;
	};
	static const Row ROWS[] = { { Size2i(1920, 1080), Size2i(1536, 864), 400 }, { Size2i(2560, 1440), Size2i(2048, 1152), 500 } };
	static constexpr int SWITCH = 7, FRAMES = 12 * SWITCH;
	ScopedSetting budget(gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, ROWS[0].mb);
	Stage stage(true);
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	const Transform3D camera = stage.scene_data.cam_transform;
	stage.object_splats = 2000;
	stage.add_object(11.0f);
	for (const Row &row : ROWS) {
		budget.ps->set_setting(budget.key, row.mb);
		for (int run = 0; run < 3; ++run) {
			const String what = vformat("%dx%d, %d MiB, run %d", row.size.x, row.size.y, row.mb, run + 1);
			stage.remove_node();
			if (!stage.resize(row.size)) { FAIL("the target could not be resized"); return; }
			stage.add_node();
			String failure;
			SettledView full, small;
			if (!settle_view(stage, row.size, DENSE_MAX_SPLATS, camera, what, full, failure)) { FAIL(what, ": ", failure); return; }
			auto &state = stage.state();
			const uint64_t second_grid = uint64_t(row.small.x) * uint64_t(row.small.y) * gs_hlod_budget::VIEW_BYTES_PER_PIXEL_ESTIMATE;
			CHECK_MESSAGE(state.hlod_route_ledger.live_bytes() + second_grid > state.hlod_budget_g_bytes, what, ": forcing premise: a second grid fits beside ", int64_t(state.hlod_route_ledger.live_bytes() >> 20), " MiB");
			const uint64_t builds = state.hlod_bundle_builds;
			const RID texture = grid_texture_of(stage);
			int empty = 0, first_empty = -1, coarse = 0;
			uint64_t least_full = UINT64_MAX, least_small = UINT64_MAX;
			String reason;
			for (int i = 0; i < FRAMES; ++i) {
				const bool is_small = (i / SWITCH) % 2 == 0;
				const Size2i size = is_small ? row.small : row.size;
				if (i % SWITCH == 0 && !stage.resize(size)) { FAIL("the target could not be resized"); return; }
				// Judged by the finished picture: splats can be selected in a frame whose raster is refused.
				const int64_t lit = lit_pixels(stage.frame());
				if (lit * 2 < int64_t(size.x) * size.y) { // The wall fills more than half of the picture, the object does not.
					++empty;
					if (first_empty < 0) { first_empty = i; reason = state.hlod_reason; }
				}
				uint64_t &least = is_small ? least_small : least_full;
				least = MIN<uint64_t>(least, state.hlod_selected_splats);
			}
			const int64_t built = int64_t(state.hlod_bundle_builds - builds);
			const bool same_grid = texture.is_valid() && grid_texture_of(stage) == texture;
			if (!settle_view(stage, row.small, DENSE_MAX_SPLATS, camera, what + ", 80 percent, settled", small, failure)) { FAIL(what, ": ", failure); return; }
			// A smaller view may refine further when it stays, but that takes longer than it stays here: neither size may fall below what the
			// view had before, or below its own rest where that is less.
			coarse = (least_full * 100 < full.splats * 98 ? 1 : 0) + (least_small * 100 < MIN(full.splats, small.splats) * 98 ? 1 : 0);
			MESSAGE(what, ": ", empty, " of ", FRAMES, " pictures without the world (first ", first_empty, " ", reason, "), pools +", built, ", splats at least ", least_full, " of ", full.splats, " and ", least_small, " of ", small.splats);
			CHECK_MESSAGE(empty == 0, what, ": ", empty, " of ", FRAMES, " pictures show no world; the first is ", first_empty, " (", reason, ")");
			CHECK_MESSAGE(built == 0, what, ": ", built, " pools were built");
			CHECK_MESSAGE(same_grid, what, ": the grid was allocated anew");
			CHECK_MESSAGE(coarse == 0, what, ": coarser while the size changes: ", least_full, " of ", full.splats, " and ", least_small, " of ", small.splats, " splats");
		}
	}
}

// The part of a larger grid holds exactly the picture of a grid of its own, the partly covered tiles at the right and lower edge included.
// Exact for the 64-bit sort keys and for grids of up to 65,536 tiles; above, the grid's size takes bits from the order of equal depths.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a view in the grid of a larger one shows the picture of a fresh view, pixel by pixel") {
	const Size2i small(1530, 861); // Neither a multiple of the tile size.
	for (const int policy : { 2, 1 }) { // ComputeRasterPolicy::ForceOff, ForceOn.
		const String what = policy == 1 ? "compute raster" : "fragment raster";
		Stage stage(true);
		if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
		const Transform3D camera = dense_camera(0.6f); // Close: the wall reaches beyond every edge.
		String failure;
		SettledView fresh, large, reused, changed_often;
		const auto start = [&](const Size2i &p_size) {
			stage.remove_node();
			if (!stage.resize(p_size)) { return false; }
			stage.add_node();
			stage.renderer->set_debug_compute_raster_policy(policy);
			return true;
		};
		if (!start(small)) { FAIL("the target could not be resized"); return; }
		if (!settle_view(stage, small, DENSE_MAX_SPLATS, camera, what + ", fresh", fresh, failure)) { FAIL(what, ": ", failure); return; }
		CHECK_MESSAGE(stage.renderer->get_performance_state().metrics.raster_path == String(policy == 1 ? "compute" : "fragment"), "forcing premise: ", what, " did not run");
		CHECK_MESSAGE(grid_of(stage) == Vector2i(small), "forcing premise: the fresh view has no grid of its own");
		if (!start(REFERENCE_SIZE)) { FAIL("the target could not be resized"); return; }
		if (!settle_view(stage, REFERENCE_SIZE, DENSE_MAX_SPLATS, camera, what + ", larger", large, failure) ||
				!settle_view(stage, small, DENSE_MAX_SPLATS, camera, what + ", in the larger grid", reused, failure)) { FAIL(what, ": ", failure); return; }
		CHECK_MESSAGE(grid_of(stage) == Vector2i(REFERENCE_SIZE), what, ": the larger grid was not kept");
		check_same_view(reused, fresh, what + ", in the larger grid");
		for (int i = 0; i < 24; ++i) { // Counts of the other size's tiles must leave no trace.
			if (i % 3 == 0 && !stage.resize((i / 3) % 2 ? small : REFERENCE_SIZE)) { FAIL("the target could not be resized"); return; }
			stage.frame(false);
		}
		if (!settle_view(stage, small, DENSE_MAX_SPLATS, camera, what + ", after a changing size", changed_often, failure)) { FAIL(what, ": ", failure); return; }
		check_same_view(changed_often, fresh, what + ", after a changing size");
		// The pictures can differ at the edges only if something is drawn there.
		int64_t right = 0, lower = 0;
		for (int y = 0; y < small.y; ++y) { right += fresh.pixels[(int64_t(y) * small.x + small.x - 1) * 4 + 1] != 0 ? 1 : 0; }
		for (int x = 0; x < small.x; ++x) { lower += fresh.pixels[(int64_t(small.y - 1) * small.x + x) * 4 + 1] != 0 ? 1 : 0; }
		CHECK_MESSAGE((right > 0 && lower > 0), "forcing premise: nothing is drawn at the edges: ", right, " / ", lower);
	}
}

// A refused world still draws its objects. That frame does not go through the pricing, so it must not replace the grid either.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: beside a refused world a changing resolution draws the objects into the grid that is there") {
	ScopedSetting budget(gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, 230);
	Stage stage(true);
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	stage.object_splats = 2000;
	stage.add_object(11.0f);
	stage.remove_node();
	if (!stage.resize(REFERENCE_SIZE)) { FAIL("the target could not be resized"); return; }
	stage.add_node();
	stage.renderer->set_max_splats(DENSE_MAX_SPLATS);
	auto &state = stage.state();
	const auto shown = TestGaussianSplatting::gs_pump_until([&]() { return lit_pixels(stage.frame()) > 0; });
	if (!shown.ready()) { FAIL("the object was never drawn: ", stage.describe(), " ", shown.describe()); return; }
	CHECK_MESSAGE(!stage.drew(), "forcing premise: the world is drawn under this budget");
	const RID texture = grid_texture_of(stage);
	int missing = 0, replaced = 0;
	for (int i = 0; i < 42; ++i) {
		if (i % 7 == 0 && !stage.resize((i / 7) % 2 ? REFERENCE_SIZE : Size2i(1536, 864))) { FAIL("the target could not be resized"); return; }
		missing += lit_pixels(stage.frame()) > 0 ? 0 : 1;
		replaced += grid_texture_of(stage) == texture ? 0 : 1;
	}
	MESSAGE("refused world: the object is missing in ", missing, " of 42 pictures, another grid in ", replaced, " (", state.hlod_reason, ")");
	CHECK_MESSAGE(missing == 0, "the object is missing in ", missing, " pictures");
	CHECK_MESSAGE((texture.is_valid() && replaced == 0), "the grid was allocated anew: ", replaced, " of 42 frames");
}

// A grid that was replaced without its tile buffers: every following frame of the same size was refused, although splats were selected.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a grid that changed outside a priced frame does not leave the pictures empty") {
	Stage stage(true);
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	const Transform3D camera = stage.scene_data.cam_transform;
	String failure;
	SettledView before;
	if (!stage.resize(Size2i(960, 540))) { FAIL("the target could not be resized"); return; }
	if (!settle_view(stage, Size2i(960, 540), DENSE_MAX_SPLATS, camera, "before", before, failure)) { FAIL(failure); return; }
	if (stage.renderer->get_tile_renderer()->resize(Vector2i(1280, 720)) != OK || !stage.resize(Size2i(1280, 720))) { FAIL("the grid could not be resized"); return; }
	int empty = 0;
	for (int i = 0; i < 12; ++i) { empty += lit_pixels(stage.frame()) * 2 < int64_t(1280) * 720 ? 1 : 0; }
	CHECK_MESSAGE(empty == 0, empty, " of 12 pictures show no world (", stage.describe(), ")");
}

static void refuse_storage_exchange(Stage &p_stage);
static void hold_grid_clock(Stage &p_stage);

// The larger grid is given back: ten seconds after the last view that filled it, if the smaller one fits beside it, and for a budget that
// has room for the world only without it. The world stays in the picture, but for one step: where neither the smaller grid nor, after it gave
// way, the coarsest pool leaves room under the old budget, the larger grid has to go first and two frames are dark until its bytes retired.
TEST_CASE("[GaussianSplatting][HLOD][World][RouteBudget][SceneTree][RequiresGPU] route budget: a smaller view gives the larger grid back, late or for a lowered budget, and stays lit") {
	ScopedSetting budget(gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, 0);
	Stage stage(true);
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	const Transform3D camera = stage.scene_data.cam_transform;
	const Size2i small(1280, 720);
	String failure;
	SettledView large, kept;
	const auto start = [&](int64_t p_mb, const Size2i &p_small) {
		budget.ps->set_setting(budget.key, p_mb);
		stage.remove_node();
		if (!stage.resize(LARGE_SIZE)) { failure = "the target could not be resized"; return false; }
		stage.add_node();
		return settle_view(stage, LARGE_SIZE, DENSE_MAX_SPLATS, camera, "larger view", large, failure) && settle_view(stage, p_small, DENSE_MAX_SPLATS, camera, "smaller view", kept, failure);
	};
	struct After {
		int dark = 0, given_back = -1;
		int empty = 0, coarsest = 0; // Of the finished pictures; frames that draw no more splats than the coarsest level.
		int waited = 0; // Frames in which the budget that is set was not the route's yet.
		int64_t over = 0; // The peak above the larger budget of the two, in bytes.
		bool within = false; // At the end the route holds no more than its budget.
		String first_dark; // What the route held in the frame before and in it.
		int64_t built = 0;
	};
	bool grid_ages = true; // Else its ten seconds do not pass, however slow the machine is.
	const auto run = [&](int p_frames, const Size2i &p_small, bool p_read = false) {
		After out;
		const uint64_t builds = stage.state().hlod_bundle_builds, before = stage.state().hlod_budget_g_bytes;
		stage.renderer->test_reset_hlod_route_peak();
		const auto held = [&]() {
			const auto &s = stage.state();
			const auto &l = s.hlod_route_ledger;
			using Ledger = RouteOwnedLedger;
			return vformat("G %d, live %d, retiring %d, pool %d, sort %d, tile buffers %d, grid %d, copy %d; coarsest pool %d", int64_t(s.hlod_budget_g_bytes >> 10), int64_t(l.live_bytes() >> 10), int64_t(l.retiring_bytes() >> 10),
						   int64_t(l.live_bytes(Ledger::BUNDLE) >> 10), int64_t(l.live_bytes(Ledger::SORT) >> 10), int64_t(l.live_bytes(Ledger::TILE_BUFFERS) >> 10), int64_t(l.live_bytes(Ledger::TARGET_TEXTURES) >> 10),
						   int64_t(l.live_bytes(Ledger::COMPOSITOR) >> 10), int64_t(s.hlod_root_pool_bytes >> 10)) + vformat("; %s, rebuild %s, grid %s", s.hlod_reason, s.hlod_last_rebuild_reason, grid_of(stage));
		};
		String last = held();
		for (int i = 0; i < p_frames; ++i) {
			if (!grid_ages) { hold_grid_clock(stage); }
			refuse_storage_exchange(stage);
			const Vector<uint8_t> pixels = stage.frame(p_read);
			out.dark += stage.drew() ? 0 : 1;
			const String now = held();
			if (!stage.drew() && out.first_dark.is_empty()) { out.first_dark = vformat("frame %d (KiB): before: %s | dark: %s", i, last, now); }
			last = now;
			out.empty += p_read && lit_pixels(pixels) * 2 < lit_pixels(kept.pixels) ? 1 : 0;
			out.coarsest += stage.state().hlod_selected_splats * 100 < kept.splats * 98 ? 1 : 0;
			if (out.given_back < 0 && grid_of(stage) == Vector2i(p_small)) { out.given_back = i; }
			const int64_t wanted = budget.ps->get_setting(budget.key);
			out.waited += wanted > 0 && stage.state().hlod_budget_g_bytes != uint64_t(wanted) << 20 ? 1 : 0;
		}
		out.built = int64_t(stage.state().hlod_bundle_builds - builds);
		const auto &ledger = stage.state().hlod_route_ledger;
		out.over = int64_t(ledger.peak_bytes()) - int64_t(MAX(before, stage.state().hlod_budget_g_bytes));
		out.within = ledger.total() <= stage.state().hlod_budget_g_bytes;
		return out;
	};
	const auto ten_seconds_pass = [&]() {
		const uint64_t now = OS::get_singleton()->get_ticks_usec(), keep = gs_hlod_budget::GRID_KEEP_USEC + 1000000;
		stage.state().hlod_grid_filled_time = gs_hlod_route_clock::WallTime(now - MIN(now, keep));
	};
	struct Late {
		String what;
		int64_t mb;
		Size2i small;
		bool lacks_pages;
	};
	// A window made lower keeps its full width: that alone does not fill the grid. Under a tight budget the grid goes for a view that lacks
	// pages: it ends as fine as a fresh one, by way of one coarse moment.
	for (const Late &late : { Late{ "with room", 0, small, false }, Late{ "lower window", 0, Size2i(LARGE_SIZE.x, 400), false }, Late{ "short of pages", 420, small, true } }) {
		if (!start(late.mb, late.small)) { FAIL(late.what, ": ", failure); return; }
		CHECK_MESSAGE(grid_of(stage) == Vector2i(LARGE_SIZE), late.what, ": the grid was given back at once");
		if (OS::get_singleton()->get_ticks_usec() < gs_hlod_budget::GRID_KEEP_USEC + 1000000) { FAIL(late.what, ": the process is too young for this test"); return; }
		grid_ages = false;
		const After before = run(20, late.small);
		grid_ages = true;
		const uint64_t refused = stage.state().hlod_cut_telemetry.page_report.page_refused_groups;
		CHECK_MESSAGE((refused != 0) == late.lacks_pages, late.what, ": forcing premise: ", refused, " groups lack pages");
		ten_seconds_pass();
		const After after = run(240, late.small, true);
		// Settled: neither the grid nor the pool moves again, however long the view stays.
		const RID texture = grid_texture_of(stage);
		ten_seconds_pass();
		const After later = run(240, late.small);
		const uint64_t reached = stage.state().hlod_selected_splats;
		MESSAGE(late.what, ": given back in frame ", before.given_back, " / ", after.given_back, ", ", after.empty, " empty pictures, ", after.coarsest, " coarser frames, pools +", after.built, " and then +", later.built,
				", splats ", kept.splats, " -> ", reached, ", groups short of pages ", refused, " -> ", int64_t(stage.state().hlod_cut_telemetry.page_report.page_refused_groups));
		CHECK_MESSAGE((later.built == 0 && later.coarsest == 0 && grid_texture_of(stage) == texture), late.what, ": it does not come to rest: ", later.built, " more pools, ", later.coarsest, " coarser frames");
		CHECK_MESSAGE(after.empty == 0, late.what, ": ", after.empty, " empty pictures");
		CHECK_MESSAGE(before.given_back < 0, late.what, ": given back early");
		CHECK_MESSAGE(after.given_back >= 0, late.what, ": the larger grid was kept after ten seconds");
		CHECK_MESSAGE(before.dark + after.dark + later.dark == 0, late.what, ": ", before.dark + after.dark + later.dark, " dark frames");
		if (late.lacks_pages) {
			stage.remove_node();
			stage.add_node();
			SettledView fresh;
			if (!settle_view(stage, late.small, DENSE_MAX_SPLATS, camera, "fresh smaller view", fresh, failure)) { FAIL(late.what, ": ", failure); return; }
			CHECK_MESSAGE(reached > kept.splats, late.what, ": no finer for it: ", kept.splats, " -> ", reached);
			CHECK_MESSAGE(reached * 100 >= fresh.splats * 98, late.what, ": ", reached, " splats, a fresh view draws ", fresh.splats);
		}
	}
	// Lowered step by step, and to the same budget in one step.
	grid_ages = false; // From here on it is given back for a budget.
	if (!start(800, small)) { FAIL(failure); return; }
	int64_t accepted = 800, given_back_at = 0;
	int dark = 0, waited = 0;
	static constexpr int GRID_FIRST_DARK = 2; // Known (#1870), measured at 360 MiB; none on a route whose view never was larger.
	int64_t over = INT64_MIN;
	// A lowered budget may be exceeded for a moment by the margin of the one before it, as a pool change may.
	const auto margin = [](int64_t p_mb) { return (p_mb << 20) / 100 * int64_t(gs_hlod_budget::MARGIN_PERCENT); };
	for (int64_t mb = 480; mb >= 120; mb -= 20) {
		budget.ps->set_setting(budget.key, mb);
		const After after = run(60, small, true);
		if (stage.state().hlod_budget_g_bytes != uint64_t(mb) << 20) { break; } // Refused: the old one stays.
		accepted = mb;
		dark += after.dark;
		waited = MAX(waited, after.waited);
		over = MAX(over, after.over);
		CHECK_MESSAGE(after.over <= margin(mb + 20), mb, " MiB: the peak is ", after.over, " bytes over the budget before it");
		CHECK_MESSAGE((after.dark <= GRID_FIRST_DARK && after.empty == after.dark), mb, " MiB: ", after.dark, " dark frames, ", after.empty, " empty pictures: ", after.first_dark);
		CHECK_MESSAGE(after.within, mb, " MiB: the route holds ", stage.state().hlod_route_ledger.total(), " bytes in the end");
		if (!given_back_at && grid_of(stage) == Vector2i(small)) { given_back_at = mb; }
	}
	MESSAGE("step by step: lowest accepted budget ", accepted, " MiB, the grid was given back at ", given_back_at, " MiB, ", dark, " dark frames, a budget waited ", waited, " frames at most, peak ", over, " bytes against the budget before; ", stage.describe());
	CHECK_MESSAGE(given_back_at > 0, "a budget was refused at the price of the larger grid: ", accepted - 20, " MiB");
	CHECK_MESSAGE(stage.drew(), "the world is not drawn under the lowest accepted budget of ", accepted, " MiB: ", stage.describe());
	// The budget changes once more while the pool gives way for the last one: lower, and back up. Nothing stays pending.
	for (const int64_t second : { given_back_at - 20, int64_t(800) }) {
		if (!start(800, small)) { FAIL(failure); return; }
		for (int64_t mb = 480; mb > given_back_at; mb -= 20) {
			budget.ps->set_setting(budget.key, mb);
			run(60, small);
		}
		budget.ps->set_setting(budget.key, given_back_at);
		const After first = run(2, small);
		budget.ps->set_setting(budget.key, second);
		const After then = run(120, small);
		const uint64_t builds = stage.state().hlod_bundle_builds;
		const After rest = run(60, small);
		MESSAGE("changed again to ", second, " MiB: waited ", first.waited, " + ", then.waited, " frames, ", first.dark + then.dark, " dark, pools +", first.built + then.built, "; ", stage.describe());
		CHECK_MESSAGE(stage.state().hlod_budget_g_bytes == uint64_t(second) << 20, "the second budget of ", second, " MiB never came");
		CHECK_MESSAGE(first.dark + then.dark + rest.dark <= GRID_FIRST_DARK, "changed again to ", second, " MiB: ", first.dark + then.dark + rest.dark, " dark frames");
		CHECK_MESSAGE((stage.state().hlod_bundle_builds == builds && !stage.state().hlod_pending_candidate.active), "changed again to ", second, " MiB: the pool does not come to rest");
	}
	if (!start(800, small)) { FAIL(failure); return; }
	budget.ps->set_setting(budget.key, accepted + 40);
	const After once = run(120, small);
	MESSAGE("one step to ", accepted + 40, " MiB: ", once.dark, " dark frames, the budget waited ", once.waited, " frames, given back in frame ", once.given_back, ", pools +", once.built, "; ", stage.describe());
	CHECK_MESSAGE(stage.state().hlod_budget_g_bytes == uint64_t(accepted + 40) << 20, "one step to ", accepted + 40, " MiB was refused");
	// The smaller grid is allocated under the old budget, once: the next frame has the new one. Where it finds no room beside the larger one,
	// the pool gives way first, and its bytes have to retire: the view is lit all the while.
	CHECK_MESSAGE((waited <= 24 && once.waited <= 1), "a budget waited ", waited, " frames step by step, ", once.waited, " in one step");
	CHECK_MESSAGE((dark <= GRID_FIRST_DARK && once.dark == 0), // In all the steps together.
			 "dark frames for a lowered budget: ", dark, " step by step, ", once.dark, " in one step");
	CHECK_MESSAGE(stage.drew(), "the world is not drawn after one step: ", stage.describe());
}

// ---- The record storage of a larger view, or of an object that came near, is given back (#1727).

// Runs p_frames views; r_dark counts those without the world. The clocks of the grid and of the storage are moved on, not slept through.
struct StorageRun {
	int dark = 0;
	uint32_t largest = 0;
};
static uint64_t first_clock_age = 0; // How old the process was at the first call of time_ago(), in ms.
static bool clock_waited = false;
// The time p_usec before now. None lies before the start of the process, so a process that is younger than that waits for the rest of it, once.
static gs_hlod_route_clock::WallTime time_ago(uint64_t p_usec) {
	const uint64_t now = OS::get_singleton()->get_ticks_usec();
	if (first_clock_age == 0) { first_clock_age = now / 1000; }
	if (now <= p_usec) {
		clock_waited = true;
		OS::get_singleton()->delay_usec(uint32_t(p_usec - now + 1000));
	}
	return gs_hlod_route_clock::WallTime(OS::get_singleton()->get_ticks_usec() - p_usec);
}
// The larger grid counts as unused for longer than it is kept.
static void let_grid_age(Stage &p_stage) { p_stage.state().hlod_grid_filled_time = time_ago(gs_hlod_budget::GRID_KEEP_USEC + 1000000); }
// With p_time_passes a spare storage ages by p_frame_usec in each frame, however long the frame takes: 30 frames for the first wait.
static StorageRun run_views(Stage &p_stage, int p_frames, bool p_time_passes, uint64_t p_frame_usec = gs_hlod_bundle::RECORD_STORAGE_SPARE_USEC / 30 + 1) {
	StorageRun out;
	auto &state = p_stage.state();
	uint64_t age = 0;
	for (int i = 0; i < p_frames; ++i) {
		if (p_time_passes && i == 0) { let_grid_age(p_stage); }
		if (p_time_passes) {
			age = state.hlod_record_shrink.spare_since.is_set() ? age + p_frame_usec : 0;
			if (age != 0) { state.hlod_record_shrink.spare_since = time_ago(age); }
		}
		p_stage.frame(false);
		out.dark += p_stage.drew() ? 0 : 1;
		out.largest = MAX(out.largest, p_stage.renderer->get_tile_renderer()->get_allocated_overlap_capacity());
	}
	return out;
}
// Before each frame: the route behaves as if the storage could not be exchanged. No target, no wait, and the pool waits for nothing.
static void refuse_storage_exchange(Stage &p_stage) {
	auto &shrink = p_stage.state().hlod_record_shrink;
	shrink.target = 0;
	shrink.spare_since = {};
	shrink.pool_waits_since = time_ago(2 * gs_hlod_bundle::RECORD_STORAGE_WAIT_USEC);
}
// Before each frame: a spare storage is exchanged in the first frame that allows it, however fast the machine is.
static void hurry_storage_exchange(Stage &p_stage) {
	auto &shrink = p_stage.state().hlod_record_shrink;
	if (shrink.spare_since.is_set()) { shrink.spare_since = time_ago(shrink.spare_usec + 1000); }
}
// Before each frame: the larger grid counts as filled just now, so its ten seconds never pass on a slow machine.
static void hold_grid_clock(Stage &p_stage) { p_stage.state().hlod_grid_filled_time = gs_hlod_route_clock::WallTime(OS::get_singleton()->get_ticks_usec()); }
static uint32_t storage_of(Stage &p_stage) { return p_stage.renderer->get_tile_renderer()->get_allocated_overlap_capacity(); }

TEST_CASE("[GaussianSplatting][HLOD][World][RecordStorage][SceneTree][RequiresGPU] record storage: the record storage of a larger view is given back with its grid, and the view shows what a fresh one shows") {
	ScopedSetting budget(gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, 0);
	struct Row {
		String what;
		Size2i large, small;
	};
	static const Row ROWS[] = { { "4K to 1440p", Size2i(3840, 2160), LARGE_SIZE }, { "1440p to 720p", LARGE_SIZE, Size2i(1280, 720) } };
	for (const Row &row : ROWS) {
		Stage stage(true);
		if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
		const Transform3D camera = stage.scene_data.cam_transform;
		String failure;
		SettledView fresh, large, kept, after;
		const auto start = [&](const Size2i &p_size) {
			stage.remove_node();
			if (!stage.resize(p_size)) { return false; }
			stage.add_node();
			return true;
		};
		if (!start(row.small) || !settle_view(stage, row.small, DENSE_MAX_SPLATS, camera, row.what + ", fresh", fresh, failure)) { FAIL(row.what, ": ", failure); return; }
		const uint32_t fresh_storage = storage_of(stage);
		if (!start(row.large) || !settle_view(stage, row.large, DENSE_MAX_SPLATS, camera, row.what + ", larger", large, failure)) { FAIL(row.what, ": ", failure); return; }
		const uint32_t large_storage = storage_of(stage);
		CHECK_MESSAGE(uint64_t(large_storage) * 4 > uint64_t(fresh_storage) * 5, row.what, ": forcing premise: the larger view holds ", large_storage, " records, a fresh one ", fresh_storage);
		// While it draws into the larger grid the view may grow again at any time: nothing is exchanged.
		if (!settle_view(stage, row.small, DENSE_MAX_SPLATS, camera, row.what + ", in the larger grid", kept, failure)) { FAIL(row.what, ": ", failure); return; }
		auto &state = stage.state();
		CHECK_MESSAGE((state.hlod_record_shrink.count == 0 && storage_of(stage) == large_storage), row.what, ": exchanged in the larger grid");
		const uint64_t live = state.hlod_route_ledger.live_bytes();
		const StorageRun run = run_views(stage, 150, true);
		CHECK_MESSAGE(grid_of(stage) == Vector2i(row.small), row.what, ": forcing premise: the larger grid was kept; the clock was first set back in a process ", int64_t(first_clock_age), " ms old");
		if (!settle_view(stage, row.small, DENSE_MAX_SPLATS, camera, row.what + ", given back", after, failure)) { FAIL(row.what, ": ", failure); return; }
		const uint32_t storage = storage_of(stage);
		const uint64_t growths = state.hlod_world_overlap_growths, builds = state.hlod_bundle_builds;
		const StorageRun rest = run_views(stage, 90, true);
		MESSAGE(row.what, ": ", large_storage, " -> ", storage, " records, a fresh view has ", fresh_storage, "; live ", int64_t(live >> 20), " -> ", int64_t(state.hlod_route_ledger.live_bytes() >> 20), " MiB, exchanged ", state.hlod_record_shrink.count, ", dark ", run.dark + after.dark + rest.dark);
		CHECK_MESSAGE(uint64_t(storage) * 4 <= uint64_t(fresh_storage) * 5, row.what, ": still ", storage, " records, a fresh view has ", fresh_storage);
		CHECK_MESSAGE(run.dark + after.dark + rest.dark == 0, row.what, ": dark frames");
		CHECK_MESSAGE(state.hlod_record_shrink.count == 1, row.what, ": exchanged ", state.hlod_record_shrink.count, " times");
		CHECK_MESSAGE((storage_of(stage) == storage && state.hlod_world_overlap_growths == growths && state.hlod_bundle_builds == builds), row.what, ": it does not come to rest");
		check_same_view(after, fresh, row.what);
	}
}

TEST_CASE("[GaussianSplatting][HLOD][World][RecordStorage][SceneTree][RequiresGPU] record storage: a changing resolution keeps its record storage, and a failed exchange leaves the old one whole") {
	ScopedSetting budget(gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, 0);
	Stage stage(true);
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	const Transform3D camera = stage.scene_data.cam_transform;
	const Size2i part(2048, 1152), small(1280, 720);
	String failure;
	SettledView large, view;
	stage.remove_node();
	if (!stage.resize(LARGE_SIZE)) { FAIL("the target could not be resized"); return; }
	stage.add_node();
	if (!settle_view(stage, LARGE_SIZE, DENSE_MAX_SPLATS, camera, "larger view", large, failure)) { FAIL(failure); return; }
	auto &state = stage.state();
	const uint32_t held = storage_of(stage);
	for (int i = 0; i < 12; ++i) { // 100 and 80 percent, each long enough for the storage's own wait.
		if (!stage.resize(i % 2 ? LARGE_SIZE : part)) { FAIL("the target could not be resized"); return; }
		for (int j = 0; j < 35; ++j) {
			if (j == 30 && state.hlod_record_shrink.spare_since.is_set()) { state.hlod_record_shrink.spare_since = gs_hlod_route_clock::WallTime(0); }
			stage.frame(false);
		}
	}
	CHECK_MESSAGE((state.hlod_record_shrink.count == 0 && storage_of(stage) == held), "exchanged ", state.hlod_record_shrink.count, " times while the resolution changed");
	// Now the view stays small. Sorter, keys and values fail in turn.
	if (!settle_view(stage, small, DENSE_MAX_SPLATS, camera, "smaller view", view, failure)) { FAIL(failure); return; }
	auto &sort = stage.renderer->get_tile_renderer()->_test_global_sort_resources();
	int dark = 0;
	let_grid_age(stage); // The larger grid goes first. The pool then waits, so the exchange would come at once.
	for (int i = 0; i < 25; ++i) {
		refuse_storage_exchange(stage);
		stage.frame(false);
		dark += stage.drew() ? 0 : 1;
	}
	CHECK_MESSAGE((grid_of(stage) == Vector2i(small) && storage_of(stage) == held), "forcing premise: the grid ", grid_of(stage), ", ", storage_of(stage), " records");
	for (int arm = 0; arm < 3; ++arm) {
		sort.test_refuse_sorter_above_elements = arm == 0 ? 1u : 0u;
		sort.test_refuse_shrink_buffer = uint32_t(arm);
		sort.shrink_failure_count = 0; // Not the wait after the failure before.
		const uint32_t hit = sort.test_shrink_refusals[arm];
		const RID keys = sort.keys_buffer, values = sort.values_buffer;
		const Ref<IGPUSorter> sorter = sort.sorter;
		const uint64_t failures = state.hlod_record_shrink.failures, live = sort.route_live_bytes();
		for (int i = 0; i < 10 && state.hlod_record_shrink.failures == failures; ++i) { dark += run_views(stage, 31, true).dark; }
		dark += run_views(stage, 20, true).dark; // Shorter than the first wait.
		CHECK_MESSAGE(state.hlod_record_shrink.failures == failures + 1, "arm ", arm, ": ", state.hlod_record_shrink.failures - failures, " failures; the next attempt has to wait");
		CHECK_MESSAGE(sort.test_shrink_refusals[arm] == hit + 1, "arm ", arm, ": the forced fault stopped ", sort.test_shrink_refusals[arm] - hit, " exchanges, not one");
		CHECK_MESSAGE((sort.capacity == held && sort.keys_buffer == keys && sort.values_buffer == values && sort.sorter == sorter && sort.route_live_bytes() == live), "arm ", arm, ": the old storage is not whole: ", sort.capacity, " of ", held, " records, ", sort.route_live_bytes(), " of ", live, " bytes");
	}
	sort.test_refuse_shrink_buffer = 0;
	sort.shrink_failure_count = 0;
	const StorageRun run = run_views(stage, 150, true);
	const Dictionary stats = stage.renderer->get_render_stats();
	CHECK_MESSAGE((int64_t(stats.get("hlod_overlap_shrinks", -1)) == 1 && int64_t(stats.get("hlod_overlap_shrink_failures", -1)) == 3), "render stats: ", stats.get("hlod_overlap_shrinks", -1), " exchanges, ", stats.get("hlod_overlap_shrink_failures", -1), " failures");
	CHECK_MESSAGE((state.hlod_record_shrink.count == 1 && storage_of(stage) < held), "no exchange after the failures: ", storage_of(stage), " of ", held);
	CHECK_MESSAGE(dark + run.dark == 0, "dark frames: ", dark + run.dark);
}

TEST_CASE("[GaussianSplatting][HLOD][World][RecordStorage][SceneTree][RequiresGPU] record storage: an object that was near gives its records back, not while it is only out of the picture") {
	ScopedSetting budget(gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, 0);
	Stage stage(true);
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	const Transform3D camera = stage.scene_data.cam_transform;
	stage.remove_node();
	if (!stage.resize(REFERENCE_SIZE)) { FAIL("the target could not be resized"); return; }
	stage.object_splats = 2000;
	stage.add_object(11.0f);
	stage.add_node();
	String failure;
	SettledView far_view, near_view, away, again;
	if (!settle_view(stage, REFERENCE_SIZE, DENSE_MAX_SPLATS, camera, "object far", far_view, failure)) { FAIL(failure); return; }
	auto &state = stage.state();
	const uint32_t first = storage_of(stage);
	Transform3D close = camera;
	for (const float distance : { 2.0f, 1.0f, 0.5f, 0.25f, 0.12f }) { // As near as it takes.
		close.origin = Vector3(11.1f, 12.3f, -4.0f + distance);
		if (!settle_view(stage, REFERENCE_SIZE, DENSE_MAX_SPLATS, close, vformat("object at %.2f m", distance), near_view, failure)) { FAIL(failure); return; }
		if (uint64_t(storage_of(stage)) * 2 > uint64_t(first) * 3) { break; }
	}
	const uint32_t grown = storage_of(stage);
	CHECK_MESSAGE(uint64_t(grown) * 4 > uint64_t(first) * 5, "forcing premise: near ", grown, " records, far ", first);
	// The camera turns to the wall beside the object without moving away from it.
	Transform3D turned = close;
	turned.basis = Basis(Vector3(1, 0, 0), -1.2f);
	stage.scene_data.cam_transform = turned;
	const uint64_t before = state.hlod_record_shrink.count;
	run_views(stage, 90, true); // Three times the first wait.
	CHECK_MESSAGE((state.hlod_record_shrink.count == before && storage_of(stage) == grown), "given back while the near object is out of the picture");
	// The view settles first: while its pages load, it uses more records than at rest.
	SettledView loading;
	if (!settle_view(stage, REFERENCE_SIZE, DENSE_MAX_SPLATS, camera, "object far, still loading", loading, failure)) { FAIL(failure); return; }
	StorageRun run;
	for (int i = 0; i < 3; ++i) {
		const StorageRun part = run_views(stage, 60, true);
		run.dark += part.dark;
		MESSAGE("object, ", (i + 1) * 60, " frames: ", storage_of(stage), " records, target ", state.hlod_record_shrink.target, ", 3/2 of ",
				stage.renderer->get_tile_renderer()->get_hlod_overlap_measured_records(0), " measured, exchanged ", state.hlod_record_shrink.count - before);
	}
	if (!settle_view(stage, REFERENCE_SIZE, DENSE_MAX_SPLATS, camera, "object far again", again, failure)) { FAIL(failure); return; }
	run.dark += loading.dark;
	MESSAGE("object: ", first, " -> ", grown, " -> ", storage_of(stage), " records, dark ", run.dark + again.dark);
	CHECK_MESSAGE(uint64_t(storage_of(stage)) * 4 <= uint64_t(first) * 5, "still ", storage_of(stage), " records, ", first, " before it was near");
	CHECK_MESSAGE(run.dark + again.dark == 0, "dark frames");
	check_same_view(again, far_view, "object far again");

	// Near again, then the object goes and the camera looks at nothing. No record is counted then, and that is known: it is a measured 0.
	if (!settle_view(stage, REFERENCE_SIZE, DENSE_MAX_SPLATS, close, "object near once more", near_view, failure)) { FAIL(failure); return; }
	const uint32_t near_again = storage_of(stage), exchanges = state.hlod_record_shrink.count;
	stage.remove_object(0);
	Transform3D nothing = camera;
	nothing.basis = Basis(Vector3(0, 1, 0), Math::PI);
	stage.scene_data.cam_transform = nothing;
	state.hlod_record_shrink.spare_usec = gs_hlod_bundle::RECORD_STORAGE_SPARE_USEC; // Not the longer wait after the exchange above.
	// One attempt fails there. The wait for the next one has to pass although nothing is drawn.
	auto &sort = stage.renderer->get_tile_renderer()->_test_global_sort_resources();
	const uint64_t failures = state.hlod_record_shrink.failures;
	const uint32_t refusals = sort.test_shrink_refusals[0];
	sort.test_refuse_sorter_above_elements = 1;
	for (int i = 0; i < 10 && state.hlod_record_shrink.failures == failures; ++i) { run_views(stage, 31, true); }
	const uint32_t asked = sort.shrink_requests;
	run_views(stage, 50, true); // After 30 frames the storage has been spare long enough: from there on each frame asks, and none tries.
	sort.test_refuse_sorter_above_elements = 0;
	CHECK_MESSAGE((state.hlod_record_shrink.failures == failures + 1 && sort.test_shrink_refusals[0] == refusals + 1 && storage_of(stage) == near_again), "in the empty view: ", state.hlod_record_shrink.failures - failures, " failures of ", sort.test_shrink_refusals[0] - refusals, " attempts, not one; ", storage_of(stage), " of ", near_again, " records");
	CHECK_MESSAGE(sort.shrink_requests >= asked + 10, "forcing premise: only ", sort.shrink_requests - asked, " frames of the wait asked for an exchange");
	run_views(stage, 150, true);
	MESSAGE("empty view: ", near_again, " -> ", storage_of(stage), " records, ", state.hlod_selected_splats, " splats; ", stage.describe());
	CHECK_MESSAGE((state.hlod_frame_active && state.hlod_selected_splats == 0), "forcing premise: the view is not empty");
	CHECK_MESSAGE(uint64_t(near_again) * 4 > uint64_t(first) * 5, "forcing premise: near again ", near_again, " records");
	CHECK_MESSAGE((state.hlod_record_shrink.count == exchanges + 1 && uint64_t(storage_of(stage)) * 4 <= uint64_t(first) * 5), "an empty view keeps ", storage_of(stage), " records");
}

TEST_CASE("[GaussianSplatting][HLOD][World][RecordStorage][SceneTree][RequiresGPU] record storage: an object that comes near again and again costs a few exchanges of the record storage, not one each time") {
	Stage stage(true);
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	const Transform3D camera = stage.scene_data.cam_transform;
	stage.object_splats = 2000;
	stage.add_object(11.0f);
	stage.add_node();
	String failure;
	SettledView view;
	if (!settle_view(stage, REFERENCE_SIZE, DENSE_MAX_SPLATS, camera, "object far", view, failure)) { FAIL(failure); return; }
	const auto &shrink = stage.state().hlod_record_shrink;
	const uint32_t first = storage_of(stage);
	Transform3D close = camera;
	close.origin = Vector3(11.1f, 12.3f, -3.0f);
	int dark = 0, spare = 0;
	const int turns = 8;
	for (int i = 0; i < turns; ++i) { // Three seconds far away each time: long enough for the first wait and the second, not for the third.
		stage.scene_data.cam_transform = close;
		dark += run_views(stage, 45, true, 3000000 / 90).dark;
		spare += uint64_t(storage_of(stage)) * 4 > uint64_t(first) * 5 ? 1 : 0;
		stage.scene_data.cam_transform = camera;
		dark += run_views(stage, 90, true, 3000000 / 90).dark;
	}
	MESSAGE(turns, " turns: ", shrink.count, " exchanges, ", first, " -> ", storage_of(stage), " records, waits ", shrink.spare_usec / 1000, " ms, dark ", dark);
	CHECK_MESSAGE(spare == turns, "forcing premise: the near object needed the larger storage in ", spare, " of ", turns, " turns");
	CHECK_MESSAGE((shrink.count >= 1 && shrink.count <= 2), shrink.count, " exchanges in ", turns, " turns");
	CHECK_MESSAGE(dark == 0, dark, " dark frames");
}

TEST_CASE("[GaussianSplatting][HLOD][World][RecordStorage][SceneTree][RequiresGPU] record storage: a budget lowered after a larger view is not refused for its record storage") {
	ScopedSetting budget(gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, 0);
	Stage stage(true);
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	const Transform3D camera = stage.scene_data.cam_transform;
	const Size2i small(1280, 720);
	String failure;
	const auto start = [&](int64_t p_mb, const Size2i &p_size) {
		budget.ps->set_setting(budget.key, p_mb);
		stage.remove_node();
		if (!stage.resize(p_size)) { return false; }
		stage.add_node();
		stage.renderer->set_max_splats(DENSE_MAX_SPLATS);
		stage.scene_data.cam_transform = camera;
		return true;
	};
	// Right after the larger view: the grid is not given back for its age, and the exchange comes in the first frame that allows it, or never.
	const auto at_once = [&](bool p_stands, bool p_exchange) {
		if (!p_stands) { hold_grid_clock(stage); }
		if (!p_exchange) { refuse_storage_exchange(stage); } else { hurry_storage_exchange(stage); }
	};
	static constexpr int64_t BUDGET_STEP = 40;
	const auto lower = [&](const Size2i &p_before, bool p_stands, bool p_exchange, int64_t p_first, int64_t &r_accepted, int &r_dark, LocalVector<uint64_t> *r_splats = nullptr) {
		SettledView view;
		if (!start(800, p_before) || !settle_view(stage, p_before, DENSE_MAX_SPLATS, camera, "before", view, failure) ||
				!settle_view(stage, small, DENSE_MAX_SPLATS, camera, "smaller view", view, failure)) { return false; }
		r_accepted = 800;
		r_dark = 0;
		if (p_stands && p_exchange) { r_dark = run_views(stage, 150, true).dark; } // Long enough for the larger grid and the storage to go.
		for (int i = 0; p_stands && !p_exchange && i < 150; ++i) { // Only the grid goes.
			if (i == 0) { let_grid_age(stage); }
			refuse_storage_exchange(stage);
			stage.frame(false);
			r_dark += stage.drew() ? 0 : 1;
		}
		for (int64_t mb = p_first; mb >= 120; mb -= BUDGET_STEP) {
			budget.ps->set_setting(budget.key, mb);
			const auto draw = [&]() {
				at_once(p_stands, p_exchange);
				stage.frame(false);
				r_dark += stage.drew() ? 0 : 1;
			};
			const auto settled = TestGaussianSplatting::gs_pump_until([&]() {
				draw();
				return stage.state().hlod_budget_g_bytes == uint64_t(mb) << 20 || stage.state().hlod_budget_g_refused_setting_mb == mb;
			});
			if (!settled.ready()) { failure = "a budget stays undecided: " + settled.describe(); return false; }
			for (int i = 0; i < 60; ++i) { draw(); }
			if (r_splats) { // At rest: how much is loaded after a number of frames depends on the machine.
				int same = 0;
				uint64_t splats = 0, nodes = 0;
				const auto rest = TestGaussianSplatting::gs_pump_until([&]() {
					draw();
					same = stage.state().hlod_selected_splats == splats && stage.resident_nodes() == nodes ? same + 1 : 0;
					splats = stage.state().hlod_selected_splats;
					nodes = stage.resident_nodes();
					return same >= 20;
				});
				if (!rest.ready()) { failure = "the view does not come to rest: " + rest.describe() + " " + stage.describe(); return false; }
				r_splats->push_back(splats);
			}
			if (stage.state().hlod_budget_g_bytes != uint64_t(mb) << 20) { break; }
			r_accepted = mb;
		}
		return true;
	};
	// One step from 800 MiB, after a fresh start.
	struct Jump {
		bool taken = false;
		int dark = 0;
		int64_t mb = 0;
		uint32_t records = 0; // Before the step, as the grid and the live bytes.
		Vector2i grid;
		uint64_t live = 0;
	};
	const auto jump = [&](const Size2i &p_before, bool p_stands, bool p_exchange, int64_t p_mb, Jump &r_jump, const Jump *p_rest_over = nullptr) { // With `p_rest_over`: higher by what is live beyond it.
		r_jump = Jump();
		SettledView view;
		if (!start(800, p_before) || !settle_view(stage, p_before, DENSE_MAX_SPLATS, camera, "before", view, failure) ||
				!settle_view(stage, small, DENSE_MAX_SPLATS, camera, "smaller view", view, failure)) { return false; }
		auto &state = stage.state();
		const auto draw = [&](int p_frames, bool p_time_passes) {
			for (int i = 0; i < p_frames; ++i) {
				if (!p_exchange) {
					if (p_time_passes && i == 0) { let_grid_age(stage); }
					at_once(p_stands, false);
					stage.frame(false);
					r_jump.dark += stage.drew() ? 0 : 1;
				} else {
					if (!p_time_passes) { at_once(p_stands, true); }
					r_jump.dark += run_views(stage, p_time_passes ? p_frames : 1, p_time_passes).dark;
					if (p_time_passes) { return; }
				}
			}
		};
		if (p_stands) { draw(150, true); }
		r_jump.records = storage_of(stage);
		r_jump.grid = grid_of(stage);
		r_jump.live = state.hlod_route_ledger.live_bytes();
		if (p_rest_over && r_jump.live > p_rest_over->live) { p_mb += int64_t((r_jump.live - p_rest_over->live + (1 << 20) - 1) >> 20); }
		r_jump.mb = p_mb;
		const String sources = String(Variant(stage.renderer->get_render_stats().get("hlod_route_live_bytes_by_source", Dictionary())));
		budget.ps->set_setting(budget.key, p_mb);
		const auto settled = TestGaussianSplatting::gs_pump_until([&]() {
			draw(1, false);
			return state.hlod_budget_g_bytes == uint64_t(p_mb) << 20 || state.hlod_budget_g_refused_setting_mb == p_mb;
		});
		if (!settled.ready()) { failure = "a budget stays undecided: " + settled.describe(); return false; }
		draw(60, false);
		r_jump.taken = state.hlod_budget_g_bytes == uint64_t(p_mb) << 20;
		MESSAGE(String(p_before == small ? "never larger" : p_stands ? "larger view before, stood" : "right after a larger view"), String(p_exchange ? "" : ", no exchange"), ", 800 -> ", p_mb, " MiB in one step: ", String(r_jump.taken ? "taken" : "refused"), ", ", r_jump.dark, " dark; before: ", r_jump.records, " records, grid ", r_jump.grid, ", ",
				int64_t(r_jump.live), " bytes, ", sources);
		return true;
	};
	int64_t own = 0, after_larger = 0, unexchanged = 0, stood = 0, stood_unexchanged = 0;
	LocalVector<uint64_t> with_exchange, without; // Splats at the end of each step.
	int own_dark = 0, larger_dark = 0, unexchanged_dark = 0, stood_dark = 0, stood_unexchanged_dark = 0;
	if (!lower(small, false, true, 320, own, own_dark) || !lower(LARGE_SIZE, true, true, 320, stood, stood_dark) ||
			!lower(LARGE_SIZE, false, true, 480, after_larger, larger_dark, &with_exchange)) { FAIL(failure); return; }
	const uint32_t exchanges = stage.state().hlod_record_shrink.count;
	if (!lower(LARGE_SIZE, true, false, 320, stood_unexchanged, stood_unexchanged_dark) || !lower(LARGE_SIZE, false, false, 480, unexchanged, unexchanged_dark, &without)) { FAIL(failure); return; }
	MESSAGE("without the exchange: ", unexchanged, " MiB, ", unexchanged_dark, " dark frames; once the view has stood ", stood_unexchanged, " MiB, ", stood_unexchanged_dark);
	CHECK_MESSAGE(stage.state().hlod_record_shrink.count == exchanges, "forcing premise: the control exchanged its storage");
	CHECK_MESSAGE(unexchanged > own, "forcing premise: the storage is in the way of no budget: ", unexchanged, " MiB without the exchange, ", own, " on a route that was never larger");
	MESSAGE("lowest accepted budget: ", own, " MiB on a route that was never larger, ", after_larger, " MiB right after a larger view, ", stood, " once the view has stood (", own_dark, ", ", larger_dark, " and ", stood_dark, " dark frames)");
	// Once the view has stood, the route takes a budget that it refuses without the exchange. How far it stays above one that was never
	// larger is not checked in steps this wide: something else of the larger view is left (#1905), see the one step below.
	CHECK_MESSAGE((stood < stood_unexchanged && own_dark == 0 && stood_dark == 0), "in steps, once the view has stood: ", stood, " MiB, ", stood_dark, " dark frames; without the exchange ", stood_unexchanged, " MiB, ", stood_unexchanged_dark, "; never larger ", own, " MiB, ", own_dark);
	// Right after the larger view there may be no time or no room for the exchange: then it is as without it, never worse.
	CHECK_MESSAGE((after_larger <= unexchanged && larger_dark <= unexchanged_dark), "right after it: ", after_larger, " MiB, ", larger_dark, " dark frames; without the exchange ", unexchanged, " MiB, ", unexchanged_dark);
	if (with_exchange.size() < without.size()) { FAIL("fewer steps than without the exchange: ", with_exchange.size(), ", ", without.size()); return; }
	for (uint32_t i = 0; i < without.size(); ++i) {
		CHECK_MESSAGE(with_exchange[i] * 100 >= without[i] * 98, "step to ", 480 - BUDGET_STEP * int(i), " MiB ends with ", with_exchange[i], " splats, without the exchange ", without[i]);
	}
	// The budget that is taken in one step without the exchange is taken with it, as in "a smaller view gives the larger grid back".
	Jump plain, hurried;
	if (!jump(LARGE_SIZE, false, false, unexchanged + 40, plain) || !jump(LARGE_SIZE, false, true, unexchanged + 40, hurried)) { FAIL(failure); return; }
	CHECK_MESSAGE(plain.taken, "forcing premise: ", unexchanged + 40, " MiB are refused in one step without the exchange");
	CHECK_MESSAGE((hurried.taken && hurried.dark <= plain.dark), "in one step to ", unexchanged + 40, " MiB right after the larger view: ", String(hurried.taken ? "taken" : "refused"), ", ", hurried.dark, " dark frames; without the exchange ", plain.dark);
	// In one step: the same storage and grid as on the route that was never larger. What else the larger view left behind (#1905) is in the
	// ledger, and the budget may be higher by that, no more.
	int64_t own_mb = own;
	Jump never, after, blocked;
	do {
		if (!jump(small, false, true, own_mb, never)) { FAIL(failure); return; }
	} while (!never.taken && (own_mb += 20) <= 400);
	if (!never.taken) { FAIL("no budget up to 400 MiB is taken in one step"); return; }
	if (!jump(LARGE_SIZE, true, true, own_mb, after, &never)) { FAIL(failure); return; }
	CHECK_MESSAGE((after.records == never.records && after.grid == never.grid), "before the step: ", after.records, " records, grid ", after.grid, "; never larger ", never.records, ", ", never.grid);
	CHECK_MESSAGE((after.taken && never.dark == 0 && after.dark == 0), "in one step to ", after.mb, " MiB: ", String(after.taken ? "taken" : "refused"), ", ", after.dark, " dark frames; never larger ", own_mb, " MiB, ", never.dark, " dark; the larger view left ", int64_t(after.live) - int64_t(never.live), " bytes");
	if (!jump(LARGE_SIZE, true, false, after.mb, blocked)) { FAIL(failure); return; }
	CHECK_MESSAGE((!blocked.taken && blocked.records > after.records), "forcing premise: without the exchange the same budget is ", String(blocked.taken ? "taken" : "refused"), " with ", blocked.records, " records");
	// The same budget after a larger view ends in the picture of a fresh start.
	SettledView fresh, view;
	const int64_t mb = 420;
	if (!start(mb, small) || !settle_view(stage, small, DENSE_MAX_SPLATS, camera, "fresh", fresh, failure)) { FAIL(failure); return; }
	if (!start(800, LARGE_SIZE) || !settle_view(stage, LARGE_SIZE, DENSE_MAX_SPLATS, camera, "larger", view, failure) ||
			!settle_view(stage, small, DENSE_MAX_SPLATS, camera, "smaller", view, failure)) { FAIL(failure); return; }
	CHECK_MESSAGE(view.splats > fresh.splats, "forcing premise: ", mb, " MiB do not lack pages: ", fresh.splats, " splats, ", view.splats, " under 800 MiB");
	const StorageRun waited = run_views(stage, 150, true);
	budget.ps->set_setting(budget.key, mb);
	StorageRun run = run_views(stage, 210, true);
	run.dark += waited.dark;
	if (!settle_view(stage, small, DENSE_MAX_SPLATS, camera, "lowered", view, failure)) { FAIL(failure); return; }
	CHECK_MESSAGE(run.dark == 0, run.dark, " dark frames");
	CHECK_MESSAGE(view.splats * 100 >= fresh.splats * 98, view.splats, " splats after the larger view, ", fresh.splats, " in a fresh one");
}

TEST_CASE("[GaussianSplatting][HLOD][World][RecordStorage][SceneTree][RequiresGPU] record storage: a world that replaces another one does not inherit what its last view needed of the record storage") {
	static constexpr int MAX_SPLATS = 1000000; // The default: the node asks for its own value again with each world.
	ScopedSetting budget(gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, 0);
	Stage stage(true);
	if (!stage.failure.is_empty()) { FAIL(stage.failure); return; }
	const Transform3D camera = stage.scene_data.cam_transform;
	const Size2i small(1280, 720);
	auto &shrink = stage.state().hlod_record_shrink;
	SettledView view;
	String failure;
	if (!settle_view(stage, LARGE_SIZE, MAX_SPLATS, camera, "larger view", view, failure) ||
			!settle_view(stage, small, MAX_SPLATS, camera, "smaller view", view, failure)) { FAIL(failure); return; }
	const uint32_t held = storage_of(stage);
	let_grid_age(stage); // The larger grid goes; the storage starts to wait.
	for (int i = 0; i < 60 && !shrink.spare_since.is_set() && shrink.count == 0; ++i) { stage.frame(false); }
	if (!shrink.spare_since.is_set() || shrink.target == 0 || shrink.count != 0) { FAIL("forcing premise: no storage waits for its exchange"); return; }
	const uint64_t serial = shrink.since_serial;
	shrink.left_records = held; // As if this were the size after an exchange a moment ago: any growth would undo it.
	shrink.exchanged = gs_hlod_route_clock::WallTime(OS::get_singleton()->get_ticks_usec());
	stage.node->set_world(DenseWorldFile::load());
	stage.node->apply_world();
	bool forgotten = false;
	for (int i = 0; i < 60 && !forgotten; ++i) {
		stage.frame(false);
		forgotten = shrink.since_serial > serial && shrink.left_records == UINT32_MAX; // Released, and the new one committed.
	}
	CHECK_MESSAGE(forgotten, "the new world still counts from frame ", serial, " of the old one");
	CHECK_MESSAGE((shrink.left_records == UINT32_MAX && shrink.spare_usec == gs_hlod_bundle::RECORD_STORAGE_SPARE_USEC), "a growth of the new world counts as one after an exchange: ", shrink.left_records, " records, wait ", shrink.spare_usec, " us");
	if (!settle_view(stage, small, MAX_SPLATS, camera, "the new world", view, failure)) { FAIL(failure); return; }
	const StorageRun run = run_views(stage, 150, true);
	CHECK_MESSAGE((shrink.count == 1 && storage_of(stage) < held), shrink.count, " exchanges, ", held, " -> ", storage_of(stage), " records");
	CHECK_MESSAGE(run.dark == 0, run.dark, " dark frames");
	// The last of these cases: the end of the output is what a green batch keeps.
	MESSAGE("record storage cases: the clock was first set back in a process ", int64_t(first_clock_age), " ms old, waited: ", clock_waited);
}

} // namespace TestHlodStreamedPromises

extern "C" int test_hlod_streamed_promises_cpp_force_link() { return 0; }
