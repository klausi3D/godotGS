/**
 * @file hlod_route_clock.h
 * @brief The time domains of the HLOD route, one type each (one-route plan v2, PR 1.1).
 */

#ifndef GS_HLOD_ROUTE_CLOCK_H
#define GS_HLOD_ROUTE_CLOCK_H

#include <cstdint>

// The route reads several counters that are all "frames" and advance at different boundaries. Compared with each other they
// pass by accident while they happen to be equal. Each domain is a type of its own: ticks of two domains neither convert nor
// compare, and a raw integer becomes a tick only where its source is read. Pure: no RenderingDevice, no engine singletons.
//
//   RouteAttempt   one publication attempt of the route (GaussianSplatRenderer::try_publish_hlod_resident_contract), counted
//                  by RouteClock. Advances in every view the route is asked to draw, whatever comes of it: drawn, braked to
//                  nothing, refused. The only clock a wait of the route (backoff, retry, poll) may use. Two views in one
//                  engine frame are two attempts.
//   RendererFrame  FrameState::frame_counter: render passes that ran to completion. STANDS STILL while a publication draws
//                  nothing. An identity for diagnostics, never a wait.
//   ServerFrame    RendererCompositor::get_frame_number(): which views share one drawn frame. An identity, and the
//                  idle age of a light view (HLOD_LIGHT_VIEW_IDLE_FRAMES), which is committed once per scene render.
//   DeviceFrame    RenderingDevice::get_captured_timestamps_frame(): when the device destroys a freed resource. Only for the
//                  retire predicate (RouteOwnedLedger) and what waits for it (the refine of a re-priced pool).
//   WallTime       OS::get_ticks_usec(): measured durations.
//
// NOT a domain of this header: HlodNodeStreamer's own frame, the argument of NodeResidency::begin_frame(). It counts the
// streamer's begin_frame() calls (one per prepared main view), so it is neither a device frame nor an attempt: with two views
// per frame it runs twice as fast as the device. Its retire delay therefore does not by itself keep a page from being reused
// while an earlier frame still reads it (from four views per frame on, the next frame can reuse it). What orders the two on
// the GPU is the write path: pages and their tables are written with RenderingDevice::buffer_update() only, a copy recorded
// on the device that reads them, and the render graph makes the copy wait for the readers, those of the previous frame
// included. A write path that bypasses the graph (a mapped buffer, another queue) must retire pages in DeviceFrame first.
namespace gs_hlod_route_clock {

template <typename Domain>
class Tick {
	static constexpr uint64_t UNSET = UINT64_MAX;
	uint64_t ticks = UNSET;

public:
	constexpr Tick() = default; // Unset: equal to no tick a counter produces.
	explicit constexpr Tick(uint64_t p_ticks) :
			ticks(p_ticks) {}

	constexpr bool is_set() const { return ticks != UNSET; }
	// Leaves the domain. For statistics and messages, never to compare with another counter.
	constexpr uint64_t value() const { return ticks; }

	// The tick p_length ticks of the SAME domain later; saturates below UNSET.
	constexpr Tick after(uint64_t p_length) const { return Tick(p_length >= UNSET - ticks ? (ticks == UNSET ? UNSET : UNSET - 1u) : ticks + p_length); }
	// Ticks since p_earlier; 0 when p_earlier is not earlier.
	constexpr uint64_t since(Tick p_earlier) const { return ticks > p_earlier.ticks ? ticks - p_earlier.ticks : 0u; }

	friend constexpr bool operator==(Tick p_a, Tick p_b) { return p_a.ticks == p_b.ticks; }
	friend constexpr bool operator!=(Tick p_a, Tick p_b) { return p_a.ticks != p_b.ticks; }
	friend constexpr bool operator<(Tick p_a, Tick p_b) { return p_a.ticks < p_b.ticks; }
	friend constexpr bool operator>=(Tick p_a, Tick p_b) { return p_a.ticks >= p_b.ticks; }
};

using RouteAttempt = Tick<struct RouteAttemptDomain>;
using RendererFrame = Tick<struct RendererFrameDomain>;
using ServerFrame = Tick<struct ServerFrameDomain>;
using DeviceFrame = Tick<struct DeviceFrameDomain>;
using WallTime = Tick<struct WallTimeDomain>;

// The route's own clock. Render thread only.
class RouteClock {
	uint64_t count = 0;

public:
	// Exactly once per publication attempt, before any of its exits. A rebuild within the attempt is the same attempt.
	RouteAttempt begin_attempt() { return RouteAttempt(++count); }
	RouteAttempt now() const { return RouteAttempt(count); }
	uint64_t attempts() const { return count; }
};

} // namespace gs_hlod_route_clock

#endif // GS_HLOD_ROUTE_CLOCK_H
