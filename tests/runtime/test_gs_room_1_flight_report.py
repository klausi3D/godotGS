"""Arithmetic, interval and malformed-input tests. No simulated Godot capture."""

import importlib.util
from pathlib import Path
import unittest

SPEC = importlib.util.spec_from_file_location("flight_report", Path(__file__).with_name("gs_room_1_flight_report.py"))
report = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(report)


def samples(times):
    """A constructed series starting at scene second 5, with nonzero wall and submission offsets."""
    boundary = 100_000
    rows = []
    for i, ms in enumerate(times):
        boundary += round(ms * 1000)
        rows.append({"frame": 300 + i, "phase": "test", "local_frame": i, "drawn_frames": 1,
                     "boundary_usec": boundary, "frame_ms": ms, "level": 0, "memory_mib": 100 + i,
                     "submission": 900 + i, "gpu_valid": True, "gpu_frame": 900 + i, "gpu_ms": i})
    return rows


def observation(submission):
    # Arithmetic model for a two-draw delay, with frame zero measured as zero ms.
    serial = submission - 2
    return {"submission": submission, "gpu_frame_valid": True, "gpu_timing_frame_serial": serial,
            "gpu_coherent_frame_serial": serial, "gpu_timing_frames_behind": 2, "gpu_frame_ms": max(0, serial - 900)}


def section_data(phase):
    begin, stop = report.PHASES[phase]
    rows = samples([10] * (60 * (stop - begin)))
    for i, row in enumerate(rows):
        frame = begin * 60 + i
        level = int(4140 <= frame < 5280)
        row.update(observation(900 + i))
        row.update(phase=phase, frame=frame, drawn_splats=14160, dropped_sources=0,
                   source_generation=-10 - level, level=level, drop_signal_samples=i // 2,
                   overflow_drop_events=0, raster_tile_cap_drop_events=0, sampled_dropped_records_total=0)
    result = {"complete": True}
    if phase == "outdoor":
        result.update(copies=120, max_admitted=120, max_refused=0)
    tail = {key: rows[-1][key] for key in report.DROP_COUNTERS}
    tail["drop_signal_samples"] += 2
    return {"schema": "gs-room-1/flight/v1", "complete": True, "problem": "", "section": phase,
            "scene_hz": 60, "stall_frame": -1, "frame_basis": "post_draw_to_post_draw", "render_thread": False,
            "warmup_ms": 400, "phases": {phase: result}, "frames": rows, "keep_world_node": True, "drop_tail": tail,
            "submission_before": 899, "timing_cooldown": [observation(900 + len(rows) + i) for i in range(3)],
            "start_usec": 100_000, "end_usec": rows[-1]["boundary_usec"]}


class FlightMeasurements(unittest.TestCase):
    def test_positions_percentiles_and_hz(self):
        rows = samples([8.33, 25, 30, 80])
        data = report._window(rows, 100_000)
        timing = data["frame_ms"]
        self.assertAlmostEqual(data["hz"], 4000 / 143.33)
        self.assertEqual((timing["over_8_33"], timing["over_25"]), (3, 2))
        self.assertEqual((timing["max"], timing["max_frame"], timing["max_scene_s"]), (80, 303, 5.05))
        self.assertAlmostEqual(timing["max_wall_s"], 0.14333)
        self.assertEqual(data["memory_mib"], {"start": 100, "end": 103, "peak": 103, "samples": 4})
        times = report._window(samples(range(100, 0, -1)), 100_000)["frame_ms"]
        self.assertEqual([times[k] for k in ("p50", "p95", "p99", "max")], [50, 95, 99, 100])

    def test_gaps_and_measured_zero(self):
        rows = samples([9] * 100)
        self.assertEqual(report._validate_gpu(rows[0], 899), 900)  # measured 0 ms
        for missing in range(1, 101):
            rows[-missing].update(gpu_valid=False, gpu_frame=None, gpu_ms=None)
            data = report._window(rows, 100_000)
            self.assertEqual(bool(report._coverage_errors(data)), missing > 1)
        self.assertIsNone(data["gpu_ms"])
        rows[0]["memory_mib"] = None
        memory = report._window(rows, 100_000)["memory_mib"]
        self.assertIsNone(memory["start"])
        self.assertIsNone(memory["peak"])

    def test_drops_require_readbacks_and_follow_renderer_lifetime(self):
        rows = samples([10] * 4)
        self.assertIsNone(report._drops(rows))
        for row in rows:
            row.update(drop_signal_samples=3, overflow_drop_events=0, raster_tile_cap_drop_events=0, sampled_dropped_records_total=0)
        self.assertIsNone(report._drops(rows))
        rows[2].update(drop_signal_samples=4, overflow_drop_events=2, raster_tile_cap_drop_events=1, sampled_dropped_records_total=18)
        rows[3].update(level=1, drop_signal_samples=12, overflow_drop_events=13,
                       raster_tile_cap_drop_events=12, sampled_dropped_records_total=90)
        # The new renderer counts from zero: its 12 readbacks and 13 events by its first row are all new.
        self.assertEqual(report._drops(rows, keep_world_node=False), {
            "drop_signal_samples": 1 + 12, "overflow_drop_events": 2 + 13, "raster_tile_cap_drop_events": 1 + 12,
            "sampled_dropped_records_total": 18 + 90})

    def test_incomplete_or_wrong_scope(self):
        for bad in (None, {}, {"schema": "gs-room-1/flight/v1", "complete": False},
                    {"schema": "gs-room-1/flight/v1", "complete": True, "problem": "", "section": "door"}):
            result = report.summarize(bad)
            self.assertFalse(result["complete"])
            self.assertTrue(result["errors"])
        self.assertTrue(report.summarize({}, section="door")["partial"])

    def test_completion_flags_cannot_replace_the_actual_frames(self):
        empty = {"schema": "gs-room-1/flight/v1", "complete": True, "problem": "", "section": "door",
                 "scene_hz": 60, "stall_frame": -1, "frame_basis": "post_draw_to_post_draw", "render_thread": False,
                 "warmup_ms": 400, "phases": {"door": {"complete": True}}, "frames": []}
        result = report.summarize(empty, section="door")
        self.assertFalse(result["complete"])
        self.assertIn("expected 480 frames", result["errors"])
        empty["phases"].clear()
        self.assertIn("unexpected phase list", report.summarize(empty, section="door")["errors"])

    def test_missing_out_of_order_or_misaligned_samples(self):
        for field, value in (("drawn_frames", 2), ("local_frame", 6), ("frame", 307), ("phase", "other"),
                             ("boundary_usec", 1), ("frame_ms", 7), ("frame_ms", float("nan")),
                             ("gpu_ms", float("inf")), ("gpu_ms", None), ("gpu_frame", 907),
                             ("gpu_valid", False), ("gpu_valid", 1), ("submission", 909)):
            with self.subTest(field=field, value=value):
                rows = samples([10] * 60)
                rows[8][field] = value
                with self.assertRaises(ValueError):
                    report._validate_frames(rows, {"test": (5, 6)}, 100_000, 700_000, -1)
        rows = samples([10] * 60)
        rows[8]["submission"] = rows[8]["gpu_frame"] = 907
        with self.assertRaisesRegex(ValueError, "stale submission"):
            report._validate_frames(rows, {"test": (5, 6)}, 100_000, 700_000, -1)
        del rows[8]["gpu_ms"]
        with self.assertRaisesRegex(ValueError, "missing GPU fields"):
            report._validate_frames(rows, {"test": (5, 6)}, 100_000, 700_000, -1)
        with self.assertRaisesRegex(ValueError, "expected 60"):
            report._validate_frames(rows[:-1], {"test": (5, 6)}, 100_000, 700_000, -1)

    def test_gpu_assignment_requires_anchor_lag_and_independent_serial(self):
        for key, wrong in (("gpu_coherent_frame_serial", 901), ("gpu_timing_frames_behind", 1),
                           ("gpu_frame_ms", 0.1), ("gpu_timing_frame_serial", 899)):
            with self.subTest(key=key):
                record = section_data("door")
                record["frames"][2][key] = wrong
                self.assertFalse(report.summarize(record, section="door")["complete"])
        record = section_data("door")
        record["submission_before"] -= 1
        self.assertFalse(report.summarize(record, section="door")["complete"])
        record = section_data("door")
        record["timing_cooldown"][1].update(gpu_frame_valid=False, gpu_frame_ms=None)
        self.assertIn("GPU time without a matching observation", report.summarize(record, section="door")["errors"])
        record["frames"][-1].update(gpu_valid=False, gpu_frame=None, gpu_ms=None)
        self.assertTrue(report.summarize(record, section="door")["complete"])  # one honest gap
        # The same apparent coverage cannot rescue an ID shifted by one on every draw.
        for row in record["frames"] + record["timing_cooldown"]:
            row["gpu_timing_frame_serial"] -= 1
            row["gpu_coherent_frame_serial"] -= 1
        self.assertIn("shifted GPU timing", report.summarize(record, section="door")["errors"][0])

    def test_loss_on_switch_and_absent_or_stalled_readbacks(self):
        record = section_data("door")
        rows = record["frames"]
        tail = record["drop_tail"]
        # Each counter alone. A binning loss on an unsampled draw shows only in overflow_drop_events.
        for key in ("overflow_drop_events", "sampled_dropped_records_total", "raster_tile_cap_drop_events"):
            for row in rows[300:] + [tail]:
                row[key] = 1
            result = report.summarize(record, section="door")
            self.assertEqual(result["overall"]["drops"][key], 1)
            self.assertIn("sampled record losses", result["errors"])
            for row in rows[300:] + [tail]:
                row[key] = 0
        self.assertTrue(report.summarize(record, section="door")["complete"])
        for row in rows:
            row["drop_signal_samples"] = 42
        self.assertFalse(report.summarize(record, section="door")["complete"])
        rows[-1]["drop_signal_samples"] = 43
        del rows[300]["raster_tile_cap_drop_events"]
        self.assertFalse(report.summarize(record, section="door")["complete"])

    def test_a_recreated_world_is_never_certified(self):
        unread = "losses of the last draws before a recreated world cannot be read"
        for lost in (0, 1):
            record = section_data("door")
            record["keep_world_node"] = False
            rows = record["frames"]
            incoming = [row for row in rows if row["level"]]
            for i, row in enumerate(incoming):
                row.update(drop_signal_samples=i // 2, overflow_drop_events=lost)
            record["drop_tail"] = {key: rows[-1][key] for key in report.DROP_COUNTERS}
            record["drop_tail"]["drop_signal_samples"] += 2
            result = report.summarize(record, section="door")
            self.assertEqual(result["overall"]["drops"]["overflow_drop_events"], lost)
            self.assertEqual(result["errors"], ["sampled record losses", unread][1 - lost:])
            self.assertFalse(result["complete"])

    def test_losses_reported_after_the_last_draw(self):
        for section in ("door", "outdoor"):
            for key in ("overflow_drop_events", "sampled_dropped_records_total", "raster_tile_cap_drop_events"):
                with self.subTest(section=section, key=key):
                    record = section_data(section)
                    record["drop_tail"][key] += 1
                    self.assertEqual(report.summarize(record, section=section)["errors"],
                                     ["record losses reported after the last draw"])

    def test_tail_needs_two_later_readbacks(self):
        record = section_data("door")
        last = record["frames"][-1]
        good = record["drop_tail"]
        samples_at_end = last["drop_signal_samples"]
        for bad in (None, {}, dict(good, drop_signal_samples=samples_at_end),
                    dict(good, drop_signal_samples=samples_at_end + 1), dict(good, overflow_drop_events=None),
                    dict(good, drop_signal_samples=samples_at_end - 1)):
            with self.subTest(tail=bad):
                record["drop_tail"] = bad
                self.assertEqual(report.summarize(record, section="door")["errors"],
                                 ["missing loss readbacks after the last draw"])
        # Even with no readback in the final 20 draws, two later ones close the window.
        for row in record["frames"][-20:]:
            row["drop_signal_samples"] = samples_at_end - 10
        record["drop_tail"] = dict(good, drop_signal_samples=samples_at_end - 8)
        self.assertTrue(report.summarize(record, section="door")["complete"])

    def test_outdoor_needs_every_object_admitted(self):
        record = section_data("outdoor")
        self.assertTrue(report.summarize(record, section="outdoor")["complete"])
        good = record["phases"]["outdoor"]
        for bad in (dict(max_admitted=0), dict(max_admitted=-1, max_refused=-1), dict(max_admitted=1),
                    dict(max_admitted=119), dict(max_admitted=121), dict(max_refused=1), dict(max_refused=None),
                    dict(copies=0, max_admitted=0), dict(copies=None)):
            with self.subTest(**bad):
                record["phases"]["outdoor"] = dict(good, **bad)
                errors = report.summarize(record, section="outdoor")["errors"]
                self.assertEqual(len(errors), 1)
                self.assertTrue(errors[0].startswith("outdoor: "))

    def test_yard_persists_through_outdoor_and_return_approach(self):
        outdoor = section_data("outdoor")
        self.assertTrue(report.summarize(outdoor, section="outdoor")["complete"])
        rows = section_data("door")["frames"] + outdoor["frames"] + section_data("return")["frames"]
        self.assertEqual(report._switch(rows, "door", 1)["mismatch_frames"], [])
        outdoor["frames"][100]["level"] = 0
        outdoor["frames"][500]["source_generation"] = -12
        rows[-360]["source_generation"] = -12
        self.assertEqual(report._switch(rows, "door", 1)["mismatch_frames"], [4420, 4820, 5160])
        self.assertFalse(report.summarize(outdoor, section="outdoor")["complete"])

    def test_switch_drops_sources_even_with_enough_timestamps(self):
        record = section_data("door")
        rows = record["frames"]
        self.assertTrue(report.summarize(record, section="door")["complete"])
        rows[300].update(source_generation=-10)
        result = report.summarize(record, section="door")
        self.assertFalse(result["complete"])
        self.assertEqual(result["switches"]["door"]["mismatch_frames"], [4140])
        rows[300].update(source_generation=-11, drawn_splats=0, dropped_sources=1, gpu_valid=False, gpu_frame=None, gpu_ms=None)
        rows[302].update(gpu_frame_valid=False, gpu_frame_ms=None)
        result = report.summarize(record, section="door")
        self.assertFalse(result["complete"])
        self.assertGreater(result["overall"]["gpu_coverage"], 0.99)
        self.assertEqual(result["overall"]["contribution"]["without_world_records"], [4140])
        rows[300].update(drawn_splats=14160, dropped_sources=None)
        self.assertIn("missing world draw or source counters", report.summarize(record, section="door")["errors"])

    def test_exact_stall_frame_and_boundary(self):
        rows = samples([79.999, 80] + [10] * 58)
        schedule = {"test": (5, 6)}
        end = rows[-1]["boundary_usec"]
        report._validate_frames(rows, schedule, 100_000, end, 301)
        for wrong in (299, 300, 302, 360):
            with self.assertRaisesRegex(ValueError, "stall"):
                report._validate_frames(rows, schedule, 100_000, end, wrong)
        with self.assertRaisesRegex(ValueError, "end_usec"):
            report._validate_frames(rows, schedule, 100_000, end + 1, 301)


if __name__ == "__main__":
    unittest.main()
