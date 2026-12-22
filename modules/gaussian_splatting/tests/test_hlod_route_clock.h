#pragma once

#include "test_macros.h"

#include "../renderer/hlod_route_clock.h"

#include <type_traits>
#include <utility>

// PR 1.1 (one-route plan v2): the route's time domains are types. The static_asserts are the test that a wrong mix does not
// compile; they hold for every ordered pair of domains.
namespace TestHlodRouteClock {

using namespace gs_hlod_route_clock;

template <typename A, typename B, typename = void>
struct CanCompareEqual : std::false_type {};
template <typename A, typename B>
struct CanCompareEqual<A, B, std::void_t<decltype(std::declval<A>() == std::declval<B>())>> : std::true_type {};
template <typename A, typename B, typename = void>
struct CanOrder : std::false_type {};
template <typename A, typename B>
struct CanOrder<A, B, std::void_t<decltype(std::declval<A>() < std::declval<B>())>> : std::true_type {};
template <typename A, typename B, typename = void>
struct CanMeasure : std::false_type {};
template <typename A, typename B>
struct CanMeasure<A, B, std::void_t<decltype(std::declval<A>().since(std::declval<B>()))>> : std::true_type {};

template <typename A, typename B>
constexpr bool separate() {
	return !std::is_convertible_v<A, B> && !std::is_constructible_v<A, B> && !std::is_assignable_v<A &, B> && !CanCompareEqual<A, B>::value &&
			!CanOrder<A, B>::value && !CanMeasure<A, B>::value;
}
template <typename A, typename... Others>
constexpr bool separate_from_all() {
	return (separate<A, Others>() && ...) && (separate<Others, A>() && ...);
}
static_assert(separate_from_all<RouteAttempt, RendererFrame, ServerFrame, DeviceFrame, WallTime>());
static_assert(separate_from_all<RendererFrame, ServerFrame, DeviceFrame, WallTime>());
static_assert(separate_from_all<ServerFrame, DeviceFrame, WallTime>());
static_assert(separate_from_all<DeviceFrame, WallTime>());
// The probes above can see a match: one domain with itself compares, orders and measures.
static_assert(CanCompareEqual<RouteAttempt, RouteAttempt>::value && CanOrder<RouteAttempt, RouteAttempt>::value && CanMeasure<RouteAttempt, RouteAttempt>::value);
// A raw counter neither becomes a tick unseen nor compares with one, and a tick does not decay to a raw counter.
static_assert(!std::is_convertible_v<uint64_t, RouteAttempt> && !std::is_assignable_v<RouteAttempt &, uint64_t> && !std::is_convertible_v<RouteAttempt, uint64_t>);
static_assert(!CanCompareEqual<RouteAttempt, uint64_t>::value && !CanOrder<uint64_t, RouteAttempt>::value);

TEST_CASE("[GaussianSplatting][HLOD][RouteClock] a tick is unset, ages within its domain and saturates") {
	const RouteAttempt unset;
	CHECK_FALSE(unset.is_set());
	CHECK(unset != RouteAttempt(0));
	CHECK(RouteAttempt(5).after(3) == RouteAttempt(8));
	CHECK(RouteAttempt(8).since(RouteAttempt(5)) == 3);
	CHECK(RouteAttempt(5).since(RouteAttempt(8)) == 0); // Never a wrapped difference.
	CHECK(RouteAttempt(7) < RouteAttempt(8));
	CHECK(RouteAttempt(8) >= RouteAttempt(8));
	// A deadline never wraps into the past and never becomes "unset".
	CHECK(RouteAttempt(5).after(UINT64_MAX).is_set());
	CHECK(RouteAttempt(5).after(UINT64_MAX) >= RouteAttempt(UINT64_MAX - 1));
	CHECK_FALSE(unset.after(1).is_set());
}

TEST_CASE("[GaussianSplatting][HLOD][RouteClock] the route clock counts one tick per attempt") {
	RouteClock clock;
	CHECK(clock.attempts() == 0);
	const RouteAttempt first = clock.begin_attempt();
	CHECK(first == clock.now());
	const RouteAttempt due = first.after(2);
	CHECK(clock.begin_attempt() < due);
	CHECK(clock.begin_attempt() >= due);
	CHECK(clock.attempts() == 3);
}

} // namespace TestHlodRouteClock
