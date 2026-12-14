/**************************************************************************/
/*  gs_test_route_render.h                                                */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/

#pragma once

#include "gs_test_present_target.h"
#include "gs_test_pump.h"
#include "gs_test_real_frame.h"
#include "test_macros.h"

#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_asset.h"
#include "../core/gaussian_splat_manager.h"
#include "../core/gaussian_splat_scene_director.h"
#include "../core/gaussian_splat_world.h"
#include "../lod/lod_config.h"
#include "../nodes/gaussian_splat_node_3d.h"
#include "../nodes/gaussian_splat_world_3d.h"
#include "../renderer/gaussian_splat_renderer.h"

#include "core/config/project_settings.h"
#include "core/math/projection.h"
#include "core/math/transform_3d.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"
#include "servers/rendering/renderer_rd/storage_rd/render_data_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/render_scene_data_rd.h"
#include "servers/rendering/rendering_device.h"

namespace TestGaussianSplatting {

// PR-11a-2c (one-route ADR section 12.7): the C3 bare-renderer GPU tests draw their payload through the one route.
//
// Before, each of these tests built a bare GaussianSplatRenderer, handed it GaussianData and drew with render_for_view:
// path (b), the resident direct publisher. Here the same payload goes into a scene and the route draws it on a real
// present target (gs_test_present_target.h):
//   - C2b: a GaussianSplatWorld with the payload as its resident data, shown by a GaussianSplatWorld3D (the automatic
//     in-core HLOD tree, one-route PR-6);
//   - C1: a GaussianSplatNode3D whose asset holds the payload (the objects-only bundle, one-route PR-1).
// The renderer the scene obtained is the one under test: its sort, tile and output state are read exactly as before.
//
// Every frame is checked for path (b) from frame 0 on: resident_direct_entries (every entry into the resident direct
// publisher) must not move from the value it had when the scene obtained its renderer, before the first frame. Since
// PR-11a-3b-1 the route provisions its byte ledger and sizes its sort buffers before its first publication, so the warm-up
// is drawn by the route too, and warm_up() asserts it.
//
// Lifetime: the present target is the first member, so it outlives the scene and its renderer.
enum class GsRouteCase {
	C1_NODE,
	C2B_WORLD,
};

class GsTestRouteRender {
	struct SortDevice {
		GaussianSplatManager *manager = nullptr;
		RenderingDevice *previous = nullptr;
		bool owned = false;
		bool set = false;
		void bind(RenderingDevice *p_rd) {
			manager = GaussianSplatManager::get_singleton();
			if (!manager) {
				manager = memnew(GaussianSplatManager);
				owned = true;
			}
			previous = manager->set_primary_rendering_device_for_testing(p_rd);
			set = true;
		}
		~SortDevice() {
			if (set) { manager->set_primary_rendering_device_for_testing(previous); }
			if (owned) { memdelete(manager); }
		}
	};

	// The cut and the route policy at their registered defaults (the route a project gets), restored afterwards.
	// Quantization is the caller's: the GPU-layout tests choose it per run.
	struct DefaultRoute {
		ProjectSettings *ps = nullptr;
		bool had_cut = false, had_route = false, set = false;
		Variant prev_cut, prev_route;
		void apply() {
			ps = ProjectSettings::get_singleton();
			if (!ps) { return; }
			const char *cut_key = LOD_CONFIG_HLOD_RUNTIME_ENABLED_PATH;
			const char *route_key = "rendering/gaussian_splatting/streaming/route_policy";
			had_cut = ps->has_setting(cut_key);
			had_route = ps->has_setting(route_key);
			prev_cut = had_cut ? ps->get_setting(cut_key) : Variant();
			prev_route = had_route ? ps->get_setting(route_key) : Variant();
			ps->set_setting(cut_key, ps->property_get_revert(cut_key));
			ps->set_setting(route_key, ps->property_get_revert(route_key));
			set = true;
		}
		~DefaultRoute() {
			if (!set) { return; }
			const char *cut_key = LOD_CONFIG_HLOD_RUNTIME_ENABLED_PATH;
			const char *route_key = "rendering/gaussian_splatting/streaming/route_policy";
			if (had_cut) { ps->set_setting(cut_key, prev_cut); } else { ps->clear(cut_key); }
			if (had_route) { ps->set_setting(route_key, prev_route); } else { ps->clear(route_key); }
		}
	};

	GsTestPresentTarget target;
	DefaultRoute route_settings;
	SortDevice sort_device;
	SceneTree *tree = nullptr;
	GaussianSplatSceneDirector *owned_director = nullptr;
	Ref<GaussianSplatWorld> world;
	GaussianSplatWorld3D *world_node = nullptr;
	GaussianSplatNode3D *object = nullptr;
	Ref<GaussianSplatRenderer> renderer;
	RenderSceneDataRD scene_data;
	RenderDataRD render_data;
	GsRouteCase route_case;
	String label;
	String failure;
	bool warmed_up = false;
	bool real_frames = false;
	// resident_direct_entries when the scene obtained its renderer (_finish(), before any frame) and after the warm-up.
	uint64_t entries_at_start = 0;
	uint64_t entries_at_warm_up = 0;

	// Checks the harness and the payload; false (with failure set) when the case cannot run.
	bool _begin(bool p_has_payload) {
		RenderingDevice *rd = RenderingDevice::get_singleton();
		tree = SceneTree::get_singleton();
		if (!rd || !tree || !tree->get_root() || !ProjectSettings::get_singleton()) {
			failure = "the GPU harness with a SceneTree root is required";
			return false;
		}
		if (!target.is_valid()) {
			failure = "present target: " + target.get_failure();
			return false;
		}
		if (!p_has_payload) {
			failure = "empty payload";
			return false;
		}
		route_settings.apply();
		sort_device.bind(rd);
		if (!GaussianSplatSceneDirector::get_singleton()) { owned_director = memnew(GaussianSplatSceneDirector); }
		return true;
	}

	void _end_frame() {
		if (real_frames) { gs_end_real_frame(renderer.is_valid() ? renderer->get_device_state().rd : nullptr); }
	}

	void _add_world(const Ref<GaussianSplatWorld> &p_world) {
		world = p_world;
		world_node = memnew(GaussianSplatWorld3D);
		world_node->set_auto_apply_on_ready(false);
		world_node->set_world(world);
		tree->get_root()->add_child(world_node);
	}

	void _add_object(const Ref<GaussianSplatAsset> &p_asset, const Transform3D &p_transform) {
		object = memnew(GaussianSplatNode3D);
		object->set_splat_asset(p_asset);
		object->set_transform(p_transform);
		tree->get_root()->add_child(object);
	}

	void _finish(const Transform3D &p_camera, const Projection &p_projection) {
		tree->process(0.0);
		if (world_node) {
			world_node->apply_world();
			if (world->has_hlod_tree() || world_node->get_hlod_auto_tree_world_for_testing().is_null()) {
				failure = "C2b premise: the world must have no tree of its own and get the automatic in-core tree";
				return;
			}
			renderer = world_node->get_renderer();
		} else {
			renderer = object->get_renderer();
		}
		if (renderer.is_null()) {
			failure = "the scene did not obtain its shared renderer";
			return;
		}
		scene_data.cam_transform = p_camera;
		scene_data.cam_projection = p_projection;
		render_data.scene_data = &scene_data;
		render_data.render_buffers = target.get_buffers();
		entries_at_start = renderer->get_resource_state().resident_direct_entries;
	}

public:
	// p_camera is the camera's pose (camera to world), as RenderSceneDataRD::cam_transform takes it.
	GsTestRouteRender(GsRouteCase p_case, const Ref<GaussianData> &p_data, const Size2i &p_size, const Transform3D &p_camera,
			const Projection &p_projection, const String &p_label) :
			GsTestRouteRender(p_case, p_data, GsTestPresentTargetConfig{ p_size, p_size }, p_camera, p_projection, p_label) {}

	// PR-11a-3a: the same scene on a present target with its own configuration (3D scaling, internal colour format).
	GsTestRouteRender(GsRouteCase p_case, const Ref<GaussianData> &p_data, const GsTestPresentTargetConfig &p_target,
			const Transform3D &p_camera, const Projection &p_projection, const String &p_label) :
			target(p_target), route_case(p_case), label(p_label) {
		if (!_begin(p_data.is_valid() && p_data->get_count() > 0)) { return; }
		if (p_case == GsRouteCase::C2B_WORLD) {
			Ref<GaussianSplatWorld> payload_world;
			payload_world.instantiate();
			payload_world->set_gaussian_data(p_data);
			_add_world(payload_world);
		} else {
			Ref<GaussianSplatAsset> asset;
			asset.instantiate();
			if (asset->populate_from_gaussian_data(p_data) != OK) {
				failure = "the payload could not be turned into an asset";
				return;
			}
			_add_object(asset, Transform3D());
		}
		_finish(p_camera, p_projection);
	}

	// C1 with the caller's asset, placed at p_node_transform.
	GsTestRouteRender(const Ref<GaussianSplatAsset> &p_asset, const Transform3D &p_node_transform, const Size2i &p_size,
			const Transform3D &p_camera, const Projection &p_projection, const String &p_label) :
			target(p_size), route_case(GsRouteCase::C1_NODE), label(p_label) {
		if (!_begin(p_asset.is_valid() && p_asset->get_splat_count() > 0)) { return; }
		_add_object(p_asset, p_node_transform);
		_finish(p_camera, p_projection);
	}

	~GsTestRouteRender() {
		renderer.unref();
		if (tree && tree->get_root()) {
			for (Node *node : { static_cast<Node *>(object), static_cast<Node *>(world_node) }) {
				if (node) {
					tree->get_root()->remove_child(node);
					memdelete(node);
				}
			}
			tree->process(0.0);
		}
		world.unref();
		if (owned_director) { memdelete(owned_director); }
	}

	GsTestRouteRender(const GsTestRouteRender &) = delete;
	GsTestRouteRender &operator=(const GsTestRouteRender &) = delete;

	bool is_valid() const { return failure.is_empty(); }
	const String &get_failure() const { return failure; }
	const Ref<GaussianSplatRenderer> &get_renderer() const { return renderer; }
	const GsTestPresentTarget &get_target() const { return target; }
	// The node of a C1 scene (null for C2b), e.g. to edit it through the director between frames.
	GaussianSplatNode3D *get_object() const { return object; }
	// PR-11a-3a: the frame description render_frame() draws with (its render buffers are the present target's). The
	// compositor cases hand it to the renderer's output calls exactly as a viewport frame does.
	RenderDataRD *get_render_data() { return &render_data; }
	RenderSceneDataRD *get_scene_data() { return &scene_data; }
	// Moves the camera (camera to world) for the next frames, e.g. to look away from every splat: a frame with nothing
	// visible, which the route draws, where an empty payload is a scene the route never takes.
	void set_camera(const Transform3D &p_camera) { scene_data.cam_transform = p_camera; }

	// True when this frame was drawn by the active route (the route's own reason and frame flag, and rendered content).
	bool route_drew() const {
		const auto &state = renderer->get_resource_state();
		return state.hlod_frame_active && state.hlod_reason == String("active") && renderer->has_rendered_content() &&
				renderer->get_instance_pipeline_buffers().hlod_relative &&
				(route_case == GsRouteCase::C1_NODE ? state.hlod_objects_only : !state.hlod_objects_only);
	}

	// Audit 2026-12-13 (Lane H): from this call on, every frame this helper renders (render_frame(), render_frame_on() and
	// the warm-up) ends as a real frame (gs_test_real_frame.h), and the fixture asserts that the device, engine and
	// compositor frames advanced. Opt-in, so the suites converted so far are the ones that call it; the static guard
	// tests/ci/check_gpu_frame_advance.py lists the rest.
	void use_real_frames() { real_frames = true; }
	bool uses_real_frames() const { return real_frames; }

	// One frame of the scene on the present target.
	void render_frame() {
		tree->process(0.0);
		renderer->render_scene_instance(&render_data);
		_end_frame();
	}

	// One frame on another present target (a resize). That target must be declared before this helper, so it outlives
	// the renderer.
	void render_frame_on(const GsTestPresentTarget &p_target) {
		RenderDataRD other;
		other.scene_data = &scene_data;
		other.render_buffers = p_target.get_buffers();
		tree->process(0.0);
		renderer->render_scene_instance(&other);
		_end_frame();
	}

	// Pumps frames until the route draws. Path (b) must not be entered from frame 0 on (PR-11a-3b-1, #1613).
	bool warm_up(uint64_t p_deadline_usec = GS_PUMP_DEADLINE_USEC) {
		if (!is_valid()) { return false; }
		const GSPumpOutcome active = gs_pump_until([&]() {
			render_frame();
			return route_drew();
		}, p_deadline_usec);
		if (!active.ready()) {
			failure = vformat("%s: the HLOD route never drew on the present target (reason %s) %s", label,
					renderer->get_resource_state().hlod_reason, active.describe());
			return false;
		}
		if (renderer->get_device_state().rd != RenderingDevice::get_singleton()) {
			failure = label + ": the scene's renderer does not draw on the harness device";
			return false;
		}
		entries_at_warm_up = renderer->get_resource_state().resident_direct_entries;
		warmed_up = true;
		CHECK_MESSAGE(entries_at_warm_up - entries_at_start == 0u, label, ": path (b) was entered ", entries_at_warm_up - entries_at_start,
				" times from frame 0 (last cause ", renderer->get_resource_state().resident_direct_last_reason, ")");
		return true;
	}

	// Entries into path (b) since the scene obtained its renderer, whether or not the route has drawn yet.
	uint64_t path_b_entries_from_frame_zero() const {
		return renderer.is_valid() ? renderer->get_resource_state().resident_direct_entries - entries_at_start : UINT64_MAX;
	}

	// Entries into path (b) since the scene obtained its renderer, before frame 0. Must stay 0.
	uint64_t path_b_entries_since_start() const {
		return warmed_up ? renderer->get_resource_state().resident_direct_entries - entries_at_start : UINT64_MAX;
	}

	// The gate's predicate, without asserting it: the route warmed up and path (b) was never entered from frame 0 on. The
	// forcing control (PR-11a-3b-2, owner decision 7) proves that a forced entry turns it false.
	bool no_path_b_holds() const { return warmed_up && path_b_entries_since_start() == 0u; }

	// The check every migrated case makes at the end of its frames.
	void check_no_path_b() const {
		CHECK_MESSAGE(warmed_up, label, ": the route never warmed up");
		CHECK_MESSAGE(path_b_entries_since_start() == 0u, label, ": path (b) was entered ", path_b_entries_since_start(),
				" times from frame 0 (last cause ", renderer->get_resource_state().resident_direct_last_reason, ")");
	}
};

} // namespace TestGaussianSplatting
