extern "C" int test_transparent_order_cpp_force_link() { return 0; }
#include "test_macros.h"
#include "../renderer/device_vram_ledger.h"
#include "../renderer/gpu_pass_timing.h"
#include "../renderer/hlod_transparent_order_budget.h"
#include "../renderer/transparent_order.h"
#include "../renderer/transparent_order_stats.h"
#include "core/math/random_pcg.h"

// Which transparent objects are wholly behind the splats of a view or wholly in front of them (#1859). A wrong "behind" or
// "in front" draws an object on the wrong side; "neither" only costs a second draw.
// tests/runtime/test_splat_transparent_order.gd judges the image.
namespace TestTransparentOrder {

using namespace gs_transparent_order;

static View view_at(const Vector3 &p_eye, const Vector3 &p_target, bool p_orthogonal = false) {
	return View(Transform3D(Basis(), p_eye).looking_at(p_target), p_orthogonal);
}

static bool splats_in_front(const LocalVector<AABB> &p_splats, const AABB &p_object, const View &p_view) {
	SplatBounds bounds;
	for (const AABB &box : p_splats) {
		bounds.add(box);
	}
	return bounds.are_all_in_front_of(p_object, p_view);
}

TEST_CASE("[GaussianSplatting][TransparentOrder] Objects are sorted against splat boxes from the camera") {
	const View view = view_at(Vector3(0, 1, 6), Vector3(0, 0.5, 0));
	const AABB tree(Vector3(-1, 0, -1), Vector3(2, 3, 2));
	const AABB window(Vector3(-1, 0, -2.5), Vector3(2, 2, 0));
	const AABB glass(Vector3(-1, 0, 2), Vector3(2, 2, 0));
	CHECK(is_behind(window, tree, view));
	CHECK_FALSE(is_behind(tree, window, view));
	CHECK(is_behind(tree, glass, view));
	CHECK_FALSE(is_behind(glass, tree, view));

	// A lake that reaches past the tree on all sides is behind it as long as the tree stands above the water.
	const AABB lake(Vector3(-20, -0.1, -20), Vector3(40, 0, 40));
	CHECK(is_behind(lake, tree, view));
	const AABB trunk_in_water(Vector3(-1, -0.5, -1), Vector3(2, 3, 2));
	CHECK_FALSE(is_behind(lake, trunk_in_water, view));
	CHECK_FALSE(is_behind(trunk_in_water, lake, view));
	// From below the surface, the water is in front of the tree.
	const View diver = view_at(Vector3(0, -1, 6), Vector3(0, 0.5, 0));
	CHECK_FALSE(is_behind(lake, tree, diver));
	CHECK(is_behind(tree, lake, diver));

	// An orthogonal camera looks along one direction, wherever it is.
	const View from_above = view_at(Vector3(0, 10, 0), Vector3(0, 0, -0.01), true);
	CHECK(is_behind(lake, tree, from_above));
	CHECK_FALSE(is_behind(tree, lake, from_above));
}

TEST_CASE("[GaussianSplatting][TransparentOrder] An object is behind only if it is behind every splat object") {
	const View view = view_at(Vector3(0, 0, 5), Vector3());
	const AABB near_splats(Vector3(-1, -1, -0.1), Vector3(2, 2, 0.2));
	const AABB far_splats(Vector3(-9, -9, -10), Vector3(18, 18, 1));
	const AABB between(Vector3(-1, -1, -1), Vector3(2, 2, 0));
	CHECK(splats_in_front(LocalVector<AABB>({ near_splats }), between, view));
	CHECK_FALSE(splats_in_front(LocalVector<AABB>({ near_splats, far_splats }), between, view));
	// Splats without bounds can be anywhere.
	CHECK_FALSE(splats_in_front(LocalVector<AABB>({ near_splats, AABB() }), between, view));
	SplatBounds bounds;
	bounds.add(near_splats);
	bounds.add(far_splats);
	CHECK_FALSE(bounds.are_all_behind(between, view));
	CHECK(bounds.are_all_behind(AABB(Vector3(-1, -1, 1), Vector3(2, 2, 0)), view));
}

// The oracle: rays through random points of both boxes. If one of them meets p_far first, "behind" is wrong.
TEST_CASE("[GaussianSplatting][TransparentOrder] No ray contradicts a box that is called behind") {
	RandomPCG random(1859);
	const auto point = [&](real_t p_range) {
		return Vector3(random.randf() * 2 - 1, random.randf() * 2 - 1, random.randf() * 2 - 1) * p_range;
	};
	int behind = 0;
	int wrong = 0;
	for (int i = 0; i < 4000; i++) {
		const View view = view_at(point(6), point(3), i % 4 == 0);
		const AABB far_box(point(4), point(2).abs());
		const AABB near_box(point(4), point(2).abs());
		if (!is_behind(far_box, near_box, view)) {
			continue;
		}
		behind++;
		for (int j = 0; j < 40; j++) {
			const Vector3 target = far_box.position + far_box.size * (point(0.5) + Vector3(0.5, 0.5, 0.5));
			const Vector3 direction = view.orthogonal ? view.forward : (target - view.origin).normalized();
			if (direction.dot(view.forward) <= 0) {
				continue; // Not in the view.
			}
			// The ray enters the near box behind the point of the far box: the order is wrong.
			Vector3 entry;
			bool inside = false;
			if (near_box.find_intersects_ray(target, direction, inside, &entry) && !inside &&
					(entry - target).dot(direction) > CMP_EPSILON) {
				wrong++;
			}
		}
	}
	CHECK(behind > 500);
	CHECK(wrong == 0);
}

TEST_CASE("[GaussianSplatting][TransparentOrder] A view that falls back says why") {
	Stats stats;
	Dictionary out;
	stats.append_to_dictionary(out);
	CHECK(int64_t(out["transparent_order_fallbacks_total"]) == 0);
	CHECK(String(out["transparent_order_last_fallback_reason"]).is_empty());
	stats.record_view(0);
	stats.record_view(3);
	for (uint32_t i = 0; i < FALLBACK_COUNT; i++) {
		stats.record_fallback(Fallback(i));
		out.clear();
		stats.append_to_dictionary(out);
		const String reason = fallback_name(i);
		CHECK_FALSE(reason.is_empty());
		CHECK(String(out["transparent_order_last_fallback_reason"]) == reason);
		CHECK(int64_t(Dictionary(out["transparent_order_fallbacks_by_reason"])[reason]) == 1);
	}
	CHECK(Dictionary(out["transparent_order_fallbacks_by_reason"]).size() == int(FALLBACK_COUNT));
	CHECK(int64_t(out["transparent_order_fallbacks_total"]) == int64_t(FALLBACK_COUNT));
	CHECK(int64_t(out["transparent_order_sorted_views_total"]) == 2);
	CHECK(int64_t(out["transparent_order_between_views_total"]) == 1);
	CHECK(int64_t(out["transparent_order_between_objects_last"]) == 3);
}

TEST_CASE("[GaussianSplatting][TransparentOrder] The textures are part of the frame class, once") {
	gs_hlod_budget::ClassInputs in;
	in.g = 1000'000'000;
	in.view_bytes = 100'000'000;
	in.shadow_caster_bytes = 1'000'000;
	const gs_hlod_budget::Classes without = gs_hlod_budget::budget_classes(in);
	in.transparent_order_bytes = 50'000'000;
	const gs_hlod_budget::Classes with = gs_hlod_budget::budget_classes(in);
	CHECK(with.f == without.f + in.transparent_order_bytes);
	CHECK(with.w == without.w - in.transparent_order_bytes);
	CHECK(with.o == without.o);

	RouteOwnedLedger ledger;
	const auto at = [](uint64_t p_frame) { return RouteOwnedLedger::DeviceFrame(p_frame); };
	ledger.observe(RouteOwnedLedger::TRANSPARENT_ORDER, 50, 0, at(10));
	CHECK(ledger.live_bytes() == 50);
	CHECK(ledger.live_bytes(RouteOwnedLedger::TRANSPARENT_ORDER) == 50);
	ledger.observe(RouteOwnedLedger::TRANSPARENT_ORDER, 0, 50, at(11));
	CHECK(ledger.live_bytes() == 0);
	CHECK(ledger.retiring_bytes(RouteOwnedLedger::TRANSPARENT_ORDER) == 50);
	ledger.expire(at(14), 3);
	CHECK(ledger.total() == 0);
}

TEST_CASE("[GaussianSplatting][TransparentOrder] The pool gives way only if both pools and the textures stay within the limit") {
	using Step = gs_hlod_budget::TransparentOrderStep;
	gs_hlod_budget::TransparentOrderRequest ask;
	ask.limit = 1000;
	ask.held_bytes = 800;
	ask.pool_bytes = 500;
	ask.smallest_pool_bytes = 100;
	ask.needed_bytes = 200;
	CHECK(gs_hlod_budget::transparent_order_step(ask) == Step::DRAW);
	ask.needed_bytes = 201;
	CHECK(gs_hlod_budget::transparent_order_step(ask) == Step::SHRINK_POOL);
	ask.needed_bytes = 600; // Exactly what the smallest pool leaves.
	CHECK(gs_hlod_budget::transparent_order_step(ask) == Step::SHRINK_POOL);
	ask.needed_bytes = 601;
	CHECK(gs_hlod_budget::transparent_order_step(ask) == Step::REFUSE);
	ask.settling = true;
	CHECK(gs_hlod_budget::transparent_order_step(ask) == Step::WAIT);
	ask.settling = false;
	ask.needed_bytes = 300;
	ask.gave_way = true;
	CHECK(gs_hlod_budget::transparent_order_step(ask) == Step::REFUSE);
	ask.gave_way = false;
	ask.smallest_pool_bytes = 201; // Not beside the drawing one.
	CHECK(gs_hlod_budget::transparent_order_step(ask) == Step::REFUSE);
	ask.smallest_pool_bytes = 0;
	ask.pool_bytes = 0; // No pool that could become smaller.
	CHECK(gs_hlod_budget::transparent_order_step(ask) == Step::REFUSE);
	ask.held_bytes = 1001;
	ask.needed_bytes = 0;
	CHECK(gs_hlod_budget::transparent_order_step(ask) == Step::REFUSE);
}

TEST_CASE("[GaussianSplatting][TransparentOrder] The reserve outlives glass that comes and goes, and a refusal is not asked again at once") {
	gs_hlod_budget::TransparentOrder order;
	const uint64_t hold = RetryHold::HOLD_MSEC;
	order.reserve_bytes = 50;
	order.asked_msec = 5000;
	CHECK_FALSE(order.reserve_expired(5000 + hold - 1));
	CHECK(order.reserve_expired(5000 + hold));
	order.live_bytes = 50;
	CHECK_FALSE(order.reserve_expired(5000 + hold));
	order.live_bytes = 0;

	order.yield_bytes = 60;
	order.pool_replaced();
	CHECK(order.yield_bytes == 0);
	CHECK(order.gave_way);
	order.refuse(7, 6000);
	CHECK_FALSE(order.gave_way);
	CHECK(order.refusals == 1);
	CHECK(order.reserve_expired(6001)); // Nobody waits for it.
	CHECK_FALSE(order.may_ask(7, 6001));
	CHECK(order.may_ask(8, 6001)); // Another size, budget or world.
	CHECK(order.may_ask(7, 6000 + hold));
	order.refuse(0, 6000); // The memory is needed for something else.
	CHECK_FALSE(order.may_ask(8, 6001));
}

// #1949: glass in the first picture of a world stayed behind the splats for a minute, although the memory was free a moment later.
TEST_CASE("[GaussianSplatting][TransparentOrder] Given up while freed bytes are still in use, the textures are asked for once more when they are gone") {
	const uint64_t hold = RetryHold::HOLD_MSEC;
	gs_hlod_budget::TransparentOrder order;
	order.give_up(true, 1000);
	CHECK_FALSE(order.may_ask(7, 1001));
	order.settled(1100);
	CHECK(order.may_ask(7, 1100));
	order.reserve_bytes = 50;
	order.asked_msec = 1100;
	CHECK_FALSE(order.reserve_expired(1101)); // What it asks for now is not dropped as a refused one.

	order.give_up(true, 1200); // Again: the memory is short.
	order.settled(1300);
	CHECK_FALSE(order.may_ask(7, 1300));
	CHECK_FALSE(order.may_ask(7, 1200 + hold - 1));
	CHECK(order.may_ask(7, 1200 + hold));

	gs_hlod_budget::TransparentOrder full;
	full.give_up(false, 1000); // Nothing is on its way.
	full.settled(1100);
	CHECK_FALSE(full.may_ask(7, 1100));

	gs_hlod_budget::TransparentOrder refused;
	refused.give_up(true, 1000);
	refused.refuse(7, 1050); // Counted with what the device holds: no room.
	refused.settled(1100);
	CHECK_FALSE(refused.may_ask(7, 1100));
}

TEST_CASE("[GaussianSplatting][TransparentOrder] After a failed texture a view waits before it tries again") {
	RetryHold hold;
	CHECK(hold.may_try(0));
	hold.record_failure(5000);
	CHECK_FALSE(hold.may_try(5000));
	CHECK_FALSE(hold.may_try(5000 + RetryHold::HOLD_MSEC - 1));
	CHECK(hold.may_try(5000 + RetryHold::HOLD_MSEC));

	Stats stats;
	stats.texture_failures.fetch_add(1);
	stats.record_fallback(FALLBACK_TEXTURE);
	stats.record_fallback(FALLBACK_TEXTURE);
	Dictionary out;
	stats.append_to_dictionary(out);
	CHECK(int64_t(out["transparent_order_texture_failures_total"]) == 1);
	CHECK(int64_t(Dictionary(out["transparent_order_fallbacks_by_reason"])["texture_not_created"]) == 2);
}

// The two passes of the ordering are published one by one, and leave the pipeline's masks and sums alone.
TEST_CASE("[GaussianSplatting][TransparentOrder] The passes of the ordering have a GPU time of their own") {
	using namespace GaussianSplatting::GpuPassTiming;
	HashMap<uint64_t, FrameStages> frames;
	const auto add = [&](Pass p_pass, uint64_t p_serial, double p_begin_ns, double p_end_ns) {
		accumulate(frames, make_label(p_pass, p_serial) + "_Begin", p_begin_ns);
		accumulate(frames, make_label(p_pass, p_serial) + "_End", p_end_ns);
	};
	add(PASS_COMPOSITE, 4, 0.0, 1000000.0);
	add(PASS_SPLAT_DEPTH, 4, 1000000.0, 1500000.0);
	add(PASS_TRANSPARENT_ORDER, 4, 1500000.0, 3500000.0);
	add(PASS_TRANSPARENT_ORDER, 5, 0.0, 9000000.0); // Of frame 5 nothing else was captured.
	const FrameDurations frame = latest_frame(frames);
	CHECK(frame.serial == 4u);
	CHECK(frame.pipeline_mask() == (1u << PASS_COMPOSITE));
	CHECK(frame.pipeline_sum_ms() == doctest::Approx(1.0));
	PassTimingAccumulator accumulator;
	accumulator.ingest(frame);
	Dictionary metrics;
	append_to_dictionary(metrics, accumulator.get_snapshot());
	const Dictionary timing = metrics["gpu_pass_timing"];
	const Dictionary passes = timing["extra_passes"];
	CHECK(float(Dictionary(passes["splat_depth"])["time_ms"]) == doctest::Approx(0.5f));
	CHECK(float(Dictionary(passes["transparent_order"])["time_ms"]) == doctest::Approx(2.0f));
	CHECK(bool(Dictionary(passes["transparent_order"])["valid"]));
	CHECK(float(timing["coherent_total_ms"]) == doctest::Approx(1.0f));
	CHECK(float(timing["coherent_total_with_extra_passes_ms"]) == doctest::Approx(3.5f));
	// A view without them reads "not measured" after a while, not the old time.
	for (uint64_t i = 0; i <= PassTimingAccumulator::STALE_RESOLVES; i++) {
		accumulator.ingest(FrameDurations());
	}
	CHECK_FALSE(accumulator.get_snapshot().valid[PASS_SPLAT_DEPTH]);
	CHECK_FALSE(accumulator.get_snapshot().valid[PASS_TRANSPARENT_ORDER]);
}

// The frame total has the two passes, and is not reported for a frame in which one of them was submitted but not measured.
TEST_CASE("[GaussianSplatting][TransparentOrder] The GPU time of a frame includes the ordering") {
	using namespace GaussianSplatting::GpuPassTiming;
	FrameDispatchRecords records;
	records.begin_frame(35, ROUTE_HLOD_FUSED);
	FrameDurations frame;
	frame.has_data = true;
	frame.serial = 35;
	double pipeline_ms = 0.0;
	for (uint32_t i = PASS_PROJECTION; i < PASS_COUNT; i++) {
		if (i == PASS_TOTAL) {
			continue;
		}
		records.record_dispatch(35, Pass(i));
		frame.valid[i] = true;
		frame.ms[i] = 1.0;
		pipeline_ms += i < PASS_TOTAL ? 1.0 : 0.0;
	}
	PassTimingAccumulator accumulator;
	accumulator.ingest(frame, 1, records.get(35));
	FrameTotalGate gate;
	CHECK(gate.update(accumulator.get_snapshot(), 35, 1));
	CHECK(gate.total_ms == doctest::Approx(pipeline_ms + 2.0));
	CHECK(accumulator.get_snapshot().coherent_total_ms == doctest::Approx(pipeline_ms));
	frame.valid[PASS_TRANSPARENT_ORDER] = false;
	accumulator.ingest(frame, 2, records.get(35));
	CHECK_FALSE(FrameTotalGate().update(accumulator.get_snapshot(), 35, 1));
	Dictionary metrics;
	append_to_dictionary(metrics, accumulator.get_snapshot());
	const Dictionary timing = metrics["gpu_pass_timing"];
	CHECK_FALSE(bool(timing["coherent_has_all_extra_passes"]));
	CHECK(Array(timing["coherent_total_excludes_passes"]).size() == 2);
}

} // namespace TestTransparentOrder
