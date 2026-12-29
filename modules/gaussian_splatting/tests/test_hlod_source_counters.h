#pragma once

#include "test_macros.h"

// #1313 / #530: the counting rules behind the GS-COMBINED-1 counters (renderer/hlod_source_counters.h) and the frame-total
// validity rule (renderer/gpu_pass_timing.h, frame_total_reportable). [HLOD] is a strict lane of run_module_tests.py.

#include "../renderer/gpu_pass_timing.h"
#include "../renderer/hlod_drawn_node.h"
#include "../renderer/hlod_source_counters.h"
#include "../renderer/hlod_split_view_capture.h"

namespace TestHlodSourceCounters {

using namespace GaussianSplatting::GpuPassTiming;

static DrawnNodeGPU draw(uint32_t p_row, uint32_t p_chunk) {
	DrawnNodeGPU d = {};
	d.instance_id = p_row;
	d.chunk_id = p_chunk;
	return d;
}

TEST_CASE("[GaussianSplatting][HLOD][SourceCounters] object splats are summed per row from the uploaded records only") {
	// Three world nodes, then a region of four chunks: rows 1 and 2 are objects; row 3 is submitted but not in the list.
	const uint32_t world_nodes = 3;
	const uint32_t chunk_splats[4] = { 10, 20, 30, 40 };
	auto splats = [&](uint32_t p_chunk) { return chunk_splats[p_chunk]; };
	LocalVector<DrawnNodeGPU> list;
	list.push_back(draw(0, 0)); // world records first
	list.push_back(draw(0, 2));
	list.push_back(draw(1, world_nodes + 0));
	list.push_back(draw(1, world_nodes + 1));
	list.push_back(draw(2, world_nodes + 3));
	LocalVector<uint64_t> rows;
	if (!gs_hlod_sources::count_object_drawn_splats(list.ptr(), 2, 3, world_nodes, 4, 4, splats, rows) || rows.size() != 4) {
		FAIL("a valid list was not attributed to its four rows");
		return;
	}
	CHECK(rows[0] == 0);
	CHECK(rows[1] == 30);
	CHECK(rows[2] == 40);
	CHECK_MESSAGE(rows[3] == 0, "a submitted row the list does not name reads 0, not absent");
	// One record fewer in the list: the count moves with it.
	if (!gs_hlod_sources::count_object_drawn_splats(list.ptr(), 2, 2, world_nodes, 4, 4, splats, rows) || rows.size() != 4) {
		FAIL("the shorter list was not attributed");
		return;
	}
	CHECK(rows[1] == 30);
	CHECK(rows[2] == 0);
	// No object record: every row 0.
	if (!gs_hlod_sources::count_object_drawn_splats(list.ptr(), 2, 0, world_nodes, 4, 4, splats, rows) || rows.size() != 4) {
		FAIL("the list without objects was not attributed");
		return;
	}
	CHECK(rows[1] == 0);
}

TEST_CASE("[GaussianSplatting][HLOD][SourceCounters] a record outside the bundle publishes nothing") {
	const uint32_t chunk_splats[2] = { 5, 6 };
	auto splats = [&](uint32_t p_chunk) { return chunk_splats[p_chunk]; };
	LocalVector<uint64_t> rows;
	LocalVector<DrawnNodeGPU> list;
	list.push_back(draw(1, 1)); // a world node index, not a region chunk
	CHECK_FALSE(gs_hlod_sources::count_object_drawn_splats(list.ptr(), 0, 1, 2, 2, 3, splats, rows));
	CHECK(rows.is_empty());
	list[0] = draw(3, 2); // a row past the rows
	CHECK_FALSE(gs_hlod_sources::count_object_drawn_splats(list.ptr(), 0, 1, 2, 2, 3, splats, rows));
	list[0] = draw(1, 4); // a chunk past the region
	CHECK_FALSE(gs_hlod_sources::count_object_drawn_splats(list.ptr(), 0, 1, 2, 2, 3, splats, rows));
	list[0] = draw(0, 2); // the world's row among the object records
	CHECK_FALSE(gs_hlod_sources::count_object_drawn_splats(list.ptr(), 0, 1, 2, 2, 3, splats, rows));
}

TEST_CASE("[GaussianSplatting][HLOD][SourceCounters] the splat composite count is per viewport and server frame") {
	gs_hlod_sources::SplatCompositeCounter counter;
	CHECK_MESSAGE(counter.count(7, 100) == -1, "a frame never seen is unknown, not 0");
	counter.note(7, 100);
	CHECK(counter.count(7, 100) == 1);
	CHECK_MESSAGE(counter.count(8, 100) == -1, "a viewport never seen in a held frame is unknown, not 0");
	counter.observe(8, 100);
	CHECK_MESSAGE(counter.count(8, 100) == 0, "a view that started and composited nothing");
	CHECK_MESSAGE(counter.count(7, 100) == 1, "another viewport's start keeps the count");
	counter.observe(7, 100);
	CHECK_MESSAGE(counter.count(7, 100) == 1, "a second view of the same viewport keeps the count");
	counter.note(7, 100); // a second composite into the same view in the same frame
	CHECK(counter.count(7, 100) == 2);
	counter.note(7, 101);
	CHECK(counter.count(7, 101) == 1);
	CHECK(counter.count(7, 100) == 2);
	counter.note(7, 100 + gs_hlod_sources::SplatCompositeCounter::FRAMES);
	CHECK_MESSAGE(counter.count(7, 100) == -1, "an evicted frame is unknown, never a count");
	// A new RenderingServer counts its frames from the start: frame 101 comes again, with another viewport.
	CHECK(counter.count(7, 101) == 1);
	CHECK_MESSAGE(counter.count(9, 101) == -1, "an entry of an earlier server is not an observation of this view");
	counter.observe(9, 101);
	CHECK(counter.count(9, 101) == 0);
	counter.note(9, 101);
	CHECK(counter.count(9, 101) == 1);
	// A view that starts in a new frame evicts the old one by itself.
	counter.observe(9, 101 + gs_hlod_sources::SplatCompositeCounter::FRAMES);
	CHECK(counter.count(9, 101 + gs_hlod_sources::SplatCompositeCounter::FRAMES) == 0);
	CHECK(counter.count(9, 101) == -1);
}

TEST_CASE("[GaussianSplatting][HLOD][SourceCounters] split views keep their own draws and count even later composites") {
	gs_hlod_sources::SplitViewCapture capture;
	gs_hlod_sources::SplatCompositeCounter ledger;
	CHECK_FALSE(capture.active());
	CHECK(capture.configure(10, 20, 100, 200));
	gs_hlod_sources::ViewCounters live;
	live.object_splats_valid = true;
	live.row_keys.push_back(0);
	live.row_keys.push_back(17);
	live.row_drawn_splats.push_back(0);
	live.row_drawn_splats.push_back(51);
	auto snapshot = [&](gs_hlod_sources::SplitViewCapture::Row &r_row) {
		r_row.sources = live;
		return true;
	};
	// Draw right first. The next view uses the same live counter and overwrites it.
	capture.record(7, 200, 2000, snapshot);
	ledger.note(2000, 7);
	live.row_drawn_splats[1] = 62;
	capture.record(7, 100, 1000, snapshot);
	ledger.note(1000, 7);
	ledger.note(2000, 7);
	const Array rows = capture.take(ledger);
	if (rows.size() != 2) {
		FAIL("The pair must contain both views.");
		return;
	}
	const Dictionary right = rows[0];
	const Dictionary left = rows[1];
	CHECK(int64_t(right.get("viewport_id", -1)) == 20);
	CHECK(int64_t(left.get("viewport_id", -1)) == 10);
	CHECK(int64_t(right.get("server_frame", -1)) == 7);
	CHECK(int64_t(left.get("server_frame", -1)) == 7);
	CHECK(int64_t(right.get("splat_composite_passes_frame", -1)) == 2);
	CHECK(int64_t(left.get("splat_composite_passes_frame", -1)) == 1);
	const Dictionary right_draws = right.get("object_drawn_splats_by_instance", Dictionary());
	const Dictionary left_draws = left.get("object_drawn_splats_by_instance", Dictionary());
	CHECK(int64_t(right_draws.get(17, -1)) == 51);
	CHECK(int64_t(left_draws.get(17, -1)) == 62);
	CHECK(capture.take(ledger).is_empty());
}

TEST_CASE("[GaussianSplatting][HLOD][SourceCounters] missing, stale or duplicate views cannot produce a split pair") {
	gs_hlod_sources::SplitViewCapture capture;
	gs_hlod_sources::SplatCompositeCounter ledger;
	auto valid = [](gs_hlod_sources::SplitViewCapture::Row &) { return true; };
	CHECK_FALSE(capture.configure(10, 10, 100, 200));
	CHECK_FALSE(capture.configure(10, 20, 100, 100));
	CHECK(capture.configure(10, 20, 100, 200));
	capture.record(7, 100, 1000, valid);
	capture.record(8, 200, 2000, valid);
	capture.record(8, 300, 3000, valid); // Unregistered target.
	CHECK(capture.take(ledger).is_empty());
	capture.record(9, 100, 1000, valid);
	capture.record(9, 100, 1000, valid);
	capture.record(9, 200, 2000, valid);
	CHECK(capture.take(ledger).is_empty());
	capture.record(10, 100, 1000, valid);
	capture.record(10, 200, 1000, valid); // Same render buffers.
	CHECK(capture.take(ledger).is_empty());
	capture.record(11, 100, 1000, valid);
	capture.record(11, 200, 2000, [](gs_hlod_sources::SplitViewCapture::Row &) { return false; });
	CHECK(capture.take(ledger).is_empty());
	capture.record(12, 100, 1000, valid);
	capture.record(12, 200, 2000, valid);
	CHECK(capture.configure(0, 0, 0, 0));
	CHECK_FALSE(capture.active());
	CHECK(capture.take(ledger).is_empty());
}

TEST_CASE("[GaussianSplatting][HLOD][SourceCounters] lights over the unclustered caps are counted") {
	CHECK(gs_hlod_sources::lights_dropped(4, 4, 0, 0) == 0);
	CHECK(gs_hlod_sources::lights_dropped(10, 8, 9, 8) == 3);
	CHECK(gs_hlod_sources::lights_dropped(3, 8, 0, 8) == 0);
}

TEST_CASE("[GaussianSplatting][HLOD][SourceCounters] a list that never reached the viewport is dropped, each producer once") {
	gs_hlod_sources::ViewCounters counters;
	auto uploaded = [&]() { // The world, two drawn objects, one row outside the view, one object the budget refused.
		counters.begin(3, 5, 0);
		counters.skip_reason = "none";
		counters.world_records = 1;
		counters.world_drawn_splats = 10;
		counters.object_records = 2;
		counters.object_splats_valid = true;
		counters.dropped_sources = 1;
		const uint64_t splats[5] = { 0, 4, 0, 6, 0 };
		for (uint64_t value : splats) {
			counters.row_drawn_splats.push_back(value);
			counters.row_keys.push_back(counters.row_keys.size());
		}
	};
	uploaded();
	counters.composited = true;
	counters.settle();
	CHECK(counters.skip_reason == "none");
	CHECK(counters.world_drawn_splats == 10);
	CHECK(counters.dropped_sources == 1);
	uploaded();
	counters.settle();
	CHECK(counters.skip_reason == gs_hlod_sources::ViewCounters::NOT_COMPOSITED);
	CHECK(counters.world_drawn_splats == 0);
	CHECK(counters.world_records + counters.object_records == 0);
	CHECK(counters.row_drawn_splats[1] + counters.row_drawn_splats[3] == 0);
	CHECK_MESSAGE(counters.dropped_sources == 4, "the world, two drawn objects and the refused one: ", counters.dropped_sources);
	// The tile stage reports the loss first; the end of the view adds nothing.
	uploaded();
	counters.lose_drawn("refused");
	counters.settle();
	CHECK(counters.skip_reason == "refused");
	CHECK(counters.dropped_sources == 4);
	// A list that could not be attributed: every object row counts.
	uploaded();
	counters.object_splats_valid = false;
	counters.settle();
	CHECK(counters.dropped_sources == 1 + 1 + 4);
	// A view that ended without an outcome drops everything it was given.
	counters.begin(4, 3, 2);
	counters.settle();
	CHECK(counters.skip_reason == gs_hlod_sources::ViewCounters::INCOMPLETE);
	CHECK(counters.dropped_sources == 5);
	// A drawn view with nothing in it (all outside the frustum) lost nothing.
	counters.begin(5, 3, 0);
	counters.skip_reason = "none";
	counters.settle();
	CHECK(counters.skip_reason == "none");
	CHECK(counters.dropped_sources == 0);
}

static PassTimingSnapshot coherent_frame(uint64_t p_serial, uint32_t p_dispatched, uint32_t p_measured, uint64_t p_age) {
	PassTimingSnapshot s;
	s.coherent_frame_serial = p_serial;
	s.coherent_pass_mask = p_measured;
	s.coherent_dispatch.serial = p_serial;
	s.coherent_dispatch.route = ROUTE_HLOD_FUSED;
	s.coherent_dispatch.dispatched_pass_mask = p_dispatched;
	s.coherent_age_resolves = p_age;
	s.coherent_total_ms = 3.0f;
	return s;
}

TEST_CASE("[GaussianSplatting][HLOD][SourceCounters] a frame total is valid only for a fresh, complete, new frame (#530)") {
	const uint32_t all = HLOD_REQUIRED_PASSES_MASK | (1u << PASS_PRESORT); // No omission receipt (#1180).
	CHECK(frame_total_reportable(coherent_frame(40, all, all, 0), 40, 39));
	CHECK_MESSAGE(!frame_total_reportable(coherent_frame(40, all, all, 0), 40, 40), "the same frame twice is stale");
	CHECK_MESSAGE(!frame_total_reportable(coherent_frame(40, all, all, 1), 40, 39), "a held frame is stale");
	CHECK_MESSAGE(!frame_total_reportable(coherent_frame(40, all, all, 0), 0, 39), "a resolve without data reports nothing");
	CHECK_MESSAGE(!frame_total_reportable(coherent_frame(40, all, all, 0), 41, 39), "the snapshot holds another frame");
	const uint32_t missing_raster = all & ~(1u << PASS_RASTER);
	CHECK_MESSAGE(!frame_total_reportable(coherent_frame(40, all, missing_raster, 0), 40, 39),
			"a frame whose dispatched raster has no timestamp is partial");
}

TEST_CASE("[GaussianSplatting][HLOD][SourceCounters] a reported frame total holds for every refresh of its engine frame and no later one (#530)") {
	const uint32_t all = HLOD_REQUIRED_PASSES_MASK | (1u << PASS_PRESORT); // No omission receipt (#1180).
	FrameTotalGate gate;
	CHECK(gate.update(coherent_frame(40, all, all, 0), 40, 7));
	CHECK_MESSAGE(gate.update(coherent_frame(40, all, all, 0), 40, 7), "the second refresh of the view lost the sample");
	// A device flush between two refreshes leaves newer, partial timestamps, or none.
	PassTimingSnapshot partial = coherent_frame(41, all, all & ~(1u << PASS_RASTER), 0);
	partial.coherent_total_ms = 1.0f;
	CHECK_MESSAGE(gate.update(partial, 41, 7), "a partial refresh replaced the complete sample");
	CHECK(gate.update(coherent_frame(40, all, all, 1), 0, 7));
	CHECK(gate.serial == 40);
	CHECK_MESSAGE(gate.total_ms == 3.0f, "the held total is the complete frame's, got ", gate.total_ms);
	CHECK_MESSAGE(!gate.update(coherent_frame(40, all, all, 0), 40, 8), "the same sample was valid in a later engine frame");
	CHECK_MESSAGE(!gate.update(partial, 41, 8), "a partial frame was reported");
	CHECK(gate.update(coherent_frame(42, all, all, 0), 42, 8));
	CHECK(gate.serial == 42);
	gate.drop_report();
	CHECK_MESSAGE(!gate.update(coherent_frame(42, all, all, 0), 42, 8), "disabled capture still reported the total");
	FrameTotalGate unclocked;
	CHECK(unclocked.update(coherent_frame(40, all, all, 0), 40, 0));
	CHECK_MESSAGE(!unclocked.update(coherent_frame(40, all, all, 0), 40, 0), "without an engine frame nothing is held");
}

} // namespace TestHlodSourceCounters
