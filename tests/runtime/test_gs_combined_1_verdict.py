#!/usr/bin/env python3
"""Unit tests for tests/runtime/gs_combined_1_verdict.py (GS-COMBINED-1, ADR section 9).

The record built by ``passing_record()`` is a constructed fixture, not a capture of the
harness: it exists to exercise the verdict's rules (the deterministic construction is
the point, tests/AGENTS.md). Every assertion is shown to pass on it, to fail on a bad
value, and to fail when its signal is missing; the fail-closed rule, the coverage floor,
the four classification states and the six forcing controls are each pinned.

Run directly or via ``python tests/ci/run_module_tests.py --guard-only``.
"""

from __future__ import annotations

import copy
import hashlib
import importlib.util
import json
import math
import re
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
MODULE_PATH = ROOT / "tests" / "runtime" / "gs_combined_1_verdict.py"
EXPECTATIONS_PATH = ROOT / "tests" / "runtime" / "gs_combined_1_expectations.json"

_spec = importlib.util.spec_from_file_location("gs_combined_1_verdict", MODULE_PATH)
V = importlib.util.module_from_spec(_spec)
assert _spec.loader is not None
_spec.loader.exec_module(V)

NO_BLOCKS = {"A": {}, "B": {}}
CLEAN_LOG = "engine started\nall good\n"


def _a5(errors=(0.1, 0.2, 0.3), drop=0) -> dict:
    """A frame's tracer account: the given errors measured, every other tracer excluded; `drop` leaves that many out."""
    population = V.A5_OBJECTS * V.A5_TRACERS_PER_OBJECT
    measured = list(range(len(errors)))
    rest = list(range(len(errors), population - drop))
    return {"errors_px": list(errors), "measured": measured,
            "excluded": {"sub_pixel": rest[::2], "crowded": rest[1::2]},
            "failures": [{"object": i // V.A5_TRACERS_PER_OBJECT, "tracer": i % V.A5_TRACERS_PER_OBJECT, "error_px": e}
                         for i, e in enumerate(errors) if e > V.A5_TOLERANCE_PX][:V.A5_FAILURE_DETAILS_MAX]}


def _keep_last_error(frame: dict) -> None:
    """The collector defect of #1694: each measurement overwrites the one before."""
    tracers = frame["a5_tracers"]
    tracers["errors_px"] = tracers["errors_px"][-1:]
    tracers["measured"] = tracers["measured"][-1:]


def _frame(i: int, variant: str) -> dict:
    t = i / 60.0
    frozen = 240 <= i < 360
    stats = {
        "frame_count": 1000 + i,
        "main_view_frame_count": 2000 + i,
        "world_drawn_splats": 50000,
        "object_drawn_splats": [500] * 32,
        "sort_input_sources": ["world", "objects"],
        "splat_composite_passes_frame": 1,
        "route_skip_reason": "none",
        "dropped_sources": 0,
        "lights_dropped": 0,
        "shadow_light_frame": 999 + i, "shadow_caster_frame": 999 + i,
        "shadow_run": "run-" + variant,
        "shadow_light_ids": {light: str(n + 1) for n, light in enumerate(V.SHADOWED_LIGHTS)},
        "shadow_roof_x": {light: n + (0.25 if i == -2 else 0) for n, light in enumerate(V.OMNI_LIGHTS)},
        "shadow_casters_rastered": {light: 100 for light in V.SHADOWED_LIGHTS},
        "shadow_no_caster_rastered": 0, "shadow_light_overflow_passes": 0, "shadow_caster_passes_refused": 0,
        "shadow_casters_rastered_total": 500, "shadow_caster_passes_cast": 28,
        # One proven-empty face per light (a cascade or cube face the casters never reach) is a legitimate outcome.
        "shadow_light_faces": {light: {"passes": passes, "cast_passes": passes, "no_caster_passes": 1,
                                       "proven_empty_passes": 1, "type": "omni_cube" if passes == 6 else "directional"}
                               for light, passes in zip(V.SHADOWED_LIGHTS, [4, 6, 6, 6, 6])},
        "ledger_bytes": 1_000_000,
        "device_allocated_bytes": 1_510_000,  # 500,000 of it is Godot's own (device_baseline)
        "ledger_budget_bytes": 2_000_000,
        "hlod_route_retiring_bytes": 0,
        "silent_truncation_frames": 0,
        "sort_dispatches_frame": 1,
        "sort_dispatch_frame": 1000 + i - 1,
        "gpu_frame_ms": 8.0 + (i % 7) * 0.1,
        "gpu_frame_valid": True,
        # Submission IDs are independent of both main-view and pass counts.
        "gs_game_1_submission_frame": 5000 + i,
        "gpu_coherent_frame_serial": 4998 + i,
        "gpu_timing_frame_serial": 4998 + i,
        "gpu_timing_frames_behind": 2,
    }
    stats.update({"hlod_reason": "active", "hlod_world_draw_records": 1, "hlod_instance_draw_records": 32})
    ramp = 1.0 + 0.25 * math.sin(2 * math.pi * (240 / 60.0 if frozen else t) / 5.0)
    lights = {"directional": {"intensity": ramp, "roi_luma": 0.1 + 0.3 * ramp}}
    for k, light in enumerate(V.OMNI_LIGHTS):
        omni = 1.0 + 0.8 * math.sin(2 * math.pi * (t if not frozen else 4.0) / 3.3 + k)
        lights[light] = {"intensity": omni, "roi_luma": 0.05 + 0.2 * omni}
    pose = "front" if i < 200 else ("inside" if i < 400 else "behind")
    probes = []
    for k in range(8):
        front = "object" if (i + k) % 2 else "world"
        obj, world = [0.1, 0.35, 1.0], [0.9, 0.1, 0.1]
        probes.append({"probe": k, "cpu_front": front, "pixel": list(obj if front == "object" else world),
                       "object_ref": obj, "world_ref": world})
    under = i % 3 == 0  # Else the cursor is on the world's fence.
    return {
        "frame": i, "engine_frame": 300 + i, "t": t, "frozen": frozen, "stats": stats,
        "frustum_objects": list(range(32)),
        "a4_probes": probes,
        "a5_tracers": _a5(),
        "pick": {"api_available": True, "target_under_cursor": under, "target_key": "42", "world_key": "7",
                 "hit_key": "42" if under else "7", "hit_distance": 11.7 if under else 14.1,
                 "partial": False, "ray_region_resident": True, "world_splats_on_cpu": True,
                 "reference_hit": {"known": True, "key": "42" if under else "7", "distance": 11.701 if under else 14.1,
                                   "fence_share": 0.0 if under else 0.99},
                 # The green ball, darker than authored, or the red fence.
                 "cursor_rgb": [0.1, 0.45, 0.15] if under else [1.0, 0.07, 0.07]},
        "character": {"pose": pose, "reference_pixels": 400, "agreeing_pixels": 396},
        "lights": lights,
        "shadow_rois": {name: {"shadow_luma": 0.1, "control_luma": 0.4} for name in V.SHADOW_SETUPS.values()},
        "frame_digest": "frozen-image" if frozen else f"img{i}",
        "input_digest": "frozen-input" if frozen else f"in{i}",
    }


def passing_record(variant: str = "B") -> dict:
    scenario = "GS-COMBINED-1 Variant " + variant
    probe = {phase: _frame(i, variant) for i, phase in enumerate(("before", "moved", "restored"), -3)}
    # Construct the S1 motion contract. Home, park all, each lamp's two
    # individual legs, home again at the start of the existing roof probe.
    probe["object_ids"] = [str(41 + i) for i in range(32)]
    home = ((-31, -0.4219641, -13.9193954), (3, -0.300888, -21.8322937),
            (-18.5, -0.4631592, -20.979985), (16, -0.8064, -18.3072872))
    probe["splats"] = [_frame(i, variant) for i in range(-13, -3)]
    for step, sample in enumerate(probe["splats"] + [probe["before"]]):
        sample["fixed_digest"] = hashlib.sha256(scenario.encode()).hexdigest()
        sample["balls"] = {}
        for k, light in enumerate(V.OMNI_LIGHTS):
            position = [0, 0, 1]
            if step in (0, 10):
                position = list(home[k])
            elif step in (2, 4, 6, 8) and k == step // 2 - 1:
                position[0] = 0.5
            sample["balls"][light] = {"id": str(50 + k), "offset": position, "range": 3, "active": True}
    return {
        "scenario": scenario,
        "schema": V.SCHEMA, "variant": variant, "frames_requested": 600,
        "segments": {"frozen": [240, 360]}, "taa_enabled": False,
        "gpu_class": "rtx3090", "build_optimized": True,
        "split_screen": None,
        "warmup": {"ready": True, "frames": 42, "msec": 500, "timeout_msec": 240000,
                   "shadow_probe": {"scenario": scenario, **probe}},
        "device_baseline": {"stable": True, "frames": 121, "msec": 90, "timeout_msec": 120000, "splat_nodes": 0,
                            "splat_renderer_alive": 0, "splat_renderer_alive_with_splats": 1, "buffer_bytes": 500_000},
        "serial_before": {"main_view_frame_count": 1999, "engine_frame": 299, "gs_game_1_submission_frame": 4999},
        "timing_cooldown": [_frame(i, variant) for i in range(600, 603)],
        "objects": {"pick_colors": {"42": [0.2, 0.9, 0.3], "43": [1.0, 0.75, 0.1], "44": [0.5, 0.2, 0.9]}},
        "world_fence_color": [0.9, 0.1, 0.1],
        "frames": [_frame(i, variant) for i in range(600)],
    }


def _split_samples(side, viewport, server_frame, t):
    """Build the synthetic cameras and probe rays by yaw/pitch rotation."""
    x = 0.3 * math.sin(math.tau * t / 10) + (-0.3 if side == 0 else 0.3)
    y = 1.8 + 0.15 * math.sin(math.tau * t / 7)
    yaw = math.atan2(x, 12)
    pitch = math.atan2(y - 1.4, math.hypot(x, 12))
    sy, cy, sp, cp = math.sin(yaw), math.cos(yaw), math.sin(pitch), math.cos(pitch)
    pose = [x, y, 2.0, cy, 0, -sy, -sy * sp, cp, -cy * sp, sy * cp, sp, cy * cp]
    probes = []
    for k in range(8):
        z = -12 + 0.4 * math.sin(math.tau * (t / 2.5 + k / 8))
        probe = {"probe": k, "card_z": z, "viewport_id": viewport, "server_frame": server_frame}
        probes.append(probe)
        if abs(z + 12) < 0.05:
            probe.update(cpu_front="excluded", excluded="coplanar")
            continue
        dx, dy, dz = -4.4 + 1.2 * k - x, 1.8 - y, z - 2
        across, back = cy * dx - sy * dz, sy * dx + cy * dz
        vertical, depth = cp * dy - sp * back, -(sp * dy + cp * back)
        scale = 360 / (math.tan(math.radians(37.5)) * depth)
        obj, world = [0.1, 0.35, 1.0], [0.9, 0.1, 0.1]
        probe.update(screen=[640 + scale * across, 360 - scale * vertical],
                     cpu_front="object" if z > -12 else "world", object_ref=obj, world_ref=world,
                     pixel=list(obj if z > -12 else world))
    return pose, probes


def _with_split(record):
    """Construct two synthetic sequences after the main run and its cooldown."""
    views = []
    for side, viewport in enumerate(("101", "102")):
        before = {"server_frame": 100, "engine_frame": 1000, "viewport_id": viewport,
                  "main_view_frame_count": 3000 + side, "frame_count": 4000 + side}
        frames = []
        for i, original in enumerate(record["frames"]):
            t = (240 if 240 <= i < 360 else i) / 60
            pose, probes = _split_samples(side, viewport, 101 + i, t)
            # Change the draw order and allow intervening shadow passes.
            order = (i + side) % 2
            serial = 4010 + i * 5 + order
            stats = dict(original["stats"], viewport_id=viewport, server_frame=101 + i,
                         main_view_frame_count=3002 + 2 * i + order, frame_count=serial, sort_dispatch_frame=serial - 1)
            stats["object_drawn_splats"] = list(original["stats"]["object_drawn_splats"])
            frames.append({"frame": i, "engine_frame": 1001 + i, "server_frame": 101 + i, "viewport_id": viewport,
                           "camera": pose, "rendered_camera": list(pose), "t": t, "stats": stats,
                           "frame_digest": hashlib.sha256(f"{side}:{t}".encode()).hexdigest(),
                           "frustum_objects": list(range(32)), "a4_probes": probes})
        views.append({"viewport_id": viewport, "world_id": "44", "serial_before": before, "frames": frames})
    record["split_screen"] = {"schema": "gs-combined-1/split/v1", "variant": record["variant"],
                              "complete": True, "problem": "", "size": [1280, 720], "frames_requested": 600,
                              "views": views}
    return record


def _panels(test, record):
    from test_gs_combined_1_panels import write_panels
    scratch = tempfile.TemporaryDirectory()
    test.addCleanup(scratch.cleanup)
    folder = Path(scratch.name) / record["variant"]
    write_panels(record, folder)
    return folder


def _states(record, blocked=None, log=CLEAN_LOG, *, panel_dir=None):
    v = V.verdict(record, blocked if blocked is not None else NO_BLOCKS, log, panel_dir=panel_dir)
    return {aid: row["state"] for aid, row in v["assertions"].items()}, v


def _all_frames(record, fn):
    for frame in record["frames"]:
        fn(frame)
    return record


class RegistryTests(unittest.TestCase):
    def test_every_assertion_is_dispatched(self):
        record = passing_record()
        results = V.evaluate_assertions(record, CLEAN_LOG)
        self.assertEqual(tuple(results), V.ASSERTION_IDS)

    def test_spec_ids_are_all_present(self):
        expected = {"A1", "A2", "A3", "A4", "A5", "A6", "C1", "C2", "C3", "L1", "L2", "L3",
                    "S1", "S2", "S3", "S4", "B1", "T1", "P1", "P2", "P3", "V1"}
        self.assertEqual(set(V.ASSERTION_IDS), expected)

    def test_thresholds_are_the_spec(self):
        self.assertEqual(V.FRAMES_REQUIRED, 600)
        self.assertEqual(V.FAMILY_MIN_FRAMES, 590)
        self.assertEqual(V.FROZEN_SEGMENT_FRAMES, 120)
        self.assertAlmostEqual(V.A4_TOLERANCE, 3 / 255)
        self.assertEqual(V.A5_TOLERANCE_PX, 0.5)
        self.assertEqual(V.L_PEARSON_MIN, 0.95)
        self.assertEqual(V.S_RATIO_MAX, 0.6)
        self.assertEqual(V.B1_LEDGER_TOLERANCE, 0.02)
        self.assertEqual(V.P_TIMING_COMPLETE_MIN, 0.99)
        # Measurability floors (PR #1315 review): not tolerances on a passing value.
        self.assertEqual(V.A4_REF_MIN_SEPARATION, 0.1)
        self.assertEqual(V.A6_MIN_OPPORTUNITIES, 1)
        # Pre-registered 2026-11-05 (ADR §9 left it unspecified); frozen.
        self.assertEqual(V.C_AGREEMENT_MIN, 0.95)
        self.assertEqual(V.GR15_TARGETS_MS["rtx3080"], {"p95": 25.0, "p99": 33.3})
        self.assertEqual(V.GR15_TARGETS_MS["rtx3090"], {"p95": 16.7, "p99": 20.0})


class PassingRecordTests(unittest.TestCase):
    def test_constructed_passing_record_meets_everything_but_v1(self):
        states, v = _states(passing_record())
        not_live = {aid: s for aid, s in states.items() if s != "live-pass"}
        # Omitting the second capture must never count as a split-screen pass.
        self.assertEqual(not_live, {"V1": "live-fail"})
        self.assertFalse(v["gate_met"])

    def test_gate_met_requires_every_row_and_no_blocks(self):
        record = _with_split(passing_record())
        folder = _panels(self, record)
        states, v = _states(record, panel_dir=folder)
        self.assertTrue(v["gate_met"], states)
        blocked = {"A": {}, "B": {"A1": {"issue": "#1", "reason": "x", "expected_failures": ["missing:x"]}}}
        _, v2 = _states(record, blocked, panel_dir=folder)
        self.assertFalse(v2["gate_met"])
        self.assertEqual(v2["stale_blocks"], ["A1"])

    def test_both_variants_have_to_be_on_the_hlod_route(self):
        for variant in V.VARIANTS:
            self.assertEqual({a: s for a, s in _states(passing_record(variant))[0].items() if s != "live-pass"}, {"V1": "live-fail"})
            for key, aid in (("hlod_reason", "A3"), ("hlod_world_draw_records", "A1"), ("hlod_instance_draw_records", "A1")):
                record = _all_frames(passing_record(variant), lambda f: f["stats"].pop(key))
                states, v = _states(record)
                self.assertEqual((states[aid], v["assertions"][aid]["codes"]), ("live-fail", [f"missing:{key}"]), (variant, key))


class SplitScreenTests(unittest.TestCase):
    def setUp(self):
        self.record = _with_split(passing_record("A"))
        self.split = self.record["split_screen"]
        self.left, self.right = self.split["views"]

    def _row(self, log=CLEAN_LOG):
        # Isolate per-frame evidence. Missing PNGs keep V1 red even on correct views.
        return V.evaluate_assertions(self.record, log)["V1"]

    def test_two_views_and_log_are_required(self):
        row = self._row()
        self.assertEqual((row["evaluated"], row["required"], row["codes"]), (600, 590, ["missing:split_panels"]))
        self.assertIn("value:log:frame_skipped", self._row("Frame skipped")["codes"])
        self.assertIn("missing:log", self._row(None)["codes"])
        self.right["frames"].pop()
        self.assertIn("record:split_views", self._row()["codes"])
        self.split["views"].pop()
        self.assertIn("record:split_views", self._row()["codes"])
        del self.record["split_screen"]
        self.assertEqual(self._row()["codes"], ["coverage:below_minimum", "missing:split_screen_job"])

    def test_each_half_is_checked_even_if_the_other_passes(self):
        self.left["frames"][11]["stats"]["object_drawn_splats"][18] = 0
        self.right["frames"][12]["stats"]["sort_input_sources"] = ["world"]
        self.left["frames"][13]["stats"]["dropped_sources"] = 1
        self.right["frames"][14]["a4_probes"][4]["pixel"] = [0, 0, 0]
        row = self._row()
        self.assertEqual(row["failing_frames"], 4)
        self.assertCountEqual(row["codes"], ["missing:split_panels", "view0:A1:value:object_drawn_splats[i]<=0",
                                             "view1:A2:value:sort_input_sources", "view0:A3:value:dropped_sources",
                                             "view1:A4:value:a4_world_front_mismatch"])

    def test_coverage_is_per_half_per_family(self):
        for frame in self.left["frames"][:10]:
            frame["frustum_objects"] = []
        for frame in self.right["frames"][10:20]:
            for probe in frame["a4_probes"][:3]:
                probe["cpu_front"] = "excluded"
        self.assertEqual(self._row()["codes"], ["missing:split_panels"])
        for probe in self.right["frames"][20]["a4_probes"][:3]:
            probe["cpu_front"] = "excluded"
        row = self._row()
        self.assertEqual(row["detail"]["coverage"][1]["A4"], 589)
        self.assertIn("coverage:below_minimum", row["codes"])
        self.assertIn("view1:A4:coverage:below_minimum", row["codes"])

    def test_probes_cannot_be_shared_across_views_or_frames(self):
        frames = self.right["frames"]
        frames[1]["a4_probes"] = self.left["frames"][1]["a4_probes"]
        frames[2]["a4_probes"] = frames[0]["a4_probes"]
        # The frozen interval has identical geometry. A stale sample still fails.
        frames[251]["a4_probes"] = frames[250]["a4_probes"]
        row = self._row()
        self.assertEqual(row["failing_frames"], 3)
        self.assertIn("view1:value:a4_probe_source", row["codes"])

    def test_geometry_is_independent_of_source_tags_and_reported_cameras(self):
        frames = self.right["frames"]
        for probe in self.left["frames"][1]["a4_probes"]:
            frames[1]["a4_probes"][probe["probe"]] = dict(probe, viewport_id=self.right["viewport_id"])
        frames[2]["a4_probes"] = [dict(p, server_frame=frames[2]["server_frame"]) for p in frames[0]["a4_probes"]]
        frames[3]["a4_probes"][1].pop("screen")
        frames[4]["a4_probes"][1]["card_z"] += 0.01
        probe = frames[5]["a4_probes"][1]
        probe.update(cpu_front="world", pixel=probe["world_ref"])
        for key in ("camera", "rendered_camera"):
            frames[6][key][3:] = [1, 0, 0, 0, 1, 0, 0, 0, 1]
        row = self._row()
        self.assertEqual(row["failing_frames"], 6)
        self.assertCountEqual(row["codes"], ["missing:split_panels", "view1:value:a4_projection", "view1:value:camera"])

    def test_split_starts_after_cooldown_on_both_clocks(self):
        for key, offset in (("engine_frame", 98), ("main_view_frame_count", 398)):
            rows = [view["serial_before"] for view in (self.left, self.right)]
            rows.extend(frame if key == "engine_frame" else frame["stats"]
                        for view in (self.left, self.right) for frame in view["frames"])
            for row in rows:
                row[key] -= offset
            self.assertIn(V.STALE_CODE, self._row()["codes"], key)
            for row in rows:
                row[key] += offset
        self.record["timing_cooldown"][-1]["engine_frame"] -= 1
        self.assertIn(V.STALE_CODE, self._row()["codes"])
        del self.record["timing_cooldown"]
        self.assertIn(V.STALE_CODE, self._row()["codes"])

    def test_wrong_viewport_or_camera_and_black_half(self):
        frames = self.right["frames"]
        frames[1]["viewport_id"] = self.left["viewport_id"]
        frames[2]["rendered_camera"] = self.left["frames"][2]["camera"]
        frames[3]["frame_digest"] = hashlib.sha256(bytes([0, 0, 0, 255]) * (1280 * 720)).hexdigest()
        frames[4]["frame_digest"] = self.left["frames"][4]["frame_digest"]
        frames[5]["frame_digest"] = frames[0]["frame_digest"]
        for probe in frames[6]["a4_probes"]:
            probe.update(pixel=[0] * 3, object_ref=[0] * 3, world_ref=[0] * 3)
        self.assertCountEqual(self._row()["codes"], ["missing:split_panels", "view1:value:viewport_id", "view1:value:camera",
                                                     "view1:value:black_image", "value:duplicated_view_image",
                                                     "view1:stale:frame_digest", "view1:value:black_probe_set"])
        self.right["viewport_id"] = self.left["viewport_id"]
        self.assertIn("value:split_view_ids", self._row()["codes"])

    def test_one_counter_cannot_stand_in_for_two_or_hide_a_stale_pair(self):
        frames = self.right["frames"]
        frames[0]["stats"] = self.left["frames"][0]["stats"]
        del frames[1]["stats"]["main_view_frame_count"]
        frames[2]["server_frame"] += 1
        frames[3]["stats"]["server_frame"] -= 1
        frames[4]["engine_frame"] -= 1
        frames[5]["stats"]["main_view_frame_count"] = self.left["frames"][5]["stats"]["main_view_frame_count"]
        for view in (self.left, self.right):
            view["frames"][6]["stats"]["main_view_frame_count"] += 1000000
        row = self._row()
        self.assertEqual((row["codes"], row["failing_frames"]), (["missing:split_panels", V.STALE_CODE], 7))
        del self.left["serial_before"]
        self.assertIn(V.STALE_CODE, self._row()["codes"])


class FailClosedTests(unittest.TestCase):
    def _assert_all_fail(self, record):
        states, _ = _states(record)
        self.assertTrue(all(s == "live-fail" for s in states.values()), states)

    def test_empty_frame_list_fails_everything(self):
        record = passing_record()
        record["frames"] = []
        self._assert_all_fail(record)

    def test_short_run_fails_everything(self):
        record = passing_record()
        record["frames"] = record["frames"][:599]
        self._assert_all_fail(record)

    def test_index_gap_fails_everything(self):
        record = passing_record()
        record["frames"][10]["frame"] = 11
        self._assert_all_fail(record)

    def test_warmup_not_ready_fails_everything(self):
        record = passing_record()
        record["warmup"]["ready"] = False
        self._assert_all_fail(record)
        states, v = _states(record)
        self.assertIn("record:warmup:not_ready", v["assertions"]["A1"]["codes"])

    def test_warmup_missing_fails_everything(self):
        record = passing_record()
        del record["warmup"]
        self._assert_all_fail(record)

    def test_late_warmup_readiness_fails_everything(self):
        # Readiness observed past the deadline is late, not ready (tests/AGENTS.md).
        record = passing_record()
        record["warmup"]["msec"] = record["warmup"]["timeout_msec"] + 1
        self._assert_all_fail(record)
        record = passing_record()
        del record["warmup"]["timeout_msec"]
        self._assert_all_fail(record)

    def test_wrong_schema_fails_everything(self):
        record = passing_record()
        record["schema"] = "other"
        self._assert_all_fail(record)

    def test_stale_serial_fails_and_does_not_count(self):
        record = passing_record()
        record["frames"][300]["stats"]["main_view_frame_count"] = record["frames"][299]["stats"]["main_view_frame_count"]
        states, v = _states(record)
        for aid in ("A1", "A4", "S3", "B1", "T1", "P3"):
            self.assertEqual(states[aid], "live-fail", aid)
            self.assertIn("stale:frame_serial", v["assertions"][aid]["codes"])

    def test_missing_frame_serial_is_stale(self):
        record = passing_record()
        del record["frames"][5]["stats"]["main_view_frame_count"]
        self.assertEqual(V.fresh_frames(record).count(False), 2)


class ShadowRedrawTests(unittest.TestCase):
    @staticmethod
    def _idle(frame, *lights):
        stats = frame["stats"]
        for light in lights:
            stats["shadow_casters_rastered_total"] -= stats["shadow_casters_rastered"].pop(light)
            stats["shadow_caster_passes_cast"] -= stats["shadow_light_faces"].pop(light)["cast_passes"]

    def _cached(self, variant="A"):
        record = passing_record(variant)
        for k, sample in enumerate(record["warmup"]["shadow_probe"]["splats"][2:]):
            self._idle(sample, *(light for light in V.OMNI_LIGHTS if light != V.OMNI_LIGHTS[k // 2]))
        for frame in record["frames"]:
            self._idle(frame, *(light for light in V.OMNI_LIGHTS if light != "omni_1" or frame["frame"] not in (32, 360)))
        return record

    def test_splat_only_motion_cannot_reuse_the_roof_control_or_a_cached_draw(self):
        for variant in V.VARIANTS:
            record = self._cached(variant)
            baseline = V.evaluate_assertions(record, CLEAN_LOG)
            self.assertEqual(baseline.pop("S1")["codes"], [])
            # #2009: erase every in-range redraw, including its independent
            # totals. The entry, exit, roofs and gameplay stay untouched.
            for sample in record["warmup"]["shadow_probe"]["splats"][2:]:
                self._idle(sample, *[light for light in V.OMNI_LIGHTS if light in sample["stats"]["shadow_light_faces"]])
            actual = V.evaluate_assertions(record, CLEAN_LOG)
            row = actual.pop("S1")
            self.assertEqual(actual, baseline)
            self.assertEqual(row["failing_frames"], 0)
            self.assertEqual(set(row["codes"]), {"missing:shadow_splat_redraw:" + light for light in V.OMNI_LIGHTS} |
                             {"missing:shadow_casters_rastered[light]", "missing:shadow_light_faces[light]"})
            self.assertEqual(_states(record)[0]["S1"], "live-fail")
            # Also remove all associated entries at setup and teardown. No
            # inconsistency in the totals may be needed to detect the loss.
            probe = record["warmup"]["shadow_probe"]
            for sample in (probe["splats"][1], probe["before"]):
                self._idle(sample, *V.OMNI_LIGHTS)
            self.assertEqual(V._eval_s1(record, [], [])[0], row["codes"])

    def test_each_splat_leg_needs_its_own_lamp_even_when_all_others_draw(self):
        baseline = passing_record()["warmup"]
        for k, light in enumerate(V.OMNI_LIGHTS):
            for step in (2 + 2 * k, 3 + 2 * k):
                with self.subTest(light=light, step=step):
                    record = {"warmup": copy.deepcopy(baseline), "scenario": baseline["shadow_probe"]["scenario"]}
                    self._idle(record["warmup"]["shadow_probe"]["splats"][step], light)
                    codes, _, detail = V._eval_s1(record, [], [])
                    self.assertIn("missing:shadow_splat_redraw:" + light, detail["probe_codes"])
                    self.assertEqual(codes, detail["probe_codes"])

    def test_splat_probe_rejects_consistently_wrong_anchors(self):
        baseline = self._cached()["warmup"]
        for defect, code in (("bad hex", "missing:shadow_splat_anchor"), ("zero", "missing:shadow_splat_anchor"),
                             ("missing order", "missing:shadow_splat_identity"),
                             ("swap", "missing:shadow_splat_caster:omni_0"),
                             ("home", "value:shadow_splat_motion:omni_0")):
            with self.subTest(defect=defect):
                record = {"warmup": copy.deepcopy(baseline), "scenario": baseline["shadow_probe"]["scenario"]}
                probe = record["warmup"]["shadow_probe"]
                if defect == "missing order":
                    probe.pop("object_ids")
                for sample in probe["splats"] + [probe["before"]]:
                    a, b = sample["balls"]["omni_0"], sample["balls"]["omni_1"]
                    if defect in ("bad hex", "zero"):
                        sample["fixed_digest"] = ("z" if defect == "bad hex" else "0") * 64
                    elif defect == "swap":
                        a["id"], b["id"] = b["id"], a["id"]
                    elif defect == "home" and math.hypot(*a["offset"]) > a["range"]:
                        # The same wrong position at both ends is still outside the lamp.
                        a["offset"][0] += 1
                self.assertIn(code, V._eval_s1(record, [], [])[0])

    def test_splat_probe_needs_measured_isolated_motion_and_current_cube_faces(self):
        baseline = self._cached()["warmup"]
        for mutate, code in (
                (lambda p: p.pop("splats"), "missing:shadow_splat_probe"),
                (lambda p: p["splats"].pop(), "missing:shadow_splat_probe"),
                (lambda p: p["splats"][2].update(fixed_digest="camera changed"), "value:shadow_splat_scene_changed"),
                (lambda p: p["splats"][2]["stats"]["shadow_roof_x"].update(omni_0=1), "value:shadow_splat_scene_changed"),
                (lambda p: p["splats"][2]["balls"]["omni_0"].update(offset=[0, 0, 1]), "value:shadow_splat_motion:omni_0"),
                (lambda p: p["splats"][2]["balls"]["omni_1"].update(offset=[1, 0, 1]), "value:shadow_splat_motion:omni_1"),
                (lambda p: p["splats"][3]["balls"]["omni_0"].update(offset=[0.5, 0, 1]), "value:shadow_splat_motion:omni_0"),
                (lambda p: p["before"]["balls"]["omni_0"].update(offset=[0, 0, 1]), "value:shadow_splat_motion:omni_0"),
                (lambda p: p["splats"][2]["balls"]["omni_0"].update(active=False), "missing:shadow_splat_caster:omni_0"),
                (lambda p: p["splats"][2]["balls"]["omni_0"].update(range=0.5), "missing:shadow_splat_caster:omni_0"),
                (lambda p: p["splats"][2]["balls"]["omni_0"].update(id="51"), "missing:shadow_splat_caster:omni_0"),
                (lambda p: p["splats"][2].update(engine_frame=288), "stale:shadow_splat_probe"),
                (lambda p: p["splats"][2]["stats"].update(main_view_frame_count=1988), "stale:shadow_splat_probe"),
                (lambda p: p["splats"][2]["stats"].update(shadow_light_frame=987), "stale:shadow_light_frame"),
                (lambda p: p["splats"][2]["stats"].update(shadow_run="other"), "missing:shadow_light_identity"),
                (lambda p: p["splats"][2]["stats"]["shadow_light_faces"]["omni_0"].update(proven_empty_passes=0),
                 "value:shadow_face_dropped")):
            with self.subTest(code=code):
                record = {"warmup": copy.deepcopy(baseline), "scenario": baseline["shadow_probe"]["scenario"]}
                mutate(record["warmup"]["shadow_probe"])
                self.assertIn(code, V._eval_s1(record, [], [])[0])

    def test_idle_omnis_and_two_redraws_preserve_other_assertions(self):
        for variant in V.VARIANTS:
            baseline = V.evaluate_assertions(passing_record(variant), CLEAN_LOG)
            actual = V.evaluate_assertions(self._cached(variant), CLEAN_LOG)
            row = actual.pop("S1")
            baseline.pop("S1")
            self.assertEqual(actual, baseline)
            self.assertEqual((row["evaluated"], row["codes"]), (600, []))
            self.assertEqual(row["detail"]["last_omni_shadow_frame"],
                             {"omni_0": 998, "omni_1": 1359, "omni_2": 998, "omni_3": 998})

    def test_motion_requires_fresh_draws_on_both_legs_and_each_lamp(self):
        for phase in ("moved", "restored"):
            for mutate in (lambda f: self._idle(f, "omni_2"),
                           lambda f: f["stats"]["shadow_roof_x"].update(omni_2=2.125),
                           lambda f: f["stats"].update(shadow_light_frame=995),
                           lambda f: f.update(engine_frame=297),
                           lambda f: f["stats"]["shadow_light_faces"]["omni_2"].update(cast_passes=5)):
                with self.subTest(phase=phase, mutate=mutate):
                    record = passing_record()
                    mutate(record["warmup"]["shadow_probe"][phase])
                    row = V.evaluate_assertions(record, CLEAN_LOG)["S1"]
                    self.assertTrue(row["codes"] and row["detail"]["probe_codes"], row)

    def test_a_redraw_cannot_hide_behind_the_cache(self):
        for mutate in (lambda s: s["shadow_casters_rastered"].pop("omni_1"),
                       lambda s: s["shadow_light_faces"].pop("omni_1"),
                       lambda s: (s["shadow_casters_rastered"].pop("omni_1"), s["shadow_light_faces"].pop("omni_1")),
                       lambda s: s["shadow_casters_rastered"].update(omni_1=0),
                       lambda s: s["shadow_light_faces"]["omni_1"].update(passes=5, cast_passes=5),
                       lambda s: s["shadow_light_faces"]["omni_1"].update(proven_empty_passes=0),
                       lambda s: s.update(shadow_light_overflow_passes=1),
                       lambda s: s.update(shadow_caster_passes_refused=1),
                       lambda s: s.update(shadow_light_frame=1030),
                       lambda s: s.pop("shadow_casters_rastered_total")):
            with self.subTest(mutate=mutate):
                record = self._cached()
                mutate(record["frames"][32]["stats"])
                row = V.evaluate_assertions(record, CLEAN_LOG)["S1"]
                self.assertTrue(row["codes"], row)
                self.assertGreater(row["failing_frames"], 1)  # No fallback to the last good drawing.

    def test_bad_redraw_is_replaced_only_by_that_lamps_next_draw(self):
        record = self._cached()
        record["frames"][32]["stats"]["shadow_light_faces"]["omni_1"].update(proven_empty_passes=0)
        row = V.evaluate_assertions(record, CLEAN_LOG)["S1"]
        self.assertIn("value:shadow_face_dropped", row["codes"])
        self.assertEqual(row["failing_frames"], 360 - 32)
        self.assertEqual(row["detail"]["last_omni_shadow_frame"]["omni_1"], 1359)

    def test_no_reuse_across_runs_scenarios_or_lamps(self):
        self.assertEqual(_states(self._cached())[0]["S1"], "live-pass")
        for mutate in (lambda r: r["warmup"].pop("shadow_probe"),
                       lambda r: r["warmup"].update(shadow_probe=passing_record("B")["warmup"]["shadow_probe"]),
                       lambda r: r["warmup"]["shadow_probe"].update(scenario="other"),
                       lambda r: r["frames"][0]["stats"].update(shadow_run="other"),
                       lambda r: r["frames"][5]["stats"]["shadow_light_ids"].update(omni_0="3", omni_1="2"),
                       lambda r: r["frames"][5]["stats"]["shadow_roof_x"].update(omni_1=0.25),
                       lambda r: self._idle(r["frames"][5], "directional")):
            with self.subTest(mutate=mutate):
                record = self._cached()
                mutate(record)
                states, _ = _states(record)
                self.assertEqual(states["S1"], "live-fail")
                self.assertEqual(states["S2"], "live-pass")

    def test_harness_records_real_roof_motion_and_current_stats(self):
        harness = (ROOT / "tests/runtime/gs_combined_1_harness.gd").read_text(encoding="utf-8")
        run = harness.split("func _run()", 1)[1]
        self.assertIn("_omni_roofs[k].global_position.x", harness)
        self.assertIn("_omni_roofs[k].position = rest[k] + Vector3.RIGHT", run)
        self.assertIn('_omni_roofs[k].position = rest[k]\n', run)
        self.assertIn('warm["shadow_probe"] = probe', run)
        self.assertIn('probe["splats"].append(_shadow_ball_snapshot(st))', run)
        self.assertIn('_set_shadow_balls(stable - WARMUP_STABLE_FRAMES)', run)
        self.assertIn('ball.global_position - lamp.global_position', harness)
        self.assertIn('ball.get_cast_shadow() and ball.is_visible_in_tree()', harness)
        self.assertIn('_objects[index].transform = Content.object_transform(index, 0.0)', harness)
        digest = harness.split("func _input_digest(", 1)[1].split("func ", 1)[0]
        self.assertIn("n.is_visible_in_tree(), n.get_cast_shadow()", digest)
        self.assertIn("n.get_splat_asset()", digest)
        self.assertIn("asset.get_instance_id()", digest)
        self.assertIn("object_ids.append(str(obj.get_instance_id()))", run)
        warmup = run.split("while stable < roof_start + 2:", 1)[1].split('warm["shadow_probe"]', 1)[0]
        self.assertLess(warmup.index("await RenderingServer.frame_pre_draw"), warmup.index("await GsRuntimeReport.frame_drawn()"))
        self.assertLess(warmup.index("await GsRuntimeReport.frame_drawn()"), warmup.index("RenderingServer.force_sync()"))
        self.assertLess(warmup.index("RenderingServer.force_sync()"), warmup.index("r.get_render_stats()"))
        self.assertIn('copied.merge(_shadow_snapshot(stats))', run)


class FrameIdentityTests(unittest.TestCase):
    """#1519: freshness keys on the main-view serial, never on the renderer pass serial."""

    @staticmethod
    def _shadow_passes(record, per_frame=5):
        # What base variant A recorded (GC1 run 45959114758 and the local base run): four
        # canonical cascade passes plus the main view advance `frame_count` by 5 per frame.
        for frame in record["frames"]:
            i = frame["frame"]
            previous = 999 if i == 0 else record["frames"][i - 1]["stats"]["frame_count"]
            frame["stats"].update(shadow_light_frame=previous, shadow_caster_frame=previous)
            frame["stats"]["frame_count"] = 1000 + per_frame * i
            frame["stats"]["sort_dispatch_frame"] = 1000 + per_frame * i - 1
        return record

    def test_shadow_passes_do_not_make_frames_stale(self):
        record = self._shadow_passes(passing_record("A"))
        self.assertEqual(V.fresh_frames(record).count(True), 600)
        states, v = _states(record)
        self.assertEqual({a: s for a, s in states.items() if s != "live-pass"}, {"V1": "live-fail"})
        self.assertEqual(v["freshness"]["fresh_frames"], 600)

    def test_base_variant_a_pattern_judges_nothing_and_fails(self):
        # The base renderer published no main-view serial: the record holds only the pass serial.
        record = self._shadow_passes(passing_record("A"))
        _all_frames(record, lambda f: f["stats"].pop("main_view_frame_count"))
        states, v = _states(record)
        self.assertEqual(v["freshness"]["fresh_frames"], 0)
        self.assertFalse(v["gate_met"])
        self.assertTrue(all(s == "live-fail" for s in states.values()), states)

    def test_first_frame_needs_its_predecessor(self):
        record = passing_record()
        del record["serial_before"]
        fresh = V.fresh_frames(record)
        self.assertFalse(fresh[0])
        self.assertEqual(fresh.count(False), 1)
        states, _ = _states(record)
        self.assertEqual(states["A1"], "live-fail")

    def test_engine_frame_must_advance_by_one(self):
        record = passing_record()
        for frame in record["frames"][100:]:
            frame["engine_frame"] += 1
        self.assertEqual(V.fresh_frames(record).count(False), 1)
        del record["frames"][7]["engine_frame"]
        self.assertEqual(V.fresh_frames(record).count(False), 3)

    def test_two_main_views_in_one_frame_are_stale(self):
        record = passing_record()
        for frame in record["frames"][50:]:
            frame["stats"]["main_view_frame_count"] += 1
        self.assertEqual(V.fresh_frames(record).count(False), 1)

    def test_fresh_minimum_is_every_frame(self):
        self.assertEqual(V.FRESH_FRAMES_MIN, V.FRAMES_REQUIRED)
        self.assertEqual(V.FRAME_SERIAL_KEY, "main_view_frame_count")

    def test_too_few_fresh_frames_cannot_pass_even_if_every_other_code_is_blocked(self):
        record = self._shadow_passes(passing_record("A"))
        _all_frames(record, lambda f: f["stats"].pop("main_view_frame_count"))
        _, v = _states(record)
        blocked = {"A": {}, "B": {}}
        for aid, row in v["assertions"].items():
            others = [c for c in row["codes"] if c != "stale:frame_serial"]
            if others:
                blocked["A"][aid] = {"issue": "#1", "reason": "x", "expected_failures": others}
        _, v2 = _states(record, blocked)
        self.assertFalse(v2["gate_met"])
        for aid in V.ASSERTION_IDS:
            if aid != "V1":
                self.assertEqual(v2["assertions"][aid]["state"], "live-fail", aid)

    def test_expectations_cannot_block_a_stale_serial(self):
        good = json.loads(EXPECTATIONS_PATH.read_text(encoding="utf-8"))
        for pattern in ("stale:frame_serial", "stale:*", "stale:frame*"):
            data = copy.deepcopy(good)
            data["blocked"]["A"]["A1"] = {"issue": "#1", "reason": "x", "expected_failures": [pattern]}
            with self.subTest(pattern=pattern):
                with self.assertRaises(V.RecordError):
                    V.load_expectations(data)

    def test_nan_fails(self):
        record = passing_record()
        record["frames"][50]["stats"]["world_drawn_splats"] = float("nan")
        states, v = _states(record)
        self.assertEqual(states["A1"], "live-fail")
        self.assertIn("nan_or_type:world_drawn_splats", v["assertions"]["A1"]["codes"])

    def test_bool_is_not_a_number(self):
        record = passing_record()
        record["frames"][50]["stats"]["dropped_sources"] = False
        states, _ = _states(record)
        self.assertEqual(states["A3"], "live-fail")


class PerAssertionTests(unittest.TestCase):
    """Each assertion: a bad value fails it, a missing signal fails it."""

    CASES = {
        "A1": [("value", lambda f: f["stats"].__setitem__("world_drawn_splats", 0)),
               ("value", lambda f: f["stats"]["object_drawn_splats"].__setitem__(3, 0)),
               ("missing", lambda f: f["stats"].pop("world_drawn_splats")),
               ("missing", lambda f: f["stats"].pop("object_drawn_splats")),
               ("missing", lambda f: f.pop("frustum_objects"))],
        "A2": [("value", lambda f: f["stats"].__setitem__("sort_dispatches_frame", 2)),
               ("value", lambda f: f["stats"].__setitem__("sort_input_sources", ["world"])),
               ("value", lambda f: f["stats"].__setitem__("splat_composite_passes_frame", 2)),
               ("stale", lambda f: f["stats"].__setitem__("sort_dispatch_frame", 0)),
               ("missing", lambda f: f["stats"].pop("sort_input_sources"))],
        "A3": [("value", lambda f: f["stats"].__setitem__("route_skip_reason", "frame_skipped")),
               ("value", lambda f: f["stats"].__setitem__("hlod_reason", "not_exclusive")),
               ("value", lambda f: f["stats"].__setitem__("dropped_sources", 1)),
               ("value", lambda f: f["stats"].__setitem__("x", "identity_shim")),
               ("missing", lambda f: f["stats"].pop("dropped_sources")),
               ("missing", lambda f: f["stats"].pop("hlod_reason"))],
        "A4": [("value", lambda f: f["a4_probes"][0].__setitem__("pixel", [0.0, 0.0, 0.0])),
               ("value", lambda f: f["a4_probes"][1].__setitem__(
                   "pixel", [v + 4 / 255 for v in f["a4_probes"][1]["pixel"]])),
               ("missing", lambda f: f.pop("a4_probes")),
               ("missing", lambda f: f["a4_probes"].pop()),
               ("missing", lambda f: f["a4_probes"][2].pop("pixel"))],
        "A5": [("value", lambda f: f.__setitem__("a5_tracers", _a5([0.1, 0.51]))),
               # #1694: the population must add up, tracer by tracer.
               ("missing", _keep_last_error),
               ("missing", lambda f: f.__setitem__("a5_tracers", _a5(drop=1))),
               ("missing", lambda f: f["a5_tracers"]["errors_px"].pop()),
               ("missing", lambda f: f["a5_tracers"].pop("measured")),
               ("missing", lambda f: f["a5_tracers"].pop("excluded")),
               ("missing", lambda f: f["a5_tracers"].pop("failures")),
               ("value", lambda f: f["a5_tracers"]["excluded"]["crowded"].append(0)),
               ("value", lambda f: f["a5_tracers"]["excluded"].__setitem__(
                   "inconvenient", f["a5_tracers"]["excluded"].pop("crowded"))),
               ("value", lambda f: f["a5_tracers"].__setitem__("failures", [{"object": 0, "tracer": 1, "error_px": 0.9}])),
               ("value", lambda f: f.__setitem__("a5_tracers", {**_a5([0.1, 0.51]), "failures": []})),
               ("nan", lambda f: f["a5_tracers"]["measured"].__setitem__(0, 512)),
               ("nan", lambda f: f["a5_tracers"]["errors_px"].__setitem__(0, -0.1)),
               ("nan", lambda f: f["a5_tracers"]["excluded"].__setitem__("crowded", 254)),
               ("missing", lambda f: f.pop("a5_tracers")),
               ("missing", lambda f: f["a5_tracers"].__setitem__("errors_px", [float("nan")]))],
        "A6": [("value", lambda f: f["pick"].update({"target_under_cursor": True, "hit_key": None})),
               ("value", lambda f: f["pick"].update({"target_under_cursor": False, "hit_key": "42"})),
               ("value", lambda f: f["pick"].update({"partial": True})),
               ("value", lambda f: f["pick"].update({"target_under_cursor": True, "hit_key": "42",
                                                     "cursor_rgb": [0.5, 0.38, 0.05]})),
               ("missing", lambda f: f["pick"].update({"target_under_cursor": True, "hit_key": "42"})
                or f["pick"].pop("cursor_rgb")),
               ("missing", lambda f: f["pick"].__setitem__("api_available", False)),
               ("missing", lambda f: f.pop("pick")),
               # The splat world is part of the answer (frame 100 is on the fence).
               ("value", lambda f: f["pick"].update({"hit_key": None})),
               ("value", lambda f: f["pick"].update({"hit_key": "43"})),
               ("value", lambda f: f["pick"].update({"hit_distance": 14.12})),
               ("value", lambda f: f["pick"].update({"world_splats_on_cpu": False})),
               ("value", lambda f: f["pick"].update({"partial": True, "ray_region_resident": False,
                                                     "world_splats_on_cpu": False})),
               ("value", lambda f: f["pick"].update({"cursor_rgb": [0.1, 0.45, 0.15]})),
               ("missing", lambda f: f["pick"].pop("hit_distance")),
               ("missing", lambda f: f["pick"].pop("reference_hit")),
               ("missing", lambda f: f["pick"].update({"reference_hit": {"known": False}})),
               ("missing", lambda f: f["pick"]["reference_hit"].pop("distance"))],
        "L3": [("value", lambda f: f["stats"].__setitem__("lights_dropped", 1)),
               ("missing", lambda f: f["stats"].pop("lights_dropped"))],
        "S1": [("value", lambda f: f["stats"]["shadow_casters_rastered"].__setitem__("omni_2", 0)),
               ("value", lambda f: f["stats"].__setitem__("shadow_no_caster_rastered", 3)),
               ("missing", lambda f: f["stats"]["shadow_casters_rastered"].pop("directional")),
               ("missing", lambda f: f["stats"].pop("shadow_no_caster_rastered")),
               # PR-3: a face that rastered nothing without an empty-face proof is dropped, even if the light cast.
               ("value", lambda f: f["stats"]["shadow_light_faces"]["omni_1"].__setitem__("proven_empty_passes", 0)),
               ("value", lambda f: f["stats"]["shadow_light_faces"]["directional"].__setitem__("no_caster_passes", 2)),
               ("value", lambda f: f["stats"]["shadow_light_faces"]["omni_0"].__setitem__("proven_empty_passes", 2)),
               ("missing", lambda f: f["stats"].pop("shadow_light_faces")),
               ("missing", lambda f: f["stats"]["shadow_light_faces"].pop("omni_3")),
               ("missing", lambda f: f["stats"]["shadow_light_faces"]["directional"].pop("proven_empty_passes"))],
        "S2": [("value", lambda f: f["shadow_rois"]["mesh_floor_under_splat_object"].__setitem__("shadow_luma", 0.3)),
               ("missing", lambda f: f["shadow_rois"].pop("mesh_floor_under_splat_object"))],
        "S3": [("value", lambda f: f["shadow_rois"]["splat_ground_under_mesh"].__setitem__("control_luma", 0.0)),
               ("missing", lambda f: f["shadow_rois"]["splat_ground_under_mesh"].__setitem__("shadow_luma", None))],
        "S4": [("value", lambda f: f["shadow_rois"]["splat_object_over_splat_world"].__setitem__("shadow_luma", 0.25)),
               ("missing", lambda f: f.pop("shadow_rois"))],
        "B1": [("value", lambda f: f["stats"].__setitem__("device_allocated_bytes", 1_530_000)),
               ("value", lambda f: f["stats"].__setitem__("ledger_budget_bytes", 10)),
               ("value", lambda f: f["stats"].__setitem__("silent_truncation_frames", 1)),
               ("missing", lambda f: f["stats"].pop("ledger_bytes")),
               ("missing", lambda f: f["stats"].pop("silent_truncation_frames")),
               ("missing", lambda f: f["stats"].pop("hlod_route_retiring_bytes"))],
    }

    def test_each_case_turns_the_assertion_red(self):
        for aid, cases in self.CASES.items():
            for index, (kind, mutate) in enumerate(cases):
                with self.subTest(assertion=aid, case=index, kind=kind):
                    record = passing_record()
                    mutate(record["frames"][100])
                    states, v = _states(record)
                    self.assertEqual(states[aid], "live-fail", v["assertions"][aid])
                    codes = v["assertions"][aid]["codes"]
                    if kind == "missing":
                        self.assertTrue(any(c.startswith(("missing:", "nan_or_type:")) for c in codes), codes)

    def test_s1_tells_a_proven_empty_light_from_a_dropped_face(self):
        # PR-3. Every face of omni_2 proven empty: 0 casters fails S1 (never loosened) with its own code, and no
        # dropped-face code. The same zero without the proof is a dropped face instead.
        record = passing_record()
        for frame in record["frames"]:
            frame["stats"]["shadow_casters_rastered"]["omni_2"] = 0
            frame["stats"]["shadow_no_caster_rastered"] = 1
            frame["stats"]["shadow_light_faces"]["omni_2"] = {"passes": 6, "cast_passes": 6, "no_caster_passes": 6,
                                                              "proven_empty_passes": 6}
        states, v = _states(record)
        codes = v["assertions"]["S1"]["codes"]
        self.assertEqual(states["S1"], "live-fail")
        self.assertIn("value:shadow_light_all_faces_proven_empty", codes)
        self.assertIn("value:shadow_casters_rastered[light]<=0", codes)
        self.assertNotIn("value:shadow_face_dropped", codes)
        for frame in record["frames"]:
            frame["stats"]["shadow_light_faces"]["omni_2"]["proven_empty_passes"] = 0
        states, v = _states(record)
        codes = v["assertions"]["S1"]["codes"]
        self.assertEqual(states["S1"], "live-fail")
        self.assertIn("value:shadow_face_dropped", codes)
        self.assertNotIn("value:shadow_light_all_faces_proven_empty", codes)

    def test_s1_control_3_marks_every_face_dropped(self):
        record = passing_record()
        V._ctl_disable_caster_pass(record)
        states, v = _states(record)
        self.assertEqual(states["S1"], "live-fail")
        self.assertIn("value:shadow_face_dropped", v["assertions"]["S1"]["codes"])

    def test_character_pose_assertions_are_separate(self):
        record = passing_record()
        record["frames"][250]["character"]["agreeing_pixels"] = 100  # inside pose
        states, _ = _states(record)
        self.assertEqual((states["C1"], states["C2"], states["C3"]), ("live-pass", "live-fail", "live-pass"))
        record = passing_record()
        record["frames"][450]["character"].pop("reference_pixels")
        states, _ = _states(record)
        self.assertEqual(states["C3"], "live-fail")
        record = passing_record()
        record["frames"][10]["character"]["reference_pixels"] = 0
        self.assertEqual(_states(record)[0]["C1"], "live-fail")

    def test_character_pose_coverage(self):
        record = passing_record()
        for f in record["frames"][0:15]:
            f["character"]["pose"] = "inside"  # front now has 185 < 190 frames
        states, v = _states(record)
        self.assertEqual(states["C1"], "live-fail")
        self.assertIn("coverage:below_minimum", v["assertions"]["C1"]["codes"])

    def test_lights_correlation(self):
        record = passing_record()
        for f in record["frames"]:
            f["lights"]["omni_1"]["roi_luma"] = 0.3  # constant: r undefined
        states, _ = _states(record)
        self.assertEqual(states["L2"], "live-fail")
        record = passing_record()
        for i, f in enumerate(record["frames"]):
            f["lights"]["directional"]["roi_luma"] = (i * 7919 % 101) / 100.0  # uncorrelated
        self.assertEqual(_states(record)[0]["L1"], "live-fail")
        record = passing_record()
        record["frames"][30]["lights"]["omni_3"].pop("roi_luma")
        states, v = _states(record)
        self.assertEqual(states["L2"], "live-fail")
        self.assertIn("missing:light_roi:omni_3", v["assertions"]["L2"]["codes"])

    def test_log_lines(self):
        for line in ("Frame skipped: no route", "route not_exclusive", "identity_shim engaged"):
            with self.subTest(line=line):
                states, _ = _states(passing_record(), log=CLEAN_LOG + line)
                self.assertEqual(states["A3"], "live-fail")
        states, v = _states(passing_record(), log=None)
        self.assertEqual(states["A3"], "live-fail")
        self.assertIn("missing:log", v["assertions"]["A3"]["codes"])


class DeviceBaselineTests(unittest.TestCase):
    """B1 (owner decision 2026-12-14): the ledger against the device bytes less Godot's own, measured without splats."""

    def _b1(self, baseline=None, device=None, ledger=None, drop=(), retiring=None):
        record = passing_record()
        record["device_baseline"].update(baseline or {})
        for key in drop:
            record["device_baseline"].pop(key)
        for frame in record["frames"]:
            if device is not None:
                frame["stats"]["device_allocated_bytes"] = device
            if retiring is not None:
                frame["stats"]["hlod_route_retiring_bytes"] = retiring
            if ledger is not None:
                frame["stats"]["ledger_bytes"] = ledger
                frame["stats"]["ledger_budget_bytes"] = 2 * ledger
        states, v = _states(record)
        return states["B1"], v["assertions"]["B1"]

    def test_a_correct_baseline_passes_and_its_numbers_are_reported(self):
        state, row = self._b1()
        self.assertEqual((state, row["codes"]), ("live-pass", []))
        self.assertEqual({k: row["detail"][k] for k in ("device_bytes", "baseline_bytes", "ledger_bytes", "unexplained_bytes")},
                         {"device_bytes": 1_510_000, "baseline_bytes": 500_000, "ledger_bytes": 1_000_000, "unexplained_bytes": 10_000})

    def test_the_readable_report_names_the_four_numbers(self):
        record = passing_record()
        self.assertIn("Variant B: B1 device 1510000 B - Godot baseline 500000 B - ledger 1000000 B = unexplained 10000 B",
                      V.markdown_table([_states(record)[1]]))
        record["device_baseline"]["splat_nodes"] = 1  # Refused: shown, but nothing is subtracted.
        self.assertIn("Variant B: B1 device 1510000 B - Godot baseline 500000 B - ledger 1000000 B = unexplained missing B",
                      V.markdown_table([_states(record)[1]]))

    def test_the_tolerance_is_two_percent_of_the_splat_share(self):
        # 1.9 % and 2.1 % of the share, in both directions. 2 % of the whole device (30,429 B) would let all four pass.
        self.assertEqual(self._b1(device=1_519_368)[0], "live-pass")
        self.assertEqual(self._b1(device=1_521_451)[1]["codes"], ["value:ledger_vs_device"])
        self.assertEqual(self._b1(device=1_500_000, ledger=1_019_000)[0], "live-pass")
        self.assertEqual(self._b1(device=1_500_000, ledger=1_021_000)[1]["codes"], ["value:ledger_vs_device"])

    def test_every_unusable_baseline_fails_with_its_own_code(self):
        cases = [
            ({"buffer_bytes": 0}, (), "value:device_baseline<=0"),
            ({"buffer_bytes": -5}, (), "value:device_baseline<=0"),
            ({"buffer_bytes": float("nan")}, (), "missing:device_baseline_bytes"),
            ({}, ("buffer_bytes",), "missing:device_baseline_bytes"),
            ({"buffer_bytes": 1_510_000}, (), "value:device_baseline>=device"),
            ({"buffer_bytes": 2_000_000}, (), "value:device_baseline>=device"),
            ({"stable": False}, (), "invalid:device_baseline_not_settled"),
            ({"msec": 120_001}, (), "invalid:device_baseline_not_settled"),
            ({"splat_nodes": 1}, (), "invalid:device_baseline_with_live_route"),
            ({"splat_renderer_alive": 1}, (), "invalid:device_baseline_with_live_route"),
            ({}, ("splat_renderer_alive",), "missing:device_baseline_route_check"),
            ({}, ("splat_nodes",), "missing:device_baseline_route_check"),
            # The renderer monitor never read 1: its 0 during the baseline proves nothing.
            ({"splat_renderer_alive_with_splats": 0}, (), "missing:device_baseline_route_check"),
            ({"splat_renderer_alive_with_splats": None}, (), "missing:device_baseline_route_check"),
        ]
        for baseline, drop, code in cases:
            with self.subTest(baseline=baseline, drop=drop):
                state, row = self._b1(baseline, drop=drop)
                self.assertEqual((state, row["codes"]), ("live-fail", [code]))

    def test_a_missing_baseline_fails(self):
        for value in (None, 500_000, "absent"):
            record = passing_record()
            record["device_baseline"] = value
            if value == "absent":
                del record["device_baseline"]
            states, v = _states(record)
            self.assertEqual((states["B1"], v["assertions"]["B1"]["codes"]), ("live-fail", ["missing:device_baseline"]))

    def test_the_other_b1_checks_do_not_depend_on_the_baseline(self):
        record = passing_record()
        del record["device_baseline"]
        for frame in record["frames"]:
            frame["stats"]["silent_truncation_frames"] = 1
            frame["stats"]["ledger_budget_bytes"] = 10
        self.assertEqual(_states(record)[1]["assertions"]["B1"]["codes"],
                         ["missing:device_baseline", "value:ledger_over_budget", "value:silent_truncation_frames"])

    def test_a_route_category_left_out_of_the_ledger_fails(self):
        # Variant B as measured on 2026-12-14, with the 12,000,000 B of #1697 counted: complete, then without the
        # compositor scratch (7,864,320 B).
        numbers = {"baseline": {"buffer_bytes": 18_468_000}, "device": 230_717_424}
        self.assertEqual(self._b1(ledger=212_246_640, **numbers)[0], "live-pass")
        self.assertEqual(self._b1(ledger=212_246_640 - 7_864_320, **numbers)[1]["codes"], ["value:ledger_vs_device"])

    def test_an_inflated_baseline_turns_a_complete_ledger_red(self):
        numbers = {"device": 230_717_424, "ledger": 212_246_640}
        self.assertEqual(self._b1({"buffer_bytes": 18_468_000 + 7_864_320}, **numbers)[1]["codes"], ["value:ledger_vs_device"])

    def test_known_limit_an_unowned_buffer_in_the_baseline_can_hide_an_equal_gap(self):
        # Not a wish: the limit of the method. Bytes that no splat node and no renderer owns cannot be told from Godot's,
        # so an inflation as large as the unexplained bytes (#1697: 12,000,000 B) would hide them.
        state, _row = self._b1({"buffer_bytes": 18_468_000 + 12_000_000}, device=230_717_424, ledger=200_246_640)
        self.assertEqual(state, "live-pass")

    # #1709: retiring bytes are freed and not yet destroyed; the device may hold none to all of them.
    def test_retiring_bytes_the_device_still_holds_are_explained(self):
        # GS-COMBINED-1 B, master 85c49517de2, frame 0: two overlap growths in one frame retired 191,793,688 B.
        numbers = {"baseline": {"buffer_bytes": 18_468_000}, "device": 410_538_724, "ledger": 200_274_508}
        self.assertEqual(self._b1(**numbers)[1]["codes"], ["value:ledger_vs_device"])
        self.assertEqual(self._b1(retiring=191_793_688, **numbers)[1]["codes"], [])

    def test_retiring_bytes_the_device_already_destroyed_are_explained(self):
        # Frame 2 of the same run: the device has destroyed them, the route still counts them for one frame.
        numbers = {"baseline": {"buffer_bytes": 18_468_000}, "device": 218_745_036, "ledger": 200_274_508}
        self.assertEqual(self._b1(retiring=191_793_688, **numbers)[1]["codes"], [])

    def test_bytes_beyond_the_retiring_ones_stay_unexplained(self):
        # The counter-test: one byte past the band at either end is red, with the tolerance unchanged.
        numbers = {"baseline": {"buffer_bytes": 18_468_000}, "ledger": 200_274_508, "retiring": 191_793_688}
        # The tolerance is 2 % of the measured share: the band ends where share (1 - t) = ledger + retiring and share (1 + t) = ledger.
        high = 18_468_000 + int((200_274_508 + 191_793_688) / (1 - V.B1_LEDGER_TOLERANCE))
        low = 18_468_000 + int(200_274_508 / (1 + V.B1_LEDGER_TOLERANCE))
        self.assertEqual(self._b1(device=high - 1000, **numbers)[1]["codes"], [])
        self.assertEqual(self._b1(device=high + 1000, **numbers)[1]["codes"], ["value:ledger_vs_device"])
        self.assertEqual(self._b1(device=low + 1000, **numbers)[1]["codes"], [])
        self.assertEqual(self._b1(device=low - 1000, **numbers)[1]["codes"], ["value:ledger_vs_device"])

    def test_a_missing_retiring_count_is_never_read_as_zero(self):
        record = passing_record()
        for frame in record["frames"]:
            frame["stats"].pop("hlod_route_retiring_bytes")
        states, v = _states(record)
        self.assertEqual(states["B1"], "live-fail")
        self.assertIn("missing:hlod_route_retiring_bytes", v["assertions"]["B1"]["codes"])


class CoverageTests(unittest.TestCase):
    # Audit 2026-12-13 (Lane H, A4-3): an empty object mask made the per-object half of A1 vacuous, so a run without
    # any object in view passed A1 on the world alone. Without the fix the first case reads live-pass.
    def test_a1_with_every_object_mask_empty_is_never_a_pass(self):
        record = _all_frames(passing_record(), lambda f: f.__setitem__("frustum_objects", []))
        states, v = _states(record)
        self.assertEqual(states["A1"], "live-fail")
        self.assertIn("coverage:empty_object_mask", v["assertions"]["A1"]["codes"])
        self.assertIn("coverage:below_minimum", v["assertions"]["A1"]["codes"])
        self.assertEqual(v["assertions"]["A1"]["evaluated"], 0)
        self.assertEqual(v["assertions"]["A1"]["detail"]["empty_object_mask_frames"], 600)
        self.assertEqual(v["assertions"]["A1"]["detail"]["objects_in_any_mask"], 0)

    def test_a1_with_every_object_mask_empty_is_never_a_pass_on_variant_a(self):
        record = _all_frames(passing_record("A"), lambda f: f.__setitem__("frustum_objects", []))
        states, v = _states(record)
        self.assertEqual(states["A1"], "live-fail")
        self.assertIn("coverage:empty_object_mask", v["assertions"]["A1"]["codes"])

    def test_a1_empty_object_masks_count_against_the_coverage_floor(self):
        record = passing_record()
        for f in record["frames"][:10]:
            f["frustum_objects"] = []
        states, v = _states(record)
        self.assertEqual(states["A1"], "live-pass")
        self.assertEqual(v["assertions"]["A1"]["evaluated"], 590)
        record["frames"][10]["frustum_objects"] = []
        states, v = _states(record)
        self.assertEqual(states["A1"], "live-fail")
        self.assertIn("coverage:empty_object_mask", v["assertions"]["A1"]["codes"])

    def test_a1_world_failure_on_an_empty_mask_frame_still_fails(self):
        record = passing_record()
        record["frames"][3]["frustum_objects"] = []
        record["frames"][3]["stats"]["world_drawn_splats"] = 0
        states, v = _states(record)
        self.assertEqual(states["A1"], "live-fail")
        self.assertIn("value:world_drawn_splats<=0", v["assertions"]["A1"]["codes"])

    # Codex review of PR #1687: the empty-mask rule returned before variant B's world-route check, so ten frames without
    # any world draw record read live-pass with 590 evaluated frames.
    def test_a1_world_route_failure_on_empty_mask_frames_still_fails(self):
        record = passing_record("B")
        for f in record["frames"][:10]:
            f["frustum_objects"] = []
            f["stats"]["hlod_world_draw_records"] = 0
        states, v = _states(record)
        self.assertEqual(states["A1"], "live-fail")
        self.assertIn("value:hlod_world_draw_records<=0", v["assertions"]["A1"]["codes"])
        self.assertEqual(v["assertions"]["A1"]["failing_frames"], 10)

    def test_a5_with_no_measurable_tracer_fails_on_coverage(self):
        record = _all_frames(passing_record(), lambda f: f.__setitem__("a5_tracers", _a5([])))
        states, v = _states(record)
        self.assertEqual(states["A5"], "live-fail")
        self.assertEqual(v["assertions"]["A5"]["codes"], ["coverage:below_minimum"])

    def test_a5_coverage_floor_is_590(self):
        record = passing_record()
        for f in record["frames"][:10]:
            f["a5_tracers"] = _a5([])
        self.assertEqual(_states(record)[0]["A5"], "live-pass")
        record["frames"][10]["a5_tracers"] = _a5([])
        self.assertEqual(_states(record)[0]["A5"], "live-fail")

    def test_a5_last_error_only_is_red_although_every_kept_error_is_small(self):
        # #1694: the original is red for its errors. Keeping only each frame's last, small error must not turn it green.
        record = _all_frames(passing_record(), lambda f: f.__setitem__("a5_tracers", _a5([0.9, 0.1])))
        self.assertEqual(_states(record)[0]["A5"], "live-fail")
        _all_frames(record, _keep_last_error)
        self.assertTrue(all(max(f["a5_tracers"]["errors_px"]) <= V.A5_TOLERANCE_PX for f in record["frames"]))
        states, v = _states(record)
        self.assertEqual(states["A5"], "live-fail")
        self.assertIn("missing:a5_tracers_unaccounted", v["assertions"]["A5"]["codes"])

    def test_a5_population_and_exclusion_reasons_are_the_harness_ones(self):
        content = (ROOT / "tests/runtime/gs_combined_1_content.gd").read_text(encoding="utf-8")
        harness = (ROOT / "tests/runtime/gs_combined_1_harness.gd").read_text(encoding="utf-8")
        self.assertIn(f"const TRACERS := {V.A5_TRACERS_PER_OBJECT}\n", content)
        self.assertIn(f"for i in range({V.A5_OBJECTS}):\n\t\tvar n := GaussianSplatNode3D.new()", harness)
        producer = harness.split("func _measure_a5(", 1)[1].split("\nfunc ", 1)[0]
        emitted = re.findall(r'\bwhy = "(\w+)"', producer) + re.findall(r'excluded\.get_or_add\("(\w+)"', producer)
        self.assertEqual(sorted(emitted), sorted(V.A5_EXCLUSIONS))
        self.assertIn(f"failures.size() < {V.A5_FAILURE_DETAILS_MAX}", producer)

    def test_a4_excluded_probes(self):
        record = passing_record()
        for f in record["frames"][:10]:
            for p in f["a4_probes"][:3]:
                p["cpu_front"] = "excluded"  # 5 defined < 6: frame not counted
        self.assertEqual(_states(record)[0]["A4"], "live-pass")
        record["frames"][10]["a4_probes"][0]["cpu_front"] = "excluded"
        record["frames"][10]["a4_probes"][1]["cpu_front"] = "excluded"
        record["frames"][10]["a4_probes"][2]["cpu_front"] = "excluded"
        self.assertEqual(_states(record)[0]["A4"], "live-fail")

    def test_a4_uniform_image_is_not_a_pass(self):
        # Both layers gone (or a uniform composite): probe and both references read the
        # same colour. Agreement is meaningless there; it must fail, never live-pass.
        def black(frame):
            for p in frame["a4_probes"]:
                p["pixel"] = [0.0, 0.0, 0.0]
                p["object_ref"] = [0.0, 0.0, 0.0]
                p["world_ref"] = [0.0, 0.0, 0.0]
        record = _all_frames(passing_record(), black)
        states, v = _states(record)
        self.assertEqual(states["A4"], "live-fail")
        self.assertIn("coverage:below_minimum", v["assertions"]["A4"]["codes"])

    def test_a4_indistinct_references_do_not_count(self):
        record = passing_record()
        for f in record["frames"][:11]:
            for p in f["a4_probes"][:3]:
                p["world_ref"] = list(p["object_ref"])  # 5 distinct < 6: frame not counted
        self.assertEqual(_states(record)[0]["A4"], "live-fail")
        record = passing_record()
        for f in record["frames"][:10]:
            for p in f["a4_probes"][:3]:
                p["world_ref"] = list(p["object_ref"])
        self.assertEqual(_states(record)[0]["A4"], "live-pass")

    def test_a4_missing_reference_fails(self):
        record = passing_record()
        del record["frames"][5]["a4_probes"][1]["world_ref"]
        states, v = _states(record)
        self.assertEqual(states["A4"], "live-fail")
        self.assertIn("missing:a4_reference", v["assertions"]["A4"]["codes"])

    def test_a6_without_a_pick_opportunity_fails_on_coverage(self):
        # A picker that never hits passes every frame without the target under the cursor.
        def no_target(frame):
            frame["pick"]["target_under_cursor"] = False
            frame["pick"]["hit_key"] = None
        record = _all_frames(passing_record(), no_target)
        states, v = _states(record)
        self.assertEqual(states["A6"], "live-fail")
        self.assertIn("coverage:no_pick_opportunity", v["assertions"]["A6"]["codes"])
        self.assertEqual(v["assertions"]["A6"]["detail"]["pick_opportunities"], 0)

    def test_a6_one_opportunity_is_enough_coverage(self):
        record = passing_record()
        for i, f in enumerate(record["frames"]):
            key = "42" if i == 7 else "7"
            f["pick"].update({"target_under_cursor": i == 7, "hit_key": key, "hit_distance": 12.0,
                              "cursor_rgb": [0.1, 0.45, 0.15] if i == 7 else [1.0, 0.07, 0.07],
                              "reference_hit": {"known": True, "key": key, "distance": 12.0, "fence_share": 1.0}})
        self.assertEqual(_states(record)[0]["A6"], "live-pass")
        record["frames"][7]["pick"]["hit_key"] = None
        self.assertEqual(_states(record)[0]["A6"], "live-fail")

    def test_a6_image_refuses_a_wrong_object_the_cpu_model_agrees_on(self):
        # The answer and the CPU reference share one splat model: both name the ring (43) at the ball's distance, so the
        # CPU-only checks pass. The drawn frame shows the green ball at the cursor.
        record = passing_record()
        for f in record["frames"]:
            if f["pick"]["target_under_cursor"]:
                f["pick"].update({"target_key": "43", "hit_key": "43"})
                f["pick"]["reference_hit"]["key"] = "43"
        states, v = _states(record)
        self.assertEqual(states["A6"], "live-fail")
        self.assertEqual(v["assertions"]["A6"]["codes"], ["value:pick_hit_disagrees_with_image"])
        # The image alone decides: the same record with a yellow cursor pixel passes.
        for f in record["frames"]:
            if f["pick"]["target_under_cursor"]:
                f["pick"]["cursor_rgb"] = [0.6, 0.45, 0.06]
        self.assertEqual(_states(record)[0]["A6"], "live-pass")

    def test_a6_an_answer_without_the_world_is_no_pass_on_either_variant(self):
        for variant in V.VARIANTS:
            self._answer_without_the_world(passing_record(variant))

    def _answer_without_the_world(self, record):
        for f in record["frames"]:
            f["pick"].update({"partial": True, "ray_region_resident": False, "world_splats_on_cpu": False})
            if not f["pick"]["target_under_cursor"]:
                f["pick"].update({"hit_key": None, "hit_distance": None})
        self.assertEqual(_states(record)[1]["assertions"]["A6"]["codes"], ["value:pick_world_not_loaded"])
        # The same answers without the admission that something is missing are wrong answers as well.
        for f in record["frames"]:
            f["pick"]["partial"] = False
        self.assertIn("value:pick_wrong_first_hit", _states(record)[1]["assertions"]["A6"]["codes"])

    def test_a6_fence_colour_is_only_judged_where_the_fence_fills_the_pixel(self):
        record = passing_record()
        record["frames"][100]["pick"]["cursor_rgb"] = [0.3, 0.25, 0.05]
        self.assertEqual(_states(record)[1]["assertions"]["A6"]["codes"], ["value:pick_world_hit_disagrees_with_image"])
        record["frames"][100]["pick"]["reference_hit"]["fence_share"] = 0.6
        self.assertEqual(_states(record)[0]["A6"], "live-pass")

    def test_a6_image_check_needs_the_colours_and_a_lit_pixel(self):
        record = passing_record()
        del record["objects"]
        states, v = _states(record)
        self.assertEqual(states["A6"], "live-fail")
        self.assertIn("missing:pick_colors", v["assertions"]["A6"]["codes"])
        record = passing_record()
        record["frames"][0]["pick"]["cursor_rgb"] = [0.0, 0.0, 0.0]
        self.assertIn("value:pick_hit_disagrees_with_image", _states(record)[1]["assertions"]["A6"]["codes"])
        record = passing_record()
        record["frames"][0]["pick"]["hit_key"] = "99"
        record["frames"][0]["pick"]["target_key"] = "99"
        self.assertIn("value:pick_hit_unknown_object", _states(record)[1]["assertions"]["A6"]["codes"])

    def test_a4_excluded_frame_still_reports_a_mismatch(self):
        record = passing_record()
        f = record["frames"][20]
        for p in f["a4_probes"][:4]:
            p["cpu_front"] = "excluded"
        f["a4_probes"][5]["pixel"] = [0.0, 0.0, 0.0]
        self.assertEqual(_states(record)[0]["A4"], "live-fail")


class StabilityTests(unittest.TestCase):
    def test_one_differing_frame_fails(self):
        record = passing_record()
        record["frames"][300]["frame_digest"] = "other"
        states, v = _states(record)
        self.assertEqual(states["T1"], "live-fail")
        self.assertEqual(v["assertions"]["T1"]["detail"]["frames_differing"], 1)

    def test_changed_inputs_are_invalid_not_a_pass(self):
        record = passing_record()
        record["frames"][300]["input_digest"] = "moved"
        states, v = _states(record)
        self.assertEqual(states["T1"], "live-fail")
        self.assertIn("invalid:inputs_not_frozen", v["assertions"]["T1"]["codes"])

    def test_taa_and_segment_shape(self):
        record = passing_record()
        record["taa_enabled"] = True
        self.assertEqual(_states(record)[0]["T1"], "live-fail")
        record = passing_record()
        record["segments"]["frozen"] = [240, 300]
        self.assertEqual(_states(record)[0]["T1"], "live-fail")
        record = passing_record()
        del record["segments"]
        self.assertEqual(_states(record)[0]["T1"], "live-fail")
        record = passing_record()
        record["frames"][250]["frame_digest"] = None
        self.assertEqual(_states(record)[0]["T1"], "live-fail")
        record = passing_record()
        record["frames"][250]["frozen"] = False
        self.assertEqual(_states(record)[0]["T1"], "live-fail")


class PerformanceTests(unittest.TestCase):
    def test_over_target_is_report_only(self):
        record = _all_frames(passing_record(), lambda f: f["stats"].__setitem__("gpu_frame_ms", 40.0))
        states, v = _states(record)
        self.assertEqual(states["P1"], "live-pass")
        self.assertEqual(states["P2"], "live-pass")
        self.assertEqual(v["assertions"]["P1"]["report_codes"], ["report:p95_over_target"])

    def test_dev_build_invalidates_p1_p2(self):
        record = passing_record()
        record["build_optimized"] = False
        states, _ = _states(record)
        self.assertEqual((states["P1"], states["P2"], states["P3"]), ("live-fail", "live-fail", "live-pass"))

    def test_unknown_gpu_has_no_target(self):
        record = passing_record()
        record["gpu_class"] = "unknown"
        self.assertEqual(_states(record)[0]["P1"], "live-fail")

    def test_only_timings_of_judged_submissions_reach_percentiles(self):
        record = passing_record()
        # At lag two, the first two results predate the run and the last two arrive in cooldown.
        for i, frame in enumerate(record["frames"] + record["timing_cooldown"]):
            frame["stats"]["gpu_frame_ms"] = 1.0 + i
        states, v = _states(record)
        self.assertEqual(states["P3"], "live-pass")
        self.assertEqual(v["assertions"]["P3"]["detail"]["complete_frames"], 600)
        self.assertEqual(v["assertions"]["P1"]["detail"]["measured_ms"], 572)
        self.assertEqual(v["assertions"]["P2"]["detail"]["measured_ms"], 596)
        # A hole in the last sample cannot be backfilled by a cooldown submission.
        record["timing_cooldown"][1]["stats"].update(gpu_frame_valid=False, gpu_frame_ms=None)
        self.assertEqual(_states(record)[1]["assertions"]["P3"]["detail"]["complete_frames"], 599)

    def test_maximum_lag_needs_the_last_cooldown_result(self):
        record = passing_record()
        for frame in record["frames"] + record["timing_cooldown"]:
            stats = frame["stats"]
            stats["gpu_timing_frames_behind"] = 3
            stats["gpu_timing_frame_serial"] -= 1
            stats["gpu_coherent_frame_serial"] -= 1
        states, v = _states(record)
        self.assertEqual(states["P3"], "live-pass")
        self.assertEqual(v["assertions"]["P3"]["detail"]["complete_frames"], 600)
        record["timing_cooldown"][-1]["stats"].update(gpu_frame_valid=False, gpu_frame_ms=None)
        self.assertEqual(_states(record)[1]["assertions"]["P3"]["detail"]["complete_frames"], 599)

    def test_consistent_but_displaced_gpu_counters_need_the_warmup_anchor(self):
        record = passing_record()
        for frame in record["frames"] + record["timing_cooldown"]:
            for key in ("gs_game_1_submission_frame", "gpu_timing_frame_serial", "gpu_coherent_frame_serial"):
                frame["stats"][key] += 1
        self.assertEqual(_states(record)[0]["P3"], "live-fail")
        del record["serial_before"]["gs_game_1_submission_frame"]
        self.assertEqual(_states(record)[0]["P3"], "live-fail")

    def test_shifted_series_invalidates_all_performance_assertions(self):
        for delta in (1, 1_000_000, -1):
            with self.subTest(delta=delta):
                record = passing_record()
                for frame in record["frames"] + record["timing_cooldown"]:
                    frame["stats"]["gpu_timing_frame_serial"] += delta
                states, _ = _states(record)
                for aid in ("P1", "P2", "P3"):
                    self.assertEqual(states[aid], "live-fail")

    def test_even_one_impossible_observation_is_not_an_allowed_gap(self):
        for key, value in (("gs_game_1_submission_frame", 5001), ("gpu_timing_frames_behind", 1),
                           ("gpu_timing_frames_behind", 2.5), ("gpu_timing_frame_serial", 0),
                           ("gpu_coherent_frame_serial", 5001), ("gpu_frame_valid", 1)):
            with self.subTest(key=key):
                record = passing_record()
                record["frames"][2]["stats"][key] = value
                self.assertEqual(_states(record)[0]["P3"], "live-fail")

    def test_missing_or_unverified_cooldown_is_not_an_allowed_gap(self):
        for change in ("missing", "short", "stale", "duplicate", "submission"):
            with self.subTest(change=change):
                record = passing_record()
                tail = record["timing_cooldown"]
                if change == "missing":
                    del record["timing_cooldown"]
                elif change == "short":
                    tail.pop()
                elif change == "stale":
                    tail[0]["engine_frame"] -= 1
                elif change == "duplicate":
                    tail[1]["stats"].update(gpu_timing_frame_serial=5598, gpu_coherent_frame_serial=5598,
                                            gpu_timing_frames_behind=3)
                else:
                    del tail[0]["stats"]["gs_game_1_submission_frame"]
                self.assertEqual(_states(record)[0]["P3"], "live-fail")

    def test_one_stale_timestamp_fails_p3(self):
        record = passing_record()
        frames = record["frames"]
        frames[300]["stats"]["gpu_timing_frame_serial"] = frames[299]["stats"]["gpu_timing_frame_serial"]
        states, v = _states(record)
        self.assertEqual(states["P3"], "live-fail")
        self.assertIn("stale:gpu_timing_frame_serial", v["assertions"]["P3"]["codes"])
        self.assertEqual(states["P1"], "live-fail")  # validity binds P1/P2 too

    def test_incomplete_timing_up_to_one_percent(self):
        record = passing_record()
        for f in record["frames"][2:8]:
            f["stats"].update(gpu_frame_valid=False, gpu_frame_ms=None)
        states, v = _states(record)
        self.assertEqual(states["P3"], "live-pass")
        self.assertEqual(v["assertions"]["P3"]["detail"]["complete_frames"], 594)
        record["frames"][8]["stats"]["gpu_frame_valid"] = False
        states, v = _states(record)
        self.assertEqual(states["P3"], "live-fail")
        self.assertIn("value:timing_complete<99%", v["assertions"]["P3"]["codes"])

    def test_lag_beyond_bound_is_incomplete(self):
        record = _all_frames(passing_record(), lambda f: f["stats"].__setitem__("gpu_timing_frames_behind", 4))
        self.assertEqual(_states(record)[0]["P3"], "live-fail")

    def test_missing_timing_key_fails(self):
        record = passing_record()
        del record["frames"][3]["stats"]["gpu_timing_frame_serial"]
        states, v = _states(record)
        self.assertEqual(states["P3"], "live-fail")
        self.assertIn("missing:gpu_timing_keys", v["assertions"]["P3"]["codes"])


class ClassificationTests(unittest.TestCase):
    def _record_without_object_drawn(self):
        return _all_frames(passing_record(), lambda f: f["stats"].pop("object_drawn_splats"))

    def test_blocked_when_every_code_is_expected(self):
        blocked = {"A": {}, "B": {"A1": {"issue": "#788", "reason": "no per-object counter",
                                         "expected_failures": ["missing:object_drawn_splats"]}}}
        states, v = _states(self._record_without_object_drawn(), blocked)
        self.assertEqual(states["A1"], "blocked")
        self.assertEqual(v["assertions"]["A1"]["issue"], "#788")
        self.assertEqual(v["blocked"], ["A1"])
        self.assertFalse(v["gate_met"])

    def test_unexplained_code_under_a_block_is_a_regression(self):
        record = self._record_without_object_drawn()
        record["frames"][7]["stats"]["world_drawn_splats"] = 0
        blocked = {"A": {}, "B": {"A1": {"issue": "#788", "reason": "x",
                                         "expected_failures": ["missing:object_drawn_splats"]}}}
        states, v = _states(record, blocked)
        self.assertEqual(states["A1"], "live-fail")
        self.assertEqual(v["assertions"]["A1"]["unexplained_codes"], ["value:world_drawn_splats<=0"])
        self.assertIn("A1", v["regressions"])

    def test_prefix_patterns(self):
        self.assertTrue(V._code_matches("missing:light_roi:omni_2", ["missing:light_roi:*"]))
        self.assertFalse(V._code_matches("missing:other", ["missing:light_roi:*"]))

    def test_stale_block(self):
        blocked = {"A": {}, "B": {"S3": {"issue": "#1095", "reason": "x", "expected_failures": ["value:shadow_ratio>0.6"]}}}
        states, v = _states(passing_record(), blocked)
        self.assertEqual(states["S3"], "stale-block")
        self.assertEqual(v["stale_blocks"], ["S3"])

    def test_blocks_are_per_variant(self):
        blocked = {"A": {"A1": {"issue": "#788", "reason": "x", "expected_failures": ["missing:object_drawn_splats"]}}, "B": {}}
        states, _ = _states(self._record_without_object_drawn(), blocked)
        self.assertEqual(states["A1"], "live-fail")


class ExpectationsLoaderTests(unittest.TestCase):
    def _good(self):
        return {"schema": V.EXPECTATIONS_SCHEMA,
                "preregistered_thresholds": {"C_AGREEMENT_MIN": {
                    "value": 0.95, "assertions": ["C1", "C2", "C3"], "preregistered": "2026-11-05",
                    "reason": "ADR §9 left it unspecified"}},
                "blocked": {"A": {}, "B": {
            "A6": {"issue": "#788", "reason": "pick is a stub", "expected_failures": ["missing:pick_api"]}}}}

    def test_good(self):
        self.assertIn("A6", V.load_expectations(self._good())["B"])

    def test_rejections(self):
        mutations = [
            lambda d: d.__setitem__("schema", "x"),
            lambda d: d["blocked"].pop("A"),
            lambda d: d["blocked"]["B"].__setitem__("Z9", d["blocked"]["B"]["A6"]),
            lambda d: d["blocked"]["B"]["A6"].__setitem__("issue", "788"),
            lambda d: d["blocked"]["B"]["A6"].__setitem__("issue", "#abc"),
            lambda d: d["blocked"]["B"]["A6"].__setitem__("reason", " "),
            lambda d: d["blocked"]["B"]["A6"].__setitem__("expected_failures", []),
            lambda d: d["blocked"]["B"]["A6"].pop("expected_failures"),
            lambda d: d.pop("preregistered_thresholds"),
            lambda d: d["preregistered_thresholds"]["C_AGREEMENT_MIN"].__setitem__("value", 0.9),
            lambda d: d["preregistered_thresholds"]["C_AGREEMENT_MIN"].__setitem__("assertions", ["C1"]),
            lambda d: d["preregistered_thresholds"]["C_AGREEMENT_MIN"].pop("preregistered"),
            lambda d: d["preregistered_thresholds"]["C_AGREEMENT_MIN"].pop("reason"),
            lambda d: d["preregistered_thresholds"].__setitem__("OTHER", {}),
        ]
        for index, mutate in enumerate(mutations):
            with self.subTest(case=index):
                data = self._good()
                mutate(data)
                with self.assertRaises(V.RecordError):
                    V.load_expectations(data)

    def test_notes_never_change_a_state(self):
        record = _all_frames(passing_record(), lambda f: f.__setitem__("a5_tracers", _a5([0.9])))
        with_note = V.verdict(record, NO_BLOCKS, CLEAN_LOG, {"B": {"A5": "needs triage"}})
        without = V.verdict(record, NO_BLOCKS, CLEAN_LOG)
        self.assertEqual(with_note["assertions"]["A5"]["state"], without["assertions"]["A5"]["state"])
        self.assertEqual(with_note["assertions"]["A5"]["note"], "needs triage")
        self.assertEqual(with_note["gate_met"], without["gate_met"])
        with self.assertRaises(V.RecordError):
            V.load_notes({"notes": {"B": {"Z9": {"reason": "x"}}}})
        with self.assertRaises(V.RecordError):
            V.load_notes({"notes": {"B": {"A5": {"reason": " "}}}})

    def test_the_repository_expectations_file_loads(self):
        data = json.loads(EXPECTATIONS_PATH.read_text(encoding="utf-8"))
        loaded = V.load_expectations(data)
        V.load_notes(data)
        self.assertEqual(set(loaded), {"A", "B"})
        # Blocked is never green: every assertion the file blocks must be listed with an issue.
        for variant in loaded.values():
            for entry in variant.values():
                self.assertRegex(entry["issue"], r"^#\d+$")

    def test_v1_requires_both_views_in_each_variant(self):
        loaded = V.load_expectations(json.loads(EXPECTATIONS_PATH.read_text(encoding="utf-8")))
        for variant in V.VARIANTS:
            with self.subTest(variant=variant):
                record = _with_split(passing_record(variant))
                folder = _panels(self, record)
                states, verdict = _states(record, loaded, panel_dir=folder)
                self.assertEqual(states["V1"], "live-pass")
                self.assertTrue(verdict["gate_met"])
                self.assertEqual(len(verdict["assertions"]["V1"]["detail"]["panels"]), 16)
                # If the capture is disconnected, the missing job is a regression.
                split = record.pop("split_screen")
                states, verdict = _states(record, loaded, panel_dir=folder)
                self.assertEqual(states["V1"], "live-fail")
                self.assertIn("V1", verdict["regressions"])
                self.assertFalse(verdict["gate_met"])
                record["split_screen"] = split
                split["views"].pop()
                states, verdict = _states(record, loaded, panel_dir=folder)
                self.assertEqual(states["V1"], "live-fail")
                self.assertIn("V1", verdict["regressions"])
                self.assertFalse(verdict["gate_met"])

    def test_s2_is_live_in_variant_b(self):
        # CI run 42876253541: variant B rasters 192384 splat casters per frame and S2 passes on
        # all 600 frames, so its #1095 block was stale. S2 is now judged live in B: a passing
        # S2 is live-pass, a failing S2 is a regression, and re-adding the old block is stale-block.
        loaded = V.load_expectations(json.loads(EXPECTATIONS_PATH.read_text(encoding="utf-8")))
        self.assertNotIn("S2", loaded["B"])
        self.assertNotIn("S2", loaded["A"])  # On the HLOD route since PR-12.
        states, v = _states(passing_record("B"), loaded)
        self.assertEqual(states["S2"], "live-pass")
        self.assertNotIn("S2", v["stale_blocks"])
        failing = _all_frames(passing_record("B"), lambda f: f["shadow_rois"][V.SHADOW_SETUPS["S2"]].__setitem__("shadow_luma", 0.4))
        states, v = _states(failing, loaded)
        self.assertEqual(states["S2"], "live-fail")
        self.assertIn("S2", v["regressions"])
        readded = {variant: dict(entries) for variant, entries in loaded.items()}
        readded["B"]["S2"] = {"issue": "#1095", "reason": "splat object casts no shadow onto a mesh floor",
                              "expected_failures": ["value:shadow_ratio>0.6"]}
        states, v = _states(passing_record("B"), readded)
        self.assertEqual(states["S2"], "stale-block")
        self.assertIn("S2", v["stale_blocks"])

    def test_s4_is_live_in_variant_b(self):
        loaded = V.load_expectations(json.loads(EXPECTATIONS_PATH.read_text(encoding="utf-8")))
        self.assertNotIn("S4", loaded["A"])
        record = passing_record("B")
        setup = V.SHADOW_SETUPS["S4"]
        roi = record["frames"][5]["shadow_rois"][setup]
        # A power-of-two denominator preserves the exact boundary and its next float.
        roi.update(shadow_luma=0.3, control_luma=0.5)
        states, v = _states(record, loaded)
        self.assertEqual(states["S4"], "live-pass")
        self.assertNotIn("S4", v["stale_blocks"])
        self.assertNotIn("S4", loaded["B"])

        readded = copy.deepcopy(loaded)
        readded["B"]["S4"] = {"issue": "#1095", "reason": "splat object casts no shadow onto the splat world",
                              "expected_failures": ["value:shadow_ratio>0.6"]}
        states, v = _states(record, readded)
        self.assertEqual(states["S4"], "stale-block")
        self.assertIn("S4", v["stale_blocks"])

        for value, code in ((math.nextafter(0.3, 1.0), "value:shadow_ratio>0.6"),
                            (None, f"missing:shadow_roi:{setup}")):
            with self.subTest(code=code):
                if value is None:
                    del roi["shadow_luma"]
                else:
                    roi["shadow_luma"] = value
                states, v = _states(record, loaded)
                self.assertEqual(states["S4"], "live-fail")
                self.assertIn("S4", v["regressions"])
                self.assertEqual(v["assertions"]["S4"]["codes"], [code])
                self.assertEqual(v["assertions"]["S4"]["failing_frames"], 1)

    def test_a4_card_showing_through_world_is_a_live_regression_in_variant_b(self):
        data = json.loads(EXPECTATIONS_PATH.read_text(encoding="utf-8"))
        loaded = V.load_expectations(data)
        notes = V.load_notes(data)
        record = passing_record("B")
        self.assertEqual(V.verdict(record, loaded, CLEAN_LOG, notes)["assertions"]["A4"]["state"], "live-pass")
        # One early probe sees the card where its CPU reference puts the fence in front.
        probe = record["frames"][0]["a4_probes"][0]
        self.assertEqual(probe["cpu_front"], "world")
        probe["pixel"] = list(probe["object_ref"])
        v = V.verdict(record, loaded, CLEAN_LOG, notes)
        self.assertEqual(v["assertions"]["A4"]["state"], "live-fail")
        self.assertIn("A4", v["regressions"])
        self.assertEqual(v["assertions"]["A4"]["codes"], ["value:a4_world_front_mismatch"])
        self.assertEqual(v["assertions"]["A4"]["failing_frames"], 1)


class ControlTests(unittest.TestCase):
    def test_every_control_is_proven_on_a_passing_record(self):
        controls = V.run_controls(passing_record(), CLEAN_LOG)
        self.assertEqual(set(controls), {"1", "2", "3", "4", "5", "6", "7"})
        for number, result in controls.items():
            with self.subTest(control=number):
                self.assertEqual(result["state"], "proven", result)

    def test_runtime_switch_availability_is_reported(self):
        controls = V.run_controls(passing_record(), CLEAN_LOG)
        # Control 3 has a runtime switch since PR-1 (GODOTGS_TEST_DISABLE_SHADOW_CASTER_PASS=1, tests builds).
        self.assertEqual({n for n, r in controls.items() if not r["runtime_switch"]}, {"1", "2", "7"})

    def test_too_few_fresh_frames_control_turns_every_target_red(self):
        # Control 7 replays base variant A: the serial moves by 5 per frame, one frame is fresh.
        control = V.run_controls(passing_record("A"), CLEAN_LOG)["7"]
        self.assertEqual(control["state"], "proven", control)
        self.assertEqual(set(control["targets"]), set(V.ASSERTION_IDS) - {"V1"})
        for aid, codes in control["target_codes_after"].items():
            self.assertIn("stale:frame_serial", codes, aid)

    def test_control_on_an_already_failing_target_is_unproven(self):
        record = _all_frames(passing_record(), lambda f: f["pick"].__setitem__("api_available", False))
        self.assertEqual(V.run_controls(record, CLEAN_LOG)["6"]["state"], "unproven")

    def test_a_blind_assertion_is_reported_broken(self):
        original = V.FRAME_EVALUATORS["A6"]
        try:
            V.FRAME_EVALUATORS["A6"] = lambda frame, record: []
            self.assertEqual(V.run_controls(passing_record(), CLEAN_LOG)["6"]["state"], "broken")
        finally:
            V.FRAME_EVALUATORS["A6"] = original

    def test_controls_do_not_mutate_the_input(self):
        record = passing_record()
        before = copy.deepcopy(record)
        V.run_controls(record, CLEAN_LOG)
        self.assertEqual(record, before)


class ReportTests(unittest.TestCase):
    def test_markdown_lists_every_assertion(self):
        _, v = _states(passing_record())
        table = V.markdown_table([v])
        self.assertIn("P3 600/600 matched", table)
        self.assertIn("CPU, whole viewport and Present unmeasured", table)
        for aid in V.ASSERTION_IDS:
            self.assertIn(f"| {aid} |", table)


if __name__ == "__main__":
    unittest.main(verbosity=2)
