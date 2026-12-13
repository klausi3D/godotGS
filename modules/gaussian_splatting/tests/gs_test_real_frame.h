/**************************************************************************/
/*  gs_test_real_frame.h                                                  */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/

#pragma once

#include "tests/test_macros.h"

#include "core/config/engine.h"
#include "core/string/ustring.h"
#include "servers/rendering/renderer_compositor.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/rendering_server_globals.h"
#include "servers/rendering_server.h"

namespace TestGaussianSplatting {

// Audit 2026-12-13 (Lane H, item 1): ONE shared real-frame fixture for the renderer GPU suites.
//
// A doctest GPU case has no engine frame loop. A case that calls render_scene_instance() again and again without ending
// the frame renders every "frame" into the same device frame, the same engine frame and the same compositor frame. Every
// behaviour that keys on a frame boundary is then invisible to it: deferred frees are never carried out, the route-owned
// ledger's retiring bytes never expire, the multi-view count never starts a new frame, and the frame identities the
// route compares (hold frames, latch frames, rows frames) never move. Such a case proves eventual rendering, not frame
// behaviour (audit A4-1/A4-9, codex_architect finding 9).
//
// gs_end_real_frame() ends the current frame the way the engine ends one and begins the next server frame. The model is
// test_hlod_route_budget_gpu.cpp (advance_device_frame), which is also the engine's own order:
//
//   Main::iteration           RenderingServerDefault::_draw ... RendererCompositor::end_frame -> RenderingDevice::swap_buffers,
//                             then Engine::increment_frames_drawn();
//   RenderingServerDefault::_draw   RendererCompositor::begin_frame for the next frame.
//
// THE THREE CLOCKS. They are different integers with different advancement boundaries and are never interchangeable
// (root AGENTS.md: name every clock with its boundary):
//
//   device slot frame   RenderingDevice::get_captured_timestamps_frame(): the Engine frames_drawn value that
//                       RenderingDevice::_begin_frame stamped on the device's current frame slot. It moves ONLY at
//                       swap_buffers(). The route-owned ledger stamps retiring bytes with it
//                       (resident_instance_contract_publisher.cpp, RouteOwnedLedger::retire_expired).
//   engine frames drawn Engine::get_frames_drawn(). It moves ONLY at Engine::increment_frames_drawn(), which the engine
//                       calls after the swap.
//   compositor frame    RendererCompositor::get_frame_number(). It moves ONLY at RendererCompositor::begin_frame(). The
//                       route's multi-view count, the shadow-rows latch and the light-view cut read it
//                       (gaussian_splat_renderer.cpp, hlod_light_view_world_cut.cpp).
//
// THE FIXTURE ASSERTS THAT EVERY CLOCK ADVANCED ACROSS ITS OWN BOUNDARY, every call:
//   * device: the slot begun by the swap carries the engine frame the swap ended (after.device_slot == before.engine),
//     which is the engine's own definition of the device frame index. A swap that did not happen leaves the old stamp;
//     from the second call of a run on that stamp is one engine frame behind, so the check fails.
//   * engine: after.engine == before.engine + 1.
//   * compositor: after.compositor == before.compositor + 1.
// A missing device or compositor is a failure, not a skip: without them no frame can be advanced, and a case that relies
// on this fixture would otherwise pass as if it had.
//
// DECLARED LIMIT (evidence-integrity rule 8): on the very first call after the device was created, before any engine frame
// was ever counted, a missing swap and a performed swap leave the same stamp (both equal the engine frame), so the device
// check of that one call cannot tell them apart; the engine and compositor checks still bind, and the next call binds
// the device check too.
//
// The fixture advances RenderingDevice::get_singleton(), the device the engine's frame loop advances. A caller passes
// the device its renderer draws on; a renderer drawing on a different device is reported, because ending the singleton's
// frame says nothing about that device's frames.
struct GsFrameClocks {
	bool has_device = false;
	bool has_compositor = false;
	uint64_t device_slot = 0; // RenderingDevice::get_captured_timestamps_frame(): moves at swap_buffers().
	uint64_t engine_drawn = 0; // Engine::get_frames_drawn(): moves at increment_frames_drawn().
	uint64_t compositor = 0; // RendererCompositor::get_frame_number(): moves at begin_frame().

	String describe() const {
		return vformat("device slot frame %s, engine frames drawn %d, compositor frame %s",
				has_device ? itos(int64_t(device_slot)) : String("<no device>"), int64_t(engine_drawn),
				has_compositor ? itos(int64_t(compositor)) : String("<no compositor>"));
	}
};

inline GsFrameClocks gs_read_frame_clocks() {
	GsFrameClocks clocks;
	if (RenderingDevice *rd = RenderingDevice::get_singleton()) {
		clocks.has_device = true;
		clocks.device_slot = rd->get_captured_timestamps_frame();
	}
	clocks.engine_drawn = Engine::get_singleton() ? Engine::get_singleton()->get_frames_drawn() : 0;
	if (RenderingServer::get_singleton() && RSG::rasterizer) {
		clocks.has_compositor = true;
		clocks.compositor = RSG::rasterizer->get_frame_number();
	}
	return clocks;
}

// Why a pair of clock readings is NOT one advanced frame. Empty when every clock advanced across its own boundary.
inline String gs_frame_advance_failure(const GsFrameClocks &p_before, const GsFrameClocks &p_after) {
	if (!p_before.has_device || !p_after.has_device) {
		return "no RenderingDevice: the device frame cannot advance";
	}
	if (!p_before.has_compositor || !p_after.has_compositor) {
		return "no RenderingServer compositor: the server frame cannot advance";
	}
	String failure;
	if (p_after.device_slot != p_before.engine_drawn) {
		failure += vformat("the device slot frame is %d, not the engine frame %d the swap ended (no swap_buffers); ",
				int64_t(p_after.device_slot), int64_t(p_before.engine_drawn));
	}
	if (p_after.engine_drawn != p_before.engine_drawn + 1) {
		failure += vformat("the engine frames drawn went %d -> %d, not +1; ", int64_t(p_before.engine_drawn), int64_t(p_after.engine_drawn));
	}
	if (p_after.compositor != p_before.compositor + 1) {
		failure += vformat("the compositor frame went %d -> %d, not +1; ", int64_t(p_before.compositor), int64_t(p_after.compositor));
	}
	return failure;
}

// Ends the current frame and begins the next one, in the engine's order. Returns the failure, empty when every clock
// advanced. Never asserts; gs_end_real_frame() is the asserting form every case uses.
[[nodiscard]] inline String gs_advance_real_frame(RenderingDevice *p_renderer_device = nullptr) {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (p_renderer_device && p_renderer_device != rd) {
		return "the renderer draws on a device that is not RenderingDevice::get_singleton(); the engine frame loop does not "
			   "advance it, so ending the singleton's frame proves nothing about the renderer's frames";
	}
	const GsFrameClocks before = gs_read_frame_clocks();
	if (rd) { rd->swap_buffers(false); }
	if (Engine::get_singleton()) { Engine::get_singleton()->increment_frames_drawn(); }
	if (RenderingServer::get_singleton() && RSG::rasterizer) { RSG::rasterizer->begin_frame(0.0); }
	const GsFrameClocks after = gs_read_frame_clocks();
	const String failure = gs_frame_advance_failure(before, after);
	if (failure.is_empty()) { return failure; }
	return failure + "before: " + before.describe() + "; after: " + after.describe();
}

// The asserting form. Records a failed check naming the clock that did not advance (FAIL_CHECK: it never unwinds, so it
// is safe inside a pump lambda) and returns false; true when the frame advanced.
inline bool gs_end_real_frame(RenderingDevice *p_renderer_device = nullptr) {
	const String failure = gs_advance_real_frame(p_renderer_device);
	if (failure.is_empty()) { return true; }
	FAIL_CHECK("real-frame fixture (gs_test_real_frame.h): the frame did not advance: ", failure);
	return false;
}

} // namespace TestGaussianSplatting
